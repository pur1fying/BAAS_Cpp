#!/usr/bin/env python3
"""M1/M2 Stage 3: High-Density Red-Old vs Cyan-New Blind Verification Grid & Verdict Applier.

Upgrades `recheck_1226/review.py` (`VERIFY.md`) for ultra-fast blind cross-verification:
  - Packs up to 80 body boxes/page (10x8) or 120 HP bars/page (8x15) into compact WebP/JPG sheets.
  - Zero Stage 1 prose/rationale passed to verifier (strict anti-anchoring!).
  - Short red ticks = BEFORE box; long cyan guides + sparse exterior dots = AFTER box; `DEL` badge = deletion.
  - Verifier outputs ONLY `reject: [[n, "why"]]` or 4-bit edge selector `partial: [[n, "1001", "why"]]`
    (1 = keep cyan/new, 0 = revert to red/old); unlisted cells are approved.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

from common import (
    BAAS_PY_ROOT,
    BATTLE_ROOT,
    atomic_write_json,
    emit_shard_meta,
    norm_to_xyxy,
    resolve_battle_root,
    utc_now_iso,
    write_capped_image,
    xyxy_to_norm_box,
)

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.columnar_store import BattleDatasetWorkspace


def make_compare_cell(
    frame_bgr: np.ndarray,
    old_xyxy: Sequence[int],
    new_xyxy: Optional[Sequence[int]],
    n_idx: int,
    frame_idx: int,
    short_tag: str,
    *,
    is_bar: bool = False,
    alarm_badge: str = "",
) -> np.ndarray:
    """Render red-old vs cyan-new comparison cell (OPT-18: larger 310x112 HP cells + bright red alarm banner)."""
    ox1, oy1, ox2, oy2 = [int(v) for v in old_xyxy]
    nx1, ny1, nx2, ny2 = [int(v) for v in (new_xyxy if new_xyxy is not None else old_xyxy)]
    opt22_wide = (not is_bar) and (os.environ.get("BAAS_OPT22_WIDE_PAD", "1").strip().lower() not in ("0", "false", "no"))
    # OPT-18: 310x112 HP cells (40/page); OPT-22: 380x340 wide-pad body cells (`pad_x=68, pad_y=44`, 12/page)!
    w_c, h_c = (310, 112) if is_bar else ((380, 340) if opt22_wide else (172, 176))
    hdr_h = 18 if is_bar else (20 if opt22_wide else 16)
    pad_x = 20 if is_bar else (68 if opt22_wide else 14)
    pad_y = 20 if is_bar else (44 if opt22_wide else 14)
    lw, rw = min(ox1, nx1), max(ox2, nx2)
    th, bh = min(oy1, ny1), max(oy2, ny2)
    max_scale = 3.8 if is_bar else (2.6 if opt22_wide else 3.4)
    scale = min((w_c - 6) / float(max(1, rw - lw + pad_x * 2)), (h_c - hdr_h - 4) / float(max(1, bh - th + pad_y * 2)), max_scale)
    dx = w_c / 2.0 - 0.5 * (lw + rw) * scale
    dy = (h_c + hdr_h) / 2.0 - 0.5 * (th + bh) * scale

    mat = np.float32([[scale, 0.0, dx + (scale - 1.0) * 0.5], [0.0, scale, dy + (scale - 1.0) * 0.5]])
    cell = cv2.warpAffine(frame_bgr, mat, (w_c, h_c), flags=cv2.INTER_NEAREST, borderValue=(12, 14, 18))
    if alarm_badge:
        # Vivid crimson header background for OPT-18 / OPT-19 / SIGN? alarms so verifier eye snaps immediately!
        cell[:hdr_h, :] = (28, 22, 155) if ("OPT18" in alarm_badge or "OPT19" in alarm_badge) else (20, 82, 175)
    else:
        cell[:hdr_h, :] = (20, 22, 28)

    is_audit_only = (new_xyxy is not None) and (list(new_xyxy) == list(old_xyxy))
    suffix = " DEL" if new_xyxy is None else (" CHK" if is_audit_only else "")
    lbl = f"{n_idx} f{frame_idx} {short_tag[:7]}{suffix}"
    lcol = (245, 245, 255) if alarm_badge else ((80, 110, 255) if new_xyxy is None else (80, 235, 255))
    cv2.putText(cell, lbl, (3, hdr_h - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.38 if is_bar else 0.36, lcol, 1, cv2.LINE_AA)
    if alarm_badge:
        (tw, _), _ = cv2.getTextSize(alarm_badge, cv2.FONT_HERSHEY_SIMPLEX, 0.36, 1)
        cv2.putText(cell, alarm_badge, (max(3, w_c - tw - 4), hdr_h - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.36, (90, 250, 255), 1, cv2.LINE_AA)

    # Red short exterior ticks for OLD box
    red = (55, 65, 250)
    rx1, ry1 = int(round(ox1 * scale + dx)), int(round(oy1 * scale + dy))
    rx2, ry2 = int(round(ox2 * scale + dx)) - 1, int(round(oy2 * scale + dy)) - 1
    for vx in (rx1, rx2):
        if 0 <= vx < w_c:
            cv2.line(cell, (vx, hdr_h), (vx, min(h_c - 1, hdr_h + 10)), red, 2)
            cv2.line(cell, (vx, h_c - 1), (vx, max(hdr_h, h_c - 11)), red, 2)
    for vy in (ry1, ry2):
        if hdr_h <= vy < h_c:
            cv2.line(cell, (0, vy), (10, vy), red, 2)
            cv2.line(cell, (w_c - 1, vy), (w_c - 11, vy), red, 2)

    # Cyan long exterior guides + 1px sparse dots for NEW box
    if new_xyxy is not None:
        cyan = (245, 245, 20)
        cx1, cy1 = int(round(nx1 * scale + dx)), int(round(ny1 * scale + dy))
        cx2, cy2 = int(round(nx2 * scale + dx)) - 1, int(round(ny2 * scale + dy)) - 1
        g_thick = 2 if is_bar else 1
        for vx in (cx1, cx2):
            if 0 <= vx < w_c:
                if cy1 - 2 > hdr_h:
                    cv2.line(cell, (vx, hdr_h), (vx, cy1 - 2), cyan, g_thick)
                if cy2 + 2 < h_c - 1:
                    cv2.line(cell, (vx, cy2 + 2), (vx, h_c - 1), cyan, g_thick)
        for vy in (cy1, cy2):
            if hdr_h <= vy < h_c:
                if cx1 - 2 > 0:
                    cv2.line(cell, (0, vy), (cx1 - 2, vy), cyan, g_thick)
                if cx2 + 2 < w_c - 1:
                    cv2.line(cell, (cx2 + 2, vy), (w_c - 1, vy), cyan, g_thick)
        if not is_bar:
            if hdr_h <= cy1 - 1 < h_c:
                cell[cy1 - 1, max(0, cx1) : min(w_c, cx2 + 1) : 7] = cyan
            if hdr_h <= cy2 + 1 < h_c:
                cell[cy2 + 1, max(0, cx1) : min(w_c, cx2 + 1) : 7] = cyan
            if 0 <= cx1 - 1 < w_c:
                cell[max(hdr_h, cy1) : min(h_c, cy2 + 1) : 7, cx1 - 1] = cyan
            if 0 <= cx2 + 1 < w_c:
                cell[max(hdr_h, cy1) : min(h_c, cy2 + 1) : 7, cx2 + 1] = cyan

    border_col = (60, 60, 240) if alarm_badge else (36, 40, 48)
    cv2.rectangle(cell, (0, 0), (w_c - 1, h_c - 1), border_col, 2 if alarm_badge else 1)
    return cell


def build_verify_grids(
    sample_id: str,
    delta_index_path: Path,
    delta_edits_path: Path,
    out_dir: Path,
    *,
    battle_root: Optional[Path] = None,
    method_id: str = "M1_kf_track",
    alarm_badges_by_kind_n: Optional[Mapping[str, Mapping[int, str]]] = None,
    opt18_alarms_meta: Optional[Mapping[int, Mapping[str, Any]]] = None,
    opt19_alarms_meta: Optional[Mapping[int, Mapping[str, Any]]] = None,
    blind_body_audit_frac: float = 0.20,
) -> Dict[str, Any]:
    """Render OPT-22 wide-pad blind verification pages for edited/dropped/alarmed boxes + 20% blind ZERO_EDIT body sample."""
    started_utc = utc_now_iso()
    t0 = time.perf_counter()
    out_dir.mkdir(parents=True, exist_ok=True)
    # Clear stale verify pages so lower-density OPT-18 page count stays 100% clean!
    for old_p in out_dir.glob(f"{sample_id}_verify_*.jpg"):
        try:
            old_p.unlink()
        except OSError:
            pass
    d_idx = json.loads(delta_index_path.read_text(encoding="utf-8"))
    d_eds = json.loads(delta_edits_path.read_text(encoding="utf-8"))
    badges_map = alarm_badges_by_kind_n or {}
    opt18_meta = opt18_alarms_meta or {}
    opt19_meta = opt19_alarms_meta or {}

    eff_battle_root = resolve_battle_root(battle_root)
    ws = BattleDatasetWorkspace(eff_battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        w, h = int(store.width), int(store.height)
        pages_by_kind: Dict[str, List[Dict[str, Any]]] = {}
        entries_by_kind: Dict[str, List[Dict[str, Any]]] = {}

        # OPT-22: Low-density 4x3 = 12 body cells/page (replaces 80/p blind spot!); OPT-18: 5x8 = 40 HP cells/page!
        for kind, edit_key, cols, rows in (("body", "body_edits", 4, 3), ("hp", "hp_edits", 5, 8)):
            src_entries = {int(e["n"]): e for e in (d_idx.get(f"{kind}_entries") or ())}
            edits_raw = list(d_eds.get(edit_key) or ())
            # OPT-22 ZERO_EDIT blind injection: randomly sample `blind_body_audit_frac` of untouched body entries
            if kind == "body" and blind_body_audit_frac > 0.0 and src_entries:
                import random as _rand

                edited_ns = {
                    int(ed["n"]) if isinstance(ed, Mapping) else int(ed[0])
                    for ed in edits_raw
                }
                untouched_ns = sorted(n for n in src_entries.keys() if n not in edited_ns)
                if untouched_ns:
                    rng = _rand.Random(f"opt22_m4_blind:{sample_id}")
                    k_blind = max(1, int(round(len(untouched_ns) * blind_body_audit_frac)))
                    for bn in sorted(rng.sample(untouched_ns, min(k_blind, len(untouched_ns)))):
                        edits_raw.append([bn, 0, 0, 0, 0, "OPT22_BLIND_CHK"])
                        k_badges_mut = dict(badges_map.get(kind) or {})
                        if bn not in k_badges_mut:
                            k_badges_mut[bn] = "CHK"
                        badges_map = {**badges_map, kind: k_badges_mut}
            k_badges = badges_map.get(kind) or {}
            v_entries: List[Dict[str, Any]] = []
            cells: List[np.ndarray] = []
            frame_cache: Dict[int, Optional[np.ndarray]] = {}

            for ed in edits_raw:
                if isinstance(ed, Mapping):
                    orig_n = int(ed["n"])
                    is_drop = str(ed.get("op") or "").strip().lower() in ("drop", "del", "delete")
                    dxyxy = [0, 0, 0, 0] if is_drop else [int(v) for v in ed.get("dxyxy", [0, 0, 0, 0])]
                else:
                    orig_n = int(ed[0])
                    is_drop = isinstance(ed[1], str) and ed[1].strip().lower() in ("drop", "del", "delete")
                    dxyxy = [0, 0, 0, 0] if is_drop else [int(ed[1]), int(ed[2]), int(ed[3]), int(ed[4])]
                ent = src_entries.get(orig_n)
                if ent is None:
                    continue
                f = int(ent["frame_idx"])
                old_xy = [int(v) for v in ent["xyxy"]]
                badge = str(k_badges.get(orig_n) or "")
                if is_drop:
                    new_xy = None
                else:
                    new_xy = [
                        max(0, min(w - 2, old_xy[0] + dxyxy[0])),
                        max(0, min(h - 2, old_xy[1] + dxyxy[1])),
                        max(2, min(w, old_xy[2] + dxyxy[2])),
                        max(2, min(h, old_xy[3] + dxyxy[3])),
                    ]
                    if new_xy == old_xy and not badge:
                        continue
                if f not in frame_cache:
                    frame_cache[f] = store.read_frame_bgr(f)
                img = frame_cache[f]
                if img is None:
                    continue
                vn = len(v_entries)
                short = "HP" if kind == "hp" else f"[{ent.get('letter','?')}]{ent['cls_name'][:5]}"
                cells.append(
                    make_compare_cell(
                        img, old_xy, new_xy, vn, f, short, is_bar=(kind == "hp"), alarm_badge=badge
                    )
                )
                # NOTE: Deliberately omit Stage 1 `reason` text for zero-anchoring blind verification!
                v_ent: Dict[str, Any] = {
                    "n": vn,
                    "orig_delta_n": orig_n,
                    "frame_idx": f,
                    "box_idx": int(ent["box_idx"]),
                    "cls_name": str(ent["cls_name"]),
                    "old_xyxy": old_xy,
                    "new_xyxy": new_xy,
                }
                if ent.get("side") == "enemy":
                    v_ent["side"] = "enemy"
                if badge:
                    v_ent["alarm_badge"] = badge
                if kind == "hp" and orig_n in opt18_meta:
                    v_ent["opt18_alarm"] = dict(opt18_meta[orig_n])
                if kind == "body" and orig_n in opt19_meta:
                    v_ent["opt19_alarm"] = dict(opt19_meta[orig_n])
                v_entries.append(v_ent)

            per_page = cols * rows
            k_pages: List[Dict[str, Any]] = []
            if cells:
                ch, cw = cells[0].shape[:2]
                for pi, off in enumerate(range(0, len(cells), per_page)):
                    sub = cells[off : off + per_page]
                    eff_r = math.ceil(len(sub) / float(cols))
                    canvas = np.full((eff_r * ch, cols * cw, 3), (12, 14, 18), dtype=np.uint8)
                    for idx_c, im in enumerate(sub):
                        r, c = divmod(idx_c, cols)
                        canvas[r * ch : (r + 1) * ch, c * cw : (c + 1) * cw] = im
                    pp = out_dir / f"{sample_id}_verify_{kind}_p{pi:03d}.jpg"
                    q, sz = write_capped_image(pp, canvas, max_bytes=780_000 if kind == "hp" else 660_000)
                    k_pages.append(
                        {
                            "page_idx": pi,
                            "path": str(pp),
                            "n_start": off,
                            "n_end": off + len(sub) - 1,
                            "cell_count": len(sub),
                            "quality": q,
                            "bytes": sz,
                        }
                    )
            pages_by_kind[kind] = k_pages
            entries_by_kind[kind] = v_entries

        elapsed = time.perf_counter() - t0
        finished_utc = utc_now_iso()
        v_index = {
            "schema_version": "baas.verify_grid_index.v1",
            "method_id": method_id,
            "sample_id": sample_id,
            "body_edit_count": len(entries_by_kind["body"]),
            "hp_edit_count": len(entries_by_kind["hp"]),
            "body_pages": pages_by_kind["body"],
            "hp_pages": pages_by_kind["hp"],
            "body_entries": entries_by_kind["body"],
            "hp_entries": entries_by_kind["hp"],
            "render_elapsed_sec": round(elapsed, 3),
        }
        v_path = out_dir / f"{sample_id}_verify_index.json"
        atomic_write_json(v_path, v_index)
        emit_shard_meta(
            out_dir / f"{sample_id}_verify_render.meta.json",
            method_id=method_id,
            sample_id=sample_id,
            shard_id="verify_grid_render",
            source_stage="stage2_verify",
            agent_id="m1_verify_grid",
            model_name="verify_grid_v1",
            started_at_utc=started_utc,
            finished_at_utc=finished_utc,
            wall_elapsed_sec=elapsed,
            net_frames_covered=len({e["frame_idx"] for k in ("body", "hp") for e in entries_by_kind[k]}),
            visually_inspected_frames=0,
            propagated_frames=0,
            stage_timings_sec={"verify_render_sec": elapsed},
            extra={"verify_index_path": str(v_path)},
        )
        return {"verify_index_path": str(v_path), "body_edits": len(entries_by_kind["body"]), "hp_edits": len(entries_by_kind["hp"]), "body_pages": pages_by_kind["body"], "hp_pages": pages_by_kind["hp"]}
    finally:
        ws.close_all()


def main() -> int:
    p = argparse.ArgumentParser(description="Render M1/M2 high-density blind verification grids.")
    p.add_argument("--sample-id", required=True)
    p.add_argument("--delta-index-json", type=Path, required=True)
    p.add_argument("--delta-edits-json", type=Path, required=True)
    p.add_argument("--out-dir", type=Path, required=True)
    p.add_argument("--battle-root", type=Path, default=None, help="Read-only battle dataset root (default: BAAS_BATTLE_ROOT or D:).")
    p.add_argument("--method-id", default="M1_kf_track")
    ns = p.parse_args()
    res = build_verify_grids(
        ns.sample_id,
        ns.delta_index_json,
        ns.delta_edits_json,
        ns.out_dir,
        battle_root=ns.battle_root,
        method_id=ns.method_id,
    )
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
