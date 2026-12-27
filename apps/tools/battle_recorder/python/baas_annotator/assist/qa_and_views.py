"""100,000-Frame Vectorized Automated QA (`QA-01..07`), HUD Phase Scanner & V1–V4 Renderer.

All CSR box checks (`QA-01..07`) use pure vectorized NumPy array operations with
zero Python per-frame loops so scanning `T = 100,000` frames / `400,000` boxes
completes in `< 80 ms`.

Visual Prompting Views (saved as WebP in `%LOCALAPPDATA%/baas-battle-annotator/cache/ai_views/`):
- V1 `formation_header`: SchaleDB `Main` `[A]..[F]` reference outfit cards + `[SUPPORT]` strip.
- V2 `som_frame`: HUD-dimmed arena with exterior `#1..#N` box pills + `R1..R6, C1..C10` grid ruler.
- V3 `crop_grid`: `1024`-wide contact sheet pairing V1 header with up to 36 `1:1` `160x192` crops.
- V4 `temporal_strip`: `5..7`-frame `1:1` `224x224` trajectory-centered filmstrip (`t-2k..t+2k`).
"""

from __future__ import annotations

import hashlib
import json
import math
import os
import tempfile
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

from .pixel_review import (
    detect_high_risk_review_targets,
    detect_ui_distractions,
    enhance_crop_clahe,
    render_edge_audit_triplet,
)
from .schaledb import TS_SUMMON_ALLOWLIST, SchaleDbCatalog, get_default_schaledb
from .yolo_manager import default_appdata_dir

LABEL_SOURCE_UNLABELED = 0
LABEL_SOURCE_AUTO_PRELABEL = 1
LABEL_SOURCE_HUMAN_VERIFIED = 2
LABEL_SOURCE_HUMAN_SKIP = 3
VALID_MASK_YOLO_BOXES = 0x10


# ---------------------------------------------------------------------------
# Deterministic Combat HUD / EX Cut-In Classifier (ported from audit_and_clean_mcap.py)
# ---------------------------------------------------------------------------

def _sky_blue_ratio(frame: np.ndarray, x1: int, y1: int, x2: int, y2: int) -> float:
    roi = frame[y1:y2, x1:x2]
    b = roi[:, :, 0].astype(np.int16)
    r = roi[:, :, 2].astype(np.int16)
    return float(((b > 190) & ((b - r) > 55)).mean())


def is_battle_pause_button(frame: np.ndarray) -> bool:
    """Top-right Pause || button present on 3-slot & 5-slot active combat screens (1280x720)."""
    h, w = frame.shape[:2]
    if w < 1260 or h < 700:
        frame = cv2.resize(frame, (1280, 720), interpolation=cv2.INTER_NEAREST)
    pts = ((1216, 48), (1227, 48), (1237, 48), (1248, 48))
    rgbs = (
        (200, 255, 200, 255, 210, 255),
        (20, 95, 40, 120, 70, 150),
        (20, 95, 40, 120, 70, 150),
        (200, 255, 200, 255, 210, 255),
    )
    for (x, y), (r1, r2, g1, g2, b1, b2) in zip(pts, rgbs):
        b, g, r = int(frame[y, x, 0]), int(frame[y, x, 1]), int(frame[y, x, 2])
        if not (r1 <= r <= r2 and g1 <= g <= g2 and b1 <= b <= b2):
            return False
    return True


def is_pause_modal(frame: np.ndarray) -> bool:
    if is_battle_pause_button(frame):
        return False
    hdr_l = frame[118:146, 470:580]
    hdr_r = frame[118:146, 700:810]
    left_rim = frame[180:560, 276:292]
    if float(hdr_l.mean()) < 220.0 or float(hdr_r.mean()) < 220.0:
        return False
    if float(left_rim.mean()) < 215.0 or float(left_rim.std()) > 28.0:
        return False
    if float(frame[180:470, 270:1010].mean()) <= 175.0:
        return False
    return (
        _sky_blue_ratio(frame, 290, 515, 460, 565) >= 0.35
        and _sky_blue_ratio(frame, 480, 515, 650, 565) >= 0.35
        and _sky_blue_ratio(frame, 665, 515, 835, 565) >= 0.35
    )


def is_black_or_loading(frame: np.ndarray) -> bool:
    mean_v = float(frame.mean())
    std_v = float(frame.std())
    return mean_v < 12.0 or (mean_v < 25.0 and std_v < 12.0)


def is_result_or_menu_screen(frame: np.ndarray) -> bool:
    if is_battle_pause_button(frame):
        return False
    for x1, y1, x2, y2 in ((540, 625, 740, 680), (1060, 620, 1220, 680)):
        roi = frame[y1:y2, x1:x2]
        b = roi[:, :, 0].astype(np.int16)
        g = roi[:, :, 1].astype(np.int16)
        r = roi[:, :, 2].astype(np.int16)
        if float(((r > 195) & (g > 180) & (b < 125)).mean()) >= 0.45:
            return True
    top_left = frame[30:95, 40:260]
    return float(top_left.mean()) > 225.0 and float(frame[595:705, 1200:1265].mean()) < 100.0


def is_active_combat_hud(frame: np.ndarray) -> bool:
    if not is_battle_pause_button(frame) or is_pause_modal(frame):
        return False
    speed_mean = float(frame[595:635, 1205:1265].mean())
    auto_mean = float(frame[655:700, 1205:1265].mean())
    return speed_mean >= 95.0 and auto_mean >= 90.0


def classify_combat_frame_bgr(frame: Optional[np.ndarray]) -> str:
    """Return `'COMBAT_HUD' | 'NO_HUD_ANIM' | 'PAUSE_MODAL' | 'BLACK_LOADING' | 'RESULT_OR_MENU' | 'DROPPED'`."""
    if frame is None:
        return "DROPPED"
    if frame.shape[1] != 1280 or frame.shape[0] != 720:
        frame = cv2.resize(frame, (1280, 720), interpolation=cv2.INTER_NEAREST)
    if is_pause_modal(frame):
        return "PAUSE_MODAL"
    if is_active_combat_hud(frame):
        return "COMBAT_HUD"
    if is_black_or_loading(frame):
        return "BLACK_LOADING"
    if is_result_or_menu_screen(frame):
        return "RESULT_OR_MENU"
    return "NO_HUD_ANIM"


def detect_noncombat_spans(
    frame_count: int,
    read_frame_fn: Callable[[int], Optional[np.ndarray]],
    ref_frame: Optional[Sequence[int] | np.ndarray] = None,
    start_frame: int = 0,
    end_frame: Optional[int] = None,
    step_scan: int = 3,
) -> Dict[str, Any]:
    """Scan `[start_frame, end_frame]` with entity-deduplicated coarse-to-boundary refinement."""
    if frame_count <= 0:
        return {"spans": [], "noncombat_spans": [], "phase_by_frame": []}
    s_f = max(0, int(start_frame))
    e_f = min(frame_count - 1, int(end_frame) if end_frame is not None else frame_count - 1)
    if e_f < s_f:
        return {"spans": [], "noncombat_spans": [], "phase_by_frame": []}

    entity_cache: Dict[int, str] = {}

    def _classify_tick(t: int) -> str:
        eid = int(ref_frame[t]) if ref_frame is not None and t < len(ref_frame) else t
        if eid < 0:
            return "DROPPED"
        if eid in entity_cache:
            return entity_cache[eid]
        cls_tag = classify_combat_frame_bgr(read_frame_fn(t))
        entity_cache[eid] = cls_tag
        return cls_tag

    step = max(1, int(step_scan))
    probe_ticks = sorted(
        set(range(s_f, min(e_f + 1, s_f + 15)))
        | set(range(max(s_f, e_f - 30), e_f + 1))
        | set(range(s_f, e_f + 1, step))
    )
    tick_cls: Dict[int, str] = {t: _classify_tick(t) for t in probe_ticks}

    for st in [t for t, c in list(tick_cls.items()) if c != "COMBAT_HUD"]:
        for t in range(max(s_f, st - step * 2), min(e_f + 1, st + step * 2 + 1)):
            if t not in tick_cls:
                tick_cls[t] = _classify_tick(t)

    phases = [tick_cls.get(t, "COMBAT_HUD") for t in range(s_f, e_f + 1)]
    spans: List[Dict[str, Any]] = []
    cur_p = phases[0]
    run_s = s_f
    for offset in range(1, len(phases)):
        p = phases[offset]
        if p != cur_p:
            run_e = s_f + offset - 1
            length = run_e - run_s + 1
            spans.append(
                {
                    "start_frame": run_s,
                    "end_frame": run_e,
                    "frame_count": length,
                    "phase": cur_p,
                    "is_ex_cutin_candidate": cur_p == "NO_HUD_ANIM" and 6 <= length <= 120,
                }
            )
            cur_p = p
            run_s = s_f + offset
    run_e = e_f
    length = run_e - run_s + 1
    spans.append(
        {
            "start_frame": run_s,
            "end_frame": run_e,
            "frame_count": length,
            "phase": cur_p,
            "is_ex_cutin_candidate": cur_p == "NO_HUD_ANIM" and 6 <= length <= 120,
        }
    )

    noncombat = [sp for sp in spans if sp["phase"] != "COMBAT_HUD"]
    return {
        "start_frame": s_f,
        "end_frame": e_f,
        "spans": spans,
        "noncombat_spans": noncombat,
        "phase_by_frame": phases,
    }


