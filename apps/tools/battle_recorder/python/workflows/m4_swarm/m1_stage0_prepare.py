#!/usr/bin/env python3
"""M1 Stage 0: 8-Worker Parallel Segmentation, Adaptive Keyframe Selection & Cold-Start Proposals.

Key improvements over M0 (`batch_pipeline_helper.py`):
  1. Multi-process (8-worker) parallel MCAP decoding, optical flow, and `0.20x` EX-aiming safe HUD classification.
  2. Deterministic non-combat span aggregation + compact Span Boundary Verification Sheet (100% visually verified
     `negative_ex` without risking false clears on `COMBAT_HUD_DIM` aiming frames).
  3. Shot/cut/flash/motion adaptive keyframe selection exploiting 30 FPS sub-pixel continuity (`~0.78 px/frame`).
  4. Zero-training high-recall cold-start proposals combining `train4/best.onnx` (189-cls class-agnostic Tier-B,
     3.3x higher recall than 17-cls `best.onnx`) + `ground_hp_bars_on_frame` + HP-bar-below visual candidates
     (discarding legacy 17-cls Tier-A identity to prevent `Eimi`-style double-box contamination).
  5. Zero per-file `os.fsync()` overhead; compact high-Q WebP/JPG renders with exterior 50px coordinate ruler.
"""

from __future__ import annotations

import argparse
import concurrent.futures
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
    PALETTE_BGR,
    TRAIN4_ONNX,
    WORK_ROOT,
    atomic_write_json,
    classify_combat_frame_safe,
    emit_shard_meta,
    is_combat_phase,
    is_enemy_red_hp_bar,
    is_in_static_hud,
    is_valid_hp_bar_geometry,
    norm_to_xyxy,
    rect_iou_xyxy,
    resolve_battle_root,
    resolve_work_root,
    utc_now_iso,
    write_capped_image,
    write_image_fast,
    xyxy_to_norm_box,
)

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.assist import (
    AssistService,
    ground_hp_bars_on_frame,
)
from baas_annotator.assist.yolo_manager import YoloModelManager
from baas_annotator.columnar_store import BattleDatasetWorkspace
from mcap_dataset_reader import McapBattleSample


# ---------------------------------------------------------------------------
# Multiprocessing Workers (Windows spawn-safe top-level functions)
# ---------------------------------------------------------------------------


def _analyze_chunk_worker(args: Tuple[str, int, int]) -> List[Dict[str, Any]]:
    """Decode a contiguous frame range and compute HUD phase, luma/flash, MAD, and sparse flow."""
    sample_dir_str, f_start, f_end = args
    sample_dir = Path(sample_dir_str)
    rows: List[Dict[str, Any]] = []
    lk_params = dict(
        winSize=(15, 15),
        maxLevel=2,
        criteria=(cv2.TERM_CRITERIA_EPS | cv2.TERM_CRITERIA_COUNT, 15, 0.03),
    )

    # Grid of 8x5 interior battlefield points on 640x360 half-res frame (avoids static HUD AND rushing top-sky/train-desert)
    gx, gy = np.meshgrid(
        np.linspace(80, 560, 8, dtype=np.float32),
        np.linspace(115, 275, 5, dtype=np.float32),
    )
    probe_pts = np.stack([gx.ravel(), gy.ravel()], axis=-1).reshape((-1, 1, 2))

    with McapBattleSample(sample_dir) as ms:
        ref_frame = ms.ref_frame
        prev_small: Optional[np.ndarray] = None
        prev_half: Optional[np.ndarray] = None
        prev_eid: int = -999

        # Include one lookback frame so the first frame of this chunk has exact MAD/flow vs f_start-1
        loop_start = max(0, f_start - 1)
        for f in range(loop_start, f_end + 1):
            eid = int(ref_frame[f]) if ref_frame is not None and f < len(ref_frame) else f
            if eid < 0:
                if f >= f_start:
                    rows.append(
                        {
                            "frame_idx": f,
                            "entity_id": eid,
                            "phase": "DROPPED",
                            "luma": 0.0,
                            "white_ratio": 0.0,
                            "mad": 0.0,
                            "flow_mag": 0.0,
                        }
                    )
                continue

            if eid == prev_eid and prev_small is not None:
                # Identical MCAP entity: 0 motion, preserve previous phase/luma
                if f >= f_start:
                    prev_row = rows[-1] if rows else None
                    rows.append(
                        {
                            "frame_idx": f,
                            "entity_id": eid,
                            "phase": prev_row["phase"] if prev_row else "COMBAT_HUD",
                            "luma": prev_row["luma"] if prev_row else 100.0,
                            "white_ratio": prev_row["white_ratio"] if prev_row else 0.0,
                            "mad": 0.0,
                            "flow_mag": 0.0,
                            "is_dup_entity": True,
                        }
                    )
                continue

            img = ms.read_frame_bgr(f)
            if img is None:
                if f >= f_start:
                    rows.append(
                        {
                            "frame_idx": f,
                            "entity_id": -1,
                            "phase": "DROPPED",
                            "luma": 0.0,
                            "white_ratio": 0.0,
                            "mad": 0.0,
                            "flow_mag": 0.0,
                        }
                    )
                continue

            phase = classify_combat_frame_safe(img)
            gray = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY)
            half = cv2.resize(gray, (640, 360), interpolation=cv2.INTER_AREA)
            small = cv2.resize(half, (320, 180), interpolation=cv2.INTER_AREA)
            luma = float(small.mean())
            white_ratio = float((small >= 242).mean())

            mad = 0.0
            flow_mag = 0.0
            if prev_small is not None:
                mad = float(np.abs(small.astype(np.float32) - prev_small.astype(np.float32)).mean())
                if prev_half is not None and is_combat_phase(phase):
                    nxt, st, _ = cv2.calcOpticalFlowPyrLK(prev_half, half, probe_pts, None, **lk_params)
                    if nxt is not None and st is not None:
                        ok = st.ravel() > 0
                        if int(ok.sum()) >= 6:
                            deltas = (nxt.reshape((-1, 2))[ok] - probe_pts.reshape((-1, 2))[ok]) * 2.0
                            mags = np.linalg.norm(deltas, axis=1)
                            # Median captures battlefield motion cleanly without false hard-cuts on speeding train-roof sky/desert!
                            flow_mag = float(np.percentile(mags, 50))

            prev_small = small
            prev_half = half
            prev_eid = eid

            if f >= f_start:
                rows.append(
                    {
                        "frame_idx": f,
                        "entity_id": eid,
                        "phase": phase,
                        "luma": round(luma, 2),
                        "white_ratio": round(white_ratio, 4),
                        "mad": round(mad, 2),
                        "flow_mag": round(flow_mag, 2),
                        "is_dup_entity": False,
                    }
                )
    return rows


