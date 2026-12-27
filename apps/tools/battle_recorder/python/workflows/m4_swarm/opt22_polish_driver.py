#!/usr/bin/env python3
"""OPT-22 Universal Existing-Dataset Polish Driver (`opt22_polish_driver.py`).

Works uniformly across ALL 82 battles on ANY battle_root (D: / E:) and ALL 5 pipelines
(`M3_tight_seed`, `M2_hp_anchor`, `skc_m4_v1`, `e_cross_repair_v1`, `legacy_fix_v1`):
  - Mirror-match safe: matches instances across frames by `(cls_name, nearest-center)` so
    ally + enemy same-class students on Scrimmage / PvP never collide!
  - Preserves `proposed_patch: null` whiteout frames and `orig_hp == 0` outro frames verbatim.
  - Renders razor-sharp `4x3 = 12 cells/page` (max `4x4 = 16`, NEVER 48/80!) wide-pad
    (`pad_x=68, pad_y=44`, `+-60px` ticks) body grids covering full halos, 50+ px devil/dragon
    tails, shoes, wings, and protruding gun barrels.
  - Closes the `ZERO_EDIT` blind spot: every untouched body cell is audited by OPT-22 AND
    subjected to a mandatory 20% blind random `CHK` sample injected into the Verifier, with an
    automatic Body-Audit Fuse (`>= 15%` blind miss rate trips `BODY_AUDIT_FUSE_TRIPPED`!).
  - Propagates verified keyframe `(dl, dt, dr, db)` corrections smoothly across all frames
    within contiguous segments (with `>30px` absolute fallback), cleans structural HP-bar bugs
    (static HUD / enemy red bar / short stubs), renders a single Q82 BEFORE-vs-AFTER visual
    audit sheet (`<= 450 KB`), and emits `baas.proposal.v1` JSONL for `proposal_committer.py`.
"""

from __future__ import annotations

import argparse
import json
import math
import random
import statistics
import sys
import time
from collections import Counter
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

PIPELINE_DIR = Path(__file__).resolve().parent
if str(PIPELINE_DIR) not in sys.path:
    sys.path.insert(0, str(PIPELINE_DIR))

from common import (
    BAAS_PY_ROOT,
    DEFAULT_BATTLE_ROOT,
    DEFAULT_WORK_ROOT,
    atomic_write_json,
    is_enemy_red_hp_bar,
    is_in_static_hud,
    is_valid_hp_bar_geometry,
    lint_direction_sign_contradictions,
    rect_iou_xyxy,
    utc_now_iso,
    write_capped_image,
    write_jsonl_atomic,
)
from legacy_cvat_driver import (
    _load_yaml_classes,
    _make_hp_cell,
    _short_name,
)
from opt22_body_audit import (
    OPT22_DEFAULT_COLS,
    OPT22_DEFAULT_ROWS,
    OPT22_PAD_X,
    OPT22_PAD_Y,
    audit_body_box_edges,
    audit_hp_bar_structural,
    compact_alarm_badge,
    estimate_temporal_bg,
    pack_opt22_pages,
    render_opt22_body_cell,
    render_opt22_verify_cell,
)

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.columnar_store import BattleDatasetWorkspace

W, H = 1280, 720
ALLOWED_VERDICT_KEYS = frozenset(
    {
        "sample_id",
        "reject_body",
        "partial_body",
        "override_body",
        "reject_hp",
        "partial_hp",
        "override_hp",
        "notes",
        "meta",
    }
)


def _is_frr(sample_id: str) -> bool:
    s = sample_id.lower()
    return ("frr_" in s) or ("tiphareth" in s) or ("chokmah" in s)


def _parse_opt22_edit(raw: Any) -> Tuple[int, str, List[int], Optional[str]]:
    if isinstance(raw, Mapping):
        n = int(raw["n"])
        op = str(raw.get("op", "shift")).strip().lower()
        op = "drop" if op in ("drop", "del", "delete") else "shift"
        dxyxy = [0, 0, 0, 0] if op == "drop" else [int(v) for v in raw.get("dxyxy", [0, 0, 0, 0])]
        new_cls = raw.get("cls_name")
        return n, op, dxyxy, (str(new_cls).strip() if new_cls else None)
    n = int(raw[0])
    if len(raw) >= 2 and isinstance(raw[1], str) and raw[1].strip().lower() in ("drop", "del", "delete"):
        return n, "drop", [0, 0, 0, 0], None
    return n, "shift", [int(raw[1]), int(raw[2]), int(raw[3]), int(raw[4])], None


def _slot_count_for(sample_id: str) -> int:
    return 5 if _is_frr(sample_id) else 3


def _pack_hp_pages(
    cells: Sequence[np.ndarray],
    out_dir: Path,
    prefix: str,
    *,
    cols: int = 4,
    rows: int = 10,
) -> List[Dict[str, Any]]:
    """Pack alarmed HP-bar cells (<= 40/page) into crisp capped WebP sheets."""
    if not cells:
        return []
    per_page = cols * rows
    ch, cw = cells[0].shape[:2]
    out_dir.mkdir(parents=True, exist_ok=True)
    pages: List[Dict[str, Any]] = []
    for p_idx, off in enumerate(range(0, len(cells), per_page)):
        sub = cells[off : off + per_page]
        use_rows = math.ceil(len(sub) / float(cols))
        canvas = np.full((use_rows * ch, cols * cw, 3), (12, 14, 18), dtype=np.uint8)
        for k, im in enumerate(sub):
            r, c = divmod(k, cols)
            canvas[r * ch : (r + 1) * ch, c * cw : (c + 1) * cw] = im
        p_path = out_dir / f"{prefix}_p{p_idx:03d}.webp"
        q, sz = write_capped_image(p_path, canvas, max_bytes=620_000, qualities=(92, 88, 84, 80))
        pages.append(
            {
                "page_idx": p_idx,
                "path": str(p_path),
                "n_start": off,
                "n_end": off + len(sub) - 1,
                "cell_count": len(sub),
                "cols": cols,
                "rows": use_rows,
                "quality": q,
                "bytes": sz,
            }
        )
    return pages


