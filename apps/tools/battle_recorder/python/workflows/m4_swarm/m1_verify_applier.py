#!/usr/bin/env python3
"""Apply High-Density Blind Verifier Verdicts (`reject` / 4-bit `partial`) and emit `baas.verified.v1`.

Takes:
  - Step 1A base keyframe boxes JSON (`*_step1a_boxes.json`)
  - Step 1B Delta Grid index (`*_kf_delta_index.json`) & Stage 1 delta edits (`*_delta_edits.json`)
  - Stage 3 Verify Grid index (`*_verify_index.json`) & Verifier verdicts (`*_verify_verdicts.json`)

Produces:
  - Final adjudicated keyframe boxes JSON (`*_kf_final_boxes.json`) ready for bidirectional propagation
  - Standardized `baas.verified.v1` JSONL + `.meta.json` for `@integrator` & `@supervisor`
"""

from __future__ import annotations

import argparse
import json
import time
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence

from common import (
    atomic_write_json,
    emit_shard_meta,
    norm_to_xyxy,
    utc_now_iso,
    write_jsonl_atomic,
    xyxy_to_norm_box,
)


def apply_verified_deltas(
    base_boxes_path: Path,
    delta_index_path: Path,
    delta_edits_path: Path,
    verify_index_path: Path,
    verdicts_path: Path,
    out_final_boxes_path: Path,
    out_verified_jsonl_path: Path,
    *,
    method_id: str = "M1_kf_track",
    width: int = 1280,
    height: int = 720,
) -> Dict[str, Any]:
    started_utc = utc_now_iso()
    t0 = time.perf_counter()

    base_raw = json.loads(base_boxes_path.read_text(encoding="utf-8"))
    boxes_by_f: Dict[int, List[Optional[Dict[str, Any]]]] = {
        int(f): [dict(b) for b in blist] for f, blist in base_raw.items()
    }
    v_idx = json.loads(verify_index_path.read_text(encoding="utf-8"))
    verdicts = json.loads(verdicts_path.read_text(encoding="utf-8"))
    sample_id = str(v_idx["sample_id"])

    stats = {
        "total_edits_reviewed": 0,
        "approved": 0,
        "rejected": 0,
        "partial": 0,
        "overridden": 0,
        "deletions_approved": 0,
        "deletions_rejected": 0,
    }
    per_frame_verdict: Dict[int, str] = {}
    per_frame_del_uncertain: Dict[int, bool] = {}
    per_frame_notes: Dict[int, List[str]] = {}

    for kind in ("body", "hp"):
        v_entries = list(v_idx.get(f"{kind}_entries") or ())
        rej_map = {int(r[0]): str(r[1]) for r in (verdicts.get(f"{kind}_reject") or ())}
        part_map = {
            int(p[0]): (str(p[1]).strip(), str(p[2]) if len(p) > 2 else "")
            for p in (verdicts.get(f"{kind}_partial") or ())
        }
        # OPT-18: Optional direct override `[[n, "drop" | [x1,y1,x2,y2], "why"]]` so verifier can directly fix/drop alarmed cells!
        over_map = {
            int(o[0]): (o[1], str(o[2]) if len(o) > 2 else "")
            for o in (verdicts.get(f"{kind}_override") or ())
        }

        for ent in v_entries:
            stats["total_edits_reviewed"] += 1
            vn = int(ent["n"])
            f = int(ent["frame_idx"])
            bi = int(ent["box_idx"])
            old_xy = [int(v) for v in ent["old_xyxy"]]
            new_xy = [int(v) for v in ent["new_xyxy"]] if ent.get("new_xyxy") is not None else None
            is_del = new_xy is None

            if f not in boxes_by_f or not (0 <= bi < len(boxes_by_f[f])) or boxes_by_f[f][bi] is None:
                continue

            if vn in over_map:
                ov_val, why = over_map[vn]
                stats["overridden"] += 1
                per_frame_verdict[f] = "revise"
                if ov_val in ("drop", "DEL", None):
                    boxes_by_f[f][bi] = None
                    stats["deletions_approved"] += 1
                    per_frame_notes.setdefault(f, []).append(f"{kind}#b{bi} OVERRIDE_DROP: {why}")
                elif isinstance(ov_val, (list, tuple)) and len(ov_val) == 4:
                    cur = boxes_by_f[f][bi]
                    assert cur is not None
                    updated = xyxy_to_norm_box([int(v) for v in ov_val], cur["cls_name"], width, height, conf=0.99)
                    if cur.get("side") == "enemy":
                        updated["side"] = "enemy"
                    boxes_by_f[f][bi] = updated
                    per_frame_notes.setdefault(f, []).append(f"{kind}#b{bi} OVERRIDE_XYXY: {why}")
                continue

            if vn in rej_map:
                stats["rejected"] += 1
                if is_del:
                    stats["deletions_rejected"] += 1
                    per_frame_del_uncertain[f] = True
                per_frame_verdict[f] = "revise"
                per_frame_notes.setdefault(f, []).append(f"{kind}#b{bi} REJECT: {rej_map[vn]}")
                # Keep old_xy unchanged (conservative restore)
                continue

            if vn in part_map and not is_del and new_xy is not None:
                mask_str, why = part_map[vn]
                if len(mask_str) != 4 or any(c not in "01" for c in mask_str):
                    raise ValueError(f"Invalid 4-bit partial mask '{mask_str}' for {kind} n={vn}")
                merged_xy = [new_xy[k] if mask_str[k] == "1" else old_xy[k] for k in range(4)]
                if merged_xy[2] <= merged_xy[0] + 1 or merged_xy[3] <= merged_xy[1] + 1:
                    # Fallback to old box if partial mask created degenerate geometry
                    per_frame_notes.setdefault(f, []).append(f"{kind}#b{bi} PARTIAL_DEGENERATE_REVERT")
                    continue
                cur = boxes_by_f[f][bi]
                assert cur is not None
                updated = xyxy_to_norm_box(merged_xy, cur["cls_name"], width, height, conf=0.99)
                if cur.get("side") == "enemy":
                    updated["side"] = "enemy"
                boxes_by_f[f][bi] = updated
                stats["partial"] += 1
                per_frame_verdict[f] = "revise"
                per_frame_notes.setdefault(f, []).append(f"{kind}#b{bi} PARTIAL({mask_str}): {why}")
                continue

            # Approved!
            stats["approved"] += 1
            per_frame_verdict.setdefault(f, "approve")
            if is_del:
                stats["deletions_approved"] += 1
                boxes_by_f[f][bi] = None
            else:
                assert new_xy is not None
                cur = boxes_by_f[f][bi]
                assert cur is not None
                updated = xyxy_to_norm_box(new_xy, cur["cls_name"], width, height, conf=0.99)
                if cur.get("side") == "enemy":
                    updated["side"] = "enemy"
                boxes_by_f[f][bi] = updated

    # Also carry over any verified `extra_adds` from delta_edits (e.g. missed student/HP bar recovered in Step 1B/2B)
    delta_edits_raw = json.loads(delta_edits_path.read_text(encoding="utf-8")) if delta_edits_path.is_file() else {}
    for add_item in (delta_edits_raw.get("extra_adds") or ()):
        af = int(add_item.get("frame_idx", add_item.get("f", -1)))
        if af < 0 or af not in boxes_by_f:
            continue
        cname = str(add_item["cls_name"]).strip()
        side = "enemy" if add_item.get("side") == "enemy" else "ally"
        if cname.startswith(("E:", "enemy:")):
            side = "enemy"
            cname = cname.split(":", 1)[1].strip()
        axy = [int(v) for v in add_item["xyxy"]]
        new_b = xyxy_to_norm_box(axy, cname, width, height, conf=0.98)
        if side == "enemy":
            new_b["side"] = "enemy"
        boxes_by_f[af].append(new_b)
        stats["extra_adds_applied"] = stats.get("extra_adds_applied", 0) + 1

    final_boxes_by_f: Dict[int, List[Dict[str, Any]]] = {
        f: [b for b in blist if b is not None] for f, blist in sorted(boxes_by_f.items())
    }
    atomic_write_json(out_final_boxes_path, {str(k): v for k, v in final_boxes_by_f.items()})

    # Emit standardized `baas.verified.v1` JSONL for all verified frames
    ver_records: List[Dict[str, Any]] = []
    for f in sorted(final_boxes_by_f.keys()):
        ver_records.append(
            {
                "schema_version": "baas.verified.v1",
                "sample_id": sample_id,
                "frame_idx": int(f),
                "method_id": method_id,
                "verdict": per_frame_verdict.get(f, "approve"),
                "del_uncertain": bool(per_frame_del_uncertain.get(f, False)),
                "needs_human_attention": bool(per_frame_del_uncertain.get(f, False)),
                "payload_mode": "full_boxes",
                "boxes": final_boxes_by_f[f],
                "elapsed_sec": 0.0,
                "notes": "; ".join(per_frame_notes.get(f, [])) or "Verified via high-density red/cyan grid.",
            }
        )
    v_sha = write_jsonl_atomic(out_verified_jsonl_path, ver_records)
    elapsed = time.perf_counter() - t0
    finished_utc = utc_now_iso()

    emit_shard_meta(
        out_verified_jsonl_path.with_suffix(".meta.json"),
        method_id=method_id,
        sample_id=sample_id,
        shard_id="verify_applied",
        source_stage="stage2_verify",
        agent_id="m1_verify_applier",
        model_name="verify_grid_applier_v1",
        started_at_utc=started_utc,
        finished_at_utc=finished_utc,
        wall_elapsed_sec=elapsed,
        net_frames_covered=len(final_boxes_by_f),
        visually_inspected_frames=len(per_frame_verdict),
        propagated_frames=0,
        stage_timings_sec={"verify_apply_sec": elapsed},
        outbox_path=out_verified_jsonl_path,
        outbox_sha256=v_sha,
        extra=stats,
    )
    return {
        "status": "ok",
        "final_boxes_path": str(out_final_boxes_path),
        "verified_jsonl_path": str(out_verified_jsonl_path),
        "stats": stats,
    }


def main() -> int:
    p = argparse.ArgumentParser(description="Apply blind verifier verdicts and output final verified keyframe boxes.")
    p.add_argument("--base-boxes-json", type=Path, required=True)
    p.add_argument("--delta-index-json", type=Path, required=True)
    p.add_argument("--delta-edits-json", type=Path, required=True)
    p.add_argument("--verify-index-json", type=Path, required=True)
    p.add_argument("--verdicts-json", type=Path, required=True)
    p.add_argument("--out-final-boxes-json", type=Path, required=True)
    p.add_argument("--out-verified-jsonl", type=Path, required=True)
    p.add_argument("--method-id", default="M1_kf_track")
    ns = p.parse_args()

    res = apply_verified_deltas(
        ns.base_boxes_json,
        ns.delta_index_json,
        ns.delta_edits_json,
        ns.verify_index_json,
        ns.verdicts_json,
        ns.out_final_boxes_json,
        ns.out_verified_jsonl,
        method_id=ns.method_id,
    )
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