def _propose_keyframes_worker(
    args: Tuple[str, str, List[int], List[str], List[str], int, float, Optional[str], Optional[str], str, List[str], Dict[int, str]]
) -> List[Dict[str, Any]]:
    """Run cold-start `train4` Tier-B + `ground_hp_bars` + HP-below candidate fusion & parallel WebP render."""
    (
        sample_dir_str,
        battle_root_str,
        kf_indices,
        formation,
        yolo_classes,
        slot_count,
        agnostic_conf,
        raw_dir_str,
        ov_dir_str,
        sample_id,
        main_names,
        phase_map,
    ) = args
    sample_dir = Path(sample_dir_str)
    battle_root = Path(battle_root_str)
    raw_dir = Path(raw_dir_str) if raw_dir_str else None
    ov_dir = Path(ov_dir_str) if ov_dir_str else None

    # Limit per-process ORT threads to 2 so 8 workers saturate multi-core CPUs cleanly without contention
    ym: Optional[YoloModelManager] = None
    t4_info: Any = None
    if TRAIN4_ONNX is not None and TRAIN4_ONNX.is_file():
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
    assist = AssistService(battle_root=battle_root)
    roles = assist.resolve_formation_roles(formation, yolo_classes)
    main_count = max(1, sum(1 for r in roles if r["role"] == "main"))

    results: List[Dict[str, Any]] = []
    with McapBattleSample(sample_dir) as ms:
        w, h = int(ms.meta.width or 1280), int(ms.meta.height or 720)
        for f in kf_indices:
            img = ms.read_frame_bgr(f)
            if img is None:
                continue

            # 1) Optional class-agnostic Tier-B chibi body localization from cold-start ONNX (if configured)
            raw_tb: List[Dict[str, Any]] = []
            if ym is not None and t4_info is not None:
                det = ym.infer_frame(
                    img,
                    model_id=t4_info.model_id,
                    dataset_classes=yolo_classes,
                    formation=[],
                    conf_threshold=0.99,
                    agnostic_fallback_conf=agnostic_conf,
                    iou_threshold=0.45,
                    nms_mode="whole",
                )
                raw_tb = det.get("tier_b") or []
            body_cands: List[Dict[str, Any]] = []
            for b in raw_tb:
                xy = norm_to_xyxy(b, w, h)
                bw = (xy[2] - xy[0]) * (1280.0 / w)
                bh = (xy[3] - xy[1]) * (720.0 / h)
                aspect = bw / max(bh, 1.0)
                if not (18.0 <= bw <= 220.0 and 26.0 <= bh <= 265.0 and 0.30 <= aspect <= 1.55):
                    continue
                if is_in_static_hud(xy, slot_count=slot_count, width=w, height=h):
                    continue
                body_cands.append(
                    {
                        "xyxy": xy,
                        "conf": round(float(b.get("conf", 0.0)), 4),
                        "source": "train4_tier_b",
                        "raw_cls": str(b.get("raw_model_cls_name") or ""),
                    }
                )

            def _iomin_xyxy(a: Sequence[float], b: Sequence[float]) -> float:
                ix1, iy1 = max(a[0], b[0]), max(a[1], b[1])
                ix2, iy2 = min(a[2], b[2]), min(a[3], b[3])
                inter = max(0.0, ix2 - ix1) * max(0.0, iy2 - iy1)
                if inter <= 0.0:
                    return 0.0
                area_a = max(1e-6, (a[2] - a[0]) * (a[3] - a[1]))
                area_b = max(1e-6, (b[2] - b[0]) * (b[3] - b[1]))
                return float(inter / min(area_a, area_b))

            # OPT-01: Class-agnostic NMS + nested-subbox suppression (IoU >= 0.38 OR IoMin >= 0.65)
            # Prefer full-body boxes over smaller nested torso/head fragments by ranking conf * area^0.15
            body_cands.sort(
                key=lambda x: x["conf"] * (((x["xyxy"][2] - x["xyxy"][0]) * (x["xyxy"][3] - x["xyxy"][1])) ** 0.15),
                reverse=True,
            )
            kept_bodies: List[Dict[str, Any]] = []
            for cand in body_cands:
                if any(
                    rect_iou_xyxy(cand["xyxy"], prev["xyxy"]) >= 0.38 or _iomin_xyxy(cand["xyxy"], prev["xyxy"]) >= 0.65
                    for prev in kept_bodies
                ):
                    continue
                kept_bodies.append(cand)
            max_cand_cap = main_count + 7 if "scrimmage" in sample_dir.name.lower() else main_count + 3
            kept_bodies = kept_bodies[:max_cand_cap]

            # 2) Ground stu_h_bar candidates (strictly excluding 3-armor-color enemy bars!)
            pseudo_existing = [
                xyxy_to_norm_box(b["xyxy"], "placeholder_student", w, h, conf=b["conf"]) for b in kept_bodies
            ]
            bars_raw = ground_hp_bars_on_frame(
                img,
                existing_boxes=pseudo_existing,
                dataset_classes=yolo_classes,
                formation=formation,
                slot_count=slot_count,
                schaledb=assist.schaledb,
                scan_unanchored=True,
                min_score=0.46,
            )
            kept_bars: List[Dict[str, Any]] = []
            for bar in bars_raw:
                bxy = norm_to_xyxy(bar, w, h)
                if not is_valid_hp_bar_geometry(bxy, w, h):
                    continue
                if is_enemy_red_hp_bar(img, bxy):
                    continue
                if is_in_static_hud(bxy, slot_count=slot_count, width=w, height=h):
                    continue
                kept_bars.append(
                    {
                        "xyxy": bxy,
                        "conf": round(float(bar.get("conf", 0.7)), 4),
                        "source": "cv_hp_bar",
                    }
                )
            kept_bars.sort(key=lambda x: x["conf"], reverse=True)
            kept_bars = kept_bars[: main_count + 2]

            # 3) 1-to-1 HP-Below Visual Candidate Fusion (for tiny 5-slot chibis missed by train4!)
            sx = w / 1280.0
            sy = h / 720.0
            used_body_idxs: set[int] = set()
            for bar in kept_bars:
                bx1, by1, bx2, by2 = bar["xyxy"]
                bcx = 0.5 * (bx1 + bx2)
                bw = float(bx2 - bx1)
                best_bi: Optional[int] = None
                best_dist = 1e9
                for bi, bd in enumerate(kept_bodies):
                    if bi in used_body_idxs:
                        continue
                    dx1, dy1, dx2, dy2 = bd["xyxy"]
                    dcx = 0.5 * (dx1 + dx2)
                    h_dist = abs(dcx - bcx)
                    v_gap = dy1 - by2
                    if h_dist <= max(24.0 * sx, bw * 0.46) and (-24.0 * sy <= v_gap <= 52.0 * sy):
                        if h_dist < best_dist:
                            best_dist = h_dist
                            best_bi = bi
                if best_bi is not None:
                    used_body_idxs.add(best_bi)
                else:
                    est_w = bw * (1.05 if slot_count >= 5 else 1.25)
                    est_h = bw * (1.35 if slot_count >= 5 else 1.65)
                    cx1 = int(max(0, round(bcx - 0.5 * est_w)))
                    cx2 = int(min(w, round(bcx + 0.5 * est_w)))
                    cy1 = int(max(0, round(by2 + 2.0 * sy)))
                    cy2 = int(min(h, round(cy1 + est_h)))
                    if (cx2 - cx1) >= 18 and (cy2 - cy1) >= 26:
                        cand_xy = [cx1, cy1, cx2, cy2]
                        # OPT-01: Skip overlapping hp_below_candidate (IoU >= 0.25 or IoMin >= 0.45 with existing body)
                        if not any(
                            rect_iou_xyxy(cand_xy, kb["xyxy"]) >= 0.25 or _iomin_xyxy(cand_xy, kb["xyxy"]) >= 0.45
                            for kb in kept_bodies
                        ):
                            kept_bodies.append(
                                {
                                    "xyxy": cand_xy,
                                    "conf": 0.25,
                                    "source": "hp_below_candidate",
                                    "raw_cls": "",
                                }
                            )

            kept_bodies.sort(key=lambda b: (b["xyxy"][0], b["xyxy"][1]))
            kept_bars.sort(key=lambda b: (b["xyxy"][0], b["xyxy"][1]))

            # 4) Parallel WebP encoding right here while `img` is already decoded in memory (0 extra decode!)
            raw_path_str: Optional[str] = None
            ov_path_str: Optional[str] = None
            if raw_dir is not None and ov_dir is not None:
                raw_p = raw_dir / f"{sample_id}_f{f:06d}_raw.webp"
                ov_p = ov_dir / f"{sample_id}_f{f:06d}_cand.webp"
                write_image_fast(raw_p, img, quality=94)
                ov = render_keyframe_candidate_overlay(
                    img,
                    f,
                    phase_map.get(f, "COMBAT_HUD"),
                    kept_bodies,
                    kept_bars,
                    main_names=main_names,
                )
                write_image_fast(ov_p, ov, quality=92)
                raw_path_str = str(raw_p)
                ov_path_str = str(ov_p)

            results.append(
                {
                    "frame_idx": int(f),
                    "body_candidates": kept_bodies,
                    "hp_bar_candidates": kept_bars,
                    "raw_path": raw_path_str,
                    "overlay_path": ov_path_str,
                }
            )
    return results


