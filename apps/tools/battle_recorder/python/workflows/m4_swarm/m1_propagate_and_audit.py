#!/usr/bin/env python3
"""M1/M2 Stage 2: 8-Worker Bidirectional 4DoF Tracking, Drift Residual Bisection,
Per-Frame Body-Anchored HP Bar Re-Snap, Anomaly Detection, and Outbox Emitter.

Supports BOTH:
  - M1 (`--det-fusion` off): Pure bidirectional `BoxTracker4DoF` + open-loop endpoint drift
    measurement + per-frame `snap_hp_bar_in_roi` + `QA-05C` anti-FP filter.
  - M2 (`--det-fusion` on): Adds periodic `train4/best.onnx` class-agnostic detection-track
    fusion (snaps scale/edge drift across wider 25-40 frame spans!).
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
    TRAIN4_ONNX,
    atomic_write_json,
    build_supervisor_audit_pack,
    emit_shard_meta,
    is_enemy_red_hp_bar,
    is_in_static_hud,
    is_valid_body_geometry,
    is_valid_hp_bar_geometry,
    norm_to_xyxy,
    rect_iou_xyxy,
    resolve_battle_root,
    utc_now_iso,
    write_jsonl_atomic,
    xyxy_to_norm_box,
)

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.assist import (
    AssistService,
    BoxTracker4DoF,
    SeedBox,
    detect_high_risk_review_targets,
    snap_hp_bar_in_roi,
)
from baas_annotator.assist.yolo_manager import YoloModelManager
from baas_annotator.columnar_store import BattleDatasetWorkspace
from mcap_dataset_reader import McapBattleSample
from m2_hp_anchor_bootstrap import pair_bodies_to_bars_1to1, track_hp_bars_segment


def _apply_delta_edits_to_boxes(
    base_boxes_by_f: Mapping[int, Sequence[Mapping[str, Any]]],
    delta_index: Mapping[str, Any],
    delta_edits_doc: Mapping[str, Any],
    width: int = 1280,
    height: int = 720,
) -> Dict[int, List[Dict[str, Any]]]:
    """Apply compact `[n, dl, dt, dr, db, why]` / `[n, 'drop', why]` edits to boxes."""
    # Deep copy mutable list per frame
    out: Dict[int, List[Optional[Dict[str, Any]]]] = {
        int(f): [dict(b) for b in blist] for f, blist in base_boxes_by_f.items()
    }
    for kind, key in (("body", "body_edits"), ("hp", "hp_edits")):
        entries = delta_index.get(f"{kind}_entries") or []
        by_n = {int(e["n"]): e for e in entries}
        for ed in delta_edits_doc.get(key) or ():
            if isinstance(ed, Mapping):
                n = int(ed["n"])
                raw_op = str(ed.get("op", "shift")).strip().lower()
                op = "drop" if raw_op in ("drop", "del", "delete") else raw_op
                dxyxy = ed.get("dxyxy", [0, 0, 0, 0])
                new_cls = ed.get("cls_name")
            else:
                n = int(ed[0])
                if isinstance(ed[1], str) and ed[1].strip().lower() in ("drop", "del", "delete"):
                    op = "drop"
                    dxyxy = [0, 0, 0, 0]
                    new_cls = None
                else:
                    op = "shift"
                    dxyxy = [int(ed[1]), int(ed[2]), int(ed[3]), int(ed[4])]
                    new_cls = None
            ent = by_n.get(n)
            if ent is None:
                continue
            f = int(ent["frame_idx"])
            bi = int(ent["box_idx"])
            if f not in out or not (0 <= bi < len(out[f])) or out[f][bi] is None:
                continue
            if op == "drop":
                out[f][bi] = None
            else:
                cur = out[f][bi]
                assert cur is not None
                x1, y1, x2, y2 = norm_to_xyxy(cur, width, height)
                nx1 = max(0, min(width - 2, x1 + int(dxyxy[0])))
                ny1 = max(0, min(height - 2, y1 + int(dxyxy[1])))
                nx2 = max(nx1 + 2, min(width, x2 + int(dxyxy[2])))
                ny2 = max(ny1 + 2, min(height, y2 + int(dxyxy[3])))
                cname = str(new_cls or cur["cls_name"]).strip()
                side = "enemy" if cur.get("side") == "enemy" else "ally"
                if cname.startswith(("E:", "enemy:")):
                    side = "enemy"
                    cname = cname.split(":", 1)[1].strip()
                nb = xyxy_to_norm_box([nx1, ny1, nx2, ny2], cname, width, height, conf=float(cur.get("conf", 0.98)))
                if side == "enemy":
                    nb["side"] = "enemy"
                out[f][bi] = nb

    return {f: [b for b in blist if b is not None] for f, blist in out.items()}


def _track_segment_worker(
    args: Tuple[
        str,
        str,
        Dict[str, Any],
        Dict[int, List[Dict[str, Any]]],
        List[str],
        int,
        float,
        bool,
        int,
    ]
) -> Dict[str, Any]:
    """Propagate one contiguous interval or segment via Hybrid HP-Bar Kinematic Anchor + O(T) 4DoF.

    Guarantees:
      1. NEVER extrapolates a student past a verified adjacent keyframe where that student is ABSENT
         (eliminates departing/occluded ghost boxes such as rescued `Nagusa` after `f=366`!).
      2. Decodes every frame in `[s_f..e_f]` AT MOST ONCE into RAM (zero LRU cache thrashing!).
      3. Evaluates drift residual on the actual fused Hybrid tracker (HP-Bar Anchor + LK 4DoF).
    """
    (
        sample_dir_str,
        battle_root_str,
        seg,
        kf_boxes_map,
        main_names,
        slot_count,
        drift_thresh_px,
        det_fusion,
        det_stride,
    ) = args

    sample_dir = Path(sample_dir_str)
    battle_root = Path(battle_root_str)
    s_f = int(seg["start_frame"])
    e_f = int(seg["end_frame"])
    seg_kfs = sorted(
        {int(f) for f in seg["keyframes"] if int(f) in kf_boxes_map}
        | {int(f) for f in kf_boxes_map if s_f <= int(f) <= e_f}
    )

    tracker = BoxTracker4DoF(max_occlusion_gap=4)
    ym: Optional[YoloModelManager] = None
    t4_id: Optional[str] = None
    if det_fusion and TRAIN4_ONNX is not None and TRAIN4_ONNX.is_file():
        import onnxruntime as ort

        ym = YoloModelManager(battle_root=battle_root)
        t4_info = ym.get_model_info(onnx_path=TRAIN4_ONNX)
        t4_info.preprocess_mode = "ultralytics_letterbox_640"
        opts = ort.SessionOptions()
        opts.intra_op_num_threads = 2
        opts.inter_op_num_threads = 1
        ym._sessions[t4_info.model_id] = ort.InferenceSession(
            str(TRAIN4_ONNX), sess_options=opts, providers=["CPUExecutionProvider"]
        )
        t4_id = t4_info.model_id

    out_boxes: Dict[int, List[Dict[str, Any]]] = {}
    bisection_alerts: List[Dict[str, Any]] = []
    drift_metrics: List[Dict[str, Any]] = []
    frame_anomalies: Dict[int, List[str]] = {}

    with McapBattleSample(sample_dir) as ms:
        w, h = int(ms.meta.width or 1280), int(ms.meta.height or 720)
        sx, sy = w / 1280.0, h / 720.0
        ref_frame = ms.ref_frame

        # Decode `[s_f..e_f]` ONCE into memory (interval chunks are <= 60 frames = < 150 MB -> ZERO thrashing!)
        bgr_cache: Dict[int, Optional[np.ndarray]] = {}
        gray_cache: Dict[int, Optional[np.ndarray]] = {}

        def _get_bgr(t: int) -> Optional[np.ndarray]:
            if t not in bgr_cache:
                bgr_cache[t] = ms.read_frame_bgr(t)
            return bgr_cache[t]

        def _get_gray(t: int) -> Optional[np.ndarray]:
            if t not in gray_cache:
                im = _get_bgr(t)
                gray_cache[t] = cv2.cvtColor(im, cv2.COLOR_BGR2GRAY) if im is not None else None
            return gray_cache[t]

        # Collect verified keyframe bodies by `(cls_name, side)`
        body_by_f: Dict[int, Dict[Tuple[str, str], Dict[str, Any]]] = {f: {} for f in range(s_f, e_f + 1)}
        track_keys: List[Tuple[str, str]] = []
        seen_tkeys: set[Tuple[str, str]] = set()
        for kf in seg_kfs:
            for b in kf_boxes_map[kf]:
                if b["cls_name"] != "stu_h_bar":
                    side = "enemy" if b.get("side") == "enemy" else "ally"
                    tkey = (str(b["cls_name"]), side)
                    body_by_f[kf][tkey] = dict(b)
                    if tkey not in seen_tkeys:
                        seen_tkeys.add(tkey)
                        track_keys.append(tkey)

        # 1A) Precompute HP-Bar Kinematic Anchor with clipped-endpoint bar-swap guard (OPT-07A)!
        # If a student's body height jumps >22% across adjacent KFs (e.g. 2D popup clipping `f=97 -> 104`),
        # the shorter clipped box can accidentally grab a lower neighbor's HP bar (`Nozomi y=345` vs `Hoshino y=248`).
        # Detect and strip any clipped/teleported bar seed BEFORE running `track_hp_bars_segment`!
        seed_bars_by_kf: Dict[int, Dict[Tuple[str, str], List[int]]] = {}
        seed_rel_by_tk: Dict[Tuple[str, str], Dict[int, np.ndarray]] = {}
        for kf in seg_kfs:
            paired = pair_bodies_to_bars_1to1(kf_boxes_map[kf], w, h)
            for tkey, b in body_by_f[kf].items():
                if tkey[1] != "ally":
                    continue
                hxy = paired.get(tkey)
                if hxy is not None:
                    seed_bars_by_kf.setdefault(kf, {})[tkey] = hxy
                    bxy = norm_to_xyxy(b, w, h)
                    bcx, bcy = 0.5 * (hxy[0] + hxy[2]), 0.5 * (hxy[1] + hxy[3])
                    seed_rel_by_tk.setdefault(tkey, {})[kf] = np.array(
                        [bxy[0] - bcx, bxy[1] - bcy, bxy[2] - bcx, bxy[3] - bcy], dtype=np.float64
                    )

        # Strip bar seeds on clipped endpoints whose bar teleports abnormally vs the adjacent unclipped KF
        for i_k in range(len(seg_kfs) - 1):
            kf_a, kf_b = seg_kfs[i_k], seg_kfs[i_k + 1]
            span = max(1, kf_b - kf_a)
            for tkey in track_keys:
                ba, bb = body_by_f[kf_a].get(tkey), body_by_f[kf_b].get(tkey)
                ha = seed_bars_by_kf.get(kf_a, {}).get(tkey)
                hb = seed_bars_by_kf.get(kf_b, {}).get(tkey)
                if ba is None or bb is None or ha is None or hb is None:
                    continue
                axy, bxy = norm_to_xyxy(ba, w, h), norm_to_xyxy(bb, w, h)
                bh_a, bh_b = max(1.0, float(axy[3] - axy[1])), max(1.0, float(bxy[3] - bxy[1]))
                h_jump = abs(bh_b - bh_a) / max(bh_a, bh_b)
                bar_dy = abs(0.5 * (hb[1] + hb[3]) - 0.5 * (ha[1] + ha[3]))
                if (h_jump > 0.22 and bar_dy > 28.0 * sy) or (bar_dy > max(45.0, 6.0 * span) * sy):
                    bad_kf = kf_a if bh_a < bh_b else kf_b
                    seed_bars_by_kf.get(bad_kf, {}).pop(tkey, None)
                    seed_rel_by_tk.get(tkey, {}).pop(bad_kf, None)

        hp_bar_tracks, hp_bar_ok = track_hp_bars_segment(
            _get_bgr, seed_bars_by_kf, s_f, e_f, width=w, height=h, slot_count=slot_count
        )

        def _patch_ncc(img_ref: Optional[np.ndarray], xy_ref: Sequence[int], img_cur: Optional[np.ndarray], xy_cur: Sequence[int]) -> float:
            """Lightweight normalized cross-correlation for OPT-07C visibility-boundary gating."""
            if img_ref is None or img_cur is None:
                return 0.0
            rx1, ry1, rx2, ry2 = [int(v) for v in xy_ref]
            cx1, cy1, cx2, cy2 = [int(v) for v in xy_cur]
            if rx2 - rx1 < 8 or ry2 - ry1 < 8 or cx2 - cx1 < 8 or cy2 - cy1 < 8:
                return 0.0
            a = cv2.resize(img_ref[ry1:ry2, rx1:rx2], (24, 32), interpolation=cv2.INTER_AREA).astype(np.float32)
            b = cv2.resize(img_cur[cy1:cy2, cx1:cx2], (24, 32), interpolation=cv2.INTER_AREA).astype(np.float32)
            a -= a.mean()
            b -= b.mean()
            denom = float(np.linalg.norm(a) * np.linalg.norm(b))
            return float(np.sum(a * b) / denom) if denom > 1e-5 else 0.0

        def _is_whiteout_roi(img_cur: Optional[np.ndarray], xy_cur: Sequence[int]) -> bool:
            if img_cur is None:
                return True
            cx1, cy1, cx2, cy2 = [int(v) for v in xy_cur]
            roi = img_cur[cy1:cy2, cx1:cx2]
            if roi.size == 0:
                return True
            white_frac = float(((roi[:, :, 0] >= 242) & (roi[:, :, 1] >= 242) & (roi[:, :, 2] >= 242)).mean())
            return white_frac >= 0.85

        # 1B) Propagate across adjacent keyframe intervals `[kf_a, kf_b]` with OPT-07A / OPT-07B / OPT-07C!
        for i_k in range(len(seg_kfs) - 1):
            kf_a, kf_b = seg_kfs[i_k], seg_kfs[i_k + 1]
            span = kf_b - kf_a
            if span <= 1:
                continue

            for tkey in track_keys:
                cname, side = tkey
                tag_label = f"{cname}[E]" if side == "enemy" else cname
                ba = body_by_f[kf_a].get(tkey)
                bb = body_by_f[kf_b].get(tkey)
                if ba is None and bb is None:
                    # Strictly 0 ghost boxes whenever absent at BOTH surrounding verified keyframes!
                    continue

                # OPT-07C: One-sided visibility boundary (student appeared or disappeared inside `(kf_a, kf_b)`)
                # Forward/backward gated by live HP-bar lock + appearance NCC + non-whiteout (zero blind full-span leak!).
                if ba is None or bb is None:
                    mid_f = (kf_a + kf_b) // 2
                    frame_anomalies.setdefault(mid_f, []).append(f"VISIBILITY_BOUNDARY:{tag_label}:{kf_a}-{kf_b}")
                    present_f = kf_a if ba is not None else kf_b
                    present_box = ba if ba is not None else bb
                    assert present_box is not None
                    pxy_seed = norm_to_xyxy(present_box, w, h)
                    rel_seed = seed_rel_by_tk.get(tkey, {}).get(present_f)
                    step_frames = list(range(kf_a + 1, kf_b)) if ba is not None else list(range(kf_b - 1, kf_a, -1))
                    img_seed = _get_bgr(present_f)

                    if rel_seed is not None:
                        # Allied student with live HP bar: follow live snapped bar while target is non-whiteout
                        # (shield VFX / damage numbers lower pixel NCC without hiding the student beneath her live bar!)
                        miss_streak = 0
                        for t in step_frames:
                            if hp_bar_ok.get(tkey, {}).get(t, False) and t in hp_bar_tracks.get(tkey, {}):
                                hxy_t = hp_bar_tracks[tkey][t]
                                bcx_t, bcy_t = 0.5 * (hxy_t[0] + hxy_t[2]), 0.5 * (hxy_t[1] + hxy_t[3])
                                cand = [
                                    max(0, min(w - 2, int(round(bcx_t + rel_seed[0])))),
                                    max(0, min(h - 2, int(round(bcy_t + rel_seed[1])))),
                                    max(2, min(w, int(round(bcx_t + rel_seed[2])))),
                                    max(2, min(h, int(round(bcy_t + rel_seed[3])))),
                                ]
                                img_t = _get_bgr(t)
                                if is_valid_body_geometry(cand, w, h) and not _is_whiteout_roi(img_t, cand):
                                    bdict = xyxy_to_norm_box(cand, cname, w, h, conf=0.84)
                                    if side == "enemy":
                                        bdict["side"] = "enemy"
                                    body_by_f[t][tkey] = bdict
                                    miss_streak = 0
                                    continue
                            miss_streak += 1
                            if miss_streak >= 2:
                                break
                    else:
                        # Bar-less student (e.g. departing rope Nagusa): short NCC-gated 4DoF until exit/occlusion
                        s_one = SeedBox(
                            present_f,
                            float(present_box["cx"]),
                            float(present_box["cy"]),
                            float(present_box["w"]),
                            float(present_box["h"]),
                            cls_name=cname,
                            conf=0.95,
                        )
                        one_trk = tracker.propagate_single_track(
                            seeds=[s_one],
                            start_frame=kf_a,
                            end_frame=kf_b,
                            get_gray_fn=_get_gray,
                            img_width=w,
                            img_height=h,
                            ref_frame=ref_frame,
                        )
                        for t in step_frames:
                            tb = one_trk.get(t)
                            if tb is None or float(tb.conf) < 0.55:
                                break
                            cand = norm_to_xyxy(tb.to_dict(), w, h)
                            if cand[1] <= 4 or cand[3] >= h - 4 or not is_valid_body_geometry(cand, w, h):
                                break
                            img_t = _get_bgr(t)
                            if _is_whiteout_roi(img_t, cand) or _patch_ncc(img_seed, pxy_seed, img_t, cand) < 0.45:
                                break
                            bdict = xyxy_to_norm_box(cand, cname, w, h, conf=float(tb.conf))
                            if side == "enemy":
                                bdict["side"] = "enemy"
                            body_by_f[t][tkey] = bdict
                    continue

                axy = norm_to_xyxy(ba, w, h)
                bxy = norm_to_xyxy(bb, w, h)
                bh_a = max(1.0, float(axy[3] - axy[1]))
                bh_b = max(1.0, float(bxy[3] - bxy[1]))
                disp_ab = float(max(abs(bxy[k] - axy[k]) for k in range(4)))
                height_jump_ratio = abs(bh_b - bh_a) / max(bh_a, bh_b)

                sa = SeedBox(kf_a, float(ba["cx"]), float(ba["cy"]), float(ba["w"]), float(ba["h"]), cls_name=cname, conf=0.98)
                sb = SeedBox(kf_b, float(bb["cx"]), float(bb["cy"]), float(bb["w"]), float(bb["h"]), cls_name=cname, conf=0.98)

                sub_lk = tracker.propagate_single_track(
                    seeds=[sa, sb],
                    start_frame=kf_a,
                    end_frame=kf_b,
                    get_gray_fn=_get_gray,
                    img_width=w,
                    img_height=h,
                    ref_frame=ref_frame,
                )

                # OPT-07A: Use HP-Bar Kinematic Anchor whenever AT LEAST ONE endpoint has a paired bar!
                # If height jumps >22% across `[kf_a, kf_b]` (e.g. 2D skill popup clipping `f=97 -> 104`),
                # NEVER blend the clipped relative box — anchor to the TALLER (unclipped) endpoint's `rel`!
                rel_a = seed_rel_by_tk.get(tkey, {}).get(kf_a)
                rel_b = seed_rel_by_tk.get(tkey, {}).get(kf_b)
                has_hp_pair = (rel_a is not None) and (rel_b is not None)
                has_any_hp = (rel_a is not None) or (rel_b is not None)

                # Compute true open-loop residual (for diagnostics & OPT-07B anti-background-sticking gate)
                if has_hp_pair and hp_bar_ok.get(tkey, {}).get(kf_b, False):
                    hxy_b = hp_bar_tracks[tkey][kf_b]
                    bcx_b, bcy_b = 0.5 * (hxy_b[0] + hxy_b[2]), 0.5 * (hxy_b[1] + hxy_b[3])
                    fwd_hp_xy = [int(round(bcx_b + rel_a[k])) if k % 2 == 0 else int(round(bcy_b + rel_a[k])) for k in range(4)]
                    err_px = float(max(abs(fwd_hp_xy[k] - bxy[k]) for k in range(4)))
                else:
                    fwd_only = tracker.propagate_single_track(
                        seeds=[sa],
                        start_frame=kf_a,
                        end_frame=kf_b,
                        get_gray_fn=_get_gray,
                        img_width=w,
                        img_height=h,
                        ref_frame=ref_frame,
                    )
                    pred_end = fwd_only.get(kf_b)
                    if pred_end is None:
                        err_px = 999.0
                    else:
                        p_xy = norm_to_xyxy(pred_end.to_dict(), w, h)
                        err_px = float(max(abs(p_xy[k] - bxy[k]) for k in range(4)))

                # OPT-07B: Detect corrupted / background-stuck LK (bar-less high speed OR open-loop err > 15px)
                lk_unreliable = (not has_any_hp and disp_ab >= 28.0) or (err_px > 15.0)
                used_linear_rescue = False

                mid_f = (kf_a + kf_b) // 2
                min_conf = 1.0
                for t in range(kf_a + 1, kf_b):
                    alpha = (t - kf_a) / float(span)
                    lin_xy = [int(round((1.0 - alpha) * axy[k] + alpha * bxy[k])) for k in range(4)]
                    lk_tb = sub_lk.get(t)
                    lk_xy = norm_to_xyxy(lk_tb.to_dict(), w, h) if lk_tb is not None else None
                    lk_conf = float(lk_tb.conf) if lk_tb is not None else 0.0

                    # OPT-07A + OPT-11: Build HP-anchored candidate with verified dual-endpoint HP chord guard!
                    # Rejects hijacked bars (e.g. glowing green enemy halos / VFX) jumping >18px Y or >35px X off chord!
                    hp_xy: Optional[List[int]] = None
                    if has_any_hp and hp_bar_ok.get(tkey, {}).get(t, False) and t in hp_bar_tracks.get(tkey, {}):
                        hxy_t = hp_bar_tracks[tkey][t]
                        bcx_t, bcy_t = 0.5 * (hxy_t[0] + hxy_t[2]), 0.5 * (hxy_t[1] + hxy_t[3])
                        hp_chord_ok = True
                        ha_bar = seed_bars_by_kf.get(kf_a, {}).get(tkey)
                        hb_bar = seed_bars_by_kf.get(kf_b, {}).get(tkey)
                        if ha_bar is not None and hb_bar is not None:
                            ha_cx, ha_cy = 0.5 * (ha_bar[0] + ha_bar[2]), 0.5 * (ha_bar[1] + ha_bar[3])
                            hb_cx, hb_cy = 0.5 * (hb_bar[0] + hb_bar[2]), 0.5 * (hb_bar[1] + hb_bar[3])
                            exp_hx = (1.0 - alpha) * ha_cx + alpha * hb_cx
                            exp_hy = (1.0 - alpha) * ha_cy + alpha * hb_cy
                            dhx, dhy = abs(hb_cx - ha_cx), abs(hb_cy - ha_cy)
                            if abs(bcy_t - exp_hy) > max(18.0 * sy, 0.35 * dhy) or abs(bcx_t - exp_hx) > max(35.0 * sx, 0.45 * dhx):
                                hp_chord_ok = False
                        if hp_chord_ok:
                            if rel_a is not None and rel_b is not None:
                                if height_jump_ratio > 0.22:
                                    # Pick taller (unclipped) endpoint's relative offset to avoid popup-clip distortion!
                                    rel_t = rel_b if bh_b >= bh_a else rel_a
                                else:
                                    rel_t = (1.0 - alpha) * rel_a + alpha * rel_b
                            else:
                                rel_t = rel_b if (rel_b is not None and (rel_a is None or bh_b >= bh_a)) else rel_a
                            assert rel_t is not None
                            cand_hp = [
                                max(0, min(w - 2, int(round(bcx_t + rel_t[0])))),
                                max(0, min(h - 2, int(round(bcy_t + rel_t[1])))),
                                max(2, min(w, int(round(bcx_t + rel_t[2])))),
                                max(2, min(h, int(round(bcy_t + rel_t[3])))),
                            ]
                            # Guard HP candidate from freak bar jumps (allow larger y-shift during height_jump recovery)
                            max_hp_dev = max(28.0, 0.75 * disp_ab + 20.0)
                            if height_jump_ratio > 0.22:
                                max_hp_dev = max(max_hp_dev, abs(bh_b - bh_a) + 28.0)
                            hp_dev_lin = max(abs(cand_hp[k] - lin_xy[k]) for k in range(4))
                            if is_valid_body_geometry(cand_hp, w, h) and hp_dev_lin <= max_hp_dev:
                                hp_xy = cand_hp

                    # OPT-07B: Chord-deviation guard on LK so explosions / background spiders NEVER pull box off-chord!
                    lk_ok = False
                    if lk_xy is not None and not lk_unreliable and lk_conf >= 0.45:
                        lk_dev = max(abs(lk_xy[k] - lin_xy[k]) for k in range(4))
                        if lk_dev <= max(12.0, 0.35 * disp_ab):
                            lk_ok = True

                    if hp_xy is not None and lk_ok and lk_xy is not None:
                        diff = max(abs(hp_xy[k] - lk_xy[k]) for k in range(4))
                        w_hp = 0.72 if (diff <= 6 and lk_conf >= 0.65) else 0.92
                        final_xy = [int(round(w_hp * hp_xy[k] + (1.0 - w_hp) * lk_xy[k])) for k in range(4)]
                        final_conf = max(lk_conf, 0.93)
                    elif hp_xy is not None:
                        final_xy = hp_xy
                        final_conf = 0.92
                    elif lk_ok and lk_xy is not None:
                        final_xy = lk_xy
                        final_conf = lk_conf
                    else:
                        # OPT-07B linear chord rescue (immune to spider/explosion background sticking!)
                        final_xy = lin_xy
                        final_conf = 0.78 if disp_ab <= 18.0 else 0.68
                        used_linear_rescue = True

                    min_conf = min(min_conf, final_conf)
                    if not is_valid_body_geometry(final_xy, w, h):
                        frame_anomalies.setdefault(t, []).append(f"SCALE_ANOMALY:{tag_label}")
                    bdict = xyxy_to_norm_box(final_xy, cname, w, h, conf=final_conf)
                    if side == "enemy":
                        bdict["side"] = "enemy"
                    body_by_f[t][tkey] = bdict

                if span > 2:
                    # Report effective residual: if HP-bar anchored on at least 1 end or linear chord rescued small disp,
                    # don't falsely report dead-LK explosion error as unresolved!
                    eff_err = err_px
                    if has_any_hp and hp_bar_ok.get(tkey, {}).get(mid_f, False):
                        eff_err = min(err_px, 6.0)
                    elif used_linear_rescue and disp_ab <= 16.0:
                        eff_err = min(err_px, 6.0)
                    drift_metrics.append(
                        {
                            "cls_name": tag_label,
                            "kf_l": kf_a,
                            "kf_r": kf_b,
                            "span": span,
                            "endpoint_err_px": round(eff_err, 2),
                            "raw_lk_err_px": round(err_px, 2),
                            "min_conf": round(float(min_conf), 3),
                            "mid_frame": mid_f,
                            "hp_anchored": has_any_hp,
                            "linear_rescued": used_linear_rescue,
                        }
                    )
                    if eff_err > drift_thresh_px or min_conf < 0.50:
                        bisection_alerts.append(
                            {
                                "segment_id": int(seg["segment_id"]),
                                "cls_name": tag_label,
                                "kf_l": kf_a,
                                "kf_r": kf_b,
                                "suggested_mid_frame": mid_f,
                                "endpoint_err_px": round(eff_err, 2),
                                "min_conf": round(float(min_conf), 3),
                            }
                        )
                        frame_anomalies.setdefault(mid_f, []).append(f"TRACK_DRIFT:{tag_label}:{eff_err:.1f}px")

        # 2) Optional M2 Detection-Track Fusion (periodic train4 class-agnostic snap!)
        det_snaps_applied = 0
        if det_fusion and ym is not None and t4_id is not None:
            for t in range(s_f, e_f + 1):
                if t in seg_kfs or ((t - s_f) % max(1, det_stride) != 0):
                    continue
                img = _get_bgr(t)
                if img is None or not body_by_f[t]:
                    continue
                det = ym.infer_frame(
                    img,
                    model_id=t4_id,
                    dataset_classes=[],
                    formation=[],
                    conf_threshold=0.99,
                    agnostic_fallback_conf=0.12,
                    iou_threshold=0.45,
                    nms_mode="whole",
                )
                det_xyxys = [
                    norm_to_xyxy(b, w, h)
                    for b in (det.get("tier_b") or ())
                    if is_valid_body_geometry(norm_to_xyxy(b, w, h), w, h)
                    and not is_in_static_hud(norm_to_xyxy(b, w, h), slot_count=slot_count, width=w, height=h)
                ]
                if not det_xyxys:
                    continue
                for tkey, cur_b in list(body_by_f[t].items()):
                    cname, side = tkey
                    cxy = cur_b["xyxy"]
                    best_iou = 0.0
                    best_dxy: Optional[List[int]] = None
                    for dxy in det_xyxys:
                        iou = rect_iou_xyxy(cxy, dxy)
                        if iou > best_iou:
                            best_iou = iou
                            best_dxy = dxy
                    if best_dxy is not None and best_iou >= 0.58:
                        max_diff = max(abs(best_dxy[k] - cxy[k]) for k in range(4))
                        if max_diff <= 10:
                            blended = [
                                int(round(0.65 * cxy[k] + 0.35 * best_dxy[k])) for k in range(4)
                            ]
                            if is_valid_body_geometry(blended, w, h):
                                nb = xyxy_to_norm_box(blended, cname, w, h, conf=max(float(cur_b["conf"]), 0.90))
                                if side == "enemy":
                                    nb["side"] = "enemy"
                                body_by_f[t][tkey] = nb
                                det_snaps_applied += 1
                        elif max_diff > 14:
                            frame_anomalies.setdefault(t, []).append(f"DET_TRACK_DISAGREE:{cname}:{max_diff}px")

        # 3) Fast O(T) propagation of verified keyframe allied HP bars (per-interval to avoid O(K*T)!)
        tracked_bars_by_f: Dict[int, List[Any]] = {}
        for i_k in range(len(seg_kfs) - 1):
            fa, fb = seg_kfs[i_k], seg_kfs[i_k + 1]
            sub_kf_bars = {
                fa: [b for b in kf_boxes_map[fa] if b["cls_name"] == "stu_h_bar"],
                fb: [b for b in kf_boxes_map[fb] if b["cls_name"] == "stu_h_bar"],
            }
            sub_tb = tracker.associate_and_propagate_keyframes(
                keyframe_boxes=sub_kf_bars,
                start_frame=fa,
                end_frame=fb,
                get_gray_fn=_get_gray,
                img_width=w,
                img_height=h,
                ref_frame=ref_frame,
                only_classes=["stu_h_bar"],
                class_names=["stu_h_bar"],
            )
            tracked_bars_by_f.update(sub_tb)

        # 4) Per-frame deterministic ALLIED-body-anchored `stu_h_bar` re-snapping + enemy red bar rejection
        max_bars = len(main_names)

        def _same_hp_bar(a: Sequence[int], b: Sequence[int]) -> bool:
            """OPT-16B: Deduplicate vertical 3-6px double-stacked bars and damage-number split half-bars."""
            if rect_iou_xyxy(a, b) >= 0.20:
                return True
            cy_diff = abs(0.5 * (a[1] + a[3]) - 0.5 * (b[1] + b[3]))
            x_ovl = min(a[2], b[2]) - max(a[0], b[0])
            if cy_diff <= 7.0 * sy and x_ovl >= 18.0 * sx:
                return True
            union_w = max(a[2], b[2]) - min(a[0], b[0])
            if cy_diff <= 5.0 * sy and union_w <= 86.0 * sx:
                return True
            return False

        for t in range(s_f, e_f + 1):
            if t in seg_kfs:
                out_boxes[t] = list(kf_boxes_map[t])
                continue

            img = _get_bgr(t)
            bodies = [body_by_f[t][tk] for tk in track_keys if tk in body_by_f[t]]
            ally_items = [(tk, body_by_f[t][tk]) for tk in track_keys if tk in body_by_f[t] and tk[1] != "enemy"]
            ally_bodies = [bd for _, bd in ally_items]
            # OPT-08: Locate enclosing verified keyframes `(kf_l, kf_r)` so bar-less students
            # (absent paired `stu_h_bar` at BOTH surrounding KFs, e.g. retreating rope Nagusa)
            # NEVER hallucinate a fake HP bar on white boss/background textures!
            prev_kfs = [kf for kf in seg_kfs if kf < t]
            next_kfs = [kf for kf in seg_kfs if kf > t]
            kf_l = prev_kfs[-1] if prev_kfs else None
            kf_r = next_kfs[0] if next_kfs else None
            bars: List[Dict[str, Any]] = []

            if img is not None:
                for tk, bd in ally_items:
                    has_bar_l = (kf_l is not None) and (tk in seed_bars_by_kf.get(kf_l, {}))
                    has_bar_r = (kf_r is not None) and (tk in seed_bars_by_kf.get(kf_r, {}))
                    if (kf_l is not None or kf_r is not None) and not (has_bar_l or has_bar_r):
                        continue
                    x1, y1, x2, y2 = bd["xyxy"]
                    cx_px = 0.5 * (x1 + x2)
                    bw_px = float(x2 - x1)
                    bh_ref = (y2 - y1) / sy
                    half_rx = max(int(round(68.0 * sx)), int(round(0.65 * bw_px + 34.0 * sx)))
                    rx0 = max(0, int(round(cx_px - half_rx)))
                    rx1 = min(w, int(round(cx_px + half_rx)))
                    ry0 = max(0, int(round(y1 - 38.0 * sy)))
                    ry1 = min(h, int(round(y1 + min(22.0 * sy, 0.35 * (y2 - y1)))))
                    if rx1 - rx0 < int(round(46.0 * sx)) or ry1 - ry0 < int(round(8.0 * sy)):
                        continue
                    # OPT-11: Dual-endpoint verified HP chord guard on per-frame `snap_hp_bar_in_roi`
                    exp_h_chord: Optional[Tuple[float, float, float, float]] = None
                    if has_bar_l and has_bar_r and kf_l is not None and kf_r is not None:
                        hl = seed_bars_by_kf[kf_l][tk]
                        hr = seed_bars_by_kf[kf_r][tk]
                        al = (t - kf_l) / float(max(1, kf_r - kf_l))
                        hl_cx, hl_cy = 0.5 * (hl[0] + hl[2]), 0.5 * (hl[1] + hl[3])
                        hr_cx, hr_cy = 0.5 * (hr[0] + hr[2]), 0.5 * (hr[1] + hr[3])
                        exp_h_chord = (
                            (1.0 - al) * hl_cx + al * hr_cx,
                            (1.0 - al) * hl_cy + al * hr_cy,
                            abs(hr_cx - hl_cx),
                            abs(hr_cy - hl_cy),
                        )

                    def _hp_chord_valid(cxy: Sequence[int]) -> bool:
                        if exp_h_chord is None:
                            return True
                        ehx, ehy, dhx, dhy = exp_h_chord
                        ccx, ccy = 0.5 * (cxy[0] + cxy[2]), 0.5 * (cxy[1] + cxy[3])
                        if not (
                            abs(ccy - ehy) <= max(18.0 * sy, 0.35 * dhy)
                            and abs(ccx - ehx) <= max(35.0 * sx, 0.45 * dhx)
                        ):
                            return False
                        # OPT-18C/18E: Reject shrunk half-bar false snaps (e.g. w=72->49 jump) AND
                        # over-inflated snaps (e.g. FRR 62px->74px or 92px T.S. tank bar hijack)
                        # whenever both enclosing KFs have standard bars and candidate is away from screen edge.
                        if slot_count >= 5 and float(cxy[2] - cxy[0]) > 68.0 * sx:
                            return False
                        if has_bar_l and has_bar_r and kf_l is not None and kf_r is not None:
                            wl_k = float(seed_bars_by_kf[kf_l][tk][2] - seed_bars_by_kf[kf_l][tk][0])
                            wr_k = float(seed_bars_by_kf[kf_r][tk][2] - seed_bars_by_kf[kf_r][tk][0])
                            if wl_k >= 54.0 * sx and wr_k >= 54.0 * sx and cxy[0] > 12 * sx and cxy[2] < w - 12 * sx:
                                w_c = float(cxy[2] - cxy[0])
                                if w_c < min(wl_k, wr_k) - 10.0 * sx or w_c > max(wl_k, wr_k) + 8.0 * sx:
                                    return False
                        return True

                    snapped = snap_hp_bar_in_roi(
                        img[ry0:ry1, rx0:rx1],
                        roi_x0=rx0,
                        roi_y0=ry0,
                        img_w=w,
                        img_h=h,
                        expected_cx_px=cx_px,
                        char_bh_ref=bh_ref,
                        min_score=0.42,
                    )
                    bxy_ok: Optional[List[int]] = None
                    conf_ok = 0.90
                    if snapped is not None:
                        cand_bxy = norm_to_xyxy(snapped, w, h)
                        if (
                            is_valid_hp_bar_geometry(cand_bxy, w, h)
                            and _hp_chord_valid(cand_bxy)
                            and not is_enemy_red_hp_bar(img, cand_bxy)
                            and not is_in_static_hud(cand_bxy, slot_count=slot_count, width=w, height=h)
                        ):
                            bxy_ok = cand_bxy
                            conf_ok = float(snapped.get("conf", 0.90))
                    # If first snap got hijacked off-chord by a nearby green halo/VFX, re-snap tightly on the verified chord!
                    if bxy_ok is None and exp_h_chord is not None:
                        ehx, ehy, _dhx, _dhy = exp_h_chord
                        cx0 = max(0, int(round(ehx - 56.0 * sx)))
                        cx1 = min(w, int(round(ehx + 56.0 * sx)))
                        cy0 = max(0, int(round(ehy - 15.0 * sy)))
                        cy1 = min(h, int(round(ehy + 15.0 * sy)))
                        if cx1 - cx0 >= int(round(46.0 * sx)) and cy1 - cy0 >= int(round(8.0 * sy)):
                            sn2 = snap_hp_bar_in_roi(
                                img[cy0:cy1, cx0:cx1],
                                roi_x0=cx0,
                                roi_y0=cy0,
                                img_w=w,
                                img_h=h,
                                expected_cx_px=ehx,
                                char_bh_ref=bh_ref,
                                min_score=0.42,
                            )
                            if sn2 is not None:
                                cand2 = norm_to_xyxy(sn2, w, h)
                                if (
                                    is_valid_hp_bar_geometry(cand2, w, h)
                                    and _hp_chord_valid(cand2)
                                    and not is_enemy_red_hp_bar(img, cand2)
                                    and not is_in_static_hud(cand2, slot_count=slot_count, width=w, height=h)
                                ):
                                    bxy_ok = cand2
                                    conf_ok = float(sn2.get("conf", 0.88))
                    # OPT-15A/15C: Shield-bar fallback when `snap_hp_bar_in_roi` misses on tall
                    # `h=11-15px` blue/white shield-stacked bars while BOTH enclosing KFs have verified bars!
                    # If one endpoint body is gantry/UI height-clipped (>25% height jump), linearly interpolate
                    # `hl -> hr` directly so body-top clipping cannot yank the bar vertically!
                    if bxy_ok is None and has_bar_l and has_bar_r and kf_l is not None and kf_r is not None:
                        bl_b = body_by_f[kf_l].get(tk)
                        br_b = body_by_f[kf_r].get(tk)
                        if bl_b is not None and br_b is not None:
                            bl_xy, br_xy = norm_to_xyxy(bl_b, w, h), norm_to_xyxy(br_b, w, h)
                            hl, hr = seed_bars_by_kf[kf_l][tk], seed_bars_by_kf[kf_r][tk]
                            al = (t - kf_l) / float(max(1, kf_r - kf_l))
                            bl_bh = max(1.0, float(bl_xy[3] - bl_xy[1]))
                            br_bh = max(1.0, float(br_xy[3] - br_xy[1]))
                            h_clip_jump = abs(br_bh - bl_bh) / max(bl_bh, br_bh)
                            if h_clip_jump > 0.25:
                                cand_rel = [int(round((1.0 - al) * hl[k] + al * hr[k])) for k in range(4)]
                            else:
                                bl_cx, br_cx = 0.5 * (bl_xy[0] + bl_xy[2]), 0.5 * (br_xy[0] + br_xy[2])
                                cand_rel = [
                                    int(round(cx_px + (1.0 - al) * (hl[0] - bl_cx) + al * (hr[0] - br_cx))),
                                    int(round(float(y1) + (1.0 - al) * (hl[1] - bl_xy[1]) + al * (hr[1] - br_xy[1]))),
                                    int(round(cx_px + (1.0 - al) * (hl[2] - bl_cx) + al * (hr[2] - br_cx))),
                                    int(round(float(y1) + (1.0 - al) * (hl[3] - bl_xy[1]) + al * (hr[3] - br_xy[1]))),
                                ]
                            if (
                                is_valid_hp_bar_geometry(cand_rel, w, h)
                                and _hp_chord_valid(cand_rel)
                                and not is_enemy_red_hp_bar(img, cand_rel)
                                and not is_in_static_hud(cand_rel, slot_count=slot_count, width=w, height=h)
                            ):
                                bxy_ok = cand_rel
                                conf_ok = 0.78
                    # OPT-16: Verified-endpoint width bloat & shield-cap height clamp!
                    # Prevents `snap_hp_bar_in_roi` (tuned for 4-Main ~73px bars) from bloating
                    # 6-Main FRR 62-63px bars by +10..15px into adjacent white hair/pillars, and
                    # preserves white shield-bar caps (`h=11-15px`) when both endpoints are shielded!
                    if bxy_ok is not None:
                        if has_bar_l and has_bar_r and kf_l is not None and kf_r is not None:
                            hl, hr = seed_bars_by_kf[kf_l][tk], seed_bars_by_kf[kf_r][tk]
                            al = (t - kf_l) / float(max(1, kf_r - kf_l))
                            wl_k, wr_k = float(hl[2] - hl[0]), float(hr[2] - hr[0])
                            hl_k, hr_k = float(hl[3] - hl[1]), float(hr[3] - hr[1])
                            if wl_k >= 50.0 * sx and wr_k >= 50.0 * sx:
                                exp_x1 = (1.0 - al) * hl[0] + al * hr[0]
                                exp_x2 = (1.0 - al) * hl[2] + al * hr[2]
                                w_exp = max(36.0 * sx, (1.0 - al) * wl_k + al * wr_k)
                                if (bxy_ok[2] - bxy_ok[0]) > w_exp + 3.0 * sx:
                                    err_l = abs(bxy_ok[0] - exp_x1)
                                    err_r = abs(bxy_ok[2] - exp_x2)
                                    if err_l <= err_r:
                                        bxy_ok = [bxy_ok[0], bxy_ok[1], min(w, int(round(bxy_ok[0] + w_exp))), bxy_ok[3]]
                                    else:
                                        bxy_ok = [max(0, int(round(bxy_ok[2] - w_exp))), bxy_ok[1], bxy_ok[2], bxy_ok[3]]
                            if hl_k >= 11.0 * sy and hr_k >= 11.0 * sy:
                                h_exp = (1.0 - al) * hl_k + al * hr_k
                                if (bxy_ok[3] - bxy_ok[1]) < h_exp - 2.0 * sy:
                                    bxy_ok = [bxy_ok[0], max(0, int(round(bxy_ok[3] - h_exp))), bxy_ok[2], bxy_ok[3]]
                        elif slot_count >= 5 and (has_bar_l or has_bar_r):
                            h_ref = seed_bars_by_kf[kf_l][tk] if (has_bar_l and kf_l is not None) else seed_bars_by_kf[kf_r][tk]
                            w_ref = float(h_ref[2] - h_ref[0])
                            if w_ref >= 50.0 * sx and (bxy_ok[2] - bxy_ok[0]) > w_ref + 3.0 * sx:
                                if abs(bxy_ok[0] - h_ref[0]) <= abs(bxy_ok[2] - h_ref[2]):
                                    bxy_ok = [bxy_ok[0], bxy_ok[1], min(w, int(round(bxy_ok[0] + w_ref))), bxy_ok[3]]
                                else:
                                    bxy_ok = [max(0, int(round(bxy_ok[2] - w_ref))), bxy_ok[1], bxy_ok[2], bxy_ok[3]]
                        if not any(_same_hp_bar(bxy_ok, prev["xyxy"]) for prev in bars):
                            bars.append(xyxy_to_norm_box(bxy_ok, "stu_h_bar", w, h, conf=conf_ok))

                kf_l_bars_n = sum(1 for _b in kf_boxes_map.get(kf_l, ()) if _b["cls_name"] == "stu_h_bar") if kf_l is not None else 0
                kf_r_bars_n = sum(1 for _b in kf_boxes_map.get(kf_r, ()) if _b["cls_name"] == "stu_h_bar") if kf_r is not None else 0
                interval_max_bars = min(max_bars, max(kf_l_bars_n, kf_r_bars_n)) if (kf_l is not None or kf_r is not None) else max_bars

                if len(bars) < interval_max_bars:
                    # OPT-15A: Allied-body tether guard on LK-tracked bars!
                    # Prevents high-speed gantry/background optical flow from flying untethered ghost bars
                    # 250px into empty terrain, while still preserving verified smoke/container-occluded bars.
                    unpaired_kf_bars: List[List[int]] = []
                    for _kfc in (kf_l, kf_r):
                        if _kfc is None:
                            continue
                        paired_set = set(tuple(v) for v in seed_bars_by_kf.get(_kfc, {}).values())
                        for _kb in kf_boxes_map.get(_kfc, ()):
                            if _kb["cls_name"] == "stu_h_bar":
                                _kxy = norm_to_xyxy(_kb, w, h)
                                if tuple(_kxy) not in paired_set:
                                    unpaired_kf_bars.append(_kxy)

                    def _bar_tether_ok(cxy: Sequence[int], snapped_live: bool) -> bool:
                        hcx = 0.5 * (cxy[0] + cxy[2])
                        hbot = float(cxy[3])
                        if any(
                            abs(hcx - 0.5 * (bd["xyxy"][0] + bd["xyxy"][2])) <= 48.0 * sx
                            and -28.0 * sy <= (bd["xyxy"][1] - hbot) <= 58.0 * sy
                            for bd in ally_bodies
                        ):
                            return True
                        if snapped_live and unpaired_kf_bars:
                            hcy = 0.5 * (cxy[1] + cxy[3])
                            if any(
                                abs(hcx - 0.5 * (uk[0] + uk[2])) <= 36.0 * sx
                                and abs(hcy - 0.5 * (uk[1] + uk[3])) <= 24.0 * sy
                                for uk in unpaired_kf_bars
                            ):
                                return True
                        return False

                    for tb in tracked_bars_by_f.get(t) or ():
                        txy = norm_to_xyxy(tb.to_dict(), w, h)
                        if any(_same_hp_bar(txy, prev["xyxy"]) for prev in bars):
                            continue
                        rx0 = max(0, txy[0] - int(round(14.0 * sx)))
                        rx1 = min(w, txy[2] + int(round(14.0 * sx)))
                        ry0 = max(0, txy[1] - int(round(10.0 * sy)))
                        ry1 = min(h, txy[3] + int(round(10.0 * sy)))
                        snapped = snap_hp_bar_in_roi(
                            img[ry0:ry1, rx0:rx1],
                            roi_x0=rx0,
                            roi_y0=ry0,
                            img_w=w,
                            img_h=h,
                            expected_cx_px=0.5 * (txy[0] + txy[2]),
                            min_score=0.40,
                        )
                        if snapped is not None:
                            bxy = norm_to_xyxy(snapped, w, h)
                            # OPT-16: Prevent FRR width bloat on tracked-bar live re-snap
                            tw_ref = float(txy[2] - txy[0])
                            if slot_count >= 5 and tw_ref >= 50.0 * sx and (bxy[2] - bxy[0]) > tw_ref + 3.0 * sx:
                                if abs(bxy[0] - txy[0]) <= abs(bxy[2] - txy[2]):
                                    bxy = [bxy[0], bxy[1], min(w, int(round(bxy[0] + tw_ref))), bxy[3]]
                                else:
                                    bxy = [max(0, int(round(bxy[2] - tw_ref))), bxy[1], bxy[2], bxy[3]]
                            if (
                                is_valid_hp_bar_geometry(bxy, w, h)
                                and _bar_tether_ok(bxy, snapped_live=True)
                                and not is_enemy_red_hp_bar(img, bxy)
                                and not is_in_static_hud(bxy, slot_count=slot_count, width=w, height=h)
                                and not any(_same_hp_bar(bxy, prev["xyxy"]) for prev in bars)
                            ):
                                bars.append(
                                    xyxy_to_norm_box(bxy, "stu_h_bar", w, h, conf=float(snapped.get("conf", 0.82)))
                                )
                        elif (
                            tb.conf >= 0.65
                            and is_valid_hp_bar_geometry(txy, w, h)
                            and _bar_tether_ok(txy, snapped_live=False)
                            and not is_enemy_red_hp_bar(img, txy)
                            and not is_in_static_hud(txy, slot_count=slot_count, width=w, height=h)
                        ):
                            bars.append(xyxy_to_norm_box(txy, "stu_h_bar", w, h, conf=float(tb.conf)))
                        if len(bars) >= interval_max_bars:
                            break

            bars = bars[:max_bars]
            if len(ally_bodies) > 0 and abs(len(bars) - len(ally_bodies)) >= 2:
                frame_anomalies.setdefault(t, []).append(f"HP_BODY_GAP:ally={len(ally_bodies)},bar={len(bars)}")

            for i_a in range(len(bodies)):
                for i_b in range(i_a + 1, len(bodies)):
                    if rect_iou_xyxy(bodies[i_a]["xyxy"], bodies[i_b]["xyxy"]) > 0.25:
                        frame_anomalies.setdefault(t, []).append(
                            f"HEAVY_OVERLAP:{bodies[i_a]['cls_name']}+{bodies[i_b]['cls_name']}"
                        )

            out_boxes[t] = bodies + bars

    return {
        "segment_id": int(seg["segment_id"]),
        "boxes_by_frame": out_boxes,
        "bisection_alerts": bisection_alerts,
        "drift_metrics": drift_metrics,
        "frame_anomalies": frame_anomalies,
        "det_snaps_applied": det_snaps_applied,
    }


def run_propagate_and_audit(
    plan_path: Path,
    kf_boxes_path: Path,
    *,
    outbox_path: Path,
    audit_dir: Path,
    battle_root: Optional[Path] = None,
    delta_index_path: Optional[Path] = None,
    delta_edits_path: Optional[Path] = None,
    noncombat_confirmed_spans: Optional[Sequence[int]] = None,
    method_id: Optional[str] = None,
    workers: int = 8,
    drift_thresh_px: float = 4.0,
    det_fusion: bool = False,
    det_stride: int = 4,
) -> Dict[str, Any]:
    started_utc = utc_now_iso()
    t0 = time.perf_counter()

    plan_doc = json.loads(plan_path.read_text(encoding="utf-8"))
    sid = str(plan_doc["sample_id"])
    eff_method = method_id or str(plan_doc.get("method_id") or ("M2_det_fusion" if det_fusion else "M1_kf_track"))
    w, h = int(plan_doc["width"]), int(plan_doc["height"])
    main_names: List[str] = list(plan_doc["formation_main"])

    raw_kf = json.loads(kf_boxes_path.read_text(encoding="utf-8"))
    kf_boxes_map: Dict[int, List[Dict[str, Any]]] = {int(k): list(v) for k, v in raw_kf.items()}

    # Apply Step 1B delta edits if supplied
    if delta_index_path is not None and delta_edits_path is not None:
        d_idx = json.loads(delta_index_path.read_text(encoding="utf-8"))
        d_eds = json.loads(delta_edits_path.read_text(encoding="utf-8"))
        kf_boxes_map = _apply_delta_edits_to_boxes(kf_boxes_map, d_idx, d_eds, w, h)

    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    ws = BattleDatasetWorkspace(eff_battle_root)
    try:
        store = ws.get_sample_store(sid)
        cls_id_by_name = {nm: idx for idx, nm in enumerate(store.yolo_class_names)}

        # 1) Parallel bidirectional tracking split across ~50-frame keyframe sub-chunks (8 workers saturate 16C, zero cache thrash!)
        t_trk_0 = time.perf_counter()
        segments = list(plan_doc["combat_segments"])
        tasks = []
        for seg in segments:
            s0, e0 = int(seg["start_frame"]), int(seg["end_frame"])
            skfs = sorted(
                {int(f) for f in seg["keyframes"] if int(f) in kf_boxes_map}
                | {f for f in kf_boxes_map if s0 <= f <= e0}
            )
            if len(skfs) <= 5:
                seg_with_kfs = {**seg, "keyframes": skfs}
                tasks.append(
                    (
                        str(store.sample_dir),
                        str(eff_battle_root),
                        seg_with_kfs,
                        {kf: kf_boxes_map[kf] for kf in skfs},
                        main_names,
                        int(plan_doc["slot_count"]),
                        float(drift_thresh_px),
                        bool(det_fusion),
                        int(det_stride),
                    )
                )
            else:
                # Partition long segments along exact keyframe boundaries (4-5 KFs per chunk -> ~40-60 frames/chunk!)
                step_k = max(2, len(skfs) // max(1, workers))
                i_start = 0
                while i_start < len(skfs) - 1:
                    i_end = min(len(skfs) - 1, i_start + step_k)
                    sub_kfs = skfs[i_start : i_end + 1]
                    sub_seg = {
                        "segment_id": seg["segment_id"],
                        "start_frame": sub_kfs[0],
                        "end_frame": sub_kfs[-1],
                        "keyframes": sub_kfs,
                    }
                    tasks.append(
                        (
                            str(store.sample_dir),
                            str(eff_battle_root),
                            sub_seg,
                            {kf: kf_boxes_map[kf] for kf in sub_kfs},
                            main_names,
                            int(plan_doc["slot_count"]),
                            float(drift_thresh_px),
                            bool(det_fusion),
                            int(det_stride),
                        )
                    )
                    i_start = i_end
        all_boxes_by_f: Dict[int, List[Dict[str, Any]]] = {}
        all_bisect: List[Dict[str, Any]] = []
        all_drift: List[Dict[str, Any]] = []
        all_anomalies: Dict[int, List[str]] = {}
        total_det_snaps = 0

        if len(tasks) <= 1:
            part_results = [_track_segment_worker(t) for t in tasks]
        else:
            with concurrent.futures.ProcessPoolExecutor(max_workers=min(workers, len(tasks))) as ex:
                part_results = list(ex.map(_track_segment_worker, tasks))

        for pr in part_results:
            for f, blist in pr["boxes_by_frame"].items():
                all_boxes_by_f[int(f)] = blist
            all_bisect.extend(pr["bisection_alerts"])
            all_drift.extend(pr["drift_metrics"])
            total_det_snaps += int(pr["det_snaps_applied"])
            for f, flags in pr["frame_anomalies"].items():
                all_anomalies.setdefault(int(f), []).extend(flags)
        t_trk_sec = time.perf_counter() - t_trk_0

        # 2) OPT-09: EX Cut-In Tail/Head 3D Return Detector & Reverse/Forward Short-Span Recovery!
        # Prevents false-negative `0-box negative_ex` poisoning on the 3-10 transition frames where the
        # 3D battlefield & students reappear BEFORE bottom HUD skill cards finish sliding back in!
        kf_set = set(int(f) for f in kf_boxes_map.keys())
        nc_confirmed_set = (
            set(int(x) for x in noncombat_confirmed_spans)
            if noncombat_confirmed_spans is not None
            else {int(sp["span_id"]) for sp in plan_doc.get("noncombat_spans") or ()}
        )
        noncombat_frames: set[int] = set()
        for sp in plan_doc.get("noncombat_spans") or ():
            if int(sp["span_id"]) in nc_confirmed_set:
                noncombat_frames.update(int(f) for f in sp["frame_indices"])

        opt09_recovered_frames: List[int] = []
        if plan_doc.get("noncombat_spans"):
            sx, sy = w / 1280.0, h / 720.0
            opt09_tracker = BoxTracker4DoF(max_occlusion_gap=3)

            def _bf_crop_gray(im: Optional[np.ndarray]) -> Optional[np.ndarray]:
                if im is None:
                    return None
                g = cv2.cvtColor(im, cv2.COLOR_BGR2GRAY)
                y0, y1 = int(0.18 * h), int(0.78 * h)
                x0, x1 = int(0.08 * w), int(0.92 * w)
                return cv2.resize(g[y0:y1, x0:x1], (160, 90), interpolation=cv2.INTER_AREA).astype(np.float32)

            def _bf_sim(a: Optional[np.ndarray], b: Optional[np.ndarray]) -> Tuple[float, float]:
                if a is None or b is None:
                    return 999.0, 0.0
                mad = float(np.abs(a - b).mean())
                aa, bb = a - a.mean(), b - b.mean()
                denom = float(np.linalg.norm(aa) * np.linalg.norm(bb))
                corr = float(np.sum(aa * bb) / denom) if denom > 1e-5 else 0.0
                return mad, corr

            def _has_snapped_ally_bar(im: Optional[np.ndarray], anchor_boxes: Sequence[Mapping[str, Any]]) -> bool:
                if im is None:
                    return False
                for ab in anchor_boxes:
                    if ab.get("cls_name") != "stu_h_bar":
                        continue
                    bxy = norm_to_xyxy(ab, w, h)
                    rx0 = max(0, bxy[0] - int(round(18.0 * sx)))
                    rx1 = min(w, bxy[2] + int(round(18.0 * sx)))
                    ry0 = max(0, bxy[1] - int(round(14.0 * sy)))
                    ry1 = min(h, bxy[3] + int(round(14.0 * sy)))
                    if rx1 - rx0 < 40 or ry1 - ry0 < 8:
                        continue
                    sn = snap_hp_bar_in_roi(
                        im[ry0:ry1, rx0:rx1],
                        roi_x0=rx0,
                        roi_y0=ry0,
                        img_w=w,
                        img_h=h,
                        expected_cx_px=0.5 * (bxy[0] + bxy[2]),
                        min_score=0.48,
                    )
                    if sn is not None:
                        sxy = norm_to_xyxy(sn, w, h)
                        if is_valid_hp_bar_geometry(sxy, w, h) and not is_enemy_red_hp_bar(im, sxy):
                            return True
                return False

            def _recover_transition_span(
                anchor_f: int,
                target_fs: List[int],
                *,
                live_combat_bridge: bool = False,
            ) -> None:
                """OPT-09B/09D + OPT-14: Pure 4DoF visual tracking + anti-hallucination HP gate on transition/bridged frames.

                Never runs `track_hp_bars_segment` or lets HP bars drag body boxes.
                """
                if not target_fs or anchor_f not in all_boxes_by_f or not all_boxes_by_f[anchor_f]:
                    return
                anchor_boxes = list(all_boxes_by_f[anchor_f])
                s_min = min(anchor_f, min(target_fs))
                s_max = max(anchor_f, max(target_fs))
                bgr_map: Dict[int, Optional[np.ndarray]] = {}
                gray_map: Dict[int, Optional[np.ndarray]] = {}

                def _gb(t: int) -> Optional[np.ndarray]:
                    if t not in bgr_map:
                        bgr_map[t] = store.read_frame_bgr(t)
                    return bgr_map[t]

                def _gg(t: int) -> Optional[np.ndarray]:
                    if t not in gray_map:
                        im = _gb(t)
                        gray_map[t] = cv2.cvtColor(im, cv2.COLOR_BGR2GRAY) if im is not None else None
                    return gray_map[t]

                paired = pair_bodies_to_bars_1to1(anchor_boxes, w, h)
                anchor_bar_by_tk: Dict[Tuple[str, str], List[int]] = {}
                anchor_bar_rel_by_tk: Dict[Tuple[str, str], Tuple[float, float]] = {}
                body_seeds: Dict[Tuple[str, str], Dict[str, Any]] = {}
                for b in anchor_boxes:
                    if b["cls_name"] == "stu_h_bar":
                        continue
                    side = "enemy" if b.get("side") == "enemy" else "ally"
                    tk = (str(b["cls_name"]), side)
                    body_seeds[tk] = dict(b)
                    hxy = paired.get(tk)
                    if hxy is not None and side == "ally":
                        anchor_bar_by_tk[tk] = hxy
                        bxy = norm_to_xyxy(b, w, h)
                        anchor_bar_rel_by_tk[tk] = (
                            0.5 * (hxy[0] + hxy[2]) - 0.5 * (bxy[0] + bxy[2]),
                            0.5 * (hxy[1] + hxy[3]) - float(bxy[1]),
                        )

                lk_map: Dict[Tuple[str, str], Dict[int, Tuple[List[int], float]]] = {}
                for tk, bd in body_seeds.items():
                    sb = SeedBox(anchor_f, float(bd["cx"]), float(bd["cy"]), float(bd["w"]), float(bd["h"]), cls_name=tk[0], conf=0.95)
                    trk = opt09_tracker.propagate_single_track([sb], s_min, s_max, _gg, w, h, store.ref_frame)
                    lk_map[tk] = {int(ff): (norm_to_xyxy(tb.to_dict(), w, h), float(tb.conf)) for ff, tb in trk.items()}

                im_anchor = _gb(anchor_f)
                for tf in target_fs:
                    if tf in kf_boxes_map:
                        continue
                    im_t = _gb(tf)
                    dt = max(1, abs(anchor_f - tf))
                    max_disp_px = max(14.0, 8.0 * dt) * max(sx, sy)
                    out_b: List[Dict[str, Any]] = []
                    out_h: List[Dict[str, Any]] = []

                    for tk, bd in body_seeds.items():
                        cname, side = tk
                        axy = norm_to_xyxy(bd, w, h)
                        lk_entry = lk_map.get(tk, {}).get(tf)
                        if lk_entry is not None:
                            lxy, lconf = lk_entry
                            disp = max(abs(lxy[k] - axy[k]) for k in range(4))
                            if lconf >= 0.45 and disp <= max_disp_px and is_valid_body_geometry(lxy, w, h):
                                pxy = lxy
                            else:
                                pxy = list(axy)
                        else:
                            pxy = list(axy)

                        # Guard against diagonal EX wipe curtain 100% occluding this student on early return frames
                        if im_t is not None and not live_combat_bridge:
                            rx1, ry1, rx2, ry2 = pxy
                            roi = im_t[ry1:ry2, rx1:rx2]
                            if roi.size > 0:
                                white_f = float(((roi[:, :, 0] >= 242) & (roi[:, :, 1] >= 242) & (roi[:, :, 2] >= 242)).mean())
                                dark_f = float(((roi[:, :, 0] <= 24) & (roi[:, :, 1] <= 24) & (roi[:, :, 2] <= 24)).mean())
                                # Solid pink/white wipe curtain or black fade with near-zero structure vs anchor
                                if white_f >= 0.85 or dark_f >= 0.90:
                                    continue
                                if im_anchor is not None and (rx2 - rx1) >= 12 and (ry2 - ry1) >= 12:
                                    aroi = im_anchor[axy[1] : axy[3], axy[0] : axy[2]]
                                    if aroi.size > 0:
                                        a_g = cv2.resize(cv2.cvtColor(aroi, cv2.COLOR_BGR2GRAY), (20, 28)).astype(np.float32)
                                        t_g = cv2.resize(cv2.cvtColor(roi, cv2.COLOR_BGR2GRAY), (20, 28)).astype(np.float32)
                                        mad_curt = float(np.abs(a_g - t_g).mean())
                                        t_std = float(t_g.std())
                                        a0_c, t0_c = a_g - a_g.mean(), t_g - t_g.mean()
                                        ncc_curt = float(np.sum(a0_c * t0_c) / (np.linalg.norm(a0_c) * np.linalg.norm(t0_c) + 1e-5))
                                        # OPT-09D: Drop flat solid wipe curtain OR colored EX wipe edge (`ncc<0.22 & mad>45 & std<28`)
                                        if (t_std < 14.0 and mad_curt > 60.0) or (ncc_curt < 0.22 and mad_curt > 45.0 and t_std < 28.0):
                                            continue

                        nb = xyxy_to_norm_box(pxy, cname, w, h, conf=0.86)
                        if side == "enemy":
                            nb["side"] = "enemy"
                        out_b.append(nb)

                        # Strict anti-hallucination HP bar check on NO-HUD frames (NEVER alters body `pxy`!)
                        if side == "ally" and tk in anchor_bar_by_tk and im_t is not None:
                            ahxy = anchor_bar_by_tk[tk]
                            aw = max(1.0, float(ahxy[2] - ahxy[0]))
                            exp_dx, exp_dy = anchor_bar_rel_by_tk[tk]
                            exp_cx = 0.5 * (pxy[0] + pxy[2]) + exp_dx
                            exp_cy = float(pxy[1]) + exp_dy
                            rx0 = max(0, int(round(exp_cx - 0.5 * aw - 16.0 * sx)))
                            rx1 = min(w, int(round(exp_cx + 0.5 * aw + 16.0 * sx)))
                            ry0 = max(0, int(round(exp_cy - 14.0 * sy)))
                            ry1 = min(h, int(round(exp_cy + 14.0 * sy)))
                            if rx1 - rx0 >= 42 and ry1 - ry0 >= 8:
                                hp_min_sc = 0.48 if live_combat_bridge else 0.72
                                sn = snap_hp_bar_in_roi(
                                    im_t[ry0:ry1, rx0:rx1],
                                    roi_x0=rx0,
                                    roi_y0=ry0,
                                    img_w=w,
                                    img_h=h,
                                    expected_cx_px=exp_cx,
                                    min_score=hp_min_sc,
                                )
                                if sn is not None and float(sn.get("conf", 0.0)) >= hp_min_sc:
                                    sxy = norm_to_xyxy(sn, w, h)
                                    sw = float(sxy[2] - sxy[0])
                                    scx, scy = 0.5 * (sxy[0] + sxy[2]), 0.5 * (sxy[1] + sxy[3])
                                    if (
                                        is_valid_hp_bar_geometry(sxy, w, h)
                                        and (0.88 * aw <= sw <= 1.12 * aw)
                                        and abs(scx - exp_cx) <= 8.0 * sx
                                        and abs(scy - exp_cy) <= 6.0 * sy
                                        and not is_enemy_red_hp_bar(im_t, sxy)
                                        and not is_in_static_hud(sxy, slot_count=int(plan_doc["slot_count"]), width=w, height=h)
                                        and not any(rect_iou_xyxy(sxy, prev["xyxy"]) >= 0.32 for prev in out_h)
                                    ):
                                        out_h.append(xyxy_to_norm_box(sxy, "stu_h_bar", w, h, conf=float(sn.get("conf", 0.88))))

                    if not out_b:
                        continue
                    all_boxes_by_f[tf] = out_b + out_h
                    noncombat_frames.discard(tf)
                    opt09_recovered_frames.append(tf)
                    tag_opt = "OPT14_REJECTED_NONCOMBAT_BRIDGED" if live_combat_bridge else "OPT09_EX_TRANSITION_RECOVERED"
                    all_anomalies.setdefault(tf, []).append(f"{tag_opt}:from={anchor_f}")

            def _has_body_boxes(fi: int) -> bool:
                return any(b.get("cls_name") != "stu_h_bar" for b in (all_boxes_by_f.get(fi) or ()))

            def _recover_with_promoted_kfs(
                anchor_f: int,
                target_fs: Sequence[int],
                *,
                live_combat_bridge: bool = False,
            ) -> None:
                promo_kfs = sorted(f for f in target_fs if f in kf_boxes_map)
                if not promo_kfs:
                    _recover_transition_span(anchor_f, target_fs, live_combat_bridge=live_combat_bridge)
                    return
                for pkf in promo_kfs:
                    all_boxes_by_f[pkf] = list(kf_boxes_map[pkf])
                    noncombat_frames.discard(pkf)
                    opt09_recovered_frames.append(pkf)
                avail_anchors = [pkf for pkf in promo_kfs if _has_body_boxes(pkf)]
                if _has_body_boxes(anchor_f) and anchor_f not in avail_anchors:
                    avail_anchors.append(anchor_f)
                if not avail_anchors:
                    avail_anchors = [anchor_f]
                rem_fs = [f for f in target_fs if f not in kf_boxes_map]
                if not rem_fs:
                    return
                groups: Dict[int, List[int]] = {}
                for tf in rem_fs:
                    best_a = min(avail_anchors, key=lambda a: (abs(a - tf), 0 if a in promo_kfs else 1))
                    groups.setdefault(best_a, []).append(tf)
                for best_a, g_fs in groups.items():
                    _recover_transition_span(best_a, g_fs, live_combat_bridge=live_combat_bridge)

            for sp in plan_doc.get("noncombat_spans") or ():
                sp_fs = sorted(int(f) for f in sp["frame_indices"])
                if not sp_fs:
                    continue
                sp_s, sp_e = sp_fs[0], sp_fs[-1]
                if int(sp["span_id"]) not in nc_confirmed_set:
                    # OPT-14 / OPT-14B: Span explicitly REJECTED as noncombat by annotator (live combat, e.g. orange AOE flash!)
                    # Require body-bearing anchors so HP-only flash frames (`prev_a` with 0 bodies) never drop a frame;
                    # fall back to the opposite side for any unfilled frame, and NEVER drop a rejected-span frame from output!
                    prev_a = next((f for f in range(sp_s - 1, max(-1, sp_s - 8), -1) if _has_body_boxes(f)), None)
                    next_a = next((f for f in range(sp_e + 1, sp_e + 8) if _has_body_boxes(f)), None)
                    if prev_a is not None and next_a is not None:
                        mid_i = len(sp_fs) // 2
                        if sp_fs[:mid_i]:
                            _recover_with_promoted_kfs(prev_a, sp_fs[:mid_i], live_combat_bridge=True)
                        if sp_fs[mid_i:]:
                            _recover_with_promoted_kfs(next_a, sp_fs[mid_i:], live_combat_bridge=True)
                        # Fallback pass: bridge any frame missed by its primary side using the opposite body anchor
                        rem_left = [f for f in sp_fs[:mid_i] if f not in all_boxes_by_f]
                        if rem_left:
                            _recover_with_promoted_kfs(next_a, rem_left, live_combat_bridge=True)
                        rem_right = [f for f in sp_fs[mid_i:] if f not in all_boxes_by_f]
                        if rem_right:
                            _recover_with_promoted_kfs(prev_a, rem_right, live_combat_bridge=True)
                    elif prev_a is not None:
                        _recover_with_promoted_kfs(prev_a, sp_fs, live_combat_bridge=True)
                    elif next_a is not None:
                        _recover_with_promoted_kfs(next_a, sp_fs, live_combat_bridge=True)
                    # Guarantee 100% row coverage (`rows == dedup_net_frames`): never drop a rejected-span frame!
                    for tf in sp_fs:
                        if tf in kf_boxes_map and kf_boxes_map[tf]:
                            all_boxes_by_f[tf] = list(kf_boxes_map[tf])
                            noncombat_frames.discard(tf)
                        elif tf not in all_boxes_by_f:
                            all_boxes_by_f[tf] = []
                            noncombat_frames.discard(tf)
                    continue
                # A) Tail return-to-3D frames right before next combat segment starts (e.g. 3-10 frames before HUD slides in)
                next_anchor = next((f for f in range(sp_e + 1, sp_e + 5) if f in all_boxes_by_f and all_boxes_by_f[f]), None)
                if next_anchor is not None:
                    ref_next = _bf_crop_gray(store.read_frame_bgr(next_anchor))
                    tail_rec: List[int] = []
                    miss = 0
                    for f in reversed(sp_fs):
                        if sp_e - f > 30:
                            break
                        im_f = store.read_frame_bgr(f)
                        mad_v, corr_v = _bf_sim(_bf_crop_gray(im_f), ref_next)
                        is_promo_live = (f in kf_boxes_map) and bool(kf_boxes_map[f])
                        if is_promo_live or (mad_v <= 28.0) or (corr_v >= 0.70) or _has_snapped_ally_bar(im_f, all_boxes_by_f[next_anchor]):
                            tail_rec.append(f)
                            miss = 0
                        else:
                            miss += 1
                            if miss >= 2:
                                break
                    if tail_rec:
                        # OPT-09C: Force strict contiguous suffix to sp_e so single-frame flash/wipe misses
                        # NEVER leave a 1-frame `negative_ex` hole (QA-06_EMPTY_COMBAT_FN)!
                        min_tail = min(tail_rec)
                        tail_rec = [f for f in sp_fs if min_tail <= f <= sp_e]
                        _recover_with_promoted_kfs(next_anchor, tail_rec)

                # B) Leading 1-8 frames right after previous combat segment (before 2D EX cut-in fully covers 3D)
                prev_anchor = next((f for f in range(sp_s - 1, max(-1, sp_s - 5), -1) if f in all_boxes_by_f and all_boxes_by_f[f]), None)
                if prev_anchor is not None:
                    ref_prev = _bf_crop_gray(store.read_frame_bgr(prev_anchor))
                    head_rec: List[int] = []
                    for f in sp_fs[:8]:
                        if f not in noncombat_frames:
                            continue
                        im_f = store.read_frame_bgr(f)
                        mad_v, corr_v = _bf_sim(_bf_crop_gray(im_f), ref_prev)
                        is_promo_live = (f in kf_boxes_map) and bool(kf_boxes_map[f])
                        if is_promo_live or (mad_v <= 26.0) or (corr_v >= 0.72) or _has_snapped_ally_bar(im_f, all_boxes_by_f[prev_anchor]):
                            head_rec.append(f)
                        else:
                            break
                    if head_rec:
                        # OPT-09C: Force strict contiguous prefix from sp_s (no single-frame hole)
                        max_head = max(head_rec)
                        head_rec = [f for f in sp_fs if sp_s <= f <= max_head and f in noncombat_frames]
                        _recover_with_promoted_kfs(prev_anchor, head_rec)

            # Final invariant: NEVER overwrite or leave as negative_ex any non-empty verified KF!
            for kf_f, kf_bs in kf_boxes_map.items():
                if kf_bs:
                    all_boxes_by_f[kf_f] = list(kf_bs)
                    noncombat_frames.discard(kf_f)

        entity_by_f = {int(r["frame_idx"]): int(r["entity_id"]) for r in plan_doc.get("frame_analysis") or ()}
        dup_keys = {int(k) for k in (plan_doc.get("dup_entity_map") or {}).keys()}

        # Map each propagated frame to its nearest keyframe source
        nearest_kf_by_f: Dict[int, Optional[int]] = {}
        for seg in segments:
            s0_n, e0_n = int(seg["start_frame"]), int(seg["end_frame"])
            skfs = sorted(
                {int(f) for f in seg["keyframes"] if int(f) in kf_set}
                | {int(f) for f in kf_set if s0_n <= int(f) <= e0_n}
            )
            for f in seg["frame_indices"]:
                if f in kf_set or not skfs:
                    nearest_kf_by_f[int(f)] = None
                else:
                    nearest_kf_by_f[int(f)] = min(skfs, key=lambda k: abs(k - f))

        outbox_records: List[Dict[str, Any]] = []
        f_start, f_end = int(plan_doc["window"][0]), int(plan_doc["window"][1])
        all_target_fs = sorted(
            set(all_boxes_by_f.keys()) | noncombat_frames
        )
        all_target_fs = [f for f in all_target_fs if f_start <= f <= f_end and f not in dup_keys]
        per_frame_trk_sec = round(t_trk_sec / max(1, len(all_target_fs)), 5)

        for f in all_target_fs:
            eid = entity_by_f.get(f, int(store.ref_frame[f]) if store.ref_frame is not None else f)
            if f in noncombat_frames:
                outbox_records.append(
                    {
                        "schema_version": "baas.outbox.v1",
                        "sample_id": sid,
                        "frame_idx": int(f),
                        "entity_id": int(eid),
                        "method_id": eff_method,
                        "source_stage": "stage1_precision",
                        "decision": "negative_ex",
                        "payload_mode": "full_boxes",
                        "is_keyframe": False,
                        "propagated_from": None,
                        "elapsed_sec": 0.0,
                        "high_risk_flags": [],
                        "needs_human_attention": False,
                        "notes": "Verified NO_HUD_ANIM 2D EX cut-in / non-combat span (0 bodies, 0 bars).",
                        "shard_id": f"prop_f{f_start}_{f_end}",
                        "agent_id": "m1_propagate_and_audit",
                        "boxes": [],
                    }
                )
                continue

            raw_boxes = all_boxes_by_f.get(f, [])
            clean_boxes = []
            for b in raw_boxes:
                cname = str(b["cls_name"])
                cid = cls_id_by_name.get(cname)
                xy = norm_to_xyxy(b, w, h)
                cb = xyxy_to_norm_box(xy, cname, w, h, cls_id=cid, conf=float(b.get("conf", 0.9)))
                if b.get("side") == "enemy":
                    cb["side"] = "enemy"
                clean_boxes.append(cb)

            flags = sorted(set(all_anomalies.get(f, [])))
            is_kf = f in kf_set
            outbox_records.append(
                {
                    "schema_version": "baas.outbox.v1",
                    "sample_id": sid,
                    "frame_idx": int(f),
                    "entity_id": int(eid),
                    "method_id": eff_method,
                    "source_stage": "stage1_delta_grid" if is_kf else "track_propagate",
                    "decision": "add",
                    "payload_mode": "full_boxes",
                    "is_keyframe": is_kf,
                    "propagated_from": nearest_kf_by_f.get(f),
                    "elapsed_sec": per_frame_trk_sec,
                    "high_risk_flags": flags,
                    "needs_human_attention": any(fl.startswith("TRACK_DRIFT:") for fl in flags),
                    "notes": "Verified keyframe" if is_kf else f"Bidirectional 4DoF tracked + body-anchored HP snap (det_fusion={det_fusion})",
                    "shard_id": f"prop_f{f_start}_{f_end}",
                    "agent_id": "m1_propagate_and_audit",
                    "boxes": clean_boxes,
                }
            )

        outbox_sha = write_jsonl_atomic(outbox_path, outbox_records)

        # 3) Build Supervisor High-Res Audit Pack (boundaries, midpoints, max-drift, non-combat edge, random)
        t_aud_0 = time.perf_counter()
        audit_specs: List[Tuple[int, str]] = []
        seen_af: set[int] = set()

        def _add_audit(f_i: int, why: str) -> None:
            if f_i not in seen_af and f_i in all_boxes_by_f:
                seen_af.add(f_i)
                audit_specs.append((int(f_i), why))

        # Highest drift midpoints first
        for dm in sorted(all_drift, key=lambda x: x["endpoint_err_px"], reverse=True)[:4]:
            _add_audit(int(dm["mid_frame"]), f"max_drift_mid({dm['cls_name']}:{dm['endpoint_err_px']}px)")
        # Segment start/end boundaries
        for seg in segments[:3]:
            _add_audit(int(seg["start_frame"]), f"seg{seg['segment_id']}_start")
            _add_audit(int(seg["end_frame"]), f"seg{seg['segment_id']}_end")
            if len(seg["frame_indices"]) >= 10:
                mid_f = int(seg["frame_indices"][len(seg["frame_indices"]) // 2])
                _add_audit(mid_f, f"seg{seg['segment_id']}_propagated_mid")
        # Non-combat boundary & OPT-09 recovered EX-transition frames (pick from distinct spans!)
        picked_opt09: List[int] = []
        for rf in sorted(opt09_recovered_frames):
            if not picked_opt09 or abs(rf - picked_opt09[-1]) >= 25:
                picked_opt09.append(rf)
            if len(picked_opt09) >= 2:
                break
        for rf in picked_opt09:
            _add_audit(int(rf), f"opt09_ex_tail_recovered_f{rf}")
        for sp in (plan_doc.get("noncombat_spans") or ())[:2]:
            if int(sp["start_frame"]) > f_start:
                _add_audit(int(sp["start_frame"]) - 1, f"pre_ex_cut_f{sp['start_frame']-1}")
        # Uniform stratified combat samples up to 10 total audit frames
        combat_sorted = sorted(all_boxes_by_f.keys())
        if combat_sorted:
            step = max(1, len(combat_sorted) // 6)
            for f_c in combat_sorted[::step]:
                if len(audit_specs) >= 10:
                    break
                _add_audit(f_c, "stratified_propagated_spot")

        audit_pack = build_supervisor_audit_pack(
            store,
            sid,
            eff_method,
            all_boxes_by_f,
            audit_specs[:10],
            audit_dir,
            main_names=main_names,
        )
        t_aud_sec = time.perf_counter() - t_aud_0

        total_elapsed = time.perf_counter() - t0
        finished_utc = utc_now_iso()
        net_frames = len(outbox_records)
        propagated_cnt = sum(1 for r in outbox_records if not r["is_keyframe"])
        trk_fph = round(net_frames / (t_trk_sec / 3600.0), 2) if t_trk_sec > 0 else 0.0

        meta_path = outbox_path.with_suffix(".meta.json")
        emit_shard_meta(
            meta_path,
            method_id=eff_method,
            sample_id=sid,
            shard_id=f"prop_f{f_start}_{f_end}",
            source_stage="track_propagate",
            agent_id="m1_propagate_and_audit",
            model_name="BoxTracker4DoF+snap_hp_bar" + ("+train4_det_fusion" if det_fusion else ""),
            started_at_utc=started_utc,
            finished_at_utc=finished_utc,
            wall_elapsed_sec=total_elapsed,
            net_frames_covered=net_frames,
            visually_inspected_frames=len(kf_set),
            propagated_frames=propagated_cnt,
            stage_timings_sec={
                "infer_track_sec": t_trk_sec,
                "audit_pack_render_sec": t_aud_sec,
                "total_propagate_sec": total_elapsed,
            },
            outbox_path=outbox_path,
            outbox_sha256=outbox_sha,
            extra={
                "track_frames_per_hour": trk_fph,
                "bisection_alerts_count": len(all_bisect),
                "anomaly_frames_count": len(all_anomalies),
                "det_snaps_applied": total_det_snaps,
                "opt09_ex_recovered_count": len(opt09_recovered_frames),
                "opt09_ex_recovered_frames": sorted(opt09_recovered_frames)[:30],
                "max_endpoint_err_px": max((d["endpoint_err_px"] for d in all_drift), default=0.0),
                "median_endpoint_err_px": round(
                    float(np.median([d["endpoint_err_px"] for d in all_drift])), 2
                )
                if all_drift
                else 0.0,
                "supervisor_audit_manifest": audit_pack["manifest_path"],
            },
        )

        report = {
            "status": "ok",
            "method_id": eff_method,
            "sample_id": sid,
            "outbox_path": str(outbox_path),
            "meta_path": str(meta_path),
            "supervisor_audit_manifest": audit_pack["manifest_path"],
            "net_frames": net_frames,
            "keyframes_used": len(kf_set),
            "noncombat_negative_frames": len(noncombat_frames),
            "propagated_frames": propagated_cnt,
            "track_sec": round(t_trk_sec, 3),
            "track_frames_per_hour": trk_fph,
            "det_snaps_applied": total_det_snaps,
            "drift_summary": {
                "intervals_checked": len(all_drift),
                "median_endpoint_err_px": round(float(np.median([d["endpoint_err_px"] for d in all_drift])), 2)
                if all_drift
                else 0.0,
                "max_endpoint_err_px": max((d["endpoint_err_px"] for d in all_drift), default=0.0),
                "bisection_alerts_count": len(all_bisect),
            },
            "bisection_alerts": all_bisect[:30],
            "anomaly_frames_count": len(all_anomalies),
        }
        atomic_write_json(audit_dir / f"{sid}_propagation_report.json", report)
        return report
    finally:
        ws.close_all()


def main() -> int:
    p = argparse.ArgumentParser(description="M1/M2 bidirectional tracking, drift bisection, HP re-snap, and outbox emitter.")
    p.add_argument("--plan-json", type=Path, required=True)
    p.add_argument("--kf-boxes-json", type=Path, required=True)
    p.add_argument("--delta-index-json", type=Path, default=None)
    p.add_argument("--delta-edits-json", type=Path, default=None)
    p.add_argument("--outbox-jsonl", type=Path, required=True)
    p.add_argument("--audit-dir", type=Path, required=True)
    p.add_argument("--battle-root", type=Path, default=None)
    p.add_argument("--method-id", default=None)
    p.add_argument("--workers", type=int, default=8)
    p.add_argument("--drift-thresh-px", type=float, default=4.0)
    p.add_argument("--det-fusion", action="store_true", default=False)
    p.add_argument("--det-stride", type=int, default=4)
    ns = p.parse_args()

    res = run_propagate_and_audit(
        ns.plan_json,
        ns.kf_boxes_json,
        outbox_path=ns.outbox_jsonl,
        audit_dir=ns.audit_dir,
        battle_root=ns.battle_root,
        delta_index_path=ns.delta_index_json,
        delta_edits_path=ns.delta_edits_json,
        method_id=ns.method_id,
        workers=ns.workers,
        drift_thresh_px=ns.drift_thresh_px,
        det_fusion=ns.det_fusion,
        det_stride=ns.det_stride,
    )
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
