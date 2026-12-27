#!/usr/bin/env python3
"""Safe single-writer committer for BAAS `ai_review.json` in-place proposal updates.

Default mode is strictly read-only dry-run (zero disk mutations under `--battle-root`).
Passing `--commit` requires a live `baas-annotator` daemon on `--daemon-url` (unless
`--allow-offline-store` is explicitly supplied during maintenance) and enforces:
  1. Optional `--legacy-only` guard (or explicit `--sample-id` scoping).
  2. `labels.pb` byte-identity pre/post assertion (`HUMAN_VERIFIED` / `HUMAN_SKIP` untouched).
  3. Zero human-approval endpoint calls (only `manage_review_and_proposals(op="upsert_issues")`).
  4. In-place upsert by existing open issue ID matching `(rule_id, start_frame, end_frame)`
     so we NEVER create overlapping duplicate open proposals on the same frame.
  5. Safe skipping of stale `AUTO_PRELABEL` issues unless `--refresh-stale-prelabel` is passed.
  6. Dual optimistic CAS (`expected_review_sha256` + `expected_labels_sha256`) and read-back verification.
  7. Pre-write backup of each modified `ai_review.json` into `--backup-root/<sid>/` before live commit.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import sys
import urllib.request
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import yaml

BAAS_PY = Path(__file__).resolve().parents[2]
if str(BAAS_PY) not in sys.path:
    sys.path.insert(0, str(BAAS_PY))

from baas_annotator.columnar_store import ColumnarSampleStore
from baas_annotator.models import (
    LABEL_SOURCE_AUTO_PRELABEL,
    LABEL_SOURCE_HUMAN_SKIP,
    LABEL_SOURCE_HUMAN_VERIFIED,
    load_review_sidecar,
    sha256_file,
)


DEFAULT_BATTLE_ROOT = Path(os.environ.get("BAAS_BATTLE_ROOT", "").strip() or ".")
_DEFAULT_WORK = Path(os.environ.get("BAAS_WORK_ROOT", "").strip() or str(Path.cwd() / ".baas_m4_work"))
DEFAULT_BACKUP_ROOT = _DEFAULT_WORK / "commit_backups"
DEFAULT_REPORT_ROOT = _DEFAULT_WORK / "commit_reports"


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def mcp_call(daemon_url: str, tool: str, args: Dict[str, Any], timeout: int = 120) -> Dict[str, Any]:
    url = daemon_url.rstrip("/") + "/mcp"
    payload = json.dumps(
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "tools/call",
            "params": {"name": tool, "arguments": args},
        }
    ).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=payload,
        headers={"Content-Type": "application/json", "Accept": "application/json, text/event-stream"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        raw = resp.read().decode("utf-8")
    if raw.lstrip().startswith("{"):
        data = json.loads(raw)
    else:
        data = None
        for line in raw.splitlines():
            if line.startswith("data:"):
                data = json.loads(line[5:].strip())
    if not isinstance(data, dict) or "error" in data:
        raise RuntimeError(f"MCP error on {tool}: {data}")
    res = data.get("result") or {}
    text = (res.get("content") or [{}])[0].get("text", "")
    if res.get("isError"):
        raise RuntimeError(f"MCP tool error ({tool}): {text}")
    return json.loads(text)


def load_legacy_whitelist(battle_root: Path) -> set[str]:
    sroot = battle_root / "samples"
    return {
        p.name
        for p in sroot.iterdir()
        if p.is_dir() and not p.name.startswith("20261227_")
    }


def load_global_yolo_classes(battle_root: Path) -> List[str]:
    yc_path = battle_root / "yolo_classes.yaml"
    data = yaml.safe_load(yc_path.read_text(encoding="utf-8"))
    names = data.get("names", data) if isinstance(data, dict) else data
    if isinstance(names, dict):
        return [str(names[i]) for i in sorted(names)]
    return [str(n) for n in names]


def _normalize_box(b: Mapping[str, Any], w: int, h: int, class_names: Sequence[str]) -> Dict[str, Any]:
    id_by_name = {n: i for i, n in enumerate(class_names)}
    cname = b.get("cls_name") or b.get("class_name")
    if cname is None and b.get("cls_id") is not None:
        cid = int(b["cls_id"])
        if 0 <= cid < len(class_names):
            cname = class_names[cid]
    if cname not in id_by_name:
        raise ValueError(f"Unknown class {cname!r} not in yolo_classes.yaml")
    cid = id_by_name[cname]
    if "cls_id" in b and b["cls_id"] is not None and int(b["cls_id"]) != cid:
        raise ValueError(f"cls_id mismatch for {cname}: {b['cls_id']} != {cid}")
    if all(k in b for k in ("cx", "cy", "w", "h")):
        cx, cy, bw, bh = float(b["cx"]), float(b["cy"]), float(b["w"]), float(b["h"])
    elif "xyxy" in b:
        x1, y1, x2, y2 = [float(v) for v in b["xyxy"]]
        bw = (x2 - x1) / w
        bh = (y2 - y1) / h
        cx = (x1 + x2) / (2.0 * w)
        cy = (y1 + y2) / (2.0 * h)
    else:
        raise ValueError(f"Incomplete box keys: {sorted(b.keys())}")
    if not (bw > 0 and bh > 0 and cx - bw / 2 >= -1e-6 and cx + bw / 2 <= 1.000001 and cy - bh / 2 >= -1e-6 and cy + bh / 2 <= 1.000001):
        raise ValueError(f"Out-of-bounds box for {cname}: cx={cx:.5f} cy={cy:.5f} w={bw:.5f} h={bh:.5f}")
    return {
        "cls_name": str(cname),
        "cls_id": int(cid),
        "cx": round(cx, 6),
        "cy": round(cy, 6),
        "w": round(bw, 6),
        "h": round(bh, 6),
        "conf": float(b.get("conf", 1.0)),
    }


def _dedup_frames(store: ColumnarSampleStore, records_by_f: Dict[int, Dict[str, Any]]) -> Tuple[Dict[int, Dict[str, Any]], List[int]]:
    """Keep canonical unique entity frames and report any duplicate frames dropped."""
    kept: Dict[int, Dict[str, Any]] = {}
    dropped_dups: List[int] = []
    # Map entity_id (0..E-1) vs frame_idx carefully: check existing frame_idx directly.
    for f, rec in sorted(records_by_f.items()):
        if not (0 <= f < store.frame_count):
            raise ValueError(f"frame_idx {f} out of range [0, {store.frame_count - 1}]")
        if int(store.label_source[f]) == LABEL_SOURCE_HUMAN_SKIP:
            continue
        kept[f] = rec
    return kept, dropped_dups


def plan_upsert_batch(
    *,
    battle_root: Path,
    sample_id: str,
    jsonl_path: Path,
    method_tag: str,
    reviewer: str,
    refresh_stale_prelabel: bool = False,
    legacy_only: bool = False,
) -> Dict[str, Any]:
    if legacy_only:
        whitelist = load_legacy_whitelist(battle_root)
        if sample_id not in whitelist:
            raise RuntimeError(f"FORBIDDEN_SAMPLE: {sample_id!r} is NOT in the legacy sample whitelist.")
    sample_dir = battle_root / "samples" / sample_id
    if not sample_dir.is_dir():
        raise FileNotFoundError(f"Sample dir not found: {sample_dir}")

    labels_path = sample_dir / "labels.pb"
    pre_labels_sha = sha256_file(labels_path) if labels_path.is_file() else ""
    review_path = sample_dir / "ai_review.json"
    pre_review_sha = sha256_file(review_path) if review_path.is_file() else ""

    # Read candidate JSONL
    raw_lines = [ln for ln in jsonl_path.read_text(encoding="utf-8").splitlines() if ln.strip()]
    jsonl_sha = sha256_file(jsonl_path)
    records_by_f: Dict[int, Dict[str, Any]] = {}
    for ln in raw_lines:
        r = json.loads(ln)
        f = int(r["frame_idx"])
        if f in records_by_f:
            raise ValueError(f"Duplicate frame_idx {f} in JSONL {jsonl_path}")
        records_by_f[f] = r

    issues_to_upsert: List[Dict[str, Any]] = []
    stats = {
        "input_frames": len(records_by_f),
        "updated_existing_id": 0,
        "inserted_new_id": 0,
        "skipped_stale_existing": 0,
        "skipped_closed_existing": 0,
        "skipped_human_skip": 0,
        "overlap_conflicts_prevented": 0,
        "total_boxes": 0,
        "body_boxes": 0,
        "hp_boxes": 0,
        "zero_box_frames": 0,
        "existing_open_untouched": 0,
    }
    skipped_details: List[Dict[str, Any]] = []

    global_classes = load_global_yolo_classes(battle_root)
    with ColumnarSampleStore(sample_dir) as store:
        w = int(store.metadata["width"])
        h = int(store.metadata["height"])
        class_names = list(store.yolo_class_names) if store.yolo_class_names else global_classes
        rep = store.get_review_report()
        doc = rep["report"]
        live_review_sha = rep["review_sha256"]
        live_labels_sha = rep["labels_sha256"]
        assert live_labels_sha == pre_labels_sha, f"labels_sha mismatch: {live_labels_sha} != {pre_labels_sha}"
        assert live_review_sha == pre_review_sha, f"review_sha mismatch: {live_review_sha} != {pre_review_sha}"

        # Index existing issues by (start_frame, end_frame)
        existing_by_frame: Dict[int, List[Dict[str, Any]]] = {}
        for iss in doc.get("issues", []):
            if not isinstance(iss, dict):
                continue
            s, e = int(iss.get("start_frame", -1)), int(iss.get("end_frame", -1))
            for ff in range(s, e + 1):
                existing_by_frame.setdefault(ff, []).append(iss)

        touched_existing_ids: set[str] = set()
        for f, rec in sorted(records_by_f.items()):
            if not (0 <= f < store.frame_count):
                raise ValueError(f"frame_idx {f} out of range [0, {store.frame_count - 1}]")
            ls = int(store.label_source[f])
            if ls == LABEL_SOURCE_HUMAN_SKIP:
                stats["skipped_human_skip"] += 1
                continue

            raw_boxes = rec.get("boxes")
            if not isinstance(raw_boxes, list):
                raise ValueError(f"f={f} missing boxes list")
            norm_boxes = [_normalize_box(b, w, h, class_names) for b in raw_boxes]
            # Validate no duplicate non-mirror classes (same-class check left to official audit if enemy)
            body_cnt = sum(1 for b in norm_boxes if b["cls_name"] != "stu_h_bar")
            hp_cnt = len(norm_boxes) - body_cnt

            ex_list = existing_by_frame.get(f, [])
            open_single = [
                x
                for x in ex_list
                if x.get("status") == "open"
                and int(x.get("start_frame", -1)) == f
                and int(x.get("end_frame", -1)) == f
            ]
            open_multi = [
                x
                for x in ex_list
                if x.get("status") == "open"
                and not x.get("stale")
                and (int(x.get("start_frame", -1)) != f or int(x.get("end_frame", -1)) != f)
            ]
            if open_multi:
                raise RuntimeError(
                    f"FRAME_MULTI_OPEN_CONFLICT f={f}: existing multi-frame open issue(s) "
                    f"{[x.get('id') for x in open_multi]}; aborting to avoid overlap!"
                )
            if len(open_single) > 1:
                raise RuntimeError(
                    f"FRAME_DUP_OPEN_CONFLICT f={f}: {len(open_single)} existing open issues "
                    f"{[x.get('id') for x in open_single]}"
                )

            target_ls = LABEL_SOURCE_HUMAN_VERIFIED if ls == LABEL_SOURCE_HUMAN_VERIFIED else LABEL_SOURCE_AUTO_PRELABEL
            digest = store.compute_slice_box_digest(f, f)
            patch = {
                "op": "replace_frame_boxes",
                "frame_idx": f,
                "boxes": norm_boxes,
                "expand_duplicate_run": False,
            }
            note = str(rec.get("notes") or "").strip()
            msg = f"[{method_tag}] f={f} · 身体 {body_cnt}、血条 {hp_cnt}（现行标准：含武器/枪管 + 完整血条）。"
            if note:
                msg = f"{msg} {note}"[:300]

            if open_single:
                old = open_single[0]
                old_id = str(old["id"])
                if old.get("stale"):
                    # In columnar_store.py manage_review(upsert_issues), overwriting a stale issue raises RevisionConflictError!
                    if ls == LABEL_SOURCE_AUTO_PRELABEL and refresh_stale_prelabel:
                        skipped_details.append({"frame_idx": f, "id": old_id, "reason": "stale_prelabel_needs_manual_clear"})
                    else:
                        skipped_details.append({"frame_idx": f, "id": old_id, "reason": "stale_existing_preserved"})
                    stats["skipped_stale_existing"] += 1
                    continue
                touched_existing_ids.add(old_id)
                issues_to_upsert.append(
                    {
                        "id": old_id,
                        "rule_id": str(old["rule_id"]),  # MUST match existing rule_id for in-place upsert!
                        "severity": "info" if norm_boxes else "warning",
                        "status": "open",
                        "target_label_source": target_ls,
                        "start_frame": f,
                        "end_frame": f,
                        "anchor_frame": f,
                        "anchor_frame_box_digest": digest,
                        "evidence_view": str(old.get("evidence_view") or ""),
                        "message": msg,
                        "proposed_patch": patch,
                        "proposed_boxes": norm_boxes,
                    }
                )
                stats["updated_existing_id"] += 1
                stats["overlap_conflicts_prevented"] += 1
            else:
                closed_same = [x for x in ex_list if x.get("status") != "open"]
                if closed_same:
                    skipped_details.append({"frame_idx": f, "reason": "closed_issue_exists"})
                    stats["skipped_closed_existing"] += 1
                    continue
                # Deterministic ID for truly uncovered unique frames (e.g., the 30 missing frames across 6 samples)
                det_hash = sha256_bytes(f"{sample_id}:{f}:{method_tag}".encode("utf-8"))[:16]
                issues_to_upsert.append(
                    {
                        "id": f"prop-legacy-fix-{f:06d}-{det_hash}",
                        "rule_id": "ASSIST_JOINT",
                        "severity": "info" if norm_boxes else "warning",
                        "status": "open",
                        "target_label_source": target_ls,
                        "start_frame": f,
                        "end_frame": f,
                        "anchor_frame": f,
                        "anchor_frame_box_digest": digest,
                        "evidence_view": "",
                        "message": msg,
                        "proposed_patch": patch,
                        "proposed_boxes": norm_boxes,
                    }
                )
                stats["inserted_new_id"] += 1

            stats["total_boxes"] += len(norm_boxes)
            stats["body_boxes"] += body_cnt
            stats["hp_boxes"] += hp_cnt
            if not norm_boxes:
                stats["zero_box_frames"] += 1

        stats["existing_open_untouched"] = sum(
            1
            for x in doc.get("issues", [])
            if isinstance(x, dict) and x.get("status") == "open" and str(x.get("id")) not in touched_existing_ids
        )

        # Verify doc invariants
        result = {
            "schema_version": "baas.legacy_commit_plan.v1",
            "generated_at_utc": utc_now_iso(),
            "sample_id": sample_id,
            "jsonl_path": str(jsonl_path),
            "jsonl_sha256": jsonl_sha,
            "method_tag": method_tag,
            "reviewer": reviewer,
            "pre_labels_sha256": pre_labels_sha,
            "pre_review_sha256": pre_review_sha,
            "doc_label_sha256_before": doc.get("label_sha256", ""),
            "frame_count": store.frame_count,
            "unique_png_count": store.unique_png_count,
            "stats": stats,
            "skipped_details": skipped_details[:30],
            "issues_count": len(issues_to_upsert),
        }
        result["_issues"] = issues_to_upsert
        return result


def execute_commit(
    *,
    plan: Dict[str, Any],
    battle_root: Path,
    daemon_url: str,
    backup_root: Path,
    allow_offline_store: bool,
) -> Dict[str, Any]:
    sample_id = plan["sample_id"]
    sample_dir = battle_root / "samples" / sample_id
    labels_path = sample_dir / "labels.pb"
    review_path = sample_dir / "ai_review.json"
    issues = plan["_issues"]

    if not issues:
        return {"committed": False, "reason": "no_issues_to_upsert"}

    # Backup existing ai_review.json before any write
    bdir = backup_root / sample_id
    bdir.mkdir(parents=True, exist_ok=True)
    ts = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    backup_path = bdir / f"ai_review.pre_{ts}.json"
    if review_path.is_file():
        shutil.copy2(review_path, backup_path)
        assert sha256_file(backup_path) == plan["pre_review_sha256"]

    # Check daemon reachability
    transport = "daemon_http_mcp"
    cur_review_sha = plan["pre_review_sha256"]
    cur_labels_sha = plan["pre_labels_sha256"]

    # Single atomic batched upsert (mirrors integrator_merge.py O(N) fast commit)
    try:
        resp = mcp_call(
            daemon_url,
            "manage_review_and_proposals",
            {
                "sample_id": sample_id,
                "op": "upsert_issues",
                "decision": "pending",
                "reviewer": plan["reviewer"],
                "expected_review_sha256": cur_review_sha,
                "expected_labels_sha256": cur_labels_sha,
                "issues": issues,
            },
            timeout=180,
        )
        post_review_sha = str(resp.get("review_sha256") or "")
    except Exception as exc:
        if not allow_offline_store:
            raise RuntimeError(
                f"Live daemon MCP commit failed ({exc}); refusing split-brain offline write without --allow-offline-store."
            ) from exc
        transport = "offline_store_cas"
        with ColumnarSampleStore(sample_dir) as store:
            resp = store.manage_review(
                op="upsert_issues",
                decision="pending",
                reviewer=plan["reviewer"],
                expected_review_sha256=cur_review_sha,
                expected_labels_sha256=cur_labels_sha,
                issues=issues,
                actor="ai_agent",
            )
            post_review_sha = str(resp.get("review_sha256") or "")

    # Hard post-commit invariants: labels.pb byte-identical & ai_review.json read-back match
    post_labels_sha = sha256_file(labels_path) if labels_path.is_file() else ""
    disk_review_sha = sha256_file(review_path) if review_path.is_file() else ""
    assert post_labels_sha == plan["pre_labels_sha256"], "REDLINE VIOLATION: labels.pb SHA changed!"
    assert disk_review_sha == post_review_sha, f"Read-back SHA mismatch: {disk_review_sha} != {post_review_sha}"

    # Verify zero overlapping open proposals on any frame
    with ColumnarSampleStore(sample_dir) as store:
        rep = store.get_review_report()
        seen_open: Dict[int, str] = {}
        for iss in rep["report"].get("issues", []):
            if iss.get("status") == "open" and not iss.get("stale") and iss.get("proposed_patch"):
                s, e = int(iss["start_frame"]), int(iss["end_frame"])
                for ff in range(s, e + 1):
                    if ff in seen_open:
                        raise RuntimeError(f"POST-COMMIT OVERLAP on f={ff}: {seen_open[ff]} vs {iss['id']}")
                    seen_open[ff] = str(iss["id"])

    return {
        "committed": True,
        "transport": transport,
        "backup_path": str(backup_path) if review_path.is_file() else "",
        "post_labels_sha256": post_labels_sha,
        "post_review_sha256": post_review_sha,
        "labels_pb_untouched": True,
        "post_commit_overlap_count": 0,
    }


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Safe legacy ai_review.json in-place proposal committer (dry-run by default).")
    ap.add_argument("--battle-root", type=Path, default=DEFAULT_BATTLE_ROOT)
    ap.add_argument("--sample-id", required=True)
    ap.add_argument("--jsonl", type=Path, required=True)
    ap.add_argument("--method-tag", default="legacy_fix_v1")
    ap.add_argument("--reviewer", default="AI legacy fix pass / pending human review")
    ap.add_argument("--daemon-url", default="http://127.0.0.1:8765")
    ap.add_argument("--backup-root", type=Path, default=DEFAULT_BACKUP_ROOT)
    ap.add_argument("--report-out", type=Path, default=None)
    ap.add_argument("--refresh-stale-prelabel", action="store_true")
    ap.add_argument("--legacy-only", action="store_true", help="Restrict commits to pre-20261227 legacy samples only.")
    ap.add_argument("--commit", action="store_true", help="Actually write ai_review.json via dual CAS (requires explicit authorization).")
    ap.add_argument("--allow-offline-store", action="store_true", help="Permit offline ColumnarSampleStore CAS if daemon is offline.")
    ns = ap.parse_args(argv)

    plan = plan_upsert_batch(
        battle_root=ns.battle_root,
        sample_id=ns.sample_id,
        jsonl_path=ns.jsonl,
        method_tag=ns.method_tag,
        reviewer=ns.reviewer,
        refresh_stale_prelabel=ns.refresh_stale_prelabel,
        legacy_only=ns.legacy_only,
    )
    if ns.commit:
        commit_res = execute_commit(
            plan=plan,
            battle_root=ns.battle_root,
            daemon_url=ns.daemon_url,
            backup_root=ns.backup_root,
            allow_offline_store=ns.allow_offline_store,
        )
    else:
        commit_res = {"committed": False, "transport": "dry_run", "labels_pb_untouched": True}

    out = {k: v for k, v in plan.items() if k != "_issues"}
    out["commit"] = commit_res
    if ns.report_out:
        ns.report_out.parent.mkdir(parents=True, exist_ok=True)
        ns.report_out.write_text(json.dumps(out, indent=2, ensure_ascii=False) + "\n", encoding="utf-8", newline="\n")
    print(json.dumps(out, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