# ---------------------------------------------------------------------------
# Adaptive Segmentation & Keyframe Selection
# ---------------------------------------------------------------------------


def build_segments_and_keyframes(
    analysis_rows: Sequence[Mapping[str, Any]],
    *,
    slot_count: int = 3,
    hard_cut_mad: float = 34.0,
    hard_cut_flow: float = 28.0,
    flash_luma_jump: float = 60.0,
    cum_flow_trigger: float = 36.0,
    cum_mad_trigger: float = 95.0,
    max_kf_gap: Optional[int] = None,
) -> Dict[str, Any]:
    """Split frame stream into continuous combat segments & non-combat spans, picking adaptive keyframes."""
    if max_kf_gap is None:
        max_kf_gap = 24 if slot_count >= 5 else 18

    # Filter out exact duplicate entities & dropped frames while preserving index map
    dedup_rows: List[Mapping[str, Any]] = []
    dup_entity_map: Dict[int, int] = {}  # dup_frame_idx -> canonical_frame_idx
    seen_eid_to_f: Dict[int, int] = {}
    dropped_frames: List[int] = []

    for r in analysis_rows:
        f = int(r["frame_idx"])
        eid = int(r["entity_id"])
        if eid < 0 or r["phase"] == "DROPPED":
            dropped_frames.append(f)
            continue
        if eid in seen_eid_to_f:
            dup_entity_map[f] = seen_eid_to_f[eid]
            continue
        seen_eid_to_f[eid] = f
        dedup_rows.append(r)

    combat_segments: List[Dict[str, Any]] = []
    noncombat_spans: List[Dict[str, Any]] = []

    cur_combat: List[Mapping[str, Any]] = []
    cur_noncombat: List[Mapping[str, Any]] = []

    def _flush_combat() -> None:
        if not cur_combat:
            return
        seg_frames = [int(x["frame_idx"]) for x in cur_combat]
        seg_id = len(combat_segments)
        kfs: List[int] = [seg_frames[0]]
        kf_reasons: Dict[int, List[str]] = {seg_frames[0]: ["seg_start"]}

        cum_flow = 0.0
        cum_mad = 0.0
        last_kf_pos = 0
        for idx in range(1, len(cur_combat)):
            r = cur_combat[idx]
            f = int(r["frame_idx"])
            cum_flow += float(r["flow_mag"])
            cum_mad += float(r["mad"])
            reasons: List[str] = []

            if idx == len(cur_combat) - 1:
                reasons.append("seg_end")
            if (idx - last_kf_pos) >= max_kf_gap:
                reasons.append("max_gap")
            # OPT-02: Relax smooth-running min stride to 10 frames; open-loop >4px drift check bisects if needed!
            if cum_flow >= cum_flow_trigger and (idx - last_kf_pos) >= 10:
                reasons.append("cum_flow")
            if cum_mad >= cum_mad_trigger and (idx - last_kf_pos) >= 10:
                reasons.append("cum_mad")
            if float(r["white_ratio"]) >= 0.28 or float(r["luma"]) >= 205.0:
                if (idx - last_kf_pos) >= 4:
                    reasons.append("flash_peak")
            # Ensure opening battle frames (f < 15) have an anchor near transition
            if f == 12 and (idx - last_kf_pos) >= 8:
                reasons.append("opening_anchor")

            if reasons:
                kfs.append(f)
                kf_reasons[f] = reasons
                cum_flow = 0.0
                cum_mad = 0.0
                last_kf_pos = idx

        combat_segments.append(
            {
                "segment_id": seg_id,
                "phase": str(cur_combat[0]["phase"]),
                "start_frame": seg_frames[0],
                "end_frame": seg_frames[-1],
                "frame_count": len(seg_frames),
                "frame_indices": seg_frames,
                "keyframes": kfs,
                "keyframe_reasons": {str(k): v for k, v in kf_reasons.items()},
            }
        )
        cur_combat.clear()

    def _flush_noncombat() -> None:
        if not cur_noncombat:
            return
        fs = [int(x["frame_idx"]) for x in cur_noncombat]
        phases = sorted({str(x["phase"]) for x in cur_noncombat})
        noncombat_spans.append(
            {
                "span_id": len(noncombat_spans),
                "start_frame": fs[0],
                "end_frame": fs[-1],
                "frame_count": len(fs),
                "frame_indices": fs,
                "phases": phases,
            }
        )
        cur_noncombat.clear()

    prev_r: Optional[Mapping[str, Any]] = None
    for r in dedup_rows:
        ph = str(r["phase"])
        if is_combat_phase(ph):
            _flush_noncombat()
            if cur_combat and prev_r is not None:
                # Never split continuous 3D combat on COMBAT_HUD <-> COMBAT_HUD_DIM (EX aiming / boss dim overlay)!
                # Bright explosions stay bridged inside the segment (`flash_peak` still places a KF for Step 2B).
                luma_jump = abs(float(r["luma"]) - float(prev_r["luma"]))
                is_hard_break = (
                    (float(r["mad"]) >= hard_cut_mad)
                    or (float(r["flow_mag"]) >= hard_cut_flow)
                    or (luma_jump >= flash_luma_jump)
                )
                if is_hard_break:
                    _flush_combat()
            cur_combat.append(r)
        else:
            _flush_combat()
            cur_noncombat.append(r)
        prev_r = r

    _flush_combat()
    _flush_noncombat()

    all_keyframes = sorted({f for seg in combat_segments for f in seg["keyframes"]})
    return {
        "dedup_frame_count": len(dedup_rows),
        "dropped_frame_count": len(dropped_frames),
        "duplicate_entity_count": len(dup_entity_map),
        "dup_entity_map": {str(k): v for k, v in dup_entity_map.items()},
        "combat_frame_count": sum(s["frame_count"] for s in combat_segments),
        "noncombat_frame_count": sum(s["frame_count"] for s in noncombat_spans),
        "combat_segments": combat_segments,
        "noncombat_spans": noncombat_spans,
        "keyframes": all_keyframes,
    }