def _load_ai_review_frames(
    battle_root: Path,
    sample_id: str,
    name_to_id: Mapping[str, int],
) -> Tuple[Dict[int, List[Dict[str, Any]]], List[int], List[int]]:
    """Load all open `ai_review.json` frames; preserve `null` patches and `outro_nohp`."""
    rv_path = battle_root / "samples" / sample_id / "ai_review.json"
    doc = json.loads(rv_path.read_text(encoding="utf-8"))
    boxes_by_f: Dict[int, List[Dict[str, Any]]] = {}
    null_frames: List[int] = []
    outro_nohp: List[int] = []
    for iss in doc.get("issues", []):
        if iss.get("status") != "open":
            continue
        f = int(iss.get("anchor_frame", iss.get("start_frame", -1)))
        if f < 0:
            continue
        pp = iss.get("proposed_patch")
        if pp is None:
            null_frames.append(f)
            continue
        raw_b = pp.get("boxes") or []
        lst: List[Dict[str, Any]] = []
        n_b = n_h = 0
        for b in raw_b:
            cn = str(b.get("cls_name") or "")
            cid = int(b.get("cls_id", name_to_id.get(cn, -1)))
            cx, cy, bw, bh = float(b["cx"]), float(b["cy"]), float(b["w"]), float(b["h"])
            xy = [
                max(0, min(W - 2, int(round((cx - bw / 2) * W)))),
                max(0, min(H - 2, int(round((cy - bh / 2) * H)))),
                max(2, min(W, int(round((cx + bw / 2) * W)))),
                max(2, min(H, int(round((cy + bh / 2) * H)))),
            ]
            if xy[2] <= xy[0]:
                xy[2] = min(W, xy[0] + 2)
            if xy[3] <= xy[1]:
                xy[3] = min(H, xy[1] + 2)
            lst.append(
                {
                    "cls_id": cid,
                    "cls_name": cn,
                    "xyxy": xy,
                    "cx": round(cx, 6),
                    "cy": round(cy, 6),
                    "w": round(bw, 6),
                    "h": round(bh, 6),
                    "conf": round(float(b.get("conf", 1.0)), 4),
                }
            )
            if cn == "stu_h_bar":
                n_h += 1
            else:
                n_b += 1
        boxes_by_f[f] = lst
        if n_b > 0 and n_h == 0:
            outro_nohp.append(f)
    return boxes_by_f, sorted(set(null_frames)), sorted(set(outro_nohp))


def _box_center(xy: Sequence[int]) -> Tuple[float, float]:
    return 0.5 * (xy[0] + xy[2]), 0.5 * (xy[1] + xy[3])


def _match_same_class_greedy(
    src_boxes: Sequence[Mapping[str, Any]],
    dst_boxes: Sequence[Mapping[str, Any]],
    *,
    max_dist_px: float = 130.0,
) -> Dict[int, int]:
    """Mirror-match-safe 1-to-1 greedy matching of `src_boxes` indices -> `dst_boxes` indices.

    Matches ONLY identical `cls_name` (excluding `stu_h_bar` unless passed explicitly) by
    minimum center distance / max IoU so ally & enemy mirror instances never cross-match!
    """
    pairs: List[Tuple[float, int, int]] = []
    for i, sb in enumerate(src_boxes):
        scn = str(sb["cls_name"])
        scx, scy = _box_center(sb["xyxy"])
        for j, db in enumerate(dst_boxes):
            if str(db["cls_name"]) != scn:
                continue
            dcx, dcy = _box_center(db["xyxy"])
            dist = math.hypot(dcx - scx, dcy - scy)
            iou = rect_iou_xyxy(sb["xyxy"], db["xyxy"])
            if dist <= max_dist_px or iou >= 0.20:
                cost = dist - 40.0 * iou
                pairs.append((cost, i, j))
    pairs.sort(key=lambda t: t[0])
    out: Dict[int, int] = {}
    used_dst: set[int] = set()
    for _c, i, j in pairs:
        if i not in out and j not in used_dst:
            out[i] = j
            used_dst.add(j)
    return out


def _select_pose_aware_kfs(
    boxes_by_f: Mapping[int, Sequence[Mapping[str, Any]]],
    outro_set: set[int],
    *,
    stride: int = 20,
    min_kf_gap: int = 10,
) -> Tuple[List[int], Dict[int, List[str]]]:
    """Select compact pose-aware KFs directly from `ai_review.json` (mirror-match safe!).

    Triggers on:
      - `SEG_START` / `SEG_END` (frame gaps > 3)
      - `CLS_CHG` (student count or class multiset changes)
      - `JUMP` (min matched IoU < 0.52)
      - `POSE_SHIFT` (speed inflection or width/height change >= 18% vs previous KF)
      - `STRIDE` (`stride` frames, default 20 = 0.67s at 30fps; `outro` uses max(stride, 36))
    """
    sorted_fs = sorted(f for f, bl in boxes_by_f.items() if any(b["cls_name"] != "stu_h_bar" for b in bl))
    if not sorted_fs:
        return [], {}
    kf_reasons: Dict[int, List[str]] = {}

    def _add(f: int, r: str) -> None:
        rl = kf_reasons.setdefault(f, [])
        if r not in rl:
            rl.append(r)

    last_kf = -9999
    last_kf_bodies: List[Mapping[str, Any]] = []
    prev_f: Optional[int] = None
    prev_b: List[Mapping[str, Any]] = []

    for f in sorted_fs:
        cur_b = [b for b in boxes_by_f[f] if b["cls_name"] != "stu_h_bar"]
        is_outro = f in outro_set
        eff_stride = max(stride, 36) if is_outro else stride
        picked = False
        if prev_f is None:
            _add(f, "SEG_START")
            picked = True
        elif f - prev_f > 3:
            _add(prev_f, "SEG_END")
            _add(f, "SEG_START")
            picked = True
        elif (f - last_kf) >= min_kf_gap:
            if Counter(b["cls_name"] for b in prev_b) != Counter(b["cls_name"] for b in cur_b):
                _add(f, "CLS_CHG")
                picked = True
            else:
                m_prev = _match_same_class_greedy(prev_b, cur_b)
                if len(m_prev) < len(prev_b):
                    _add(f, "JUMP")
                    picked = True
                else:
                    min_iou = min((rect_iou_xyxy(prev_b[i]["xyxy"], cur_b[j]["xyxy"]) for i, j in m_prev.items()), default=1.0)
                    if min_iou < 0.52:
                        _add(f, "JUMP")
                        picked = True
                if not picked and last_kf_bodies:
                    m_kf = _match_same_class_greedy(last_kf_bodies, cur_b, max_dist_px=180.0)
                    for i, j in m_kf.items():
                        x1a, y1a, x2a, y2a = last_kf_bodies[i]["xyxy"]
                        x1b, y1b, x2b, y2b = cur_b[j]["xyxy"]
                        wa, ha = max(1.0, float(x2a - x1a)), max(1.0, float(y2a - y1a))
                        wb, hb = max(1.0, float(x2b - x1b)), max(1.0, float(y2b - y1b))
                        # Significant scale/pose change OR large horizontal move since last KF
                        if abs(wb - wa) / max(wa, wb) >= 0.20 or abs(hb - ha) / max(ha, hb) >= 0.20:
                            _add(f, "POSE_SHIFT")
                            picked = True
                            break
                        if math.hypot(0.5 * (x1b + x2b) - 0.5 * (x1a + x2a), 0.5 * (y1b + y2b) - 0.5 * (y1a + y2a)) >= 72.0:
                            _add(f, "MOTION_KF")
                            picked = True
                            break
        if (not picked) and (f - last_kf) >= eff_stride:
            _add(f, "OUTRO" if is_outro else "STRIDE")
            picked = True
        if picked:
            last_kf = f
            last_kf_bodies = cur_b
        prev_f = f
        prev_b = cur_b

    _add(sorted_fs[-1], "SEG_END")
    return sorted(kf_reasons.keys()), kf_reasons