# ---------------------------------------------------------------------------
# Vectorized 100,000-Frame Automated QA Engine (`QA-01..07`)
# ---------------------------------------------------------------------------

def compute_csr_slice_digest(
    offsets: np.ndarray,
    yolo_cls: np.ndarray,
    yolo_cx: np.ndarray,
    yolo_cy: np.ndarray,
    yolo_w: np.ndarray,
    yolo_h: np.ndarray,
    start_frame: int,
    end_frame: int,
) -> str:
    """Compute deterministic SHA-256 of CSR boxes in `[start_frame..end_frame]` (matches ColumnarSampleStore)."""
    if len(offsets) <= 1 or end_frame < start_frame:
        return ""
    max_f = len(offsets) - 2
    s = max(0, min(int(start_frame), max_f))
    e = max(s, min(int(end_frame), max_f))
    b0, b1 = int(offsets[s]), int(offsets[e + 1])
    h = hashlib.sha256()
    h.update((offsets[s : e + 2] - b0).astype("<i4").tobytes())
    h.update(yolo_cls[b0:b1].astype("<i4").tobytes())
    h.update(np.round(yolo_cx[b0:b1], 5).astype("<f4").tobytes())
    h.update(np.round(yolo_cy[b0:b1], 5).astype("<f4").tobytes())
    h.update(np.round(yolo_w[b0:b1], 5).astype("<f4").tobytes())
    h.update(np.round(yolo_h[b0:b1], 5).astype("<f4").tobytes())
    return h.hexdigest()


def _coalesce_frames_to_ranges(frames: np.ndarray, max_gap: int = 3) -> List[Tuple[int, int]]:
    if len(frames) == 0:
        return []
    uniq = np.unique(frames.astype(np.int64))
    if len(uniq) == 1:
        f0 = int(uniq[0])
        return [(f0, f0)]
    splits = np.flatnonzero(np.diff(uniq) > max_gap) + 1
    groups = np.split(uniq, splits)
    return [(int(g[0]), int(g[-1])) for g in groups if len(g) > 0]


def _vectorized_iou_arrays(
    cx1: np.ndarray,
    cy1: np.ndarray,
    w1: np.ndarray,
    h1: np.ndarray,
    cx2: np.ndarray,
    cy2: np.ndarray,
    w2: np.ndarray,
    h2: np.ndarray,
) -> Tuple[np.ndarray, np.ndarray]:
    """Vectorized `(iou, iomin)` across paired 1D box arrays."""
    ax1, ay1 = cx1 - 0.5 * w1, cy1 - 0.5 * h1
    ax2, ay2 = cx1 + 0.5 * w1, cy1 + 0.5 * h1
    bx1, by1 = cx2 - 0.5 * w2, cy2 - 0.5 * h2
    bx2, by2 = cx2 + 0.5 * w2, cy2 + 0.5 * h2

    iw = np.maximum(0.0, np.minimum(ax2, bx2) - np.maximum(ax1, bx1))
    ih = np.maximum(0.0, np.minimum(ay2, by2) - np.maximum(ay1, by1))
    inter = iw * ih
    area1 = np.maximum(1e-9, w1 * h1)
    area2 = np.maximum(1e-9, w2 * h2)
    union = np.maximum(1e-9, area1 + area2 - inter)
    min_a = np.maximum(1e-9, np.minimum(area1, area2))
    return inter / union, inter / min_a


