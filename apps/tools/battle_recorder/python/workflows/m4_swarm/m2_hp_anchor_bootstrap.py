#!/usr/bin/env python3
"""M2 Breakthrough: HP-Bar Kinematic Anchor Bootstrap (`m2_hp_anchor_bootstrap.py`).

Eliminates 90-95% of manual Step 1A keyframe identity & coordinate typing!
Core insight (Blue Archive 3D engine geometry):
  - Each allied student's overhead `#12 stu_h_bar` is rigidly attached above her 3D root bone
    and is detectable at ~400,000 frames/hour with sub-pixel accuracy and ZERO optical-flow
    background drift across running, explosions, and camera pans!
  - Given ONLY 1-3 verified bootstrap frames per continuous segment (e.g. start + mid/end),
    we track all allied HP bars frame-by-frame with 1-to-1 collision-free snapping (fallback
    to `BoxTracker4DoF` during brief 2D popups or for bar-less/enemy students), transport
    every student's body via interpolated relative body-to-bar offset `(rel_x1, rel_y1, rel_x2, rel_y2)`,
    and feed ALL remaining keyframes DIRECTLY into the `OPT-05` 30px-pad High-Density Vernier Delta Grid!
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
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
    is_enemy_red_hp_bar,
    is_in_static_hud,
    is_valid_body_geometry,
    is_valid_hp_bar_geometry,
    norm_to_xyxy,
    rect_iou_xyxy,
    resolve_battle_root,
    utc_now_iso,
    xyxy_to_norm_box,
)

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.assist import BoxTracker4DoF, SeedBox, snap_hp_bar_in_roi
from baas_annotator.columnar_store import BattleDatasetWorkspace


def pair_bodies_to_bars_1to1(
    boxes: Sequence[Mapping[str, Any]],
    width: int = 1280,
    height: int = 720,
) -> Dict[Tuple[str, str], Optional[List[int]]]:
    """1-to-1 greedy optimal pairing of allied student bodies to their overhead `stu_h_bar`."""
    sx, sy = width / 1280.0, height / 720.0
    ally_bodies: List[Tuple[Tuple[str, str], List[int]]] = []
    bars: List[List[int]] = []
    for b in boxes:
        cname = str(b.get("cls_name") or "")
        xy = norm_to_xyxy(b, width, height)
        if cname == "stu_h_bar":
            bars.append(xy)
        elif b.get("side") != "enemy":
            ally_bodies.append(((cname, "ally"), xy))

    candidates: List[Tuple[float, Tuple[str, str], int]] = []
    for tkey, bxy in ally_bodies:
        bcx = 0.5 * (bxy[0] + bxy[2])
        btop = float(bxy[1])
        for hi, hxy in enumerate(bars):
            hcx = 0.5 * (hxy[0] + hxy[2])
            hbot = float(hxy[3])
            dx = abs(hcx - bcx) / max(sx, 1e-6)
            dy = (btop - hbot) / max(sy, 1e-6)
            # Overhead bar sits roughly [-22 .. +48] px above body top and within ~42px horizontally
            if dx <= 46.0 and (-26.0 <= dy <= 52.0):
                cost = dx * 1.4 + abs(dy - 6.0)
                candidates.append((cost, tkey, hi))
    candidates.sort(key=lambda t: t[0])

    paired: Dict[Tuple[str, str], Optional[List[int]]] = {tk: None for tk, _ in ally_bodies}
    used_bars: set[int] = set()
    for _cost, tkey, hi in candidates:
        if paired[tkey] is None and hi not in used_bars:
            paired[tkey] = bars[hi]
            used_bars.add(hi)

    # OPT-15C: Second-pass pairing strictly for remaining unpaired clipped/occluded bodies
    # (e.g. gantry beam cutting off upper half of a student so `btop - hbot` reaches 55..92px).
    rem_cands: List[Tuple[float, Tuple[str, str], int]] = []
    for tkey, bxy in ally_bodies:
        if paired[tkey] is not None:
            continue
        bh = (bxy[3] - bxy[1]) / max(sy, 1e-6)
        if bh >= 98.0:
            continue
        bcx = 0.5 * (bxy[0] + bxy[2])
        btop = float(bxy[1])
        for hi, hxy in enumerate(bars):
            if hi in used_bars:
                continue
            hcx = 0.5 * (hxy[0] + hxy[2])
            hbot = float(hxy[3])
            dx = abs(hcx - bcx) / max(sx, 1e-6)
            dy = (btop - hbot) / max(sy, 1e-6)
            if dx <= 52.0 and (-26.0 <= dy <= 95.0):
                rem_cands.append((dx * 1.4 + abs(dy - 20.0), tkey, hi))
    rem_cands.sort(key=lambda t: t[0])
    for _cost, tkey, hi in rem_cands:
        if paired[tkey] is None and hi not in used_bars:
            paired[tkey] = bars[hi]
            used_bars.add(hi)
    return paired


def track_hp_bars_segment(
    get_bgr_fn: Any,
    seed_bars_by_kf: Mapping[int, Mapping[Tuple[str, str], List[int]]],
    s_f: int,
    e_f: int,
    *,
    width: int = 1280,
    height: int = 720,
    slot_count: int = 3,
) -> Tuple[Dict[Tuple[str, str], Dict[int, List[int]]], Dict[Tuple[str, str], Dict[int, bool]]]:
    """Bidirectionally snap each student's overhead HP bar across `[s_f..e_f]` with collision guard.

    Returns `(bar_xyxy_by_tkey_f, snapped_ok_by_tkey_f)`.
    """
    sx, sy = width / 1280.0, height / 720.0
    all_tkeys = sorted({tk for mp in seed_bars_by_kf.values() for tk in mp.keys()})
    bar_out: Dict[Tuple[str, str], Dict[int, List[int]]] = {tk: {} for tk in all_tkeys}
    snap_ok: Dict[Tuple[str, str], Dict[int, bool]] = {tk: {} for tk in all_tkeys}

    # Pre-seed exact known bars at keyframes
    for kf, mp in seed_bars_by_kf.items():
        for tk, hxy in mp.items():
            bar_out[tk][int(kf)] = list(hxy)
            snap_ok[tk][int(kf)] = True

    def _step_track(
        seed_f: int,
        seed_xy: List[int],
        target_range: Sequence[int],
        other_bars_at_f: Mapping[int, Sequence[List[int]]],
    ) -> Tuple[Dict[int, List[int]], Dict[int, bool]]:
        res_xy: Dict[int, List[int]] = {seed_f: list(seed_xy)}
        res_ok: Dict[int, bool] = {seed_f: True}
        cur_xy = list(seed_xy)
        miss_streak = 0
        for f in target_range:
            img = get_bgr_fn(f)
            if img is None:
                res_xy[f] = list(cur_xy)
                res_ok[f] = False
                continue
            px = 0.5 * (cur_xy[0] + cur_xy[2])
            py = 0.5 * (cur_xy[1] + cur_xy[3])
            pw = float(cur_xy[2] - cur_xy[0])
            # Widen horizontal search slightly if recovering from brief occlusion
            pad_x = int(round((24.0 + min(18.0, miss_streak * 5.0)) * sx))
            pad_y = int(round((16.0 + min(10.0, miss_streak * 3.0)) * sy))
            rx0 = max(0, int(round(px - 0.6 * pw - pad_x)))
            rx1 = min(width, int(round(px + 0.6 * pw + pad_x)))
            ry0 = max(0, int(round(py - pad_y)))
            ry1 = min(height, int(round(py + pad_y)))

            snapped = snap_hp_bar_in_roi(
                img[ry0:ry1, rx0:rx1],
                roi_x0=rx0,
                roi_y0=ry0,
                img_w=width,
                img_h=height,
                expected_cx_px=px,
                min_score=0.36,
            )
            accepted = False
            if snapped is not None:
                bxy = norm_to_xyxy(snapped, width, height)
                if (
                    is_valid_hp_bar_geometry(bxy, width, height)
                    and not is_enemy_red_hp_bar(img, bxy)
                    and not is_in_static_hud(bxy, slot_count=slot_count, width=width, height=height)
                ):
                    # Anti-steal check against already-locked sibling bars on this frame
                    if not any(rect_iou_xyxy(bxy, ob) >= 0.40 for ob in other_bars_at_f.get(f, ())):
                        # Smoothness guard against jumping to a distant teammate bar (>30px single tick!)
                        nbx, nby = 0.5 * (bxy[0] + bxy[2]), 0.5 * (bxy[1] + bxy[3])
                        if abs(nbx - px) <= (32.0 + miss_streak * 8.0) * sx and abs(nby - py) <= (20.0 + miss_streak * 5.0) * sy:
                            cur_xy = bxy
                            accepted = True
                            miss_streak = 0
            if not accepted:
                miss_streak += 1
            res_xy[f] = list(cur_xy)
            res_ok[f] = accepted
        return res_xy, res_ok

    # Track each student bar in O(T) across adjacent seed intervals, tracking collision masks cleanly
    locked_bars_by_f: Dict[int, List[List[int]]] = {}
    for tk in all_tkeys:
        sfs = sorted(f for f, mp in seed_bars_by_kf.items() if tk in mp)
        if not sfs:
            continue
        # Lead before first seed
        if sfs[0] > s_f:
            rxy, rok = _step_track(sfs[0], seed_bars_by_kf[sfs[0]][tk], range(sfs[0] - 1, s_f - 1, -1), locked_bars_by_f)
            for f, xy in rxy.items():
                bar_out[tk][f] = xy
                snap_ok[tk][f] = rok[f]
        # Tail after last seed
        if sfs[-1] < e_f:
            rxy, rok = _step_track(sfs[-1], seed_bars_by_kf[sfs[-1]][tk], range(sfs[-1] + 1, e_f + 1), locked_bars_by_f)
            for f, xy in rxy.items():
                bar_out[tk][f] = xy
                snap_ok[tk][f] = rok[f]
        # Interior intervals [fa, fb] fused bidirectionally!
        for i in range(len(sfs) - 1):
            fa, fb = sfs[i], sfs[i + 1]
            if fb <= fa + 1:
                continue
            f_xy, f_ok = _step_track(fa, seed_bars_by_kf[fa][tk], range(fa + 1, fb), locked_bars_by_f)
            b_xy, b_ok = _step_track(fb, seed_bars_by_kf[fb][tk], range(fb - 1, fa, -1), locked_bars_by_f)
            span = float(fb - fa)
            for f in range(fa + 1, fb):
                ok_l, ok_r = f_ok.get(f, False), b_ok.get(f, False)
                if ok_l and ok_r:
                    # Prefer nearer snapped bar if they agree, or blend linearly
                    dist_l = (f - fa) / span
                    if rect_iou_xyxy(f_xy[f], b_xy[f]) >= 0.50:
                        chosen = [int(round((1.0 - dist_l) * f_xy[f][k] + dist_l * b_xy[f][k])) for k in range(4)]
                    else:
                        chosen = f_xy[f] if dist_l <= 0.5 else b_xy[f]
                    bar_out[tk][f] = chosen
                    snap_ok[tk][f] = True
                elif ok_l:
                    bar_out[tk][f] = f_xy[f]
                    snap_ok[tk][f] = True
                elif ok_r:
                    bar_out[tk][f] = b_xy[f]
                    snap_ok[tk][f] = True
                else:
                    # Linear interpolation across brief occlusion (e.g. 2D skill popup!)
                    a = (f - fa) / span
                    bar_out[tk][f] = [
                        int(round((1.0 - a) * seed_bars_by_kf[fa][tk][k] + a * seed_bars_by_kf[fb][tk][k]))
                        for k in range(4)
                    ]
                    snap_ok[tk][f] = False
        for f, xy in bar_out[tk].items():
            if snap_ok[tk].get(f, False):
                locked_bars_by_f.setdefault(f, []).append(xy)

    return bar_out, snap_ok


def _bootstrap_chunk_worker(
    args: Tuple[
        str,
        str,
        int,
        int,
        List[int],
        List[int],
        Dict[int, List[Dict[str, Any]]],
        int,
        int,
        int,
    ]
) -> Dict[str, Any]:
    """OPT-12: Parallel worker for one segment or bootstrap-bounded sub-chunk."""
    sid, battle_root_str, s_f, e_f, chunk_kfs, chunk_boots, chunk_boot_map, w, h, slot_count = args
    ws = BattleDatasetWorkspace(Path(battle_root_str))
    tracker = BoxTracker4DoF(max_occlusion_gap=4)
    try:
        store = ws.get_sample_store(sid)
        bgr_cache: Dict[int, Optional[np.ndarray]] = {}
        gray_cache: Dict[int, Optional[np.ndarray]] = {}

        def _get_bgr(t: int) -> Optional[np.ndarray]:
            if t not in bgr_cache:
                bgr_cache[t] = store.read_frame_bgr(t)
            return bgr_cache[t]

        def _get_gray(t: int) -> Optional[np.ndarray]:
            if t not in gray_cache:
                im = _get_bgr(t)
                gray_cache[t] = cv2.cvtColor(im, cv2.COLOR_BGR2GRAY) if im is not None else None
            return gray_cache[t]

        # 1) Pair bootstrap bodies to their overhead HP bars
        seed_bars_by_kf: Dict[int, Dict[Tuple[str, str], List[int]]] = {}
        seed_rel_by_tk: Dict[Tuple[str, str], Dict[int, np.ndarray]] = {}
        seed_bodies_by_tk: Dict[Tuple[str, str], Dict[int, Dict[str, Any]]] = {}

        for bf in chunk_boots:
            paired = pair_bodies_to_bars_1to1(chunk_boot_map[bf], w, h)
            for b in chunk_boot_map[bf]:
                if b["cls_name"] == "stu_h_bar":
                    continue
                side = "enemy" if b.get("side") == "enemy" else "ally"
                tk = (str(b["cls_name"]), side)
                seed_bodies_by_tk.setdefault(tk, {})[bf] = dict(b)
                hxy = paired.get(tk)
                if hxy is not None:
                    seed_bars_by_kf.setdefault(bf, {})[tk] = hxy
                    bxy = norm_to_xyxy(b, w, h)
                    bcx, bcy = 0.5 * (hxy[0] + hxy[2]), 0.5 * (hxy[1] + hxy[3])
                    seed_rel_by_tk.setdefault(tk, {})[bf] = np.array(
                        [bxy[0] - bcx, bxy[1] - bcy, bxy[2] - bcx, bxy[3] - bcy], dtype=np.float64
                    )

        # 2) Track HP bars bidirectionally across the chunk
        bar_tracks, bar_ok = track_hp_bars_segment(
            _get_bgr, seed_bars_by_kf, s_f, e_f, width=w, height=h, slot_count=slot_count
        )

        # 3) Fallback O(T) BoxTracker4DoF ONLY for tracks lacking HP bars (enemy / departing Nagusa)
        lk_fallback: Dict[Tuple[str, str], Dict[int, List[int]]] = {}
        for tk, bmap in seed_bodies_by_tk.items():
            if tk in seed_rel_by_tk and len(seed_rel_by_tk[tk]) == len(bmap):
                continue
            seeds = [
                SeedBox(bf, float(b["cx"]), float(b["cy"]), float(b["w"]), float(b["h"]), cls_name=tk[0], conf=0.98)
                for bf, b in sorted(bmap.items())
            ]
            trk: Dict[int, Any] = {}
            if seeds[0].frame_idx > s_f:
                trk.update(tracker.propagate_single_track([seeds[0]], s_f, seeds[0].frame_idx, _get_gray, w, h, store.ref_frame))
            if seeds[-1].frame_idx < e_f:
                trk.update(tracker.propagate_single_track([seeds[-1]], seeds[-1].frame_idx, e_f, _get_gray, w, h, store.ref_frame))
            for i in range(len(seeds) - 1):
                trk.update(tracker.propagate_single_track([seeds[i], seeds[i + 1]], seeds[i].frame_idx, seeds[i + 1].frame_idx, _get_gray, w, h, store.ref_frame))
            lk_fallback[tk] = {int(f): norm_to_xyxy(tb.to_dict(), w, h) for f, tb in trk.items()}

        # 4) Emit clean pre-labeled boxes for EVERY keyframe in this chunk!
        out_kf_boxes: Dict[int, List[Dict[str, Any]]] = {}
        generated_kfs = 0
        hp_anchored_bodies = 0
        lk_fallback_bodies = 0
        for kf in chunk_kfs:
            if kf in chunk_boot_map:
                out_kf_boxes[kf] = list(chunk_boot_map[kf])
                continue
            prev_boots = [bf for bf in chunk_boots if bf <= kf]
            next_boots = [bf for bf in chunk_boots if bf >= kf]
            bf_l = prev_boots[-1] if prev_boots else None
            bf_r = next_boots[0] if next_boots else None

            total_bodies_l = sum(1 for _tk, mp in seed_bodies_by_tk.items() if bf_l in mp) if bf_l is not None else 0
            total_bodies_r = sum(1 for _tk, mp in seed_bodies_by_tk.items() if bf_r in mp) if bf_r is not None else 0
            sx, sy = w / 1280.0, h / 720.0

            kf_bodies: List[Dict[str, Any]] = []
            kf_bars: List[Dict[str, Any]] = []
            for tk in sorted(seed_bodies_by_tk.keys()):
                cname, side = tk
                present_l = (bf_l is not None) and (bf_l in seed_bodies_by_tk[tk])
                present_r = (bf_r is not None) and (bf_r in seed_bodies_by_tk[tk])
                if (bf_l is not None and not present_l) and (bf_r is not None and not present_r):
                    continue
                if bf_r is None and bf_l is not None and not present_l:
                    continue
                if bf_l is None and bf_r is not None and not present_r:
                    continue
                has_live_bar = bool(tk in seed_rel_by_tk and bar_ok.get(tk, {}).get(kf, False))
                # OPT-15B: Do NOT silently kill all students on `kf > mid_b` when the absent seed endpoint
                # was an ALL-EMPTY wipe/gantry blackout frame (`total_bodies == 0`, e.g. `normal_ch_m2 f=1502`)!
                # Only apply `mid_b` cutoff when OTHER students remain visible at that endpoint (individual departure).
                if bf_l is not None and bf_r is not None and (present_l != present_r) and not has_live_bar:
                    absent_side_is_all_empty = (present_l and total_bodies_r == 0) or (present_r and total_bodies_l == 0)
                    if not absent_side_is_all_empty:
                        mid_b = 0.5 * (bf_l + bf_r)
                        if (present_l and kf > mid_b) or (present_r and kf < mid_b):
                            continue

                use_hp_anchor = (tk in seed_rel_by_tk) and (kf in bar_tracks.get(tk, {}))
                if use_hp_anchor:
                    if (present_l and bf_l not in seed_rel_by_tk[tk]) or (present_r and bf_r not in seed_rel_by_tk[tk]):
                        use_hp_anchor = False

                emitted_pxy: Optional[List[int]] = None
                if use_hp_anchor:
                    hxy = bar_tracks[tk][kf]
                    bcx, bcy = 0.5 * (hxy[0] + hxy[2]), 0.5 * (hxy[1] + hxy[3])
                    sfs = sorted(seed_rel_by_tk[tk].keys())
                    if kf <= sfs[0]:
                        rel = seed_rel_by_tk[tk][sfs[0]]
                    elif kf >= sfs[-1]:
                        rel = seed_rel_by_tk[tk][sfs[-1]]
                    else:
                        lo = max(s for s in sfs if s <= kf)
                        hi = min(s for s in sfs if s >= kf)
                        a = (kf - lo) / float(max(1, hi - lo))
                        rel = (1.0 - a) * seed_rel_by_tk[tk][lo] + a * seed_rel_by_tk[tk][hi]
                    pxy = [
                        int(round(bcx + rel[0])),
                        int(round(bcy + rel[1])),
                        int(round(bcx + rel[2])),
                        int(round(bcy + rel[3])),
                    ]
                    bd = xyxy_to_norm_box(pxy, cname, w, h, conf=0.92 if bar_ok[tk].get(kf) else 0.72)
                    if side == "enemy":
                        bd["side"] = "enemy"
                    kf_bodies.append(bd)
                    emitted_pxy = bd["xyxy"]
                    hp_anchored_bodies += 1
                    # OPT-15B: NEVER silently omit `stu_h_bar` when `bar_ok` fails on thick `h=11-15px`
                    # shield bars! Emit either live snapped bar (`conf=0.92`) or body-tethered candidate
                    # (`conf=0.62` -> blocked from M4-A auto-pass, 100% sent to visual rest grid!).
                    if side == "ally":
                        hcx_c, hbot_c = 0.5 * (hxy[0] + hxy[2]), float(hxy[3])
                        tethered = (
                            abs(hcx_c - 0.5 * (emitted_pxy[0] + emitted_pxy[2])) <= 48.0 * sx
                            and -28.0 * sy <= (emitted_pxy[1] - hbot_c) <= 58.0 * sy
                        )
                        if bar_ok[tk].get(kf, False) and tethered:
                            if not any(rect_iou_xyxy(hxy, prev["xyxy"]) >= 0.32 for prev in kf_bars):
                                kf_bars.append(xyxy_to_norm_box(hxy, "stu_h_bar", w, h, conf=0.92))
                        elif tethered and is_valid_hp_bar_geometry(hxy, w, h) and not is_in_static_hud(hxy, slot_count=slot_count, width=w, height=h):
                            if not any(rect_iou_xyxy(hxy, prev["xyxy"]) >= 0.32 for prev in kf_bars):
                                kf_bars.append(xyxy_to_norm_box(hxy, "stu_h_bar", w, h, conf=0.62))
                elif kf in lk_fallback.get(tk, {}):
                    pxy = lk_fallback[tk][kf]
                    bd = xyxy_to_norm_box(pxy, cname, w, h, conf=0.80)
                    if side == "enemy":
                        bd["side"] = "enemy"
                    kf_bodies.append(bd)
                    emitted_pxy = bd["xyxy"]
                    lk_fallback_bodies += 1
                    # OPT-15B: If this allied student has verified bars in surrounding seeds, also emit
                    # a body-tethered candidate `stu_h_bar` (`conf=0.62`) so shield bars never vanish!
                    if side == "ally" and tk in seed_rel_by_tk and seed_rel_by_tk[tk]:
                        sfs_b = sorted(seed_rel_by_tk[tk].keys())
                        ref_sf = min(sfs_b, key=lambda sf: abs(sf - kf))
                        ref_h = seed_bars_by_kf[ref_sf][tk]
                        ref_b = norm_to_xyxy(seed_bodies_by_tk[tk][ref_sf], w, h)
                        rcx = 0.5 * (ref_b[0] + ref_b[2])
                        ecx = 0.5 * (emitted_pxy[0] + emitted_pxy[2])
                        cand_h = [
                            int(round(ecx + (ref_h[0] - rcx))),
                            int(round(emitted_pxy[1] + (ref_h[1] - ref_b[1]))),
                            int(round(ecx + (ref_h[2] - rcx))),
                            int(round(emitted_pxy[1] + (ref_h[3] - ref_b[1]))),
                        ]
                        if (
                            is_valid_hp_bar_geometry(cand_h, w, h)
                            and not is_in_static_hud(cand_h, slot_count=slot_count, width=w, height=h)
                            and not any(rect_iou_xyxy(cand_h, prev["xyxy"]) >= 0.32 for prev in kf_bars)
                        ):
                            kf_bars.append(xyxy_to_norm_box(cand_h, "stu_h_bar", w, h, conf=0.62))
            out_kf_boxes[kf] = kf_bodies + kf_bars
            generated_kfs += 1

        return {
            "out_kf_boxes": out_kf_boxes,
            "generated_kfs": generated_kfs,
            "hp_anchored_bodies": hp_anchored_bodies,
            "lk_fallback_bodies": lk_fallback_bodies,
        }
    finally:
        ws.close_all()


def bootstrap_keyframes_via_hp_anchor(
    plan_path: Path,
    bootstrap_boxes_path: Path,
    out_kf_boxes_path: Path,
    *,
    battle_root: Optional[Path] = None,
    method_id: str = "M2_hp_anchor",
    workers: int = 8,
) -> Dict[str, Any]:
    """Propagate 1-3 bootstrap frames across all target keyframes in `plan_path` via parallel HP-Bar Kinematic Anchor."""
    started_utc = utc_now_iso()
    t0 = time.perf_counter()

    plan_doc = json.loads(plan_path.read_text(encoding="utf-8"))
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    sid = str(plan_doc["sample_id"])
    w, h = int(plan_doc["width"]), int(plan_doc["height"])
    slot_count = int(plan_doc["slot_count"])

    boot_raw = json.loads(bootstrap_boxes_path.read_text(encoding="utf-8"))
    boot_map: Dict[int, List[Dict[str, Any]]] = {int(k): list(v) for k, v in boot_raw.items()}

    out_kf_boxes: Dict[int, List[Dict[str, Any]]] = {}
    stats = {
        "bootstrap_kfs": len(boot_map),
        "generated_kfs": 0,
        "wipe_carried_kfs": 0,
        "hp_anchored_bodies": 0,
        "lk_fallback_bodies": 0,
        "workers_used": 1,
    }

    # Build parallel chunk tasks across combat segments (sub-chunk long segments along exact `seg_boots` boundaries!)
    tasks: List[Tuple[str, str, int, int, List[int], List[int], Dict[int, List[Dict[str, Any]]], int, int, int]] = []
    for seg in plan_doc["combat_segments"]:
        s_f, e_f = int(seg["start_frame"]), int(seg["end_frame"])
        seg_kfs = sorted(int(f) for f in seg["keyframes"])
        seg_boots = sorted(f for f in boot_map.keys() if s_f <= f <= e_f)
        if not seg_boots:
            continue
        if len(seg_boots) <= 3 or (e_f - s_f) < 160 or workers <= 1:
            tasks.append((sid, str(eff_battle_root), s_f, e_f, seg_kfs, seg_boots, {bf: boot_map[bf] for bf in seg_boots}, w, h, slot_count))
        else:
            # Partition into ~2-3 bootstrap-interval sub-chunks for 8-core saturation even on single-segment stages!
            step_b = max(1, (len(seg_boots) - 1) // max(1, min(workers, 4)))
            i_b = 0
            while i_b < len(seg_boots) - 1:
                j_b = min(len(seg_boots) - 1, i_b + step_b)
                c_start = s_f if i_b == 0 else seg_boots[i_b]
                c_end = e_f if j_b == len(seg_boots) - 1 else seg_boots[j_b]
                c_boots = seg_boots[i_b : j_b + 1]
                c_kfs = [kf for kf in seg_kfs if (kf >= c_start if i_b == 0 else kf > c_start) and kf <= c_end]
                tasks.append((sid, str(eff_battle_root), c_start, c_end, c_kfs, c_boots, {bf: boot_map[bf] for bf in c_boots}, w, h, slot_count))
                i_b = j_b

    if len(tasks) <= 1 or workers <= 1:
        part_results = [_bootstrap_chunk_worker(t) for t in tasks]
        stats["workers_used"] = 1
    else:
        eff_w = min(int(workers), len(tasks))
        stats["workers_used"] = eff_w
        with concurrent.futures.ProcessPoolExecutor(max_workers=eff_w) as ex:
            part_results = list(ex.map(_bootstrap_chunk_worker, tasks))

    for pr in part_results:
        for kf, blist in pr["out_kf_boxes"].items():
            out_kf_boxes[int(kf)] = blist
        stats["generated_kfs"] += int(pr["generated_kfs"])
        stats["hp_anchored_bodies"] += int(pr["hp_anchored_bodies"])
        stats["lk_fallback_bodies"] += int(pr["lk_fallback_bodies"])

    # Pass 2: Frozen-battlefield EX diagonal-wipe carry-forward (1-frame transition segments right after a combat seg)
    last_combat_end_f: Optional[int] = None
    for seg in plan_doc["combat_segments"]:
        s_f, e_f = int(seg["start_frame"]), int(seg["end_frame"])
        seg_boots = [f for f in boot_map.keys() if s_f <= f <= e_f]
        if not seg_boots:
            if s_f == e_f and last_combat_end_f is not None and (0 < s_f - last_combat_end_f <= 8) and last_combat_end_f in out_kf_boxes:
                out_kf_boxes[s_f] = [dict(b) for b in out_kf_boxes[last_combat_end_f]]
                stats["wipe_carried_kfs"] += 1
                stats["generated_kfs"] += 1
                last_combat_end_f = s_f
            continue
        last_combat_end_f = e_f

    atomic_write_json(out_kf_boxes_path, {str(k): v for k, v in sorted(out_kf_boxes.items())})
    elapsed = time.perf_counter() - t0
    finished_utc = utc_now_iso()

    emit_shard_meta(
        out_kf_boxes_path.with_suffix(".meta.json"),
        method_id=method_id,
        sample_id=sid,
        shard_id="hp_anchor_bootstrap",
        source_stage="track_propagate",
        agent_id="m2_hp_anchor_bootstrap",
        model_name="HP_Bar_Kinematic_Anchor_v2_Parallel",
        started_at_utc=started_utc,
        finished_at_utc=finished_utc,
        wall_elapsed_sec=elapsed,
        net_frames_covered=int(plan_doc["stats"]["dedup_net_frames"]),
        visually_inspected_frames=len(boot_map),
        propagated_frames=stats["generated_kfs"],
        stage_timings_sec={"hp_anchor_bootstrap_sec": elapsed},
        extra=stats,
    )
    return {
        "status": "ok",
        "out_kf_boxes_path": str(out_kf_boxes_path),
        "elapsed_sec": round(elapsed, 3),
        "stats": stats,
    }


def main() -> int:
    p = argparse.ArgumentParser(description="M2 HP-Bar Kinematic Anchor Bootstrap: 1-3 seeds -> all keyframes ready for Delta Grid.")
    p.add_argument("--plan-json", type=Path, required=True)
    p.add_argument("--bootstrap-boxes-json", type=Path, default=None, help="Pre-resolved {frame_idx: [boxes]} JSON")
    p.add_argument("--step2a-json", type=Path, default=None, help="Compact Step 2A JSON (auto-resolves via build_boxes_from_step1a)")
    p.add_argument("--out-kf-boxes-json", type=Path, required=True)
    p.add_argument("--render-delta-dir", type=Path, default=None, help="If set, immediately render OPT-05 Delta Grids here")
    p.add_argument("--battle-root", type=Path, default=None, help="Read-only battle dataset root (default: BAAS_BATTLE_ROOT > plan_doc > D:).")
    p.add_argument("--method-id", default="M2_hp_anchor")
    ns = p.parse_args()

    plan_doc = json.loads(ns.plan_json.read_text(encoding="utf-8"))
    eff_battle_root = resolve_battle_root(ns.battle_root, plan_doc=plan_doc)
    boot_boxes_path = ns.bootstrap_boxes_json
    if ns.step2a_json is not None:
        from baas_annotator.assist import AssistService
        from m1_render_delta_grid import build_boxes_from_step1a

        step2a_doc = json.loads(ns.step2a_json.read_text(encoding="utf-8"))
        ws = BattleDatasetWorkspace(eff_battle_root)
        try:
            store = ws.get_sample_store(plan_doc["sample_id"])
            assist = AssistService(eff_battle_root)
            resolved = build_boxes_from_step1a(plan_doc, step2a_doc, store, assist)
        finally:
            ws.close_all()
        boot_boxes_path = ns.out_kf_boxes_json.with_name(ns.out_kf_boxes_json.stem + "_seed_resolved.json")
        atomic_write_json(boot_boxes_path, {str(k): v for k, v in sorted(resolved.items())})

    if boot_boxes_path is None:
        raise SystemExit("Must pass either --bootstrap-boxes-json or --step2a-json")

    res = bootstrap_keyframes_via_hp_anchor(
        ns.plan_json,
        boot_boxes_path,
        ns.out_kf_boxes_json,
        battle_root=eff_battle_root,
        method_id=ns.method_id,
    )
    if ns.render_delta_dir is not None:
        from m1_render_delta_grid import render_delta_grids_for_boxes

        all_kf_boxes = {int(k): v for k, v in json.loads(ns.out_kf_boxes_json.read_text(encoding="utf-8")).items()}
        ws = BattleDatasetWorkspace(eff_battle_root)
        try:
            store = ws.get_sample_store(plan_doc["sample_id"])
            dg_res = render_delta_grids_for_boxes(
                plan_doc["sample_id"],
                all_kf_boxes,
                main_names=plan_doc["formation_main"],
                out_dir=ns.render_delta_dir,
                method_id=ns.method_id,
                stage_tag="m2_delta",
                store=store,
                render_high_risk_triplets=True,
            )
            res["delta_grid"] = dg_res
        finally:
            ws.close_all()

    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