def _battle_cls_p90(boxes_by_f: Mapping[int, Sequence[Mapping[str, Any]]]) -> Dict[str, Tuple[float, float]]:
    ws: Dict[str, List[float]] = {}
    hs: Dict[str, List[float]] = {}
    for bl in boxes_by_f.values():
        for b in bl:
            cn = str(b["cls_name"])
            if cn == "stu_h_bar":
                continue
            xy = b["xyxy"]
            ws.setdefault(cn, []).append(float(xy[2] - xy[0]))
            hs.setdefault(cn, []).append(float(xy[3] - xy[1]))
    out: Dict[str, Tuple[float, float]] = {}
    for cn, wlist in ws.items():
        if len(wlist) >= 15:
            wlist.sort()
            hlist = sorted(hs[cn])
            out[cn] = (wlist[int(0.90 * (len(wlist) - 1))], hlist[int(0.90 * (len(hlist) - 1))])
    return out


def _estimate_box_displacement(
    boxes_by_f: Mapping[int, Sequence[Mapping[str, Any]]],
    f: int,
    box: Mapping[str, Any],
) -> float:
    """Measure how far this student moved over `[f-15 .. f+15]` (for clean temporal-bg gating)."""
    cn = str(box["cls_name"])
    cx0, cy0 = _box_center(box["xyxy"])
    best_d = 0.0
    for dt in (-18, -12, 12, 18):
        bl = boxes_by_f.get(f + dt)
        if not bl:
            continue
        cands = [b for b in bl if str(b["cls_name"]) == cn]
        if not cands:
            continue
        nearest = min(cands, key=lambda b: math.hypot(_box_center(b["xyxy"])[0] - cx0, _box_center(b["xyxy"])[1] - cy0))
        d = math.hypot(_box_center(nearest["xyxy"])[0] - cx0, _box_center(nearest["xyxy"])[1] - cy0)
        if d <= 220.0:
            best_d = max(best_d, d)
    return best_d