def run_qa_scan(
    *,
    sample_id: str,
    frame_count: int,
    label_source: np.ndarray,
    valid_mask: np.ndarray,
    yolo_box_offset: np.ndarray,
    yolo_cls: np.ndarray,
    yolo_cx: np.ndarray,
    yolo_cy: np.ndarray,
    yolo_w: np.ndarray,
    yolo_h: np.ndarray,
    yolo_conf: Optional[np.ndarray] = None,
    class_names: Sequence[str] = (),
    formation: Sequence[str] = (),
    enemy_formation: Sequence[str] = (),
    has_enemy_students: Optional[bool] = None,
    known_students: Optional[Sequence[str] | set[str]] = None,
    slot_count: int = 3,
    img_width: int = 1280,
    img_height: int = 720,
    ref_frame: Optional[np.ndarray] = None,
    phase_by_frame: Optional[Sequence[str]] = None,
    label_sha256: str = "",
    schaledb: Optional[SchaleDbCatalog] = None,
    max_issues_per_rule: int = 40,
) -> Dict[str, Any]:
    """Run vectorized `QA-01..07` checks over up to 100,000+ frames and return `baas.ai_review.v1` report."""
    catalog = schaledb or get_default_schaledb()
    T = int(frame_count)
    src = np.asarray(label_source, dtype=np.uint8) if len(label_source) == T else np.zeros(T, dtype=np.uint8)
    msk = np.asarray(valid_mask, dtype=np.uint8) if len(valid_mask) == T else np.zeros(T, dtype=np.uint8)
    offsets = (
        np.asarray(yolo_box_offset, dtype=np.int64)
        if len(yolo_box_offset) == T + 1
        else np.zeros(T + 1, dtype=np.int64)
    )
    cls_arr = np.asarray(yolo_cls, dtype=np.int32)
    cx_arr = np.asarray(yolo_cx, dtype=np.float32)
    cy_arr = np.asarray(yolo_cy, dtype=np.float32)
    w_arr = np.asarray(yolo_w, dtype=np.float32)
    h_arr = np.asarray(yolo_h, dtype=np.float32)
    n_boxes = len(cls_arr)
    conf_arr = (
        np.asarray(yolo_conf, dtype=np.float32)
        if yolo_conf is not None and len(yolo_conf) == n_boxes
        else np.ones(n_boxes, dtype=np.float32)
    )

    box_counts = (offsets[1:] - offsets[:-1]).astype(np.int32)
    labeled_mask = ((src == LABEL_SOURCE_AUTO_PRELABEL) | (src == LABEL_SOURCE_HUMAN_VERIFIED)) & (
        (msk & VALID_MASK_YOLO_BOXES) != 0
    )
    n_labeled = int(labeled_mask.sum())
    frame_of_box = np.repeat(np.arange(T, dtype=np.int32), box_counts) if n_boxes > 0 else np.empty(0, dtype=np.int32)
    active_box_mask = labeled_mask[frame_of_box] if n_boxes > 0 else np.empty(0, dtype=bool)

    roles = catalog.resolve_formation_roles(formation, class_names)
    formation_counts: Dict[str, int] = {}
    for fn in formation:
        canon = catalog.canonicalize_name(fn) or fn
        formation_counts[canon] = formation_counts.get(canon, 0) + 1
    enemy_counts: Dict[str, int] = {}
    for ef in enemy_formation:
        canon = catalog.canonicalize_name(ef) or ef
        enemy_counts[canon] = enemy_counts.get(canon, 0) + 1
    eff_has_enemy = bool(has_enemy_students) if has_enemy_students is not None else bool(enemy_counts)

    main_names = [r["name"] for r in roles if r["role"] == "main"]
    support_non_ts = {r["name"] for r in roles if r["role"] == "support" and not r["is_ts_summoner"]}
    ally_on_field_counts = {k: v for k, v in formation_counts.items() if k not in support_non_ts}

    known_student_set: Optional[set[str]] = None
    if known_students is not None:
        known_student_set = set()
        for ks in known_students:
            s_ks = str(ks).strip()
            if s_ks:
                known_student_set.add(s_ks)
                canon_ks = catalog.canonicalize_name(s_ks)
                if canon_ks:
                    known_student_set.add(canon_ks)

    def _is_known_student_name(cname: str) -> bool:
        if known_student_set is not None:
            if cname in known_student_set:
                return True
            canon_c = catalog.canonicalize_name(cname)
            return bool(canon_c and canon_c in known_student_set)
        if catalog.is_loaded:
            return catalog.is_known_student(cname)
        return False

    num_vocab = max(len(class_names), int(cls_arr.max()) + 1 if n_boxes > 0 else 0)
    cname_of = [class_names[i] if i < len(class_names) else f"class_{i}" for i in range(num_vocab)]
    id_by_name = {name: idx for idx, name in enumerate(cname_of)}
    is_hbar_lut = np.array(
        [i < len(cname_of) and cname_of[i] == "stu_h_bar" for i in range(max(num_vocab, 1))],
        dtype=bool,
    )

    issues: List[Dict[str, Any]] = []
    seq = 1

    def _emit(
        rule_id: str,
        severity: str,
        s_f: int,
        e_f: int,
        message: str,
        proposed_patch: Optional[Dict[str, Any]] = None,
        anchor_f: Optional[int] = None,
    ) -> None:
        nonlocal seq
        af = int(anchor_f if anchor_f is not None else ((s_f + e_f) // 2))
        tgt_src = int(src[af]) if 0 <= af < T and int(src[af]) in (1, 2) else 1
        digest = compute_csr_slice_digest(offsets, cls_arr, cx_arr, cy_arr, w_arr, h_arr, s_f, e_f)
        prop_boxes: Optional[List[Dict[str, Any]]] = None
        if isinstance(proposed_patch, Mapping):
            if proposed_patch.get("op") == "upsert_box" and isinstance(proposed_patch.get("box"), Mapping):
                prop_boxes = [dict(proposed_patch["box"])]
            elif proposed_patch.get("op") == "replace_frame_boxes" and isinstance(proposed_patch.get("boxes"), list):
                prop_boxes = [dict(b) for b in proposed_patch["boxes"]]
        entry: Dict[str, Any] = {
            "id": f"qa-{seq:04d}",
            "rule_id": rule_id,
            "severity": severity,
            "status": "open",
            "target_label_source": tgt_src,
            "start_frame": int(s_f),
            "end_frame": int(e_f),
            "anchor_frame": af,
            "anchor_frame_box_digest": digest,
            "evidence_view": None,
            "message": message,
            "proposed_patch": proposed_patch,
            "stale": False,
            "resolution_note": "",
        }
        if prop_boxes is not None:
            entry["proposed_boxes"] = prop_boxes
        issues.append(entry)
        seq += 1

    # ------------------------------------------------------------------
    # QA-01: Out-of-Formation & Off-Field Support Class Hallucinations
    # ------------------------------------------------------------------
    if (formation or enemy_counts or eff_has_enemy) and n_boxes > 0 and num_vocab > 0:
        allowed_lut = np.zeros(num_vocab, dtype=bool)
        off_support_lut = np.zeros(num_vocab, dtype=bool)
        for cid, cname in enumerate(cname_of):
            if cname == "stu_h_bar":
                allowed_lut[cid] = True
            elif not eff_has_enemy:
                if cname in formation_counts:
                    if cname in support_non_ts:
                        off_support_lut[cid] = True
                    else:
                        allowed_lut[cid] = True
            elif enemy_counts:
                # Explicit enemy roster: allow ally on-field union enemy_formation (exempting enemy Support).
                if cname in enemy_counts:
                    allowed_lut[cid] = True
                elif cname in formation_counts:
                    if cname in support_non_ts:
                        off_support_lut[cid] = True
                    else:
                        allowed_lut[cid] = True
            else:
                # Fallback enemy-student stage without explicit enemy_formation: allow all known SchaleDB students,
                # still blocking non-students / mobs / typos.
                if cname in formation_counts or _is_known_student_name(cname):
                    allowed_lut[cid] = True

        # Determine which Main Strikers have 0 boxes across the sample (candidate relabel targets)
        present_cids = set(np.unique(cls_arr[active_box_mask]).tolist())
        missing_mains = [m for m in main_names if id_by_name.get(m, -1) not in present_cids]

        bad_out_mask = active_box_mask & (~allowed_lut[cls_arr]) & (~off_support_lut[cls_arr])
        if np.any(bad_out_mask):
            for bad_cid in np.unique(cls_arr[bad_out_mask]):
                b_frames = frame_of_box[bad_out_mask & (cls_arr == bad_cid)]
                ranges = _coalesce_frames_to_ranges(b_frames, max_gap=5)[:max_issues_per_rule]
                bad_name = cname_of[int(bad_cid)]
                for s_f, e_f in ranges:
                    patch: Optional[Dict[str, Any]] = None
                    if not eff_has_enemy and len(missing_mains) == 1:
                        tgt_name = missing_mains[0]
                        patch = {
                            "op": "relabel_box_class_range",
                            "start_frame": s_f,
                            "end_frame": e_f,
                            "from_cls_id": int(bad_cid),
                            **(
                                {"to_cls_id": int(id_by_name[tgt_name])}
                                if tgt_name in id_by_name
                                else {"to_cls_name": tgt_name}
                            ),
                        }
                    if enemy_counts:
                        msg = (
                            f"Out-of-formation class '{bad_name}' (id={int(bad_cid)}) not in ally squad "
                            f"{list(formation)} or enemy squad {list(enemy_formation)}."
                        )
                    elif eff_has_enemy:
                        msg = (
                            f"Non-student or unknown class '{bad_name}' (id={int(bad_cid)}) boxed on "
                            f"enemy-student stage (only ally/enemy SchaleDB students allowed)."
                        )
                    else:
                        msg = f"Out-of-formation class '{bad_name}' (id={int(bad_cid)}) not in squad {list(formation)}."
                    _emit(
                        "QA-01_OUT_OF_FORMATION",
                        "error",
                        s_f,
                        e_f,
                        msg,
                        proposed_patch=patch,
                    )

        bad_sup_mask = active_box_mask & off_support_lut[cls_arr]
        if np.any(bad_sup_mask):
            for sup_cid in np.unique(cls_arr[bad_sup_mask]):
                s_frames = frame_of_box[bad_sup_mask & (cls_arr == sup_cid)]
                for s_f, e_f in _coalesce_frames_to_ranges(s_frames, max_gap=5)[:max_issues_per_rule]:
                    _emit(
                        "QA-01B_OFF_FIELD_SUPPORT",
                        "error",
                        s_f,
                        e_f,
                        f"Off-field Special '{cname_of[int(sup_cid)]}' (Support, non-TS) boxed on 3D battlefield.",
                        proposed_patch={
                            "op": "delete_boxes_in_range",
                            "start_frame": s_f,
                            "end_frame": e_f,
                            "cls_id": int(sup_cid),
                        },
                    )

    # ------------------------------------------------------------------
    # QA-02: Missing Formation `Main` Striker Across Session / >90f Mid-Battle Gap
    # ------------------------------------------------------------------
    if main_names and n_labeled >= 10:
        first_labeled = int(np.flatnonzero(labeled_mask)[0])
        last_labeled = int(np.flatnonzero(labeled_mask)[-1])
        for m_name in main_names:
            mcid = id_by_name.get(m_name)
            if mcid is None:
                _emit(
                    "QA-02_MISSING_MAIN_STRIKER",
                    "warning",
                    first_labeled,
                    last_labeled,
                    f"On-field Striker '{m_name}' is unregistered in yolo_classes.yaml and has 0 labeled boxes.",
                )
                continue
            m_frames = np.unique(frame_of_box[active_box_mask & (cls_arr == mcid)])
            ratio = len(m_frames) / float(max(1, n_labeled))
            if ratio < 0.15:
                _emit(
                    "QA-02_MISSING_MAIN_STRIKER",
                    "warning",
                    first_labeled,
                    last_labeled,
                    f"On-field Striker '{m_name}' (id={mcid}) appears in only {len(m_frames)}/{n_labeled} ({ratio:.1%}) labeled frames.",
                )
            elif len(m_frames) >= 2:
                gaps = np.diff(m_frames)
                big_gaps = np.flatnonzero(gaps > 90)
                for gi in big_gaps[:max_issues_per_rule]:
                    gs, ge = int(m_frames[gi] + 1), int(m_frames[gi + 1] - 1)
                    # Only flag if intermediate frames were actually labeled
                    if int(labeled_mask[gs : ge + 1].sum()) >= 30:
                        _emit(
                            "QA-02_MID_BATTLE_DROPOUT",
                            "warning",
                            gs,
                            ge,
                            f"Striker '{m_name}' vanishes for {ge - gs + 1} frames ({gs}..{ge}) and reappears at frame {ge + 1}.",
                        )

    # ------------------------------------------------------------------
    # QA-03: Per-Frame Cardinality Violation & High-IoU Duplicate Boxes
    # ------------------------------------------------------------------
    multi_instance_cids: set[int] = set()
    if n_boxes >= 2:
        act_idx = np.flatnonzero(active_box_mask)
        if len(act_idx) >= 2:
            f_act = frame_of_box[act_idx]
            c_act = cls_arr[act_idx]
            # 3A: Same-class cardinality (`count(c, t) > max_allowed(c)`)
            order_cf = np.lexsort((f_act, c_act))
            f_s = f_act[order_cf]
            c_s = c_act[order_cf]
            change = np.empty(len(f_s) + 1, dtype=bool)
            change[0] = True
            change[-1] = True
            change[1:-1] = (f_s[1:] != f_s[:-1]) | (c_s[1:] != c_s[:-1])
            bounds = np.flatnonzero(change)
            run_lens = bounds[1:] - bounds[:-1]
            dup_runs = np.flatnonzero(run_lens > 1)
            if len(dup_runs) > 0:
                max_allowed_lut = np.ones(max(num_vocab, 1), dtype=np.int32)
                for cid, cname in enumerate(cname_of):
                    if cname == "stu_h_bar":
                        max_allowed_lut[cid] = 12
                    elif eff_has_enemy:
                        if enemy_counts:
                            ally_c = ally_on_field_counts.get(cname, 0)
                            enemy_c = enemy_counts.get(cname, 0)
                            max_allowed_lut[cid] = max(1, ally_c + enemy_c)
                        elif cname in formation_counts or _is_known_student_name(cname):
                            max_allowed_lut[cid] = 2
                    elif cname in formation_counts:
                        max_allowed_lut[cid] = max(1, formation_counts[cname])
                dup_frames_by_cls: Dict[int, List[int]] = {}
                for ri in dup_runs:
                    b_start = int(bounds[ri])
                    cid_v = int(c_s[b_start])
                    if not is_hbar_lut[cid_v] and int(max_allowed_lut[cid_v]) > 1:
                        multi_instance_cids.add(cid_v)
                    if int(run_lens[ri]) > int(max_allowed_lut[cid_v]):
                        dup_frames_by_cls.setdefault(cid_v, []).append(int(f_s[b_start]))
                for cid_v, d_frames in dup_frames_by_cls.items():
                    for s_f, e_f in _coalesce_frames_to_ranges(np.asarray(d_frames), max_gap=2)[:max_issues_per_rule]:
                        _emit(
                            "QA-03_SAME_CLASS_DUPLICATE",
                            "error",
                            s_f,
                            e_f,
                            f"Duplicate boxes of class '{cname_of[cid_v]}' (id={cid_v}) within the same frame "
                            f"(limit={int(max_allowed_lut[cid_v])}).",
                        )

            # 3B: Intra-frame box overlap (`IoU > 0.55` or `IoMin > 0.78`) across BOTH cross-class and same-class pairs
            # so mirror matches permit 2 non-overlapping same-class instances while catching double-boxed duplicates.
            max_k = int(min(24, box_counts[labeled_mask].max() if n_labeled > 0 else 0))
            overlap_frames: List[int] = []
            for k in range(1, max_k):
                same_f = f_act[:-k] == f_act[k:]
                if not np.any(same_f):
                    continue
                ia = act_idx[:-k][same_f]
                ib = act_idx[k:][same_f]
                ious, iomins = _vectorized_iou_arrays(
                    cx_arr[ia], cy_arr[ia], w_arr[ia], h_arr[ia],
                    cx_arr[ib], cy_arr[ib], w_arr[ib], h_arr[ib],
                )
                hit = (ious > 0.55) | (iomins > 0.78)
                if np.any(hit):
                    overlap_frames.extend(frame_of_box[ia[hit]].tolist())
            if overlap_frames:
                for s_f, e_f in _coalesce_frames_to_ranges(np.asarray(overlap_frames), max_gap=2)[:max_issues_per_rule]:
                    _emit(
                        "QA-03B_OVERLAPPING_DUPLICATE_BOX",
                        "warning",
                        s_f,
                        e_f,
                        "Two boxes on the same frame overlap heavily (IoU > 0.55 or IoMin > 0.78); check NMS double-box.",
                    )

    # ------------------------------------------------------------------
    # QA-04: Temporal Box Pop / Flicker / Identity Swap
    # ------------------------------------------------------------------
    if n_boxes >= 2:
        # Exclude anonymous `stu_h_bar` anchors and multi-instance mirror classes from 1-box-per-(cls, frame) diffing.
        is_multi_lut = is_hbar_lut.copy()
        for m_cid in multi_instance_cids:
            if 0 <= m_cid < len(is_multi_lut):
                is_multi_lut[m_cid] = True

        act_idx = np.flatnonzero(active_box_mask & (~is_multi_lut[cls_arr]))
        if len(act_idx) >= 2:
            f_act = frame_of_box[act_idx]
            c_act = cls_arr[act_idx]
            # Deduplicate to 1 primary box per `(cls, frame)` for temporal trajectory diffing
            order = np.lexsort((-conf_arr[act_idx], f_act, c_act))
            idx_s = act_idx[order]
            f_s = frame_of_box[idx_s]
            c_s = cls_arr[idx_s]
            first_mask = np.empty(len(idx_s), dtype=bool)
            first_mask[0] = True
            first_mask[1:] = (f_s[1:] != f_s[:-1]) | (c_s[1:] != c_s[:-1])
            u_idx = idx_s[first_mask]
            u_f = f_s[first_mask]
            u_c = c_s[first_mask]

            if len(u_idx) >= 2:
                same_c = u_c[1:] == u_c[:-1]
                dt = np.where(same_c, u_f[1:] - u_f[:-1], -1)

                # 4A: 1..3 frame flicker dropout (`2 <= dt <= 4` and endpoint IoU > 0.45)
                flick_cand = np.flatnonzero((dt >= 2) & (dt <= 4))
                if len(flick_cand) > 0:
                    ia = u_idx[flick_cand]
                    ib = u_idx[flick_cand + 1]
                    ious, _ = _vectorized_iou_arrays(
                        cx_arr[ia], cy_arr[ia], w_arr[ia], h_arr[ia],
                        cx_arr[ib], cy_arr[ib], w_arr[ib], h_arr[ib],
                    )
                    hits = flick_cand[ious > 0.45]
                    emitted_04a = 0
                    for hi in hits:
                        if emitted_04a >= max_issues_per_rule:
                            break
                        fa, fb = int(u_f[hi]), int(u_f[hi + 1])
                        if not np.all(labeled_mask[fa + 1 : fb]):
                            continue
                        cid_v = int(u_c[hi])
                        ba_i, bb_i = int(u_idx[hi]), int(u_idx[hi + 1])
                        mid_f = fa + 1
                        alpha = 1.0 / float(fb - fa)
                        interp_box = {
                            "cls_id": cid_v,
                            "cx": round(float((1.0 - alpha) * cx_arr[ba_i] + alpha * cx_arr[bb_i]), 6),
                            "cy": round(float((1.0 - alpha) * cy_arr[ba_i] + alpha * cy_arr[bb_i]), 6),
                            "w": round(float((1.0 - alpha) * w_arr[ba_i] + alpha * w_arr[bb_i]), 6),
                            "h": round(float((1.0 - alpha) * h_arr[ba_i] + alpha * h_arr[bb_i]), 6),
                            "conf": round(float(min(conf_arr[ba_i], conf_arr[bb_i]) * 0.8), 4),
                        }
                        _emit(
                            "QA-04_FLICKER_DROPOUT",
                            "warning",
                            fa + 1,
                            fb - 1,
                            f"'{cname_of[cid_v]}' drops out for {fb - fa - 1} frame(s) between {fa} and {fb} (IoU={ious[np.flatnonzero(flick_cand == hi)[0]]:.2f}).",
                            proposed_patch={
                                "op": "upsert_box",
                                "frame_idx": mid_f,
                                "box": interp_box,
                            }
                            if (fb - fa) == 2
                            else None,
                            anchor_f=mid_f,
                        )
                        emitted_04a += 1

                # 4B: Consecutive-frame teleport / ID swap (`dt == 1`, center jump > 95 px & IoU < 0.20)
                adj = np.flatnonzero(dt == 1)
                if len(adj) > 0:
                    ia = u_idx[adj]
                    ib = u_idx[adj + 1]
                    fa_arr = u_f[adj]
                    fb_arr = u_f[adj + 1]
                    diff_ent = (
                        (ref_frame[fa_arr] != ref_frame[fb_arr])
                        if ref_frame is not None and len(ref_frame) == T
                        else np.ones(len(adj), dtype=bool)
                    )
                    dx_px = (cx_arr[ib] - cx_arr[ia]) * img_width
                    dy_px = (cy_arr[ib] - cy_arr[ia]) * img_height
                    jump_px = np.hypot(dx_px, dy_px)
                    ious, _ = _vectorized_iou_arrays(
                        cx_arr[ia], cy_arr[ia], w_arr[ia], h_arr[ia],
                        cx_arr[ib], cy_arr[ib], w_arr[ib], h_arr[ib],
                    )
                    jump_hits = adj[diff_ent & (jump_px > 95.0) & (ious < 0.20)]
                    for jh in jump_hits[:max_issues_per_rule]:
                        cid_v = int(u_c[jh])
                        f1 = int(u_f[jh + 1])
                        if phase_by_frame is not None and f1 < len(phase_by_frame):
                            if phase_by_frame[f1] != "COMBAT_HUD" or phase_by_frame[f1 - 1] != "COMBAT_HUD":
                                continue
                        _emit(
                            "QA-04B_TEMPORAL_JUMP_SWAP",
                            "warning",
                            f1 - 1,
                            f1,
                            f"'{cname_of[cid_v]}' jumps >95 px in 1 tick ({f1 - 1}->{f1}, IoU<0.20); check for ID swap.",
                            anchor_f=f1,
                        )

        # 4B-Multi: Nearest-neighbor adjacent-frame jump check for multi-instance mirror classes
        # so ally/enemy order swaps never falsely trigger >95 px teleports.
        for cid_v in sorted(multi_instance_cids):
            m_idx = np.flatnonzero(active_box_mask & (cls_arr == cid_v))
            if len(m_idx) < 2:
                continue
            m_f = frame_of_box[m_idx]
            f_change = np.empty(len(m_f) + 1, dtype=bool)
            f_change[0] = True
            f_change[-1] = True
            f_change[1:-1] = m_f[1:] != m_f[:-1]
            f_bounds = np.flatnonzero(f_change)
            n_u = len(f_bounds) - 1
            emitted_multi = 0
            for ui in range(n_u - 1):
                if emitted_multi >= max_issues_per_rule:
                    break
                fa = int(m_f[f_bounds[ui]])
                fb = int(m_f[f_bounds[ui + 1]])
                if fb != fa + 1:
                    continue
                if ref_frame is not None and len(ref_frame) == T and int(ref_frame[fa]) == int(ref_frame[fb]):
                    continue
                if phase_by_frame is not None and fb < len(phase_by_frame):
                    if phase_by_frame[fb] != "COMBAT_HUD" or phase_by_frame[fa] != "COMBAT_HUD":
                        continue
                a_ids = m_idx[f_bounds[ui] : f_bounds[ui + 1]]
                b_ids = m_idx[f_bounds[ui + 1] : f_bounds[ui + 2]]
                na, nb = len(a_ids), len(b_ids)
                # Pairwise center distance (px) and IoU
                dx = (cx_arr[a_ids][:, None] - cx_arr[b_ids][None, :]) * img_width
                dy = (cy_arr[a_ids][:, None] - cy_arr[b_ids][None, :]) * img_height
                dist_mat = np.hypot(dx, dy)
                pairs: List[Tuple[int, int]] = []
                if na == 2 and nb == 2:
                    if dist_mat[0, 0] + dist_mat[1, 1] <= dist_mat[0, 1] + dist_mat[1, 0]:
                        pairs = [(0, 0), (1, 1)]
                    else:
                        pairs = [(0, 1), (1, 0)]
                else:
                    used_a: set[int] = set()
                    used_b: set[int] = set()
                    flat_order = np.argsort(dist_mat.ravel())
                    for flat_k in flat_order:
                        ai, bi = divmod(int(flat_k), nb)
                        if ai in used_a or bi in used_b:
                            continue
                        used_a.add(ai)
                        used_b.add(bi)
                        pairs.append((ai, bi))
                        if len(pairs) >= min(na, nb):
                            break
                jumped = False
                for ai, bi in pairs:
                    if float(dist_mat[ai, bi]) > 95.0:
                        ia_i, ib_i = int(a_ids[ai]), int(b_ids[bi])
                        pair_iou, _ = _vectorized_iou_arrays(
                            cx_arr[ia_i : ia_i + 1], cy_arr[ia_i : ia_i + 1],
                            w_arr[ia_i : ia_i + 1], h_arr[ia_i : ia_i + 1],
                            cx_arr[ib_i : ib_i + 1], cy_arr[ib_i : ib_i + 1],
                            w_arr[ib_i : ib_i + 1], h_arr[ib_i : ib_i + 1],
                        )
                        if float(pair_iou[0]) < 0.20:
                            jumped = True
                            break
                if jumped:
                    _emit(
                        "QA-04B_TEMPORAL_JUMP_SWAP",
                        "warning",
                        fa,
                        fb,
                        f"'{cname_of[cid_v]}' (multi-instance) jumps >95 px in 1 tick ({fa}->{fb}, IoU<0.20); check for ID swap.",
                        anchor_f=fb,
                    )
                    emitted_multi += 1

    # ------------------------------------------------------------------
    # QA-05: Tight/Loose Geometry Bounds, Scale Drift & HUD Contamination
    # ------------------------------------------------------------------
    if n_boxes > 0:
        act_idx = np.flatnonzero(active_box_mask)
        if len(act_idx) > 0:
            # Resolution-normalized 1280x720 canonical pixel coordinates
            w_ref = w_arr[act_idx] * 1280.0
            h_ref = h_arr[act_idx] * 720.0
            cx_ref = cx_arr[act_idx] * 1280.0
            cy_ref = cy_arr[act_idx] * 720.0
            c_act = cls_arr[act_idx]
            f_act = frame_of_box[act_idx]

            is_ts_lut = np.array(
                [i < len(cname_of) and cname_of[i] in TS_SUMMON_ALLOWLIST for i in range(max(num_vocab, 1))],
                dtype=bool,
            )
            is_hbar = is_hbar_lut[c_act]
            is_exempt = is_ts_lut[c_act] | is_hbar

            hud_x_cut = 620.0 if slot_count >= 5 else 760.0
            hud_hit = ((cy_ref > 585.0) & (cx_ref > hud_x_cut)) | ((cy_ref < 68.0) & (cx_ref > 1185.0))
            if np.any(hud_hit):
                for s_f, e_f in _coalesce_frames_to_ranges(f_act[hud_hit], max_gap=3)[:max_issues_per_rule]:
                    _emit(
                        "QA-05_HUD_CONTAMINATION",
                        "error",
                        s_f,
                        e_f,
                        "Bounding box center falls inside static 2D skill-card / pause HUD zone.",
                    )

            aspect_ref = w_ref / np.maximum(h_ref, 1.0)
            geom_bad = (~is_exempt) & (
                (w_ref < 20.0)
                | (h_ref < 30.0)
                | (w_ref > 205.0)
                | (h_ref > 245.0)
                | (aspect_ref < 0.36)
                | (aspect_ref > 1.38)
            )
            if np.any(geom_bad):
                for s_f, e_f in _coalesce_frames_to_ranges(f_act[geom_bad], max_gap=3)[:max_issues_per_rule]:
                    _emit(
                        "QA-05B_BOX_SCALE_DRIFT",
                        "warning",
                        s_f,
                        e_f,
                        "Abnormal chibi box size or aspect ratio (outside 20..205 x 30..245 px @ 1280x720 or aspect 0.36..1.38).",
                    )

            hbar_bad = is_hbar & (
                (aspect_ref < 3.0)
                | (h_ref < 2.5)
                | (h_ref > 20.0)
                | (w_ref < 34.0)
                | (w_ref > 86.0)
            )
            if np.any(hbar_bad):
                for s_f, e_f in _coalesce_frames_to_ranges(f_act[hbar_bad], max_gap=3)[:max_issues_per_rule]:
                    _emit(
                        "QA-05C_HP_BAR_GEOMETRY",
                        "warning",
                        s_f,
                        e_f,
                        "Abnormal stu_h_bar geometry (expected full outer [left_border..right_border] container "
                        "34..86 x 3..20 px @ 1280x720 with w/h >= 3.0; check for partial green HP stub <34 px, "
                        "TS vehicle/Boss bar >86 px, or body/speech-bubble mislabel h>20 px / aspect<3.0).",
                    )

    # ------------------------------------------------------------------
    # QA-06: Empty-Frame False Negative vs EX Cut-In Ghost Positive
    # ------------------------------------------------------------------
    empty_labeled = np.flatnonzero(labeled_mask & (box_counts == 0))
    if len(empty_labeled) > 0:
        if phase_by_frame is not None and len(phase_by_frame) == T:
            fn_frames = np.asarray([f for f in empty_labeled if phase_by_frame[int(f)] == "COMBAT_HUD"], dtype=np.int64)
        else:
            # Pure-CSR heuristic: isolated 1..5 frame 0-box holes immediately surrounded by >=3-box combat frames
            fn_list: List[int] = []
            for s_f, e_f in _coalesce_frames_to_ranges(empty_labeled, max_gap=1):
                if (e_f - s_f + 1) <= 5 and s_f > 0 and e_f + 1 < T:
                    if box_counts[s_f - 1] >= 3 and box_counts[e_f + 1] >= 3:
                        fn_list.extend(range(s_f, e_f + 1))
            fn_frames = np.asarray(fn_list, dtype=np.int64)

        if len(fn_frames) > 0:
            for s_f, e_f in _coalesce_frames_to_ranges(fn_frames, max_gap=3)[:max_issues_per_rule]:
                _emit(
                    "QA-06_EMPTY_COMBAT_FN",
                    "error",
                    s_f,
                    e_f,
                    "0-box frame during active COMBAT_HUD combat (suspected empty-frame false negative). "
                    "If heavy VFX/smoke occludes character bodies, annotate visible stu_h_bar full-border "
                    "boxes (0 character boxes) or use '跳过本帧' (HUMAN_SKIP); reserve '0 框负样本' strictly "
                    "for NO_HUD_ANIM EX cut-ins / transitions with 0 bodies and 0 HP bars.",
                )

    if phase_by_frame is not None and len(phase_by_frame) == T:
        cutin_ghost = [
            t for t in np.flatnonzero(labeled_mask & (box_counts > 0))
            if phase_by_frame[int(t)] in ("NO_HUD_ANIM", "PAUSE_MODAL", "BLACK_LOADING", "RESULT_OR_MENU")
        ]
        if cutin_ghost:
            for s_f, e_f in _coalesce_frames_to_ranges(np.asarray(cutin_ghost), max_gap=1)[:max_issues_per_rule]:
                _emit(
                    "QA-06B_CUTIN_GHOST_POSITIVE",
                    "warning",
                    s_f,
                    e_f,
                    "Boxes present during non-HUD EX cut-in / modal screen; verify 0-box negative interval.",
                    proposed_patch={
                        "op": "mark_empty_negative_range",
                        "start_frame": s_f,
                        "end_frame": e_f,
                    },
                )

    # ------------------------------------------------------------------
    # QA-07: Stratified HUMAN_VERIFIED Spot-Check Anchor Picker
    # ------------------------------------------------------------------
    spot_anchors: List[Dict[str, Any]] = []
    ver_box_mask = (src[frame_of_box] == LABEL_SOURCE_HUMAN_VERIFIED) if n_boxes > 0 else np.empty(0, dtype=bool)
    if np.any(ver_box_mask):
        v_idx = np.flatnonzero(ver_box_mask)
        for cid_v in np.unique(cls_arr[v_idx]):
            c_sub = v_idx[cls_arr[v_idx] == cid_v]
            pick_bi = int(c_sub[int(np.argmin(conf_arr[c_sub]))])
            spot_anchors.append(
                {
                    "cls_id": int(cid_v),
                    "cls_name": cname_of[int(cid_v)],
                    "frame_idx": int(frame_of_box[pick_bi]),
                    "box_idx": pick_bi,
                    "cx": float(cx_arr[pick_bi]),
                    "cy": float(cy_arr[pick_bi]),
                    "w": float(w_arr[pick_bi]),
                    "h": float(h_arr[pick_bi]),
                }
            )

    err_cnt = sum(1 for it in issues if it["severity"] == "error")
    warn_cnt = sum(1 for it in issues if it["severity"] == "warning")
    decision = "needs_rework" if err_cnt > 0 else ("pending" if warn_cnt > 0 else "passed")

    return {
        "schema": "baas.ai_review.v1",
        "frame_number_base": 0,
        "range_end_inclusive": True,
        "sample_id": sample_id,
        "frame_count": T,
        "label_sha256": label_sha256,
        "updated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "reviewer": "ai-qa",
        "decision": decision,
        "summary": {
            "errors": err_cnt,
            "warnings": warn_cnt,
            "infos": sum(1 for it in issues if it["severity"] == "info"),
            "open_count": sum(1 for it in issues if it["status"] == "open"),
            "total_issues": len(issues),
            "audited_frames": T,
            "audited_labeled_frames": n_labeled,
            "total_boxes": n_boxes,
        },
        "issues": issues,
        "spot_check_anchors": spot_anchors,
    }


def save_ai_review_sidecar(
    sample_dir: Path,
    report: Mapping[str, Any],
    preserve_resolved: bool = True,
) -> Path:
    """Atomically write `samples/<sample_id>/ai_review.json` (`mkstemp` + `fsync` + `os.replace`)."""
    sidecar = sample_dir / "ai_review.json"
    merged = dict(report)
    new_issues = list(report.get("issues", []))

    if preserve_resolved and sidecar.is_file():
        try:
            prev = json.loads(sidecar.read_text(encoding="utf-8"))
            resolved_by_sig = {
                (it.get("rule_id"), it.get("anchor_frame_box_digest")): it
                for it in prev.get("issues", [])
                if it.get("status") in ("dismissed", "accepted", "verified") and it.get("anchor_frame_box_digest")
            }
            for it in new_issues:
                sig = (it.get("rule_id"), it.get("anchor_frame_box_digest"))
                if sig in resolved_by_sig:
                    it["status"] = resolved_by_sig[sig]["status"]
                    it["resolution_note"] = resolved_by_sig[sig].get("resolution_note", "")
        except Exception:
            pass

    merged["issues"] = new_issues
    sample_dir.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix="ai_review_", suffix=".json.tmp", dir=str(sample_dir))
    try:
        payload = (json.dumps(merged, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
        os.write(fd, payload)
        os.fsync(fd)
    finally:
        os.close(fd)
    os.replace(tmp_name, sidecar)
    return sidecar


# ---------------------------------------------------------------------------
# V1–V4 Visual Prompting Renderer (cached WebP outside `<battle_root>`)
# ---------------------------------------------------------------------------

_PALETTE_BGR: Tuple[Tuple[int, int, int], ...] = (
    (80, 215, 255),
    (110, 240, 120),
    (255, 175, 75),
    (165, 120, 255),
    (100, 130, 255),
    (235, 235, 90),
    (210, 130, 255),
    (140, 255, 195),
)


class VisualPromptRenderer:
    """Renders V1–V4 WebP visual prompts into `%LOCALAPPDATA%/baas-battle-annotator/cache/ai_views/`."""

    def __init__(
        self,
        appdata_dir: Path | str | None = None,
        schaledb: Optional[SchaleDbCatalog] = None,
    ) -> None:
        self.cache_dir = default_appdata_dir(appdata_dir) / "cache" / "ai_views"
        self.schaledb = schaledb or get_default_schaledb()

    def _save_webp(self, img_bgr: np.ndarray, tag: str, quality: int = 85) -> Tuple[Path, int]:
        self.cache_dir.mkdir(parents=True, exist_ok=True)
        h = hashlib.sha256()
        h.update(tag.encode("utf-8"))
        h.update(img_bgr[::8, ::8].tobytes())
        fname = f"{tag}_{h.hexdigest()[:12]}.webp"
        out_path = self.cache_dir / fname
        ok, buf = cv2.imencode(".webp", img_bgr, [cv2.IMWRITE_WEBP_QUALITY, int(quality)])
        if not ok:
            raise RuntimeError("cv2.imencode('.webp') failed.")
        raw = bytes(buf)
        tmp = out_path.with_suffix(".webp.tmp")
        tmp.write_bytes(raw)
        os.replace(tmp, out_path)
        return out_path, len(raw)

    def build_formation_header_image(
        self,
        formation: Sequence[str],
        yolo_classes: Sequence[str] = (),
        target_width: int = 1024,
        enemy_formation: Sequence[str] = (),
    ) -> Tuple[np.ndarray, List[Dict[str, Any]]]:
        """Render V1 Formation Reference Header BGR banner + structured slot legend (optional enemy strip)."""
        roles = self.schaledb.resolve_formation_roles(formation, yolo_classes)
        mains = [r for r in roles if r["role"] == "main"]
        supports = [r for r in roles if r["role"] == "support"]
        enemy_roles = self.schaledb.resolve_formation_roles(enemy_formation, yolo_classes) if enemy_formation else []
        collisions = self.schaledb.detect_alt_collisions([*formation, *enemy_formation])

        ally_h = 156 if not collisions else 178
        enemy_h = 138 if enemy_roles else 0
        header_h = ally_h + enemy_h
        banner = np.full((header_h, target_width, 3), (30, 26, 24), dtype=np.uint8)
        cv2.rectangle(banner, (0, 0), (target_width - 1, header_h - 1), (75, 70, 65), 1)

        legend: List[Dict[str, Any]] = []
        n_cols = max(1, len(mains))
        col_w = min(240, max(120, (target_width - 16) // n_cols))
        for idx, r in enumerate(mains):
            slot_letter = chr(ord("A") + idx)
            x0 = 8 + idx * col_w
            portraits = self.schaledb.load_reference_portraits_for_name(r["name"], target_height=96)
            px = x0 + 4
            for pim in portraits[:2]:
                pw = min(pim.shape[1], max(32, (col_w - 12) // max(1, min(2, len(portraits)))))
                p_rsz = cv2.resize(pim, (pw, 96), interpolation=cv2.INTER_AREA)
                if px + pw < target_width - 4:
                    banner[26 : 26 + 96, px : px + pw] = p_rsz
                    px += pw + 2

            cid_txt = f"id={r['cls_id']}" if r["cls_id"] is not None else "NEW"
            color = _PALETTE_BGR[idx % len(_PALETTE_BGR)]
            cv2.putText(
                banner,
                f"[{slot_letter}] {r['name'][:17]}",
                (x0 + 4, 19),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.44,
                color,
                1,
                cv2.LINE_AA,
            )
            cv2.putText(
                banner,
                f"ON-FIELD ({cid_txt})",
                (x0 + 4, 138),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.38,
                (195, 200, 205),
                1,
                cv2.LINE_AA,
            )
            legend.append({"slot": slot_letter, "side": "ally", **r})

        if supports:
            sup_str = "OFF-FIELD SUPPORT: " + ", ".join(
                f"{s['name']}{'(TS)' if s['is_ts_summoner'] else ''}" for s in supports
            )
            cv2.putText(
                banner,
                sup_str[:125],
                (10, 152),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.38,
                (135, 145, 165),
                1,
                cv2.LINE_AA,
            )
        if collisions:
            cv2.putText(
                banner,
                collisions[0]["hint"][:130],
                (10, 171),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.38,
                (90, 200, 255),
                1,
                cv2.LINE_AA,
            )

        if enemy_roles:
            ey0 = ally_h
            cv2.rectangle(banner, (1, ey0), (target_width - 2, header_h - 2), (34, 24, 32), -1)
            cv2.line(banner, (1, ey0), (target_width - 2, ey0), (95, 78, 125), 1)
            cv2.putText(
                banner,
                "ENEMY STUDENTS (3D BODY ONLY - NEVER BOX ENEMY RED/YELLOW/CYAN/PURPLE HP BARS)",
                (10, ey0 + 16),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.40,
                (115, 130, 248),
                1,
                cv2.LINE_AA,
            )
            en_cols = max(1, len(enemy_roles))
            en_col_w = min(200, max(112, (target_width - 16) // en_cols))
            for idx, er in enumerate(enemy_roles):
                slot_tag = f"E{idx + 1}"
                x0 = 8 + idx * en_col_w
                if x0 + 48 >= target_width:
                    break
                portraits = self.schaledb.load_reference_portraits_for_name(er["name"], target_height=76)
                px = x0 + 4
                for pim in portraits[:1]:
                    pw = min(pim.shape[1], max(32, en_col_w - 10))
                    p_rsz = cv2.resize(pim, (pw, 76), interpolation=cv2.INTER_AREA)
                    if px + pw < target_width - 4:
                        banner[ey0 + 40 : ey0 + 40 + 76, px : px + pw] = p_rsz
                cid_txt = f"id={er['cls_id']}" if er["cls_id"] is not None else "NEW"
                cv2.putText(
                    banner,
                    f"[{slot_tag}] {er['name'][:14]}",
                    (x0 + 4, ey0 + 34),
                    cv2.FONT_HERSHEY_SIMPLEX,
                    0.40,
                    (120, 145, 252),
                    1,
                    cv2.LINE_AA,
                )
                cv2.putText(
                    banner,
                    f"ENEMY ({cid_txt})",
                    (x0 + 4, ey0 + 131),
                    cv2.FONT_HERSHEY_SIMPLEX,
                    0.35,
                    (185, 175, 200),
                    1,
                    cv2.LINE_AA,
                )
                legend.append({"slot": slot_tag, "side": "enemy", **er})
        return banner, legend

    def render_som_frame(
        self,
        sample_id: str,
        frame_idx: int,
        frame_bgr: np.ndarray,
        boxes: Sequence[Mapping[str, Any]],
        formation: Sequence[str] = (),
        yolo_classes: Sequence[str] = (),
        slot_count: int = 3,
        quality: int = 85,
        enemy_formation: Sequence[str] = (),
    ) -> Dict[str, Any]:
        """Render V2 Set-of-Mark arena overlay with dimmed HUD, exterior `#1..#N` tags & `10x6` grid."""
        canvas = frame_bgr.copy()
        h, w = canvas.shape[:2]

        # Dim static HUD by 65% so 2D skill cards remain faintly legible for context but visually muted
        hud_x1 = int(round((605 if slot_count >= 5 else 740) * (w / 1280.0)))
        hud_y1 = int(round(545 * (h / 720.0)))
        canvas[hud_y1:h, hud_x1:w] = (canvas[hud_y1:h, hud_x1:w].astype(np.float32) * 0.35).astype(np.uint8)

        # Subtle 10x6 grid ruler (`R1..R6, C1..C10`) for missing-target grid reporting
        for c in range(10):
            gx = int(round(c * w / 10.0))
            if c > 0:
                cv2.line(canvas, (gx, 0), (gx, 14), (170, 175, 185), 1)
            cv2.putText(canvas, f"C{c + 1}", (gx + 4, 12), cv2.FONT_HERSHEY_PLAIN, 0.85, (205, 210, 220), 1)
        for r in range(6):
            gy = int(round(r * h / 6.0))
            if r > 0:
                cv2.line(canvas, (0, gy), (18, gy), (170, 175, 185), 1)
            cv2.putText(canvas, f"R{r + 1}", (2, gy + 14), cv2.FONT_HERSHEY_PLAIN, 0.85, (205, 210, 220), 1)

        marks_meta: List[Dict[str, Any]] = []
        for idx, b in enumerate(boxes, start=1):
            cx, cy, bw, bh = float(b["cx"]), float(b["cy"]), float(b["w"]), float(b["h"])
            x1 = int(np.clip(round((cx - 0.5 * bw) * w), 0, w - 1))
            y1 = int(np.clip(round((cy - 0.5 * bh) * h), 0, h - 1))
            x2 = int(np.clip(round((cx + 0.5 * bw) * w), 0, w - 1))
            y2 = int(np.clip(round((cy + 0.5 * bh) * h), 0, h - 1))
            cid = b.get("cls_id") if b.get("cls_id") is not None else b.get("cls")
            cname = b.get("cls_name") or (
                yolo_classes[int(cid)] if cid is not None and 0 <= int(cid) < len(yolo_classes) else "?"
            )
            is_hbar = str(cname) == "stu_h_bar" or (y2 - y1) <= max(12, int(round(14.0 * (h / 720.0))))
            if is_hbar:
                # Crisp 1px exterior lime hairline + endcap ticks so 1px left/right white borders remain visible
                color = (53, 230, 163)  # #a3e635 lime in BGR
                ex1, ey1 = max(0, x1 - 1), max(0, y1 - 1)
                ex2, ey2 = min(w - 1, x2 + 1), min(h - 1, y2 + 1)
                cv2.rectangle(canvas, (ex1, ey1), (ex2, ey2), color, 1)
                for tx in (x1, x2):
                    cv2.line(canvas, (tx, max(0, ey1 - 3)), (tx, ey1), color, 1)
                    cv2.line(canvas, (tx, ey2), (tx, min(h - 1, ey2 + 3)), color, 1)
                pill_txt = f"#{idx} HP"
                tw = max(36, 7 * len(pill_txt) + 6)
                py2 = max(16, ey1 - 2)
                py1 = py2 - 14
                px1 = min(max(0, x1), max(0, w - tw - 2))
                cv2.rectangle(canvas, (px1, py1), (px1 + tw, py2), (18, 24, 18), -1)
                cv2.rectangle(canvas, (px1, py1), (px1 + tw, py2), color, 1)
                cv2.putText(canvas, pill_txt, (px1 + 3, py2 - 3), cv2.FONT_HERSHEY_SIMPLEX, 0.36, color, 1, cv2.LINE_AA)
            else:
                color = _PALETTE_BGR[(idx - 1) % len(_PALETTE_BGR)]
                cv2.rectangle(canvas, (x1, y1), (x2, y2), (15, 15, 18), 3)
                cv2.rectangle(canvas, (x1, y1), (x2, y2), color, 2)

                # Exterior top-left pill tag (`0%` interior character occlusion)
                pill_txt = f"#{idx} {cname[:14]}"
                tw = max(44, 8 * len(pill_txt) + 8)
                py2 = max(18, y1 - 2)
                py1 = py2 - 17
                px1 = min(max(0, x1), max(0, w - tw - 2))
                cv2.rectangle(canvas, (px1, py1), (px1 + tw, py2), (20, 22, 26), -1)
                cv2.rectangle(canvas, (px1, py1), (px1 + tw, py2), color, 1)
                cv2.putText(canvas, pill_txt, (px1 + 4, py2 - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.42, color, 1, cv2.LINE_AA)
            marks_meta.append({"mark_id": idx, "cls_id": cid, "cls_name": cname, "xyxy_px": [x1, y1, x2, y2]})

        legend: List[Dict[str, Any]] = []
        if formation or enemy_formation:
            hdr, legend = self.build_formation_header_image(
                formation,
                yolo_classes,
                target_width=w,
                enemy_formation=enemy_formation,
            )
            canvas = np.vstack([hdr, canvas])

        out_path, fbytes = self._save_webp(canvas, f"v2_som_{sample_id}_f{frame_idx}", quality=quality)
        return {
            "view_id": out_path.stem,
            "mode": "som_frame",
            "sample_id": sample_id,
            "frame_idx": int(frame_idx),
            "view_path": str(out_path),
            "file_size_bytes": fbytes,
            "width": int(canvas.shape[1]),
            "height": int(canvas.shape[0]),
            "marks_meta": marks_meta,
            "formation_legend": legend,
        }

    def render_crop_grid(
        self,
        sample_id: str,
        crop_items: Sequence[Mapping[str, Any]],
        read_frame_fn: Callable[[int], Optional[np.ndarray]],
        formation: Sequence[str] = (),
        yolo_classes: Sequence[str] = (),
        tile_w: int = 160,
        tile_h: int = 192,
        cols: int = 6,
        quality: int = 85,
        enemy_formation: Sequence[str] = (),
    ) -> Dict[str, Any]:
        """Render V3 `1:1` Multi-Crop Contact Grid paired with V1 SchaleDB Formation Header."""
        items = list(crop_items)[:36]
        cols = max(1, min(cols, max(1, len(items))))
        rows = max(1, math.ceil(max(1, len(items)) / float(cols)))
        sheet_w = max(640, cols * tile_w)

        tiles_canvas = np.full((rows * tile_h, sheet_w, 3), (22, 24, 28), dtype=np.uint8)
        marks_meta: List[Dict[str, Any]] = []
        frame_cache: Dict[int, Optional[np.ndarray]] = {}

        for idx, it in enumerate(items, start=1):
            r_i, c_i = divmod(idx - 1, cols)
            tx0, ty0 = c_i * tile_w, r_i * tile_h
            f_idx = int(it["frame_idx"])
            if f_idx not in frame_cache:
                frame_cache[f_idx] = read_frame_fn(f_idx)
            im = frame_cache[f_idx]
            tile = np.full((tile_h, tile_w, 3), (32, 34, 40), dtype=np.uint8)

            cid = it.get("cls_id") if it.get("cls_id") is not None else it.get("cls")
            cname = it.get("cls_name") or (
                yolo_classes[int(cid)] if cid is not None and 0 <= int(cid) < len(yolo_classes) else "?"
            )
            if im is not None:
                ih, iw = im.shape[:2]
                cx_px = float(it["cx"]) * iw
                cy_px = float(it["cy"]) * ih
                bw_px = float(it["w"]) * iw
                bh_px = float(it["h"]) * ih
                is_hbar = str(cname) == "stu_h_bar" or bh_px <= max(12.0, 15.0 * (ih / 720.0))
                is_small_chibi = (not is_hbar) and (bw_px < 56.0 * (iw / 1280.0) or bh_px < 72.0 * (ih / 720.0))

                body_h = tile_h - 22
                if is_hbar:
                    # Upscale sub-10px HP bars (~1.8x-2.1x nearest-neighbor) with generous left/right & head/buff context
                    need_w = max(76, int(round(bw_px * 1.55)))
                    need_h = max(48, int(round(bh_px * 7.5)))
                    scale = max(need_w / float(tile_w), need_h / float(body_h), 0.45)
                elif is_small_chibi:
                    # Upscale zoomed-out 25x40 px raid chibis (~1.8x-2.2x) with generous surrounding context
                    need_w = max(72, int(round(bw_px * 1.95)))
                    need_h = max(78, int(round(bh_px * 1.95)))
                    scale = max(need_w / float(tile_w), need_h / float(body_h), 0.45)
                else:
                    need_w = max(tile_w, int(round(bw_px * 1.35)))
                    need_h = max(body_h, int(round(bh_px * 1.35)))
                    scale = max(need_w / float(tile_w), need_h / float(body_h), 1.0)

                win_w = max(8, min(iw, int(round(tile_w * scale))))
                win_h = max(8, min(ih, int(round(body_h * scale))))
                wx1 = int(np.clip(round(cx_px - 0.5 * win_w), 0, max(0, iw - win_w)))
                wy1 = int(np.clip(round(cy_px - 0.5 * win_h), 0, max(0, ih - win_h)))
                sub = im[wy1 : min(ih, wy1 + win_h), wx1 : min(iw, wx1 + win_w)]
                if sub.size > 0:
                    sx_sub = sub.shape[1] / float(tile_w)
                    sy_sub = sub.shape[0] / float(body_h)
                    interp = cv2.INTER_NEAREST if (is_hbar or scale < 0.85) else cv2.INTER_AREA
                    rsz = cv2.resize(sub, (tile_w, body_h), interpolation=interp)
                    tile[22:, :] = rsz

                    bx1 = int(np.clip(round((cx_px - 0.5 * bw_px - wx1) / max(sx_sub, 1e-6)), 1, tile_w - 2))
                    by1 = 22 + int(np.clip(round((cy_px - 0.5 * bh_px - wy1) / max(sy_sub, 1e-6)), 1, body_h - 2))
                    bx2 = int(np.clip(round((cx_px + 0.5 * bw_px - wx1) / max(sx_sub, 1e-6)), 1, tile_w - 2))
                    by2 = 22 + int(np.clip(round((cy_px + 0.5 * bh_px - wy1) / max(sy_sub, 1e-6)), 1, body_h - 2))
                    if is_hbar:
                        color = (53, 230, 163)
                        ex1, ey1 = max(0, bx1 - 1), max(22, by1 - 1)
                        ex2, ey2 = min(tile_w - 1, bx2 + 1), min(tile_h - 1, by2 + 1)
                        cv2.rectangle(tile, (ex1, ey1), (ex2, ey2), color, 1)
                        for tx in (bx1, bx2):
                            cv2.line(tile, (tx, max(22, ey1 - 5)), (tx, ey1), color, 1)
                            cv2.line(tile, (tx, ey2), (tx, min(tile_h - 1, ey2 + 5)), color, 1)
                    else:
                        color = _PALETTE_BGR[(idx - 1) % len(_PALETTE_BGR)]
                        cv2.rectangle(tile, (bx1, by1), (bx2, by2), color, 1)
            cv2.rectangle(tile, (0, 0), (tile_w - 1, tile_h - 1), (70, 74, 82), 1)
            cv2.putText(
                tile,
                f"#{idx} f={f_idx} {str(cname)[:10]}",
                (4, 15),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.38,
                (235, 238, 245),
                1,
                cv2.LINE_AA,
            )
            tiles_canvas[ty0 : ty0 + tile_h, tx0 : tx0 + tile_w] = tile
            marks_meta.append({"mark_id": idx, "frame_idx": f_idx, "cls_id": cid, "cls_name": cname})

        legend: List[Dict[str, Any]] = []
        if formation or enemy_formation:
            hdr, legend = self.build_formation_header_image(
                formation,
                yolo_classes,
                target_width=sheet_w,
                enemy_formation=enemy_formation,
            )
            sheet = np.vstack([hdr, tiles_canvas])
        else:
            sheet = tiles_canvas

        out_path, fbytes = self._save_webp(sheet, f"v3_grid_{sample_id}_n{len(items)}", quality=quality)
        return {
            "view_id": out_path.stem,
            "mode": "crop_grid",
            "sample_id": sample_id,
            "view_path": str(out_path),
            "file_size_bytes": fbytes,
            "width": int(sheet.shape[1]),
            "height": int(sheet.shape[0]),
            "crop_count": len(items),
            "marks_meta": marks_meta,
            "formation_legend": legend,
        }

    def render_temporal_strip(
        self,
        sample_id: str,
        frame_indices: Sequence[int],
        read_frame_fn: Callable[[int], Optional[np.ndarray]],
        boxes_by_frame: Mapping[int, Sequence[Mapping[str, Any]]],
        focus_center_norm: Optional[Tuple[float, float]] = None,
        panel_size: int = 224,
        quality: int = 85,
    ) -> Dict[str, Any]:
        """Render V4 `1:1` horizontal temporal strip (`t-2k..t+2k`) for flicker/drift/cut-in checks."""
        f_list = [int(f) for f in frame_indices[:9]] or [0]
        panels: List[np.ndarray] = []

        # Determine trajectory center if not explicitly given
        if focus_center_norm is None:
            cxs, cys = [], []
            for f in f_list:
                for b in boxes_by_frame.get(f, ()):
                    cxs.append(float(b["cx"]))
                    cys.append(float(b["cy"]))
            focus_center_norm = (float(np.median(cxs)), float(np.median(cys))) if cxs else (0.5, 0.5)

        for f in f_list:
            im = read_frame_fn(f)
            panel = np.full((panel_size + 26, panel_size, 3), (26, 28, 34), dtype=np.uint8)
            phase_tag = classify_combat_frame_bgr(im)
            if im is not None:
                ih, iw = im.shape[:2]
                fboxes = list(boxes_by_frame.get(f, ()))
                cx_px = (float(fboxes[0]["cx"]) if fboxes else focus_center_norm[0]) * iw
                cy_px = (float(fboxes[0]["cy"]) if fboxes else focus_center_norm[1]) * ih
                wx1 = int(np.clip(round(cx_px - 0.5 * panel_size), 0, max(0, iw - panel_size)))
                wy1 = int(np.clip(round(cy_px - 0.5 * panel_size), 0, max(0, ih - panel_size)))
                sub = im[wy1 : min(ih, wy1 + panel_size), wx1 : min(iw, wx1 + panel_size)]
                if sub.size > 0:
                    panel[26 : 26 + sub.shape[0], : sub.shape[1]] = sub
                for bi, b in enumerate(fboxes):
                    bx1 = int(np.clip(round((float(b["cx"]) - 0.5 * float(b["w"])) * iw - wx1), 0, panel_size - 1))
                    by1 = 26 + int(np.clip(round((float(b["cy"]) - 0.5 * float(b["h"])) * ih - wy1), 0, panel_size - 1))
                    bx2 = int(np.clip(round((float(b["cx"]) + 0.5 * float(b["w"])) * iw - wx1), 0, panel_size - 1))
                    by2 = 26 + int(np.clip(round((float(b["cy"]) + 0.5 * float(b["h"])) * ih - wy1), 0, panel_size - 1))
                    cv2.rectangle(panel, (bx1, by1), (bx2, by2), _PALETTE_BGR[bi % len(_PALETTE_BGR)], 2)

            n_b = len(boxes_by_frame.get(f, ()))
            hdr_col = (110, 235, 130) if phase_tag == "COMBAT_HUD" else (90, 190, 255)
            cv2.putText(
                panel,
                f"f={f} b={n_b} {phase_tag[:10]}",
                (5, 17),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.40,
                hdr_col,
                1,
                cv2.LINE_AA,
            )
            cv2.rectangle(panel, (0, 0), (panel_size - 1, panel_size + 25), (70, 75, 85), 1)
            panels.append(panel)

        strip = np.hstack(panels)
        out_path, fbytes = self._save_webp(strip, f"v4_strip_{sample_id}_f{f_list[0]}_{f_list[-1]}", quality=quality)
        return {
            "view_id": out_path.stem,
            "mode": "temporal_strip",
            "sample_id": sample_id,
            "frame_indices": f_list,
            "view_path": str(out_path),
            "file_size_bytes": fbytes,
            "width": int(strip.shape[1]),
            "height": int(strip.shape[0]),
        }