# ---------------------------------------------------------------------------
# Fast Visual Renderers (Exterior Ruler Overlays + Span Verification Sheet)
# ---------------------------------------------------------------------------


def render_keyframe_candidate_overlay(
    frame_bgr: np.ndarray,
    frame_idx: int,
    phase: str,
    body_candidates: Sequence[Mapping[str, Any]],
    hp_bar_candidates: Sequence[Mapping[str, Any]],
    *,
    main_names: Sequence[str],
) -> np.ndarray:
    """Render full-res candidate overlay with exterior 50px coordinate ruler (0 combat pixels covered)."""
    h, w = frame_bgr.shape[:2]
    pad_l, pad_r, pad_t, pad_b = 42, 24, 46, 26
    canvas = np.full((h + pad_t + pad_b, w + pad_l + pad_r, 3), (20, 22, 28), dtype=np.uint8)
    inner = frame_bgr.copy()

    # Draw subtle 100px dotted reference ticks inside canvas ONLY at border edges (exterior ticks carry numbers)
    # Draw HP bar candidates first (thin bright green hairlines + h0..hN tags)
    for hi, bar in enumerate(hp_bar_candidates):
        x1, y1, x2, y2 = [int(v) for v in bar["xyxy"]]
        col = (60, 240, 140)
        cv2.rectangle(inner, (max(0, x1 - 1), max(0, y1 - 1)), (min(w - 1, x2 + 1), min(h - 1, y2 + 1)), col, 1)
        cv2.putText(inner, f"h{hi}", (max(1, x1), max(10, y1 - 3)), cv2.FONT_HERSHEY_SIMPLEX, 0.34, col, 1, cv2.LINE_AA)

    # Draw body candidates: cyan solid for train4_tier_b, dashed orange for hp_below_candidate
    for bi, bd in enumerate(body_candidates):
        x1, y1, x2, y2 = [int(v) for v in bd["xyxy"]]
        is_hp_cand = bd.get("source") == "hp_below_candidate"
        col = (40, 165, 255) if is_hp_cand else (255, 235, 40)
        if is_hp_cand:
            # Dashed rectangle
            for x in range(x1, x2, 8):
                cv2.line(inner, (x, y1), (min(x + 4, x2), y1), col, 2)
                cv2.line(inner, (x, y2), (min(x + 4, x2), y2), col, 2)
            for y in range(y1, y2, 8):
                cv2.line(inner, (x1, y), (x1, min(y + 4, y2)), col, 2)
                cv2.line(inner, (x2, y), (x2, min(y + 4, y2)), col, 2)
            pill = f"#{bi}?"
        else:
            cv2.rectangle(inner, (x1, y1), (x2, y2), (16, 18, 24), 2)
            cv2.rectangle(inner, (x1, y1), (x2, y2), col, 1)
            pill = f"#{bi}"

        (tw, th), _ = cv2.getTextSize(pill, cv2.FONT_HERSHEY_SIMPLEX, 0.48, 1)
        pw, ph = tw + 8, th + 6
        px1 = int(np.clip(x1, 1, max(1, w - pw - 1)))
        py1 = max(1, y1 - ph - 2) if y1 >= ph + 4 else min(max(1, h - ph - 1), y2 + 2)
        cv2.rectangle(inner, (px1, py1), (px1 + pw, py1 + ph), (16, 20, 26), -1)
        cv2.rectangle(inner, (px1, py1), (px1 + pw, py1 + ph), col, 1)
        cv2.putText(inner, pill, (px1 + 4, py1 + ph - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.48, col, 1, cv2.LINE_AA)

    canvas[pad_t : pad_t + h, pad_l : pad_l + w] = inner
    cv2.rectangle(canvas, (pad_l - 1, pad_t - 1), (pad_l + w, pad_t + h), (120, 130, 148), 1)

    # Exterior 50px / 100px coordinate ruler
    for x in range(0, w + 1, 50):
        px = pad_l + x
        major = (x % 100 == 0)
        tick = 9 if major else 5
        col = (230, 235, 245) if major else (130, 140, 155)
        cv2.line(canvas, (px, pad_t - 1), (px, pad_t - tick), col, 1)
        cv2.line(canvas, (px, pad_t + h), (px, pad_t + h + tick), col, 1)
        if major:
            cv2.putText(canvas, str(x), (max(2, px - 12), pad_t - 11), cv2.FONT_HERSHEY_SIMPLEX, 0.34, col, 1, cv2.LINE_AA)
            cv2.putText(canvas, str(x), (max(2, px - 12), pad_t + h + 20), cv2.FONT_HERSHEY_SIMPLEX, 0.34, col, 1, cv2.LINE_AA)
    for y in range(0, h + 1, 50):
        py = pad_t + y
        major = (y % 100 == 0)
        tick = 9 if major else 5
        col = (230, 235, 245) if major else (130, 140, 155)
        cv2.line(canvas, (pad_l - 1, py), (pad_l - tick, py), col, 1)
        cv2.line(canvas, (pad_l + w, py), (pad_l + w + tick, py), col, 1)
        if major:
            cv2.putText(canvas, str(y), (4, py + 4), cv2.FONT_HERSHEY_SIMPLEX, 0.34, col, 1, cv2.LINE_AA)

    # Top legend banner
    legend = " ".join(f"[{chr(65 + i)}]{nm}" for i, nm in enumerate(main_names))
    hdr = f"f={frame_idx} ({phase}) | bodies={len(body_candidates)} bars={len(hp_bar_candidates)} | {legend}"
    cv2.putText(canvas, hdr[:165], (8, 16), cv2.FONT_HERSHEY_SIMPLEX, 0.44, (110, 240, 255), 1, cv2.LINE_AA)
    return canvas


def render_noncombat_verify_sheets(
    store: Any,
    noncombat_spans: Sequence[Mapping[str, Any]],
    out_dir: Path,
    sample_id: str,
) -> List[Dict[str, Any]]:
    """Render compact 36-tile contact sheet(s) verifying start-1, start, mid, end, end+1 of every non-combat span."""
    if not noncombat_spans:
        return []
    tiles: List[Tuple[int, str, np.ndarray]] = []
    for sp in noncombat_spans:
        sid_n = int(sp["span_id"])
        s, e = int(sp["start_frame"]), int(sp["end_frame"])
        probes: List[Tuple[int, str]] = []
        if s > 0:
            probes.append((s - 1, f"sp{sid_n} PRE(s-1)"))
        probes.append((s, f"sp{sid_n} START"))
        span_len = e - s + 1
        # OPT-03: For spans > 20 frames, sample every 13 frames (+5, +18, +31...) so hidden combat flashes cannot slip by!
        if span_len > 20:
            seen_p = {s, e}
            p_cur = s + 5
            while p_cur < e:
                if p_cur not in seen_p:
                    probes.append((p_cur, f"sp{sid_n} +{p_cur - s}"))
                    seen_p.add(p_cur)
                p_cur += 13
        elif e - s >= 2:
            probes.append(((s + e) // 2, f"sp{sid_n} MID"))
        if e > s:
            probes.append((e, f"sp{sid_n} END"))
        if e + 1 < store.frame_count:
            probes.append((e + 1, f"sp{sid_n} POST(e+1)"))
        for f, tag in probes:
            img = store.read_frame_bgr(f)
            if img is None:
                continue
            ph = classify_combat_frame_safe(img)
            tw, th = 320, 180
            sm = cv2.resize(img, (tw, th), interpolation=cv2.INTER_AREA)
            tile = np.full((th + 22, tw, 3), (22, 26, 32), dtype=np.uint8)
            tile[22:, :] = sm
            col = (80, 240, 120) if not is_combat_phase(ph) else (80, 200, 255)
            cv2.putText(tile, f"f={f} {tag} [{ph}]", (4, 15), cv2.FONT_HERSHEY_SIMPLEX, 0.36, col, 1, cv2.LINE_AA)
            cv2.rectangle(tile, (0, 0), (tw - 1, th + 21), (70, 76, 90), 1)
            tiles.append((f, tag, tile))

    pages: List[Dict[str, Any]] = []
    per_page = 36
    cols = 6
    out_dir.mkdir(parents=True, exist_ok=True)
    for pi, off in enumerate(range(0, len(tiles), per_page)):
        sub = tiles[off : off + per_page]
        rows = math.ceil(len(sub) / float(cols))
        th, tw = sub[0][2].shape[:2]
        canvas = np.full((rows * th, cols * tw, 3), (14, 16, 20), dtype=np.uint8)
        for idx, (_f, _t, im) in enumerate(sub):
            r, c = divmod(idx, cols)
            canvas[r * th : (r + 1) * th, c * tw : (c + 1) * tw] = im
        p_path = out_dir / f"{sample_id}_noncombat_p{pi:02d}.jpg"
        q, sz = write_capped_image(p_path, canvas, max_bytes=560_000)
        pages.append(
            {
                "page_idx": pi,
                "path": str(p_path),
                "tile_count": len(sub),
                "quality": q,
                "bytes": sz,
                "probes": [{"frame_idx": x[0], "tag": x[1]} for x in sub],
            }
        )
    return pages


def render_keyframe_contact_sheets(
    kf_overlays: Sequence[Tuple[int, np.ndarray]],
    out_dir: Path,
    sample_id: str,
    *,
    cols: int = 2,
    rows: int = 2,
    tile_w: int = 860,
    tile_h: int = 500,
) -> List[Dict[str, Any]]:
    """Pack 2x2 high-legibility keyframe candidate overlays into compact contact sheets (ideal for 3-slot)."""
    if not kf_overlays:
        return []
    out_dir.mkdir(parents=True, exist_ok=True)
    per_page = cols * rows
    pages: List[Dict[str, Any]] = []
    for pi, off in enumerate(range(0, len(kf_overlays), per_page)):
        sub = kf_overlays[off : off + per_page]
        eff_rows = math.ceil(len(sub) / float(cols))
        canvas = np.full((eff_rows * tile_h, cols * tile_w, 3), (16, 18, 24), dtype=np.uint8)
        for idx, (_f, ov) in enumerate(sub):
            r, c = divmod(idx, cols)
            resized = cv2.resize(ov, (tile_w, tile_h), interpolation=cv2.INTER_AREA)
            canvas[r * tile_h : (r + 1) * tile_h, c * tile_w : (c + 1) * tile_w] = resized
        p_path = out_dir / f"{sample_id}_kf_sheet_{pi:03d}.jpg"
        q, sz = write_capped_image(p_path, canvas, max_bytes=640_000)
        pages.append(
            {
                "page_idx": pi,
                "path": str(p_path),
                "frame_indices": [int(x[0]) for x in sub],
                "quality": q,
                "bytes": sz,
            }
        )
    return pages


# ---------------------------------------------------------------------------
# Main Stage 0 Runner
# ---------------------------------------------------------------------------


def run_m1_stage0(
    sample_id: str,
    *,
    start_frame: int = 0,
    end_frame: Optional[int] = None,
    work_dir: Path,
    battle_root: Optional[Path] = None,
    method_id: str = "M1_kf_track",
    workers: int = 8,
    agnostic_conf: float = 0.08,
    max_kf_gap: Optional[int] = None,
    cum_flow_trigger: float = 36.0,
) -> Dict[str, Any]:
    started_utc = utc_now_iso()
    t_total_0 = time.perf_counter()

    work_dir.mkdir(parents=True, exist_ok=True)
    eff_battle_root = resolve_battle_root(battle_root)
    ws = BattleDatasetWorkspace(eff_battle_root)
    assist = AssistService(battle_root=eff_battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        f_start = max(0, int(start_frame))
        f_end = min(store.frame_count - 1, int(end_frame) if end_frame is not None else store.frame_count - 1)
        total_window = f_end - f_start + 1
        roles = assist.resolve_formation_roles(store.formation, store.yolo_class_names)
        main_names = [r["name"] for r in roles if r["role"] == "main"]
        support_names = [r["name"] for r in roles if r["role"] == "support"]

        # 1) Parallel frame analysis (decode + safe HUD + MAD + flow)
        t_ana_0 = time.perf_counter()
        eff_workers = max(1, min(workers, total_window // 20 + 1))
        chunk_sz = math.ceil(total_window / float(eff_workers))
        chunks = [
            (str(store.sample_dir), f_start + i * chunk_sz, min(f_end, f_start + (i + 1) * chunk_sz - 1))
            for i in range(eff_workers)
            if f_start + i * chunk_sz <= f_end
        ]
        analysis_rows: List[Dict[str, Any]] = []
        if len(chunks) == 1:
            analysis_rows = _analyze_chunk_worker(chunks[0])
        else:
            with concurrent.futures.ProcessPoolExecutor(max_workers=len(chunks)) as ex:
                for chunk_res in ex.map(_analyze_chunk_worker, chunks):
                    analysis_rows.extend(chunk_res)
        analysis_rows.sort(key=lambda r: int(r["frame_idx"]))
        t_ana_sec = time.perf_counter() - t_ana_0

        # 2) Segmentation & adaptive keyframe selection
        seg_info = build_segments_and_keyframes(
            analysis_rows,
            slot_count=store.slot_count,
            cum_flow_trigger=cum_flow_trigger,
            max_kf_gap=max_kf_gap,
        )
        keyframes = list(seg_info["keyframes"])
        phase_by_f = {int(r["frame_idx"]): str(r["phase"]) for r in analysis_rows}

        # 3) Parallel cold-start proposal + parallel WebP rendering on keyframes ONLY (zero duplicate decode!)
        t_prop_0 = time.perf_counter()
        raw_dir = work_dir / "kf_raw"
        ov_dir = work_dir / "kf_overlay"
        raw_dir.mkdir(parents=True, exist_ok=True)
        ov_dir.mkdir(parents=True, exist_ok=True)

        proposals_by_f: Dict[int, Dict[str, Any]] = {}
        if keyframes:
            p_workers = max(1, min(workers, len(keyframes)))
            kf_chunks = [keyframes[i::p_workers] for i in range(p_workers)]
            kf_tasks = [
                (
                    str(store.sample_dir),
                    str(eff_battle_root),
                    sub_kf,
                    list(store.formation),
                    list(store.yolo_class_names),
                    int(store.slot_count),
                    float(agnostic_conf),
                    str(raw_dir),
                    str(ov_dir),
                    sample_id,
                    main_names,
                    {k: phase_by_f.get(k, "COMBAT_HUD") for k in sub_kf},
                )
                for sub_kf in kf_chunks
                if sub_kf
            ]
            if len(kf_tasks) == 1:
                for item in _propose_keyframes_worker(kf_tasks[0]):
                    proposals_by_f[int(item["frame_idx"])] = item
            else:
                with concurrent.futures.ProcessPoolExecutor(max_workers=len(kf_tasks)) as ex:
                    for part in ex.map(_propose_keyframes_worker, kf_tasks):
                        for item in part:
                            proposals_by_f[int(item["frame_idx"])] = item
        t_prop_sec = time.perf_counter() - t_prop_0

        # 4) Lightweight formation header + non-combat verification sheet + 2x2 contact sheets
        t_ren_0 = time.perf_counter()
        hdr_img, _legend = assist.renderer.build_formation_header_image(store.formation, store.yolo_class_names)
        hdr_path = work_dir / f"{sample_id}_formation.png"
        write_image_fast(hdr_path, hdr_img)

        nc_pages = render_noncombat_verify_sheets(store, seg_info["noncombat_spans"], work_dir / "noncombat", sample_id)

        kf_records: List[Dict[str, Any]] = []
        ov_for_sheets: List[Tuple[int, np.ndarray]] = []
        for f in keyframes:
            prop = proposals_by_f.get(f)
            if prop is None or not prop.get("overlay_path"):
                continue
            ov_img = cv2.imread(prop["overlay_path"])
            if ov_img is not None:
                ov_for_sheets.append((f, ov_img))
            kf_records.append(
                {
                    "frame_idx": int(f),
                    "phase": phase_by_f.get(f, "COMBAT_HUD"),
                    "raw_path": prop["raw_path"],
                    "overlay_path": prop["overlay_path"],
                    "body_candidates": prop["body_candidates"],
                    "hp_bar_candidates": prop["hp_bar_candidates"],
                }
            )
        kf_sheets = render_keyframe_contact_sheets(ov_for_sheets, work_dir / "kf_sheets", sample_id)
        t_ren_sec = time.perf_counter() - t_ren_0

        total_elapsed = time.perf_counter() - t_total_0
        finished_utc = utc_now_iso()
        net_frames = int(seg_info["dedup_frame_count"])
        stage0_fph = round(net_frames / (total_elapsed / 3600.0), 2) if total_elapsed > 0 else 0.0
        leverage_est = round(net_frames / max(1, len(keyframes)), 2)

        plan_doc = {
            "schema_version": "baas.m1_stage0_plan.v1",
            "method_id": method_id,
            "sample_id": sample_id,
            "battle_root": str(eff_battle_root),
            "yolo_vocab_count": len(store.yolo_class_names),
            "slot_count": int(store.slot_count),
            "width": int(store.width),
            "height": int(store.height),
            "window": [f_start, f_end],
            "formation": list(store.formation),
            "formation_main": main_names,
            "formation_letter_map": {chr(65 + i): nm for i, nm in enumerate(main_names)},
            "formation_support": support_names,
            "formation_header_path": str(hdr_path),
            "stats": {
                "total_window_frames": total_window,
                "dedup_net_frames": net_frames,
                "combat_frames": int(seg_info["combat_frame_count"]),
                "noncombat_frames": int(seg_info["noncombat_frame_count"]),
                "combat_segments_count": len(seg_info["combat_segments"]),
                "noncombat_spans_count": len(seg_info["noncombat_spans"]),
                "keyframe_count": len(keyframes),
                "estimated_leverage_ratio": leverage_est,
                "avg_body_cands_per_kf": round(
                    sum(len(k["body_candidates"]) for k in kf_records) / max(1, len(kf_records)), 2
                ),
                "avg_hp_cands_per_kf": round(
                    sum(len(k["hp_bar_candidates"]) for k in kf_records) / max(1, len(kf_records)), 2
                ),
            },
            "timings_sec": {
                "analyze_sec": round(t_ana_sec, 3),
                "propose_kf_sec": round(t_prop_sec, 3),
                "render_sec": round(t_ren_sec, 3),
                "total_stage0_sec": round(total_elapsed, 3),
                "stage0_frames_per_hour": stage0_fph,
            },
            "noncombat_verify_pages": nc_pages,
            "keyframe_contact_sheets": kf_sheets,
            "combat_segments": seg_info["combat_segments"],
            "noncombat_spans": seg_info["noncombat_spans"],
            "dup_entity_map": seg_info["dup_entity_map"],
            "keyframes": kf_records,
            "frame_analysis": analysis_rows,
        }
        plan_path = work_dir / f"{sample_id}_stage0_plan.json"
        atomic_write_json(plan_path, plan_doc)

        meta_path = work_dir / f"{sample_id}_stage0.meta.json"
        emit_shard_meta(
            meta_path,
            method_id=method_id,
            sample_id=sample_id,
            shard_id=f"stage0_f{f_start}_{f_end}",
            source_stage="prelabel",
            agent_id="m1_stage0_prepare",
            model_name="train4_tierB+ground_hp_bars+safe_hud",
            started_at_utc=started_utc,
            finished_at_utc=finished_utc,
            wall_elapsed_sec=total_elapsed,
            net_frames_covered=net_frames,
            visually_inspected_frames=0,
            propagated_frames=0,
            stage_timings_sec={
                "stage0_prep_sec": total_elapsed,
                "analyze_sec": t_ana_sec,
                "propose_kf_sec": t_prop_sec,
                "render_sec": t_ren_sec,
            },
            extra={
                "plan_path": str(plan_path),
                "keyframe_count": len(keyframes),
                "estimated_leverage_ratio": leverage_est,
                "noncombat_spans": len(seg_info["noncombat_spans"]),
                "combat_segments": len(seg_info["combat_segments"]),
            },
        )
        return {
            "status": "ok",
            "plan_path": str(plan_path),
            "meta_path": str(meta_path),
            "stats": plan_doc["stats"],
            "timings_sec": plan_doc["timings_sec"],
        }
    finally:
        ws.close_all()


def main() -> int:
    p = argparse.ArgumentParser(description="M1 Stage 0 parallel segmentation & cold-start keyframe proposer.")
    p.add_argument("--sample-id", required=True)
    p.add_argument("--start-frame", type=int, default=0)
    p.add_argument("--end-frame", type=int, default=None)
    p.add_argument("--work-dir", type=Path, default=None, help="Explicit output directory for this sample (overrides --work-root/renders/campaign_m2/<sample_id>).")
    p.add_argument("--battle-root", type=Path, default=None, help="Read-only battle dataset root (default: BAAS_BATTLE_ROOT or D:).")
    p.add_argument("--work-root", type=Path, default=None, help="Isolated annotation work root used when --work-dir is omitted.")
    p.add_argument("--method-id", default="M1_kf_track")
    p.add_argument("--workers", type=int, default=8)
    p.add_argument("--agnostic-conf", type=float, default=0.08)
    p.add_argument("--max-kf-gap", type=int, default=None)
    p.add_argument("--cum-flow-trigger", type=float, default=36.0)
    ns = p.parse_args()

    eff_work_dir = ns.work_dir if ns.work_dir is not None else (resolve_work_root(ns.work_root) / "renders" / "campaign_m2" / ns.sample_id)
    res = run_m1_stage0(
        ns.sample_id,
        start_frame=ns.start_frame,
        end_frame=ns.end_frame,
        work_dir=eff_work_dir,
        battle_root=ns.battle_root,
        method_id=ns.method_id,
        workers=ns.workers,
        agnostic_conf=ns.agnostic_conf,
        max_kf_gap=ns.max_kf_gap,
        cum_flow_trigger=ns.cum_flow_trigger,
    )
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