def cmd_prepare(
    sample_id: str,
    battle_root: Path,
    out_root: Path,
    *,
    stride: int = 20,
    min_kf_gap: int = 10,
    cols: int = OPT22_DEFAULT_COLS,
    rows: int = OPT22_DEFAULT_ROWS,
    temporal_probe: bool = True,
) -> Dict[str, Any]:
    t0 = time.perf_counter()
    _, name_to_id = _load_yaml_classes(battle_root)
    boxes_by_f, null_frames, outro_nohp = _load_ai_review_frames(battle_root, sample_id, name_to_id)
    outro_set = set(outro_nohp)
    is_frr = _is_frr(sample_id)
    slot_count = _slot_count_for(sample_id)

    kfs, kf_reasons = _select_pose_aware_kfs(boxes_by_f, outro_set, stride=stride, min_kf_gap=min_kf_gap)
    p90_map = _battle_cls_p90(boxes_by_f)

    s_dir = out_root / sample_id
    body_dir = s_dir / "body_pages"
    hp_dir = s_dir / "hp_pages"
    s_dir.mkdir(parents=True, exist_ok=True)

    body_entries: List[Dict[str, Any]] = []
    hp_entries: List[Dict[str, Any]] = []
    body_cells: List[np.ndarray] = []
    hp_cells: List[np.ndarray] = []
    alarm_counts: Counter[str] = Counter()

    ws = BattleDatasetWorkspace(battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        total_frames = int(store.frame_count)
        frame_cache: Dict[int, Optional[np.ndarray]] = {}

        def _get_bgr(fi: int) -> Optional[np.ndarray]:
            if fi not in frame_cache:
                frame_cache[fi] = store.read_frame_bgr(fi)
            return frame_cache[fi]

        for f in kfs:
            img = _get_bgr(f)
            if img is None:
                continue
            cur = boxes_by_f[f]
            bodies = [(bi, b) for bi, b in enumerate(cur) if b["cls_name"] != "stu_h_bar"]
            bars = [(bi, b) for bi, b in enumerate(cur) if b["cls_name"] == "stu_h_bar"]
            all_bxy = [b["xyxy"] for _, b in bodies]
            all_hxy = [b["xyxy"] for _, b in bars]

            # Compute temporal background ONCE per KF if any student is moving >= 18px
            temp_bg = None
            if temporal_probe and bodies:
                max_disp = max((_estimate_box_displacement(boxes_by_f, f, b) for _, b in bodies), default=0.0)
                if max_disp >= 18.0:
                    temp_bg = estimate_temporal_bg(_get_bgr, f, total_frames, all_bxy)

            for bi, b in bodies:
                n = len(body_entries)
                cn = str(b["cls_name"])
                xy = list(b["xyxy"])
                others = [ob["xyxy"] for obi, ob in bodies if obi != bi]
                p90w, p90h = p90_map.get(cn, (None, None))
                disp = _estimate_box_displacement(boxes_by_f, f, b)
                aud = audit_body_box_edges(
                    img,
                    xy,
                    others,
                    all_hxy,
                    temporal_bg_bgr=temp_bg,
                    box_displacement_px=disp,
                    battle_cls_p90_w=p90w,
                    battle_cls_p90_h=p90h,
                )
                alarms = aud["alarms"]
                for a in alarms:
                    alarm_counts[a] += 1
                badge = compact_alarm_badge(alarms)
                lbl = f"n{n} f{f} {_short_name(cn)[:14]} ({xy[2]-xy[0]}x{xy[3]-xy[1]})"
                cell = render_opt22_body_cell(
                    img,
                    xy,
                    lbl,
                    neighbor_xyxys=others,
                    risk_badge=badge,
                    pad_x=OPT22_PAD_X,
                    pad_y=OPT22_PAD_Y,
                )
                body_cells.append(cell)
                body_entries.append(
                    {
                        "n": n,
                        "frame_idx": f,
                        "box_idx": bi,
                        "cls_name": cn,
                        "cls_id": int(b["cls_id"]),
                        "xyxy": xy,
                        "alarms": alarms,
                        "kf_reasons": kf_reasons.get(f, []),
                    }
                )

            # Structural HP-bar audit: ONLY render HP bars that hit structural alarms!
            for bi, b in bars:
                xy = list(b["xyxy"])
                h_alarms = audit_hp_bar_structural(img, xy, slot_count=slot_count, is_frr=is_frr)
                if h_alarms:
                    for a in h_alarms:
                        alarm_counts[a] += 1
                    hn = len(hp_entries)
                    badge = compact_alarm_badge(h_alarms)
                    lbl = f"h{hn} f{f} HP {xy[2]-xy[0]}x{xy[3]-xy[1]}"
                    hp_cells.append(_make_hp_cell(img, xy, lbl, alarm_badge=badge))
                    hp_entries.append(
                        {
                            "n": hn,
                            "frame_idx": f,
                            "box_idx": bi,
                            "cls_name": "stu_h_bar",
                            "cls_id": int(b["cls_id"]),
                            "xyxy": xy,
                            "alarms": h_alarms,
                        }
                    )
            # Evict old cached frames to cap RAM
            if len(frame_cache) > 48:
                frame_cache.clear()
    finally:
        ws.close_all()

    body_pages = pack_opt22_pages(body_cells, body_dir, f"{sample_id}_opt22_body", cols=cols, rows=rows)
    hp_pages = _pack_hp_pages(hp_cells, hp_dir, f"{sample_id}_opt22_hp", cols=4, rows=10) if hp_cells else []

    kf_base = {str(f): boxes_by_f[f] for f in kfs}
    manifest = {
        "schema_version": "baas.opt22_polish.v1",
        "sample_id": sample_id,
        "battle_root": str(battle_root),
        "is_frr": is_frr,
        "slot_count": slot_count,
        "total_open_frames": len(boxes_by_f),
        "null_patch_frames": null_frames,
        "outro_nohp_frames": outro_nohp,
        "kfs": kfs,
        "kf_count": len(kfs),
        "body_count": len(body_entries),
        "hp_alarmed_count": len(hp_entries),
        "grid_spec": f"{cols}x{rows} ({cols*rows}/p) pad={OPT22_PAD_X}x{OPT22_PAD_Y}",
        "alarm_counts": dict(alarm_counts),
        "body_pages": body_pages,
        "hp_pages": hp_pages,
        "body_entries": body_entries,
        "hp_entries": hp_entries,
        "prepared_at_utc": utc_now_iso(),
        "elapsed_sec": round(time.perf_counter() - t0, 2),
    }
    atomic_write_json(s_dir / "manifest.json", manifest)
    atomic_write_json(s_dir / "kf_base_boxes.json", kf_base)
    return {
        "status": "ok",
        "sample_id": sample_id,
        "total_open_frames": len(boxes_by_f),
        "kf_count": len(kfs),
        "body_count": len(body_entries),
        "body_pages": len(body_pages),
        "hp_alarmed_count": len(hp_entries),
        "alarm_counts": dict(alarm_counts),
        "manifest": str(s_dir / "manifest.json"),
        "elapsed_sec": manifest["elapsed_sec"],
    }


def cmd_apply(
    sample_id: str,
    edits_path: Path,
    battle_root: Path,
    out_root: Path,
    *,
    blind_audit_frac: float = 0.20,
    cols: int = OPT22_DEFAULT_COLS,
    rows: int = OPT22_DEFAULT_ROWS,
) -> Dict[str, Any]:
    """Apply Stage 1 edits + build OPT-22 wide-pad Verify Grid with ZERO_EDIT Blind-Audit Injection!"""
    s_dir = out_root / sample_id
    manifest = json.loads((s_dir / "manifest.json").read_text(encoding="utf-8"))
    kf_base = {int(k): v for k, v in json.loads((s_dir / "kf_base_boxes.json").read_text(encoding="utf-8")).items()}
    edits = json.loads(edits_path.read_text(encoding="utf-8"))
    sign_warns = lint_direction_sign_contradictions(edits)

    _, name_to_id = _load_yaml_classes(battle_root)
    post: Dict[int, List[Optional[Dict[str, Any]]]] = {f: [dict(b) for b in bl] for f, bl in kf_base.items()}

    body_by_n = {int(e["n"]): e for e in manifest["body_entries"]}
    hp_by_n = {int(e["n"]): e for e in manifest["hp_entries"]}

    edited_body_ns: set[int] = set()
    edited_hp_ns: set[int] = set()
    v_body_specs: List[Dict[str, Any]] = []
    v_hp_specs: List[Dict[str, Any]] = []

    for raw in edits.get("body_edits") or ():
        n, op, dxyxy, new_cls = _parse_opt22_edit(raw)
        ent = body_by_n.get(n)
        if ent is None:
            continue
        f, bi = int(ent["frame_idx"]), int(ent["box_idx"])
        cur = post[f][bi]
        if cur is None:
            continue
        old_xy = list(cur["xyxy"])
        edited_body_ns.add(n)
        if op == "drop":
            post[f][bi] = None
            new_xy = None
        else:
            nx1 = max(0, min(W - 2, old_xy[0] + dxyxy[0]))
            ny1 = max(0, min(H - 2, old_xy[1] + dxyxy[1]))
            nx2 = max(nx1 + 2, min(W, old_xy[2] + dxyxy[2]))
            ny2 = max(ny1 + 2, min(H, old_xy[3] + dxyxy[3]))
            new_xy = [nx1, ny1, nx2, ny2]
            cname = str(new_cls or cur["cls_name"]).strip()
            post[f][bi] = {
                "cls_id": name_to_id.get(cname, int(cur["cls_id"])),
                "cls_name": cname,
                "xyxy": new_xy,
                "cx": round(0.5 * (nx1 + nx2) / W, 6),
                "cy": round(0.5 * (ny1 + ny2) / H, 6),
                "w": round((nx2 - nx1) / W, 6),
                "h": round((ny2 - ny1) / H, 6),
                "conf": 0.99,
            }
        v_body_specs.append(
            {
                "frame_idx": f,
                "box_idx": bi,
                "cls_name": str(ent["cls_name"]),
                "old_xyxy": old_xy,
                "new_xyxy": new_xy,
                "source": "edited",
                "alarm_badge": "",
            }
        )

    for raw in edits.get("hp_edits") or ():
        n, op, dxyxy, _ = _parse_opt22_edit(raw)
        ent = hp_by_n.get(n)
        if ent is None:
            continue
        f, bi = int(ent["frame_idx"]), int(ent["box_idx"])
        cur = post[f][bi]
        if cur is None:
            continue
        old_xy = list(cur["xyxy"])
        edited_hp_ns.add(n)
        if op == "drop":
            post[f][bi] = None
            new_xy = None
        else:
            nx1 = max(0, min(W - 2, old_xy[0] + dxyxy[0]))
            ny1 = max(0, min(H - 2, old_xy[1] + dxyxy[1]))
            nx2 = max(nx1 + 2, min(W, old_xy[2] + dxyxy[2]))
            ny2 = max(ny1 + 2, min(H, old_xy[3] + dxyxy[3]))
            new_xy = [nx1, ny1, nx2, ny2]
            post[f][bi] = {
                "cls_id": int(cur["cls_id"]),
                "cls_name": "stu_h_bar",
                "xyxy": new_xy,
                "cx": round(0.5 * (nx1 + nx2) / W, 6),
                "cy": round(0.5 * (ny1 + ny2) / H, 6),
                "w": round((nx2 - nx1) / W, 6),
                "h": round((ny2 - ny1) / H, 6),
                "conf": 0.99,
            }
        v_hp_specs.append(
            {
                "frame_idx": f,
                "box_idx": bi,
                "cls_name": "stu_h_bar",
                "old_xyxy": old_xy,
                "new_xyxy": new_xy,
                "source": "edited",
                "alarm_badge": "",
            }
        )

    # OPT-22 ZERO_EDIT GUARD: inject ALL alarmed ZERO_EDIT bodies + 20% deterministic blind sample
    # of unflagged ZERO_EDIT bodies into independent verification!
    untouched_alarmed = [e for e in manifest["body_entries"] if int(e["n"]) not in edited_body_ns and e.get("alarms")]
    untouched_clean = [e for e in manifest["body_entries"] if int(e["n"]) not in edited_body_ns and not e.get("alarms")]
    rng = random.Random(f"opt22_blind:{sample_id}")
    n_blind = max(1, int(round(len(untouched_clean) * blind_audit_frac))) if untouched_clean else 0
    blind_sample = rng.sample(untouched_clean, min(n_blind, len(untouched_clean))) if n_blind else []

    for ent in untouched_alarmed:
        f, bi = int(ent["frame_idx"]), int(ent["box_idx"])
        xy = list(ent["xyxy"])
        v_body_specs.append(
            {
                "frame_idx": f,
                "box_idx": bi,
                "cls_name": str(ent["cls_name"]),
                "old_xyxy": xy,
                "new_xyxy": xy,
                "source": "zero_edit_alarmed",
                "alarm_badge": compact_alarm_badge(ent.get("alarms") or ()),
            }
        )
    for ent in blind_sample:
        f, bi = int(ent["frame_idx"]), int(ent["box_idx"])
        xy = list(ent["xyxy"])
        v_body_specs.append(
            {
                "frame_idx": f,
                "box_idx": bi,
                "cls_name": str(ent["cls_name"]),
                "old_xyxy": xy,
                "new_xyxy": xy,
                "source": "zero_edit_blind_chk",
                "alarm_badge": "",
            }
        )

    # Also inject any untouched alarmed HP bars!
    for ent in manifest["hp_entries"]:
        if int(ent["n"]) not in edited_hp_ns:
            xy = list(ent["xyxy"])
            v_hp_specs.append(
                {
                    "frame_idx": int(ent["frame_idx"]),
                    "box_idx": int(ent["box_idx"]),
                    "cls_name": "stu_h_bar",
                    "old_xyxy": xy,
                    "new_xyxy": xy,
                    "source": "zero_edit_alarmed",
                    "alarm_badge": compact_alarm_badge(ent.get("alarms") or ()),
                }
            )

    # Sort chronologically so blind CHK cells are completely indistinguishable by position
    v_body_specs.sort(key=lambda r: (r["frame_idx"], r["box_idx"]))
    v_hp_specs.sort(key=lambda r: (r["frame_idx"], r["box_idx"]))

    v_dir = s_dir / "verify_pages"
    v_body_cells: List[np.ndarray] = []
    v_hp_cells: List[np.ndarray] = []

    ws = BattleDatasetWorkspace(battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        cache: Dict[int, Optional[np.ndarray]] = {}

        def _img(fi: int) -> Optional[np.ndarray]:
            if fi not in cache:
                cache[fi] = store.read_frame_bgr(fi)
            return cache[fi]

        for vi, sp in enumerate(v_body_specs):
            sp["v"] = vi
            im = _img(int(sp["frame_idx"]))
            assert im is not None
            v_body_cells.append(
                render_opt22_verify_cell(
                    im,
                    sp["old_xyxy"],
                    sp["new_xyxy"],
                    vi,
                    int(sp["frame_idx"]),
                    _short_name(sp["cls_name"])[:12],
                    alarm_badge=sp["alarm_badge"],
                )
            )
        for vi, sp in enumerate(v_hp_specs):
            sp["v"] = vi
            im = _img(int(sp["frame_idx"]))
            assert im is not None
            xy = sp["new_xyxy"] if sp["new_xyxy"] is not None else sp["old_xyxy"]
            suffix = " DEL" if sp["new_xyxy"] is None else (" CHK" if sp["source"] != "edited" else "")
            v_hp_cells.append(
                _make_hp_cell(im, xy, f"vh{vi} f{sp['frame_idx']} HP{suffix}", alarm_badge=sp["alarm_badge"])
            )
    finally:
        ws.close_all()

    v_body_pages = pack_opt22_pages(v_body_cells, v_dir, f"{sample_id}_verify_body", cols=cols, rows=rows)
    v_hp_pages = _pack_hp_pages(v_hp_cells, v_dir, f"{sample_id}_verify_hp", cols=4, rows=10) if v_hp_cells else []

    v_index = {
        "schema_version": "baas.opt22_verify_index.v1",
        "sample_id": sample_id,
        "edited_body_count": len(edited_body_ns),
        "zero_edit_alarmed_injected": len(untouched_alarmed),
        "zero_edit_blind_chk_injected": len(blind_sample),
        "body_verify_total": len(v_body_specs),
        "hp_verify_total": len(v_hp_specs),
        "sign_warnings": sign_warns,
        "body_pages": v_body_pages,
        "hp_pages": v_hp_pages,
        "body_entries": v_body_specs,
        "hp_entries": v_hp_specs,
    }
    atomic_write_json(s_dir / "kf_post_s1_boxes.json", {str(k): v for k, v in post.items()})
    atomic_write_json(s_dir / "verify_index.json", v_index)
    return {
        "status": "ok",
        "sample_id": sample_id,
        "edited_body": len(edited_body_ns),
        "zero_edit_alarmed": len(untouched_alarmed),
        "zero_edit_blind_chk": len(blind_sample),
        "verify_body_pages": len(v_body_pages),
        "verify_hp_pages": len(v_hp_pages),
        "sign_warns": len(sign_warns),
    }


def cmd_verify_apply(
    sample_id: str,
    verdicts_path: Path,
    out_root: Path,
    *,
    fuse_threshold: float = 0.15,
) -> Dict[str, Any]:
    """Apply blind verifier verdicts (`reject` / `partial` / `override`) + evaluate Body-Audit Fuse."""
    s_dir = out_root / sample_id
    kf_base = {int(k): v for k, v in json.loads((s_dir / "kf_base_boxes.json").read_text(encoding="utf-8")).items()}
    post = {int(k): v for k, v in json.loads((s_dir / "kf_post_s1_boxes.json").read_text(encoding="utf-8")).items()}
    v_idx = json.loads((s_dir / "verify_index.json").read_text(encoding="utf-8"))
    verdicts = json.loads(verdicts_path.read_text(encoding="utf-8"))

    bad_keys = sorted(set(verdicts.keys()) - ALLOWED_VERDICT_KEYS)
    if bad_keys:
        raise ValueError(f"Unknown verdict keys {bad_keys}; allowed: {sorted(ALLOWED_VERDICT_KEYS)}")

    stats = Counter()
    blind_total = 0
    blind_missed = 0

    for kind, rk, pk, ok in (
        ("body", "reject_body", "partial_body", "override_body"),
        ("hp", "reject_hp", "partial_hp", "override_hp"),
    ):
        entries = v_idx.get(f"{kind}_entries") or []
        rej = {int(r[0]): str(r[1]) for r in (verdicts.get(rk) or ())}
        part = {int(p[0]): (str(p[1]).strip(), str(p[2]) if len(p) > 2 else "") for p in (verdicts.get(pk) or ())}
        over: Dict[int, Any] = {}
        for o in verdicts.get(ok) or ():
            over[int(o[0])] = o

        for ent in entries:
            vi = int(ent["v"])
            f, bi = int(ent["frame_idx"]), int(ent["box_idx"])
            old_xy = list(ent["old_xyxy"])
            new_xy = list(ent["new_xyxy"]) if ent.get("new_xyxy") is not None else None
            is_blind = (kind == "body") and (ent.get("source") == "zero_edit_blind_chk")
            if is_blind:
                blind_total += 1

            if vi in over:
                raw_o = over[vi]
                if is_blind:
                    blind_missed += 1
                stats[f"{kind}_override"] += 1
                if isinstance(raw_o[1], str) and raw_o[1].strip().lower() in ("drop", "del"):
                    post[f][bi] = None
                else:
                    dl, dt, dr, db = int(raw_o[1]), int(raw_o[2]), int(raw_o[3]), int(raw_o[4])
                    base_xy = new_xy if new_xy is not None else old_xy
                    nx1 = max(0, min(W - 2, base_xy[0] + dl))
                    ny1 = max(0, min(H - 2, base_xy[1] + dt))
                    nx2 = max(nx1 + 2, min(W, base_xy[2] + dr))
                    ny2 = max(ny1 + 2, min(H, base_xy[3] + db))
                    cur = post[f][bi] or kf_base[f][bi]
                    post[f][bi] = {
                        "cls_id": int(cur["cls_id"]),
                        "cls_name": str(cur["cls_name"]),
                        "xyxy": [nx1, ny1, nx2, ny2],
                        "cx": round(0.5 * (nx1 + nx2) / W, 6),
                        "cy": round(0.5 * (ny1 + ny2) / H, 6),
                        "w": round((nx2 - nx1) / W, 6),
                        "h": round((ny2 - ny1) / H, 6),
                        "conf": 0.99,
                    }
            elif vi in rej:
                stats[f"{kind}_reject"] += 1
                post[f][bi] = dict(kf_base[f][bi])
            elif vi in part and new_xy is not None:
                mask, _ = part[vi]
                if len(mask) != 4 or any(c not in "01" for c in mask):
                    raise ValueError(f"Invalid 4-bit partial mask '{mask}' for {kind} v={vi}")
                merged = [new_xy[k] if mask[k] == "1" else old_xy[k] for k in range(4)]
                if merged[2] > merged[0] + 1 and merged[3] > merged[1] + 1:
                    cur = post[f][bi] or kf_base[f][bi]
                    post[f][bi] = {
                        "cls_id": int(cur["cls_id"]),
                        "cls_name": str(cur["cls_name"]),
                        "xyxy": merged,
                        "cx": round(0.5 * (merged[0] + merged[2]) / W, 6),
                        "cy": round(0.5 * (merged[1] + merged[3]) / H, 6),
                        "w": round((merged[2] - merged[0]) / W, 6),
                        "h": round((merged[3] - merged[1]) / H, 6),
                        "conf": 0.99,
                    }
                    stats[f"{kind}_partial"] += 1
            else:
                stats[f"{kind}_approved"] += 1

    blind_miss_rate = (blind_missed / blind_total) if blind_total > 0 else 0.0
    fuse_tripped = (blind_total >= 5) and (blind_miss_rate >= fuse_threshold)

    atomic_write_json(s_dir / "kf_final_boxes.json", {str(k): v for k, v in post.items()})
    res = {
        "status": "BODY_AUDIT_FUSE_TRIPPED" if fuse_tripped else "ok",
        "sample_id": sample_id,
        "stats": dict(stats),
        "blind_chk_total": blind_total,
        "blind_chk_missed": blind_missed,
        "blind_chk_miss_rate": round(blind_miss_rate, 4),
        "fuse_tripped": fuse_tripped,
    }
    atomic_write_json(s_dir / "verify_summary.json", res)
    return res


def cmd_finalize(
    sample_id: str,
    battle_root: Path,
    out_root: Path,
    *,
    tag: str = "opt22_polish_v1",
) -> Dict[str, Any]:
    """Propagate verified keyframe `(dl, dt, dr, db)` edits smoothly across ALL frames (mirror-match safe!)."""
    t0 = time.perf_counter()
    s_dir = out_root / sample_id
    manifest = json.loads((s_dir / "manifest.json").read_text(encoding="utf-8"))
    kf_base = {int(k): v for k, v in json.loads((s_dir / "kf_base_boxes.json").read_text(encoding="utf-8")).items()}
    kf_final = {int(k): v for k, v in json.loads((s_dir / "kf_final_boxes.json").read_text(encoding="utf-8")).items()}

    _, name_to_id = _load_yaml_classes(battle_root)
    orig_by_f, null_frames, _ = _load_ai_review_frames(battle_root, sample_id, name_to_id)
    null_set = set(null_frames)
    kfs = sorted(kf_final.keys())
    kf_set = set(kfs)

    # Precompute per-KF delta map: for each surviving body on KF f, record `(cls_name, orig_xy, final_xy, delta)`
    # and dropped indices!
    kf_body_deltas: Dict[int, List[Dict[str, Any]]] = {}
    kf_dropped_bodies: Dict[int, List[Dict[str, Any]]] = {}
    for f in kfs:
        base_bl = kf_base[f]
        fin_bl = kf_final[f]
        d_list: List[Dict[str, Any]] = []
        drop_list: List[Dict[str, Any]] = []
        for bi, b0 in enumerate(base_bl):
            if b0["cls_name"] == "stu_h_bar":
                continue
            bf = fin_bl[bi] if bi < len(fin_bl) else None
            if bf is None:
                drop_list.append({"cls_name": b0["cls_name"], "xyxy": b0["xyxy"]})
            else:
                oxy = b0["xyxy"]
                fxy = bf["xyxy"]
                d_list.append(
                    {
                        "cls_name": bf["cls_name"],
                        "orig_cls": b0["cls_name"],
                        "orig_xy": oxy,
                        "final_xy": fxy,
                        "delta": [fxy[k] - oxy[k] for k in range(4)],
                    }
                )
        kf_body_deltas[f] = d_list
        kf_dropped_bodies[f] = drop_list

    # Partition all open frames into contiguous segments (break at frame gap > 3 or null patch)
    all_fs = sorted(orig_by_f.keys())
    segs: List[List[int]] = []
    cur_seg: List[int] = []
    for f in all_fs:
        if cur_seg and (f - cur_seg[-1] > 3 or any(nf in null_set for nf in range(cur_seg[-1] + 1, f))):
            segs.append(cur_seg)
            cur_seg = []
        cur_seg.append(f)
    if cur_seg:
        segs.append(cur_seg)

    final_by_f: Dict[int, List[Dict[str, Any]]] = {}
    slot_count = _slot_count_for(sample_id)
    is_frr = _is_frr(sample_id)

    for seg in segs:
        seg_kfs = [f for f in kfs if seg[0] <= f <= seg[-1]]
        for f in seg:
            if f in kf_set:
                final_by_f[f] = [dict(b) for b in kf_final[f] if b is not None]
                continue
            orig_bl = orig_by_f[f]
            orig_bodies = [b for b in orig_bl if b["cls_name"] != "stu_h_bar"]
            orig_bars = [dict(b) for b in orig_bl if b["cls_name"] == "stu_h_bar"]
            # Strip static-HUD HP bars automatically
            orig_bars = [
                b for b in orig_bars if not is_in_static_hud(b["xyxy"], slot_count=slot_count, width=W, height=H)
            ]

            # Find bracketing KFs inside this contiguous segment
            kf_l = max((k for k in seg_kfs if k < f), default=None)
            kf_r = min((k for k in seg_kfs if k > f), default=None)
            out_bodies: List[Dict[str, Any]] = []

            for ob in orig_bodies:
                cn = str(ob["cls_name"])
                oxy = ob["xyxy"]
                ocx, ocy = _box_center(oxy)

                def _find_nearest_kf_rec(kf_idx: Optional[int]) -> Optional[Dict[str, Any]]:
                    if kf_idx is None:
                        return None
                    cands = [r for r in kf_body_deltas[kf_idx] if r["orig_cls"] == cn]
                    if not cands:
                        return None
                    best = min(
                        cands,
                        key=lambda r: math.hypot(_box_center(r["orig_xy"])[0] - ocx, _box_center(r["orig_xy"])[1] - ocy),
                    )
                    dist = math.hypot(_box_center(best["orig_xy"])[0] - ocx, _box_center(best["orig_xy"])[1] - ocy)
                    return best if dist <= 165.0 else None

                rec_l = _find_nearest_kf_rec(kf_l)
                rec_r = _find_nearest_kf_rec(kf_r)

                if rec_l is not None and rec_r is not None and kf_l is not None and kf_r is not None:
                    alpha = (f - kf_l) / float(max(1, kf_r - kf_l))
                    # Smooth delta interpolation (preserves 30fps micro-motion while carrying exact halo/tail/gun/shoe fixes!)
                    max_shift = max(max(abs(v) for v in rec_l["delta"]), max(abs(v) for v in rec_r["delta"]))
                    if max_shift > 36 and (kf_r - kf_l) <= 24:
                        # OPT-20 large-shift hybrid: blend delta & absolute linearly for extreme tail/drift fixes
                        d_xy = [int(round(oxy[k] + (1.0 - alpha) * rec_l["delta"][k] + alpha * rec_r["delta"][k])) for k in range(4)]
                        a_xy = [int(round((1.0 - alpha) * rec_l["final_xy"][k] + alpha * rec_r["final_xy"][k])) for k in range(4)]
                        # Prefer delta when original track moved smoothly, absolute if orig jumped
                        nxy = [int(round(0.65 * d_xy[k] + 0.35 * a_xy[k])) for k in range(4)]
                    else:
                        nxy = [int(round(oxy[k] + (1.0 - alpha) * rec_l["delta"][k] + alpha * rec_r["delta"][k])) for k in range(4)]
                    new_cn = rec_l["cls_name"]
                elif rec_l is not None:
                    nxy = [oxy[k] + rec_l["delta"][k] for k in range(4)]
                    new_cn = rec_l["cls_name"]
                elif rec_r is not None:
                    nxy = [oxy[k] + rec_r["delta"][k] for k in range(4)]
                    new_cn = rec_r["cls_name"]
                else:
                    nxy = list(oxy)
                    new_cn = cn

                nx1 = max(0, min(W - 2, int(nxy[0])))
                ny1 = max(0, min(H - 2, int(nxy[1])))
                nx2 = max(nx1 + 4, min(W, int(nxy[2])))
                ny2 = max(ny1 + 4, min(H, int(nxy[3])))
                out_bodies.append(
                    {
                        "cls_id": name_to_id.get(new_cn, int(ob["cls_id"])),
                        "cls_name": new_cn,
                        "xyxy": [nx1, ny1, nx2, ny2],
                        "cx": round(0.5 * (nx1 + nx2) / W, 6),
                        "cy": round(0.5 * (ny1 + ny2) / H, 6),
                        "w": round((nx2 - nx1) / W, 6),
                        "h": round((ny2 - ny1) / H, 6),
                        "conf": float(ob.get("conf", 0.96)),
                    }
                )
            final_by_f[f] = out_bodies + orig_bars

    # Emit standardized baas.proposal.v1 JSONL (preserving null patches by omitting them!)
    rows_out: List[Dict[str, Any]] = []
    tot_boxes = 0
    for f in all_fs:
        bl = final_by_f[f]
        tot_boxes += len(bl)
        n_b = sum(1 for b in bl if b["cls_name"] != "stu_h_bar")
        n_h = len(bl) - n_b
        src = "opt22_kf_verified" if f in kf_set else "opt22_propagated"
        rows_out.append(
            {
                "schema_version": "baas.proposal.v1",
                "sample_id": sample_id,
                "frame_idx": f,
                "method_id": tag,
                "source_stage": src,
                "message": f"[{tag}] f={f} · Body:{n_b} Bar:{n_h} · {src}",
                "boxes": [
                    {
                        "cls_id": int(b["cls_id"]),
                        "cls_name": str(b["cls_name"]),
                        "cx": float(b["cx"]),
                        "cy": float(b["cy"]),
                        "w": float(b["w"]),
                        "h": float(b["h"]),
                        "conf": float(b.get("conf", 0.96)),
                    }
                    for b in bl
                ],
            }
        )

    outbox_dir = out_root / "outbox"
    outbox_dir.mkdir(parents=True, exist_ok=True)
    jsonl_path = outbox_dir / f"{sample_id}__{tag}.jsonl"
    write_jsonl_atomic(jsonl_path, rows_out)

    # Render single Q82 BEFORE-vs-AFTER visual audit composite (12 frames: 6 KFs + 6 propagated!)
    qa_cells: List[np.ndarray] = []
    ws = BattleDatasetWorkspace(battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        non_empty = [f for f in all_fs if any(b["cls_name"] != "stu_h_bar" for b in final_by_f[f])]
        pick_kfs = [f for f in kfs if f in non_empty]
        pick_prop = [f for f in non_empty if f not in kf_set]
        chosen: List[int] = []
        if pick_kfs:
            step = max(1, len(pick_kfs) // 6)
            chosen.extend(pick_kfs[::step][:6])
        if pick_prop:
            step = max(1, len(pick_prop) // 6)
            chosen.extend(pick_prop[::step][:6])
        chosen = sorted(set(chosen))[:12]
        for f in chosen:
            img = store.read_frame_bgr(f)
            if img is None:
                continue
            ob_list = [b for b in orig_by_f[f] if b["cls_name"] != "stu_h_bar"]
            fb_list = [b for b in final_by_f[f] if b["cls_name"] != "stu_h_bar"]
            if not fb_list:
                continue
            # Pick the body with the largest edit delta on this frame so the supervisor sees the real change!
            best_b = fb_list[0]
            best_old = ob_list[0]["xyxy"] if ob_list else best_b["xyxy"]
            best_chg = -1
            m = _match_same_class_greedy(ob_list, fb_list)
            for oi, fi_idx in m.items():
                oxy = ob_list[oi]["xyxy"]
                fxy = fb_list[fi_idx]["xyxy"]
                chg = sum(abs(fxy[k] - oxy[k]) for k in range(4))
                if chg > best_chg:
                    best_chg = chg
                    best_b = fb_list[fi_idx]
                    best_old = oxy
            kind_tag = "KF" if f in kf_set else "PROP"
            qa_cells.append(
                render_opt22_verify_cell(
                    img,
                    best_old,
                    best_b["xyxy"],
                    len(qa_cells),
                    f,
                    f"{_short_name(best_b['cls_name'])[:9]}[{kind_tag}]",
                    cell_size=(340, 300),
                )
            )
    finally:
        ws.close_all()

    qa_sheet_path = ""
    if qa_cells:
        ch, cw = qa_cells[0].shape[:2]
        cols_q = 4
        rows_q = math.ceil(len(qa_cells) / float(cols_q))
        canvas = np.full((rows_q * ch, cols_q * cw, 3), (12, 14, 18), dtype=np.uint8)
        for i, c in enumerate(qa_cells):
            r, col = divmod(i, cols_q)
            canvas[r * ch : (r + 1) * ch, col * cw : (col + 1) * cw] = c
        qpath = s_dir / f"{sample_id}__before_after_qa.jpg"
        write_capped_image(qpath, canvas, max_bytes=450_000, qualities=(84, 80, 76))
        qa_sheet_path = str(qpath)

    # Measure mean body width BEFORE vs AFTER
    w_before = [b["xyxy"][2] - b["xyxy"][0] for f in all_fs for b in orig_by_f[f] if b["cls_name"] != "stu_h_bar"]
    w_after = [b["xyxy"][2] - b["xyxy"][0] for f in all_fs for b in final_by_f[f] if b["cls_name"] != "stu_h_bar"]
    h_before = [b["xyxy"][3] - b["xyxy"][1] for f in all_fs for b in orig_by_f[f] if b["cls_name"] != "stu_h_bar"]
    h_after = [b["xyxy"][3] - b["xyxy"][1] for f in all_fs for b in final_by_f[f] if b["cls_name"] != "stu_h_bar"]

    summary = {
        "status": "ok",
        "sample_id": sample_id,
        "tag": tag,
        "frames_emitted": len(rows_out),
        "null_frames_preserved": len(null_frames),
        "total_boxes": tot_boxes,
        "mean_w_before": round(statistics.mean(w_before), 2) if w_before else 0.0,
        "mean_w_after": round(statistics.mean(w_after), 2) if w_after else 0.0,
        "mean_h_before": round(statistics.mean(h_before), 2) if h_before else 0.0,
        "mean_h_after": round(statistics.mean(h_after), 2) if h_after else 0.0,
        "jsonl": str(jsonl_path),
        "before_after_qa_sheet": qa_sheet_path,
        "elapsed_sec": round(time.perf_counter() - t0, 2),
    }
    atomic_write_json(s_dir / "finalize_summary.json", summary)
    return summary


def main() -> None:
    ap = argparse.ArgumentParser(description="OPT-22 Universal Existing-Dataset Polish Driver")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p1 = sub.add_parser("prepare")
    p1.add_argument("--sample-id", required=True)
    p1.add_argument("--battle-root", type=Path, default=DEFAULT_BATTLE_ROOT)
    p1.add_argument("--out-root", type=Path, default=DEFAULT_WORK_ROOT / "opt22_polish")
    p1.add_argument("--stride", type=int, default=20)
    p1.add_argument("--min-kf-gap", type=int, default=10)
    p1.add_argument("--cols", type=int, default=OPT22_DEFAULT_COLS)
    p1.add_argument("--rows", type=int, default=OPT22_DEFAULT_ROWS)
    p1.add_argument("--no-temporal-probe", action="store_true")

    p2 = sub.add_parser("apply")
    p2.add_argument("--sample-id", required=True)
    p2.add_argument("--edits", type=Path, required=True)
    p2.add_argument("--battle-root", type=Path, default=DEFAULT_BATTLE_ROOT)
    p2.add_argument("--out-root", type=Path, default=DEFAULT_WORK_ROOT / "opt22_polish")
    p2.add_argument("--blind-audit-frac", type=float, default=0.20)
    p2.add_argument("--cols", type=int, default=OPT22_DEFAULT_COLS)
    p2.add_argument("--rows", type=int, default=OPT22_DEFAULT_ROWS)

    p3 = sub.add_parser("verify-apply")
    p3.add_argument("--sample-id", required=True)
    p3.add_argument("--verdicts", type=Path, required=True)
    p3.add_argument("--out-root", type=Path, default=DEFAULT_WORK_ROOT / "opt22_polish")
    p3.add_argument("--fuse-threshold", type=float, default=0.15)

    p4 = sub.add_parser("finalize")
    p4.add_argument("--sample-id", required=True)
    p4.add_argument("--battle-root", type=Path, default=DEFAULT_BATTLE_ROOT)
    p4.add_argument("--out-root", type=Path, default=DEFAULT_WORK_ROOT / "opt22_polish")
    p4.add_argument("--tag", default="opt22_polish_v1")

    args = ap.parse_args()
    if args.cmd == "prepare":
        res = cmd_prepare(
            args.sample_id,
            args.battle_root,
            args.out_root,
            stride=args.stride,
            min_kf_gap=args.min_kf_gap,
            cols=args.cols,
            rows=args.rows,
            temporal_probe=not args.no_temporal_probe,
        )
    elif args.cmd == "apply":
        res = cmd_apply(
            args.sample_id,
            args.edits,
            args.battle_root,
            args.out_root,
            blind_audit_frac=args.blind_audit_frac,
            cols=args.cols,
            rows=args.rows,
        )
    elif args.cmd == "verify-apply":
        res = cmd_verify_apply(
            args.sample_id,
            args.verdicts,
            args.out_root,
            fuse_threshold=args.fuse_threshold,
        )
    else:
        res = cmd_finalize(args.sample_id, args.battle_root, args.out_root, tag=args.tag)
    print(json.dumps(res, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
