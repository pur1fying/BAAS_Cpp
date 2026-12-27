#!/usr/bin/env python3
"""Track L2 continuous-video driver (`--seed-from-ai-review` + OPT-20 wide weapon padding).

Strictly read-only against `<battle-root>`.
Writes ONLY under isolated `<out-root>` (default `<work-root>/legacy_fix`).

Key architectural decisions (grounded in `#718`, `#721`, `#723`, `#724`):
  1. Seeds directly from existing `ai_review.json` open `replace_frame_boxes` proposals
     (zero from-scratch Step 2A needed!), covering ALL 26 L2 batches (`30,179` open issues).
  2. **ALL 26 batches are ally-only** (`hard_ch_*` confirmed 0 enemy students in `#721`).
  3. **Preserves all 36 `proposed_patch: null` Yesod whiteout flash frames untouched**
     (strictly omitted from emitted JSONL so `@integrator` keeps `null` verbatim!).
  4. **Preserves all 479 legal HUD-hidden outro/victory frames (`orig_hp==0`) with `0` HP bars**
     (never hallucinates ghost HP bars on end-screen animations!).
  5. **Covers EVERY non-null open `ai_review.json` `frame_idx`** (including the `17,116` frames
     where `ref_frame != f`!), emitting `replace_frame_boxes` with `expand_duplicate_run=False`.
  6. **OPT-20 Wide Weapon Padding** (`pad_x=48, pad_y=32`, 48/p `6x8` Q90, `±40px` vernier ticks)
     + **OPT-17/18/18D/18E** HP auto-tiering (respects `slot_count=6` FRR `<=68px` width cap on
     `frr_tiphareth_*`) + **OPT-19** full-KF body self-check (`SPIKE`, `TINY`, `NOHP`).
  7. **Smooth Delta Interpolation**: linear `(dl, dt, dr, db)` interpolation of refined KF edits
     onto existing per-frame `ai_review.json` boxes within contiguous matching segments (breaks
     across scene cuts / `null`-patch gaps / box-count changes), preserving natural 30 FPS
     micro-motion while propagating exact weapon/halo/shoe expansions cleanly across all frames!
  8. Subcommands: `prepare`, `apply`, `verify-apply`, `finalize`, `batch-prepare`.
"""

from __future__ import annotations

import argparse
import json
import math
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
    norm_to_xyxy,
    rect_iou_xyxy,
    utc_now_iso,
    write_jsonl_atomic,
    xyxy_to_norm_box,
)
from legacy_cvat_driver import (
    _draw_text_outline,
    _load_yaml_classes,
    _make_hp_cell,
    _make_opt20_body_cell,
    _pack_grid,
    _parse_edit_entry,
    _short_name,
)
from m1_render_delta_grid import _allied_hp_green_ratio

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.assist import snap_hp_bar_in_roi
from baas_annotator.columnar_store import BattleDatasetWorkspace

DEFAULT_OUT_ROOT = DEFAULT_WORK_ROOT / "legacy_fix"
W, H = 1280, 720


def list_l2_samples(battle_root: Path) -> List[str]:
    samples_dir = battle_root / "samples"
    return sorted(
        d.name
        for d in samples_dir.iterdir()
        if d.is_dir() and not d.name.startswith("20261227_") and d.name != "legacy_cvat_yolo_v1_cn_741f"
    )


def _is_frr_battle(sample_id: str) -> bool:
    return "frr_" in sample_id or "tiphareth" in sample_id


def _load_ai_review_frames(
    battle_root: Path,
    sample_id: str,
    name_to_id: Mapping[str, int],
) -> Tuple[Dict[int, List[Dict[str, Any]]], List[int], List[int]]:
    """Return `(boxes_by_f, null_patch_frames, outro_nohp_frames)` from sample's `ai_review.json`."""
    rv_path = battle_root / "samples" / sample_id / "ai_review.json"
    doc = json.loads(rv_path.read_text(encoding="utf-8"))
    boxes_by_f: Dict[int, List[Dict[str, Any]]] = {}
    null_frames: List[int] = []
    outro_nohp: List[int] = []
    for iss in doc.get("issues", []):
        if iss.get("status") != "open":
            continue
        f = int(iss.get("anchor_frame", -1))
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
            lst.append({
                "cls_id": cid,
                "cls_name": cn,
                "xyxy": xy,
                "cx": round(cx, 6),
                "cy": round(cy, 6),
                "w": round(bw, 6),
                "h": round(bh, 6),
                "conf": round(float(b.get("conf", 1.0)), 4),
            })
            if cn == "stu_h_bar":
                n_h += 1
            else:
                n_b += 1
        boxes_by_f[f] = lst
        if n_b > 0 and n_h == 0:
            outro_nohp.append(f)
    return boxes_by_f, sorted(set(null_frames)), sorted(set(outro_nohp))


def _select_adaptive_kfs(
    boxes_by_f: Mapping[int, Sequence[Mapping[str, Any]]],
    outro_set: set[int],
    *,
    stride: int = 24,
    min_kf_gap: int = 10,
) -> Tuple[List[int], Dict[int, List[str]]]:
    """Select compact adaptive KFs directly from `ai_review.json` motion/topology changes.

    Debounces single-frame occlusion/flicker `CLS_CHG` and `JUMP` triggers with `min_kf_gap`
    so crowded 6-student FRR battles don't explode into 450+ redundant flicker KFs, while
    still preserving every `SEG_START`/`SEG_END` gap boundary verbatim.
    """
    sorted_fs = sorted(boxes_by_f.keys())
    if not sorted_fs:
        return [], {}
    kf_reasons: Dict[int, List[str]] = {}

    def _add(f: int, r: str) -> None:
        rl = kf_reasons.setdefault(f, [])
        if r not in rl:
            rl.append(r)

    last_kf = -9999
    prev_f: Optional[int] = None
    prev_b: List[Mapping[str, Any]] = []
    for f in sorted_fs:
        cur_all = boxes_by_f[f]
        cur_b = [b for b in cur_all if b["cls_name"] != "stu_h_bar"]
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
            prev_cls = sorted(b["cls_name"] for b in prev_b)
            cur_cls = sorted(b["cls_name"] for b in cur_b)
            if prev_cls != cur_cls:
                _add(f, "CLS_CHG")
                picked = True
            else:
                min_iou = 1.0
                for pb_ in prev_b:
                    best = max(
                        (rect_iou_xyxy(pb_["xyxy"], cb_["xyxy"]) for cb_ in cur_b if cb_["cls_name"] == pb_["cls_name"]),
                        default=0.0,
                    )
                    min_iou = min(min_iou, best)
                if min_iou < 0.55:
                    _add(f, "JUMP")
                    picked = True
        if is_outro and not picked and (f - last_kf) >= eff_stride:
            _add(f, "OUTRO")
            picked = True
        elif (not picked) and (f - last_kf) >= eff_stride:
            _add(f, "STRIDE")
            picked = True
        if picked:
            last_kf = f
        prev_f = f
        prev_b = cur_b
    _add(sorted_fs[-1], "SEG_END")
    kfs = sorted(kf_reasons.keys())
    return kfs, kf_reasons


def _check_hp_opt17_18e(
    img: np.ndarray,
    xy: List[int],
    other_bars: Sequence[List[int]],
    *,
    is_frr: bool,
) -> Tuple[bool, str, Optional[List[int]]]:
    """OPT-17/18/18D/18E HP auto-tiering (respects 5/6-slot FRR `<=68px` width cap)."""
    slot_count = 6 if is_frr else 4
    max_w = 68 if is_frr else 84
    if not is_valid_hp_bar_geometry(xy, W, H):
        return False, "BAD_GEOM", None
    if (xy[2] - xy[0]) > max_w:
        return False, "OPT18E_WIDE", None
    if is_enemy_red_hp_bar(img, xy):
        return False, "ENEMY_RED", None
    if is_in_static_hud(xy, slot_count=slot_count, width=W, height=H):
        return False, "STATIC_HUD", None
    if any(rect_iou_xyxy(xy, ob) >= 0.30 for ob in other_bars):
        return False, "DUP_HP", None

    strict_g = _allied_hp_green_ratio(img, xy)
    ix1, iy1 = max(0, xy[0] + 1), max(0, xy[1] + 1)
    ix2, iy2 = min(W, xy[2] - 1), min(H, xy[3] - 1)
    if ix2 > ix1 and iy2 > iy1:
        iroi = img[iy1:iy2, ix1:ix2]
        ihsv = cv2.cvtColor(iroi, cv2.COLOR_BGR2HSV)
        ib, ig, ir = iroi[:, :, 0].astype(np.int16), iroi[:, :, 1].astype(np.int16), iroi[:, :, 2].astype(np.int16)
        loose_g = float(((ihsv[:, :, 0] >= 34) & (ihsv[:, :, 0] <= 78) & (ihsv[:, :, 1] >= 75) & (ihsv[:, :, 2] >= 70) & ((ig - ir) >= 10) & ((ig - ib) >= 18)).mean())
    else:
        loose_g = 0.0

    rx0, rx1 = max(0, xy[0] - 28), min(W, xy[2] + 28)
    ry0, ry1 = max(0, xy[1] - 22), min(H, xy[3] + 22)
    sxy: Optional[List[int]] = None
    s_gr = 0.0
    if (rx1 - rx0) >= 44 and (ry1 - ry0) >= 10:
        sn = snap_hp_bar_in_roi(img[ry0:ry1, rx0:rx1], roi_x0=rx0, roi_y0=ry0, img_w=W, img_h=H, expected_cx_px=None, min_score=0.45)
        if sn is not None:
            cand = norm_to_xyxy(sn, W, H)
            c_gr = _allied_hp_green_ratio(img, cand)
            if (
                is_valid_hp_bar_geometry(cand, W, H)
                and (cand[2] - cand[0]) <= max_w
                and c_gr >= 0.12
                and not is_enemy_red_hp_bar(img, cand)
                and not is_in_static_hud(cand, slot_count=slot_count, width=W, height=H)
                and not any(rect_iou_xyxy(cand, ob) >= 0.30 for ob in other_bars)
            ):
                sxy = cand
                s_gr = c_gr

    if sxy is not None:
        dl_x1 = int(sxy[0] - xy[0])
        sw = int(sxy[2] - sxy[0])
        cur_w = int(xy[2] - xy[0])
        min_lshf_w = 48 if is_frr else 54
        min_snap_w = 56 if is_frr else 68
        is_low_hp_stub_fp = (abs(xy[0] - sxy[0]) <= 4) and (abs(xy[3] - sxy[3]) <= 3) and (sw < cur_w - 6)
        if (not is_low_hp_stub_fp) and dl_x1 >= 10 and sw >= min_lshf_w and s_gr >= 0.35 and abs(sxy[3] - xy[3]) <= 4:
            gy1 = max(xy[1], xy[3] - 8) if (xy[3] - xy[1]) >= 12 else xy[1]
            gap_g = _allied_hp_green_ratio(img, [xy[0], gy1, sxy[0], xy[3]])
            gsub = img[max(0, gy1) : min(H, xy[3]), max(0, xy[0]) : min(W, sxy[0])]
            white_frac = 0.0
            if gsub.size:
                ghsv = cv2.cvtColor(gsub, cv2.COLOR_BGR2HSV)
                white_frac = float(((ghsv[:, :, 1] <= 45) & (ghsv[:, :, 2] >= 185)).mean())
            if gap_g < 0.06 and (dl_x1 >= 14 or white_frac < 0.45):
                return False, "OPT18D_LSHF", sxy

        iou = rect_iou_xyxy(xy, sxy)
        max_edge = max(abs(xy[k] - sxy[k]) for k in range(4))
        if (not is_low_hp_stub_fp) and iou < 0.55 and (abs(xy[0] - sxy[0]) >= 5 or abs(xy[3] - sxy[3]) >= 4):
            if strict_g < 0.45 or s_gr > strict_g + 0.10:
                if sw >= min_snap_w or strict_g < 0.12:
                    return False, "OPT18_SHIFT", sxy
        if strict_g >= 0.45 and iou >= 0.55 and max_edge <= 2:
            return True, "M4A_SNAP_OK", sxy
        if strict_g >= 0.65 and is_low_hp_stub_fp:
            return True, "M4A_GREEN_OK", sxy
        if iou >= 0.72 and max_edge <= 3 and strict_g >= 0.25:
            return True, "M4A_AGREE", sxy

    if strict_g < 0.05 and loose_g < 0.38:
        return False, "OPT18_ZERO_G", sxy
    return False, "HP_UNVERIFIED", sxy


def _scan_opt19_l2(
    kf_boxes_by_f: Mapping[int, Sequence[Mapping[str, Any]]],
    outro_set: set[int],
) -> List[Dict[str, Any]]:
    """OPT-19 full-KF body check (`SPIKE`, `TINY`, `NOHP`, skipping `NOHP` on legal outro frames)."""
    stats: Dict[str, List[Tuple[float, float, float]]] = {}
    tracks: Dict[str, List[Tuple[int, int, float, float]]] = {}
    for f in sorted(kf_boxes_by_f.keys()):
        bl = kf_boxes_by_f[f]
        cnt = Counter(b["cls_name"] for b in bl if b["cls_name"] != "stu_h_bar")
        for bi, b in enumerate(bl):
            cn = b["cls_name"]
            if cn == "stu_h_bar":
                continue
            xy = b["xyxy"]
            bw, bh = float(max(1, xy[2] - xy[0])), float(max(1, xy[3] - xy[1]))
            stats.setdefault(cn, []).append((bw, bh, bw * bh))
            if cnt[cn] == 1:
                tracks.setdefault(cn, []).append((f, bi, 0.5 * (xy[0] + xy[2]), 0.5 * (xy[1] + xy[3])))

    med = {
        cn: (statistics.median(v[0] for v in vs), statistics.median(v[1] for v in vs), statistics.median(v[2] for v in vs))
        for cn, vs in stats.items()
        if len(vs) >= 3
    }
    by_fb: Dict[Tuple[int, int], List[str]] = {}
    for f in sorted(kf_boxes_by_f.keys()):
        bl = kf_boxes_by_f[f]
        hps = [b["xyxy"] for b in bl if b["cls_name"] == "stu_h_bar"]
        for bi, b in enumerate(bl):
            cn = b["cls_name"]
            if cn == "stu_h_bar":
                continue
            xy = b["xyxy"]
            bw, bh = float(max(1, xy[2] - xy[0])), float(max(1, xy[3] - xy[1]))
            if (f not in outro_set) and len(hps) >= 2:
                bcx, by1 = 0.5 * (xy[0] + xy[2]), float(xy[1])
                cands = [hxy for hxy in hps if -20.0 <= (by1 - float(hxy[3])) <= 65.0]
                min_dx = min((abs(bcx - 0.5 * (hxy[0] + hxy[2])) for hxy in cands), default=9999.0)
                if (not cands) or min_dx > 32.0:
                    by_fb.setdefault((f, bi), []).append("NOHP")
            if cn in med:
                mw, mh, ma = med[cn]
                if bw < 0.62 * mw or bh < 0.62 * mh or (bw * bh) < 0.45 * ma:
                    by_fb.setdefault((f, bi), []).append("TINY")
    for cn, pts in tracks.items():
        for i in range(1, len(pts) - 1):
            fp, _, cxp, cyp = pts[i - 1]
            fc, bc, cxc, cyc = pts[i]
            fn, _, cxn, cyn = pts[i + 1]
            if (fn - fp) <= 60:
                d_pc = math.hypot(cxc - cxp, cyc - cyp)
                d_cn = math.hypot(cxn - cxc, cyn - cyc)
                d_pn = math.hypot(cxn - cxp, cyn - cyc)
                if d_pc > 38.0 and d_cn > 38.0 and d_pn < 38.0:
                    by_fb.setdefault((fc, bc), []).append("SPIKE")
    return [{"frame_idx": f, "box_idx": bi, "reasons": rs} for (f, bi), rs in sorted(by_fb.items())]


def _render_overview_4x4(
    store: Any,
    kf_items: Sequence[Dict[str, Any]],
    out_path: Path,
) -> Tuple[int, int]:
    TW, TH = 620, 366
    cells = []
    for item in kf_items:
        f = int(item["frame_idx"])
        img = store.read_frame_bgr(f)
        if img is None:
            canvas = np.full((TH, TW, 3), 24, dtype=np.uint8)
            cv2.putText(canvas, f"f={f} MISSING", (12, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 0, 255), 2)
            cells.append(canvas)
            continue
        ov = img.copy()
        for bi, b in enumerate(item["boxes"]):
            x1, y1, x2, y2 = b["xyxy"]
            cn = b["cls_name"]
            if cn == "stu_h_bar":
                cv2.rectangle(ov, (x1, y1), (x2, y2), (255, 220, 0), 2)
            else:
                cv2.rectangle(ov, (x1, y1), (x2, y2), (80, 255, 90), 2)
                cv2.putText(ov, f"b{bi}:{_short_name(cn)[:8]}", (x1, max(14, y1 - 4)), cv2.FONT_HERSHEY_SIMPLEX, 0.50, (80, 255, 90), 2, cv2.LINE_AA)
        flags = item.get("flags", [])
        is_red = any(fl in ("SPIKE", "TINY", "NOHP", "CLS_CHG", "JUMP", "HP!=B") for fl in flags)
        canvas = np.full((TH, TW, 3), 18, dtype=np.uint8)
        canvas[:20, :] = (28, 22, 165) if is_red else (22, 26, 34)
        n_b = sum(1 for b in item["boxes"] if b["cls_name"] != "stu_h_bar")
        n_h = sum(1 for b in item["boxes"] if b["cls_name"] == "stu_h_bar")
        hdr = f"f={f:04d} B={n_b} H={n_h} {','.join(flags[:5])}"
        cv2.putText(canvas, hdr[:72], (5, 14), cv2.FONT_HERSHEY_SIMPLEX, 0.42, (240, 248, 255), 1, cv2.LINE_AA)
        resized = cv2.resize(ov, (TW - 2, TH - 22), interpolation=cv2.INTER_AREA)
        canvas[21 : 21 + resized.shape[0], 1 : 1 + resized.shape[1]] = resized
        cells.append(canvas)
    return _pack_grid(cells, cols=4, out_path=out_path, max_bytes=900_000, qualities=(88, 82, 76, 70))


def _prepare_one(
    battle_root: Path,
    out_root: Path,
    sample_id: str,
    *,
    stride: int = 24,
    min_kf_gap: int = 12,
    ws: BattleDatasetWorkspace,
    name_to_id: Mapping[str, int],
) -> Dict[str, Any]:
    t0 = time.perf_counter()
    sdir = out_root / "l2_video" / sample_id
    sdir.mkdir(parents=True, exist_ok=True)
    is_frr = _is_frr_battle(sample_id)

    rv_by_f, null_frames, outro_nohp = _load_ai_review_frames(battle_root, sample_id, name_to_id)
    outro_set = set(outro_nohp)
    eff_min_gap = max(min_kf_gap, 18) if is_frr else min_kf_gap
    kfs, kf_reasons = _select_adaptive_kfs(rv_by_f, outro_set, stride=stride, min_kf_gap=eff_min_gap)
    kf_boxes = {f: rv_by_f[f] for f in kfs}

    opt19 = _scan_opt19_l2(kf_boxes, outro_set)
    opt19_by_fb = {(a["frame_idx"], a["box_idx"]): a["reasons"] for a in opt19}

    store = ws.get_sample_store(sample_id)
    body_cells_meta: List[Dict[str, Any]] = []
    hp_cells_meta: List[Dict[str, Any]] = []
    hp_m4a_list: List[Dict[str, Any]] = []
    body_imgs: List[np.ndarray] = []
    hp_imgs: List[np.ndarray] = []
    overview_items: List[Dict[str, Any]] = []

    for f in kfs:
        img = store.read_frame_bgr(f)
        if img is None:
            continue
        bl = kf_boxes[f]
        stu_xy = [(bi, b["xyxy"]) for bi, b in enumerate(bl) if b["cls_name"] != "stu_h_bar"]
        hp_xy = [(bi, b["xyxy"]) for bi, b in enumerate(bl) if b["cls_name"] == "stu_h_bar"]
        f_flags = list(kf_reasons.get(f, []))
        if f in outro_set:
            if "OUTRO" not in f_flags:
                f_flags.append("OUTRO")
        elif len(stu_xy) != len(hp_xy):
            f_flags.append("HP!=B")
        for bi, _ in stu_xy:
            for r in opt19_by_fb.get((f, bi), ()):
                if r not in f_flags:
                    f_flags.append(r)
        overview_items.append({"frame_idx": f, "boxes": bl, "flags": f_flags})

        for bi, b in enumerate(bl):
            cn = b["cls_name"]
            if cn == "stu_h_bar":
                continue
            xy = b["xyxy"]
            fl = list(opt19_by_fb.get((f, bi), []))
            if f in outro_set:
                fl.append("OUTRO")
            nb_xy = [oxy for obi, oxy in stu_xy if obi != bi and (rect_iou_xyxy(xy, oxy) > 0.01 or (min(abs(xy[2] - oxy[0]), abs(oxy[2] - xy[0])) < 18 and min(abs(xy[3] - oxy[1]), abs(oxy[3] - xy[1])) < 18))]
            if any(rect_iou_xyxy(xy, oxy) > 0.08 for oxy in nb_xy) and "OVL" not in fl:
                fl.append("OVL")
            n_idx = len(body_cells_meta)
            lbl = f"{n_idx} f{f} b{bi} {_short_name(cn)}"
            body_imgs.append(_make_opt20_body_cell(img, xy, lbl, neighbor_xyxys=nb_xy, badges=fl, pad_x=48, pad_y=32))
            body_cells_meta.append({"n": n_idx, "frame_idx": f, "box_idx": bi, "cls_name": cn, "cls_id": b["cls_id"], "xyxy": xy, "flags": fl})

        for bi, xy in hp_xy:
            others = [oxy for obi, oxy in hp_xy if obi != bi]
            ok_m4a, reason, sxy = _check_hp_opt17_18e(img, xy, others, is_frr=is_frr)
            if ok_m4a:
                hp_m4a_list.append({"frame_idx": f, "box_idx": bi, "xyxy": xy, "reason": reason})
            else:
                n_idx = len(hp_cells_meta)
                lbl = f"{n_idx} f{f} b{bi} HP"
                hp_imgs.append(_make_hp_cell(img, xy, lbl, alarm_badge=reason))
                hp_cells_meta.append({"n": n_idx, "frame_idx": f, "box_idx": bi, "cls_name": "stu_h_bar", "xyxy": xy, "reason": reason, "snap_xyxy": sxy})

    # Remove stale image pages from any prior higher-KF prepare
    for old_jpg in sdir.glob("*.jpg"):
        old_jpg.unlink(missing_ok=True)

    # Pack sheets
    body_pages = []
    for p_idx in range(0, len(body_imgs), 48):
        pn = p_idx // 48
        op = sdir / f"body_p{pn:02d}.jpg"
        q, sz = _pack_grid(body_imgs[p_idx : p_idx + 48], cols=6, out_path=op, max_bytes=920_000, qualities=(90, 84, 78, 72))
        body_pages.append({"page": pn, "path": str(op), "count": len(body_imgs[p_idx : p_idx + 48]), "q": q, "bytes": sz})

    hp_pages = []
    for p_idx in range(0, len(hp_imgs), 40):
        pn = p_idx // 40
        op = sdir / f"hp_p{pn:02d}.jpg"
        q, sz = _pack_grid(hp_imgs[p_idx : p_idx + 40], cols=4, out_path=op, max_bytes=820_000, qualities=(92, 88, 82, 76))
        hp_pages.append({"page": pn, "path": str(op), "count": len(hp_imgs[p_idx : p_idx + 40]), "q": q, "bytes": sz})

    ov_pages = []
    for p_idx in range(0, len(overview_items), 16):
        pn = p_idx // 16
        op = sdir / f"diff_frames_p{pn:02d}.jpg"
        q, sz = _render_overview_4x4(store, overview_items[p_idx : p_idx + 16], op)
        ov_pages.append({"page": pn, "path": str(op), "count": len(overview_items[p_idx : p_idx + 16]), "q": q, "bytes": sz})

    atomic_write_json(sdir / "seed_kf_boxes.json", {str(f): kf_boxes[f] for f in kfs})
    manifest = {
        "schema": "baas.l2_video_manifest.v1",
        "sample_id": sample_id,
        "is_frr": is_frr,
        "is_ally_only": True,
        "stride": stride,
        "total_open_frames": len(rv_by_f),
        "null_patch_frames": null_frames,
        "outro_nohp_frames": outro_nohp,
        "kf_count": len(kfs),
        "kf_frames": kfs,
        "body_count": len(body_cells_meta),
        "body_pages": body_pages,
        "hp_m4a_count": len(hp_m4a_list),
        "hp_review_count": len(hp_cells_meta),
        "hp_pages": hp_pages,
        "overview_pages": ov_pages,
        "opt19_alarm_count": len(opt19),
        "body_cells": body_cells_meta,
        "hp_cells": hp_cells_meta,
        "hp_m4a": hp_m4a_list,
        "elapsed_sec": round(time.perf_counter() - t0, 2),
        "created_at": utc_now_iso(),
    }
    atomic_write_json(sdir / "manifest.json", manifest)
    return {
        "sample_id": sample_id,
        "open_f": len(rv_by_f),
        "null": len(null_frames),
        "outro": len(outro_nohp),
        "kfs": len(kfs),
        "bodies": len(body_cells_meta),
        "body_p": len(body_pages),
        "hp_m4a": len(hp_m4a_list),
        "hp_rev": len(hp_cells_meta),
        "hp_p": len(hp_pages),
        "ov_p": len(ov_pages),
        "opt19": len(opt19),
        "sec": manifest["elapsed_sec"],
    }


def cmd_prepare(args: argparse.Namespace) -> None:
    battle_root = Path(args.battle_root)
    out_root = Path(args.out_root)
    _, name_to_id = _load_yaml_classes(battle_root)
    ws = BattleDatasetWorkspace(battle_root)
    try:
        res = _prepare_one(battle_root, out_root, args.sample_id, stride=int(args.stride), min_kf_gap=int(args.min_kf_gap), ws=ws, name_to_id=name_to_id)
    finally:
        ws.close_all()
    print(json.dumps(res, ensure_ascii=False, indent=2))


def cmd_batch_prepare(args: argparse.Namespace) -> None:
    t0 = time.perf_counter()
    battle_root = Path(args.battle_root)
    out_root = Path(args.out_root)
    _, name_to_id = _load_yaml_classes(battle_root)
    sids = list_l2_samples(battle_root)
    if args.limit > 0:
        sids = sids[: args.limit]
    ws = BattleDatasetWorkspace(battle_root)
    rows = []
    try:
        for sid in sids:
            r = _prepare_one(battle_root, out_root, sid, stride=int(args.stride), min_kf_gap=int(args.min_kf_gap), ws=ws, name_to_id=name_to_id)
            rows.append(r)
            print(f"  {sid:56s} open={r['open_f']:4d} null={r['null']:2d} kf={r['kfs']:2d} B={r['bodies']:3d}({r['body_p']}p) hp={r['hp_m4a']}/{r['hp_m4a']+r['hp_rev']} rev={r['hp_rev']}({r['hp_p']}p) ov={r['ov_p']}p opt19={r['opt19']} {r['sec']:.1f}s")
    finally:
        ws.close_all()
    atomic_write_json(out_root / "l2_video" / "batch_prepare_summary.json", {"samples": rows, "elapsed_sec": round(time.perf_counter() - t0, 2), "created_at": utc_now_iso()})
    print(f"\nDONE batch-prepare {len(rows)} battles in {time.perf_counter()-t0:.1f}s | tot_kfs={sum(x['kfs'] for x in rows)} | tot_body_p={sum(x['body_p'] for x in rows)} | tot_hp_p={sum(x['hp_p'] for x in rows)} | tot_ov_p={sum(x['ov_p'] for x in rows)}")


def cmd_apply(args: argparse.Namespace) -> None:
    t0 = time.perf_counter()
    battle_root = Path(args.battle_root)
    out_root = Path(args.out_root)
    sdir = out_root / "l2_video" / args.sample_id
    manifest = json.loads((sdir / "manifest.json").read_text(encoding="utf-8"))
    seed_kfs = json.loads((sdir / "seed_kf_boxes.json").read_text(encoding="utf-8"))
    edits_doc = json.loads(Path(args.edits).read_text(encoding="utf-8"))
    _, name_to_id = _load_yaml_classes(battle_root)

    sign_warns = lint_direction_sign_contradictions(edits_doc)
    sw_keys = {(w["kind"], w["n"]) for w in sign_warns}
    post_kfs: Dict[str, List[Optional[Dict[str, Any]]]] = {fk: [dict(b) for b in bl] for fk, bl in seed_kfs.items()}
    body_by_n = {int(c["n"]): c for c in manifest["body_cells"]}
    hp_by_n = {int(c["n"]): c for c in manifest["hp_cells"]}
    vb_items: List[Dict[str, Any]] = []
    vh_items: List[Dict[str, Any]] = []

    def _do(kind: str, raw_ed: Any) -> None:
        ed = _parse_edit_entry(raw_ed)
        meta = (body_by_n if kind == "body" else hp_by_n).get(ed["n"])
        if meta is None:
            raise ValueError(f"Unknown {kind} n={ed['n']}")
        fk, bi = str(meta["frame_idx"]), int(meta["box_idx"])
        old_xy = [int(v) for v in meta["xyxy"]]
        cur = post_kfs[fk][bi]
        if cur is None:
            return
        badges = ["SIGN?"] if (kind, ed["n"]) in sw_keys else []
        if ed["op"] == "drop":
            post_kfs[fk][bi] = None
            new_xy = None
        else:
            if ed["xyxy"] is not None:
                nx1, ny1, nx2, ny2 = ed["xyxy"]
            else:
                dl, dt, dr, db = ed["dxyxy"]
                nx1, ny1, nx2, ny2 = old_xy[0] + dl, old_xy[1] + dt, old_xy[2] + dr, old_xy[3] + db
            nx1, ny1 = max(0, min(W - 2, nx1)), max(0, min(H - 2, ny1))
            nx2, ny2 = max(nx1 + 2, min(W, nx2)), max(ny1 + 2, min(H, ny2))
            new_xy = [nx1, ny1, nx2, ny2]
            cn = ed["cls_name"] or cur["cls_name"]
            norm = xyxy_to_norm_box(new_xy, cn, W, H)
            upd = dict(cur)
            upd.update({"xyxy": new_xy, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"], "cls_name": cn, "cls_id": name_to_id[cn]})
            if ed["cls_name"]:
                badges.append("RECLS")
            post_kfs[fk][bi] = upd
        lst = vb_items if kind == "body" else vh_items
        lst.append({"v_idx": len(lst), "kind": kind, "n": ed["n"], "frame_idx": int(fk), "box_idx": bi, "cls_name": ed["cls_name"] or meta["cls_name"], "old_xyxy": old_xy, "new_xyxy": new_xy, "badges": badges, "why": ed["why"]})

    for ed in edits_doc.get("body_edits") or ():
        _do("body", ed)
    for ed in edits_doc.get("hp_edits") or ():
        _do("hp", ed)
    for rl in edits_doc.get("relabel") or ():
        fk, bi, cn = str(int(rl["f"])), int(rl["b"]), str(rl["cls_name"])
        if cn not in name_to_id:
            raise ValueError(f"Unknown cls_name={cn!r}")
        cur = post_kfs[fk][bi]
        if cur is not None:
            cur["cls_name"] = cn
            cur["cls_id"] = name_to_id[cn]
            vb_items.append({"v_idx": len(vb_items), "kind": "body", "n": -1, "frame_idx": int(fk), "box_idx": bi, "cls_name": cn, "old_xyxy": cur["xyxy"], "new_xyxy": cur["xyxy"], "badges": ["RECLS"], "why": str(rl.get("why") or "relabel")})
    for ab in edits_doc.get("add_boxes") or ():
        fk, cn = str(int(ab["f"])), str(ab["cls_name"])
        if cn not in name_to_id:
            raise ValueError(f"Unknown cls_name={cn!r}")
        xy = [max(0, int(ab["xyxy"][0])), max(0, int(ab["xyxy"][1])), min(W, int(ab["xyxy"][2])), min(H, int(ab["xyxy"][3]))]
        norm = xyxy_to_norm_box(xy, cn, W, H)
        bi = len(post_kfs[fk])
        post_kfs[fk].append({"cls_id": name_to_id[cn], "cls_name": cn, "xyxy": xy, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"], "conf": 1.0})
        lst = vh_items if cn == "stu_h_bar" else vb_items
        lst.append({"v_idx": len(lst), "kind": "hp" if cn == "stu_h_bar" else "body", "n": -1, "frame_idx": int(fk), "box_idx": bi, "cls_name": cn, "old_xyxy": xy, "new_xyxy": xy, "badges": ["ADD"], "why": str(ab.get("why") or "add")})

    ws = BattleDatasetWorkspace(battle_root)
    try:
        store = ws.get_sample_store(args.sample_id)
        vb_imgs = []
        for rec in vb_items:
            im = store.read_frame_bgr(rec["frame_idx"])
            if im is None:
                continue
            disp = rec["new_xyxy"] if rec["new_xyxy"] is not None else rec["old_xyxy"]
            vb_imgs.append(_make_opt20_body_cell(im, disp, f"{rec['v_idx']} f{rec['frame_idx']} {_short_name(rec['cls_name'])}" + (" DEL" if rec["new_xyxy"] is None else ""), badges=rec["badges"], pad_x=48, pad_y=32, compare_old_xyxy=rec["old_xyxy"], is_deleted=(rec["new_xyxy"] is None)))
        vh_imgs = []
        for rec in vh_items:
            im = store.read_frame_bgr(rec["frame_idx"])
            if im is None:
                continue
            disp = rec["new_xyxy"] if rec["new_xyxy"] is not None else rec["old_xyxy"]
            vh_imgs.append(_make_hp_cell(im, disp, f"{rec['v_idx']} f{rec['frame_idx']} HP" + (" DEL" if rec["new_xyxy"] is None else ""), alarm_badge=" ".join(rec["badges"]), compare_old_xyxy=rec["old_xyxy"], is_deleted=(rec["new_xyxy"] is None)))
    finally:
        ws.close_all()

    vb_pages = []
    for p_idx in range(0, len(vb_imgs), 48):
        pn = p_idx // 48
        op = sdir / f"verify_body_p{pn:02d}.jpg"
        q, sz = _pack_grid(vb_imgs[p_idx : p_idx + 48], cols=6, out_path=op, max_bytes=920_000, qualities=(90, 84, 78))
        vb_pages.append({"page": pn, "path": str(op), "count": len(vb_imgs[p_idx : p_idx + 48]), "q": q, "bytes": sz})
    vh_pages = []
    for p_idx in range(0, len(vh_imgs), 40):
        pn = p_idx // 40
        op = sdir / f"verify_hp_p{pn:02d}.jpg"
        q, sz = _pack_grid(vh_imgs[p_idx : p_idx + 40], cols=4, out_path=op, max_bytes=820_000, qualities=(92, 88, 82))
        vh_pages.append({"page": pn, "path": str(op), "count": len(vh_imgs[p_idx : p_idx + 40]), "q": q, "bytes": sz})

    atomic_write_json(sdir / "post_kf_boxes.json", post_kfs)
    atomic_write_json(sdir / "verify_index.json", {"sample_id": args.sample_id, "sign_warnings": sign_warns, "verify_body": vb_items, "verify_hp": vh_items, "verify_body_pages": vb_pages, "verify_hp_pages": vh_pages, "created_at": utc_now_iso()})
    print(f"DONE apply {args.sample_id} in {time.perf_counter()-t0:.2f}s | body_edits={len(vb_items)} ({len(vb_pages)}p) | hp_edits={len(vh_items)} ({len(vh_pages)}p) | sign_warns={len(sign_warns)}")


def cmd_verify_apply(args: argparse.Namespace) -> None:
    out_root = Path(args.out_root)
    sdir = out_root / "l2_video" / args.sample_id
    post_raw = json.loads((sdir / "post_kf_boxes.json").read_text(encoding="utf-8"))
    vidx = json.loads((sdir / "verify_index.json").read_text(encoding="utf-8"))
    verdicts = json.loads(Path(args.verdicts).read_text(encoding="utf-8-sig")) if args.verdicts else {}
    allowed_keys = {"reject_body", "partial_body", "reject_hp", "partial_hp", "override_body", "override_hp", "notes", "sample_id", "shard", "verifier", "summary"}
    bad_keys = sorted(k for k in verdicts.keys() if k not in allowed_keys)
    if bad_keys:
        raise ValueError(
            f"Unsupported verdicts.json keys {bad_keys}! Expected ONLY: reject_body, partial_body, reject_hp, partial_hp, override_body, override_hp "
            "(4-bit LTRB mask '1'=keep cyan/new, '0'=revert red/old; override=[v_idx,dl,dt,dr,db,why] relative to current new box)."
        )

    def _rev(kind: str, v_i: int, mask: Optional[str]) -> None:
        items = vidx["verify_body"] if kind == "body" else vidx["verify_hp"]
        rec = next((x for x in items if int(x["v_idx"]) == v_i), None)
        if rec is None:
            raise ValueError(f"Unknown {kind} v_idx={v_i}")
        fk, bi = str(rec["frame_idx"]), int(rec["box_idx"])
        if mask is None:
            if "ADD" in rec.get("badges", []):
                post_raw[fk][bi] = None
            else:
                ox = rec["old_xyxy"]
                norm = xyxy_to_norm_box(ox, rec["cls_name"], W, H)
                cur = post_raw[fk][bi] or {"cls_name": rec["cls_name"], "conf": 1.0}
                cur.update({"xyxy": ox, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"]})
                post_raw[fk][bi] = cur
        else:
            ox = rec["old_xyxy"]
            nx = rec["new_xyxy"] or ox
            merged = [nx[k] if mask[k] == "1" else ox[k] for k in range(4)]
            norm = xyxy_to_norm_box(merged, rec["cls_name"], W, H)
            cur = post_raw[fk][bi] or {"cls_name": rec["cls_name"], "conf": 1.0}
            cur.update({"xyxy": merged, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"]})
            post_raw[fk][bi] = cur

    cnt = 0
    for kind, kr, kp in (("body", "reject_body", "partial_body"), ("hp", "reject_hp", "partial_hp")):
        for e in verdicts.get(kr) or ():
            _rev(kind, int(e[0] if isinstance(e, list) else e), None)
            cnt += 1
        for e in verdicts.get(kp) or ():
            _rev(kind, int(e[0]), str(e[1]))
            cnt += 1

    # Optional verifier residual override: [v_idx, dl, dt, dr, db, "why"] relative to current NEW box
    ovr_cnt = 0
    ovr_recs: List[Tuple[str, Dict[str, Any], List[int]]] = []
    for kind, key_o in (("body", "override_body"), ("hp", "override_hp")):
        items = vidx["verify_body"] if kind == "body" else vidx["verify_hp"]
        for entry in verdicts.get(key_o) or ():
            v_i, dl, dt, dr, db = int(entry[0]), int(entry[1]), int(entry[2]), int(entry[3]), int(entry[4])
            rec = next((x for x in items if int(x["v_idx"]) == v_i), None)
            if rec is None:
                raise ValueError(f"Unknown {kind} v_idx={v_i} for override")
            fk, bi = str(rec["frame_idx"]), int(rec["box_idx"])
            cur = post_raw[fk][bi]
            base_xy = (cur["xyxy"] if cur is not None else (rec["new_xyxy"] or rec["old_xyxy"]))
            nxy = [max(0, min(W - 2, base_xy[0] + dl)), max(0, min(H - 2, base_xy[1] + dt)), 0, 0]
            nxy[2] = max(nxy[0] + 2, min(W, base_xy[2] + dr))
            nxy[3] = max(nxy[1] + 2, min(H, base_xy[3] + db))
            norm = xyxy_to_norm_box(nxy, rec["cls_name"], W, H)
            upd = dict(cur) if cur is not None else {"cls_name": rec["cls_name"], "conf": 1.0}
            upd.update({"xyxy": nxy, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"]})
            post_raw[fk][bi] = upd
            ovr_recs.append((kind, rec, nxy))
            ovr_cnt += 1

    if ovr_recs:
        ws = BattleDatasetWorkspace(DEFAULT_BATTLE_ROOT)
        try:
            store = ws.get_sample_store(args.sample_id)
            ob_imgs, oh_imgs = [], []
            for kind, rec, nxy in ovr_recs:
                im = store.read_frame_bgr(int(rec["frame_idx"]))
                if im is None:
                    continue
                if kind == "body":
                    ob_imgs.append(_make_opt20_body_cell(im, nxy, f"{rec['v_idx']} f{rec['frame_idx']} {_short_name(rec['cls_name'])}", badges=["OVR"], pad_x=48, pad_y=32, compare_old_xyxy=rec["new_xyxy"] or rec["old_xyxy"]))
                else:
                    oh_imgs.append(_make_hp_cell(im, nxy, f"{rec['v_idx']} f{rec['frame_idx']} HP", alarm_badge="OVR", compare_old_xyxy=rec["new_xyxy"] or rec["old_xyxy"]))
            if ob_imgs:
                _pack_grid(ob_imgs, cols=6, out_path=sdir / "verify_override_body.jpg", max_bytes=920_000, qualities=(90, 84, 78))
            if oh_imgs:
                _pack_grid(oh_imgs, cols=4, out_path=sdir / "verify_override_hp.jpg", max_bytes=820_000, qualities=(92, 88, 82))
        finally:
            ws.close_all()

    final_kfs = {fk: [b for b in bl if b is not None] for fk, bl in post_raw.items()}
    atomic_write_json(sdir / "final_kf_boxes.json", final_kfs)
    print(f"DONE verify-apply {args.sample_id} | reverted={cnt} | overridden={ovr_cnt} | kfs={len(final_kfs)}")


def cmd_finalize(args: argparse.Namespace) -> None:
    """Propagate refined KF edits onto ALL non-null `ai_review.json` open frames.

    Handles all 4 propagation regimes (`#729`):
      1. Full-span `drop` (both bounding KFs dropped OR one dropped while the other has no kept match,
         plus optional explicit `drop_spans` in `edits.json`).
      2. Full-span `add_boxes` & `relabel` (interpolates matched `add_boxes` pairs between KFs when
         dist < 160px and gap <= 48f; propagates relabels cleanly).
      3. Large-offset correction (`max(|dxy|) > 30px`): switches automatically from `orig + lerp(delta)`
         to **absolute linear interpolation** between verified `final_box[kl]` and `final_box[kr]`
         so wild intermediate pillar/teammate jumps never pull the corrected trajectory off-target!
      4. Built-in full-batch health audit (`kf_dup`, `prop_dup`, `null_leaked`, `outro_hp_leaked`,
         `frr_wide_gt68`, `max_frame_jump_px`, `opt19_kf`, `w>h%`, `delta_mean_w/h`).
    """
    t0 = time.perf_counter()
    battle_root = Path(args.battle_root)
    out_root = Path(args.out_root)
    sdir = out_root / "l2_video" / args.sample_id
    outbox = out_root / "outbox"
    outbox.mkdir(parents=True, exist_ok=True)
    _, name_to_id = _load_yaml_classes(battle_root)
    is_frr = _is_frr_battle(args.sample_id)
    max_hp_w = 68 if is_frr else 84

    rv_by_f, null_frames, outro_nohp = _load_ai_review_frames(battle_root, args.sample_id, name_to_id)
    null_set = set(null_frames)
    outro_set = set(outro_nohp)
    seed_kfs = {int(k): v for k, v in json.loads((sdir / "seed_kf_boxes.json").read_text(encoding="utf-8")).items()}
    fp = sdir / "final_kf_boxes.json"
    if not fp.exists():
        fp = sdir / "post_kf_boxes.json"
    final_kfs = {int(k): [b for b in v if b is not None] for k, v in json.loads(fp.read_text(encoding="utf-8")).items()}

    # Optional explicit drop_spans / relabel_spans from edits file if stored alongside manifest
    explicit_drop_spans: List[Dict[str, Any]] = []
    explicit_relabel_spans: List[Dict[str, Any]] = []
    for cand_ed in (sdir / "edits.json", out_root / "l2_video" / f"{args.sample_id}_edits.json"):
        if cand_ed.is_file():
            try:
                edoc = json.loads(cand_ed.read_text(encoding="utf-8"))
                explicit_drop_spans.extend(edoc.get("drop_spans") or ())
                explicit_relabel_spans.extend(edoc.get("relabel_spans") or ())
            except Exception:
                pass

    # Partition each KF's diff into matched deltas, drops, and newly added boxes
    kf_list = sorted(final_kfs.keys())
    kf_deltas: Dict[int, List[Dict[str, Any]]] = {}
    kf_drops: Dict[int, List[Dict[str, Any]]] = {}
    kf_adds: Dict[int, List[Dict[str, Any]]] = {}
    for kf in kf_list:
        sb = seed_kfs.get(kf, [])
        fb = final_kfs.get(kf, [])
        pairs = []
        for si, a in enumerate(sb):
            for fi_, c in enumerate(fb):
                iou = rect_iou_xyxy(a["xyxy"], c["xyxy"])
                if iou >= 0.20:
                    bonus = 1.0 if a["cls_name"] == c["cls_name"] else 0.0
                    pairs.append((iou + bonus, si, fi_))
        pairs.sort(reverse=True)
        used_s: set[int] = set()
        used_f: set[int] = set()
        d_entries = []
        for _, si, fi_ in pairs:
            if si in used_s or fi_ in used_f:
                continue
            used_s.add(si)
            used_f.add(fi_)
            a, c = sb[si], fb[fi_]
            d_entries.append({
                "cls_name": a["cls_name"],
                "new_cls": c["cls_name"],
                "orig_xyxy": [int(v) for v in a["xyxy"]],
                "final_xyxy": [int(v) for v in c["xyxy"]],
                "dxyxy": [int(c["xyxy"][k] - a["xyxy"][k]) for k in range(4)],
            })
        kf_deltas[kf] = d_entries
        kf_drops[kf] = [
            {"cls_name": sb[si]["cls_name"], "orig_xyxy": [int(v) for v in sb[si]["xyxy"]]}
            for si in range(len(sb))
            if si not in used_s
        ]
        kf_adds[kf] = [
            {"cls_name": fb[fi_]["cls_name"], "xyxy": [int(v) for v in fb[fi_]["xyxy"]], "conf": float(fb[fi_].get("conf", 1.0))}
            for fi_ in range(len(fb))
            if fi_ not in used_f
        ]

    def _match_entry(
        entries: Sequence[Dict[str, Any]],
        cls_name: str,
        xy: Sequence[int],
        *,
        min_iou: float = 0.25,
        allow_center_fallback: bool = True,
        max_center_dist: float = 90.0,
    ) -> Optional[Dict[str, Any]]:
        best = None
        best_iou = min_iou
        for e in entries:
            if e["cls_name"] != cls_name:
                continue
            iou = rect_iou_xyxy(xy, e["orig_xyxy"])
            if iou > best_iou:
                best_iou = iou
                best = e
        if best is not None or (not allow_center_fallback):
            return best
        # Unique nearest same-class center-distance fallback (prevents FRR fast-move IoU<0.25 drop-to-zero!)
        cands = []
        for e in entries:
            if e["cls_name"] != cls_name:
                continue
            d = _center_dist(xy, e["orig_xyxy"])
            if d <= max_center_dist:
                cands.append((d, e))
        if not cands:
            return None
        cands.sort(key=lambda x: x[0])
        if len(cands) >= 2 and (cands[1][0] - cands[0][0]) < 15.0:
            return None  # ambiguous competition — do not guess
        return cands[0][1]

    def _center_dist(a: Sequence[int], b: Sequence[int]) -> float:
        return math.hypot(0.5 * (a[0] + a[2]) - 0.5 * (b[0] + b[2]), 0.5 * (a[1] + a[3]) - 0.5 * (b[1] + b[3]))

    def _has_same_cls_near(entries: Sequence[Dict[str, Any]], cls_name: str, xy: Sequence[int], max_dist: float = 120.0) -> bool:
        return any(e["cls_name"] == cls_name and _center_dist(xy, e["orig_xyxy"]) <= max_dist for e in entries)

    import bisect

    records = []
    tot_b = tot_h = wh_gt = bad_cls = frr_wide_gt68 = hp_gt_max_w = 0
    kf_dup_hp = kf_dup_bd = prop_dup_hp = prop_dup_bd = 0
    dedup_dropped_hp = dedup_dropped_bd = 0
    unmatched_non_kf_boxes = 0
    null_leaked = outro_hp_leaked = 0
    delta_lerp_cnt = abs_lerp_cnt = drop_interp_cnt = add_interp_cnt = relabel_interp_cnt = 0
    widths, heights = [], []
    orig_b = orig_h = orig_wh_gt = 0
    orig_widths, orig_heights = [], []
    prev_centers_by_cls: Dict[str, Tuple[int, float, float]] = {}
    max_frame_jump_px = 0.0
    top_jumps: List[Tuple[float, int, str]] = []

    kf_set = set(final_kfs.keys())
    for f in sorted(rv_by_f.keys()):
        if f in null_set:
            continue
        orig_bl = rv_by_f[f]
        for b in orig_bl:
            if b["cls_name"] == "stu_h_bar":
                orig_h += 1
            else:
                orig_b += 1
                bw0, bh0 = b["xyxy"][2] - b["xyxy"][0], b["xyxy"][3] - b["xyxy"][1]
                orig_widths.append(bw0)
                orig_heights.append(bh0)
                if bw0 > bh0:
                    orig_wh_gt += 1

        if f in kf_set:
            out_raw = [dict(b) for b in final_kfs[f]]
            # Enforce outro 0-HP invariant on KFs too
            if f in outro_set:
                out_raw = [b for b in out_raw if b["cls_name"] != "stu_h_bar"]
        else:
            pos = bisect.bisect_left(kf_list, f)
            kl = kf_list[pos - 1] if pos > 0 else None
            kr = kf_list[pos] if pos < len(kf_list) else None
            if kl is not None and any(kl < nf < f for nf in null_set):
                kl = None
            if kr is not None and any(f < nf < kr for nf in null_set):
                kr = None
            if kl is not None and f - kl > 48:
                kl = None
            if kr is not None and kr - f > 48:
                kr = None
            alpha = ((f - kl) / float(max(1, kr - kl))) if (kl is not None and kr is not None) else (0.0 if kl is not None else 1.0)

            out_raw = []
            for b in orig_bl:
                cn = b["cls_name"]
                xy = [int(v) for v in b["xyxy"]]
                if cn == "stu_h_bar" and f in outro_set:
                    continue
                # Explicit drop_spans override
                if any(int(sp["f0"]) <= f <= int(sp["f1"]) and str(sp["cls_name"]) == cn for sp in explicit_drop_spans):
                    drop_interp_cnt += 1
                    continue

                ml = _match_entry(kf_deltas.get(kl, ()), cn, xy) if kl is not None else None
                mr = _match_entry(kf_deltas.get(kr, ()), cn, xy) if kr is not None else None
                dl_drop_entry = _match_entry(kf_drops.get(kl, ()), cn, xy, min_iou=0.55, allow_center_fallback=False) if kl is not None else None
                dr_drop_entry = _match_entry(kf_drops.get(kr, ()), cn, xy, min_iou=0.55, allow_center_fallback=False) if kr is not None else None
                dl_drop = dl_drop_entry is not None
                dr_drop = dr_drop_entry is not None

                # Rule 1: Smart drop propagation (double-side drop OR single-side IoU>=0.55 drop without competing kept box)
                if (dl_drop and dr_drop) or (dl_drop and mr is None) or (dr_drop and ml is None):
                    other_has_kept = (
                        (dl_drop and kr is not None and (not dr_drop) and _has_same_cls_near(kf_deltas.get(kr, ()), cn, xy, 90.0))
                        or (dr_drop and kl is not None and (not dl_drop) and _has_same_cls_near(kf_deltas.get(kl, ()), cn, xy, 90.0))
                    )
                    if not other_has_kept:
                        drop_interp_cnt += 1
                        continue

                # Rule 3: Large-offset (>30px) absolute linear interpolation vs normal delta lerp
                new_cn = cn
                if ml is not None and mr is not None:
                    max_abs_d = max(max(abs(v) for v in ml["dxyxy"]), max(abs(v) for v in mr["dxyxy"]))
                    if max_abs_d > 30 and _center_dist(ml["final_xyxy"], mr["final_xyxy"]) <= 140.0:
                        new_xy = [int(round(ml["final_xyxy"][k] * (1.0 - alpha) + mr["final_xyxy"][k] * alpha)) for k in range(4)]
                        abs_lerp_cnt += 1
                    else:
                        dxy = [int(round(ml["dxyxy"][k] * (1.0 - alpha) + mr["dxyxy"][k] * alpha)) for k in range(4)]
                        new_xy = [xy[k] + dxy[k] for k in range(4)]
                        delta_lerp_cnt += 1
                    if ml["new_cls"] == mr["new_cls"]:
                        new_cn = ml["new_cls"]
                    else:
                        new_cn = ml["new_cls"] if alpha < 0.5 else mr["new_cls"]
                elif ml is not None:
                    if max(abs(v) for v in ml["dxyxy"]) > 30 and _center_dist(xy, ml["orig_xyxy"]) <= 45.0:
                        new_xy = list(ml["final_xyxy"])
                        abs_lerp_cnt += 1
                    else:
                        new_xy = [xy[k] + ml["dxyxy"][k] for k in range(4)]
                        delta_lerp_cnt += 1
                    new_cn = ml["new_cls"]
                elif mr is not None:
                    if max(abs(v) for v in mr["dxyxy"]) > 30 and _center_dist(xy, mr["orig_xyxy"]) <= 45.0:
                        new_xy = list(mr["final_xyxy"])
                        abs_lerp_cnt += 1
                    else:
                        new_xy = [xy[k] + mr["dxyxy"][k] for k in range(4)]
                        delta_lerp_cnt += 1
                    new_cn = mr["new_cls"]
                else:
                    unmatched_non_kf_boxes += 1
                    new_xy = list(xy)

                # Explicit relabel_spans override
                for rsp in explicit_relabel_spans:
                    if int(rsp["f0"]) <= f <= int(rsp["f1"]) and str(rsp["from_cls"]) == new_cn:
                        new_cn = str(rsp["to_cls"])
                if new_cn != cn:
                    relabel_interp_cnt += 1

                nx1, ny1 = max(0, min(W - 2, new_xy[0])), max(0, min(H - 2, new_xy[1]))
                nx2, ny2 = max(nx1 + 2, min(W, new_xy[2])), max(ny1 + 2, min(H, new_xy[3]))
                # Do NOT silently truncate right white border of stu_h_bar; flag in `hp_gt_max_w` instead!
                if new_cn == "stu_h_bar" and (nx2 - nx1) > max_hp_w:
                    hp_gt_max_w += 1
                norm = xyxy_to_norm_box([nx1, ny1, nx2, ny2], new_cn, W, H)
                out_raw.append({"cls_id": name_to_id[new_cn], "cls_name": new_cn, "xyxy": [nx1, ny1, nx2, ny2], "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"], "conf": b.get("conf", 1.0)})

            # Rule 2: Propagate matched `add_boxes` pairs between bounding KFs (skip stu_h_bar on outro frames)
            if kl is not None and kr is not None:
                adds_l = kf_adds.get(kl, ())
                adds_r = kf_adds.get(kr, ())
                used_r: set[int] = set()
                for al in adds_l:
                    cn = al["cls_name"]
                    if cn == "stu_h_bar" and f in outro_set:
                        continue
                    best_ri = None
                    best_d = 160.0
                    for ri, ar in enumerate(adds_r):
                        if ri in used_r or ar["cls_name"] != cn:
                            continue
                        dd = _center_dist(al["xyxy"], ar["xyxy"])
                        if dd < best_d:
                            best_d = dd
                            best_ri = ri
                    if best_ri is not None:
                        used_r.add(best_ri)
                        ar = adds_r[best_ri]
                        axy = [int(round(al["xyxy"][k] * (1.0 - alpha) + ar["xyxy"][k] * alpha)) for k in range(4)]
                        axy = [max(0, min(W - 2, axy[0])), max(0, min(H - 2, axy[1])), max(2, min(W, axy[2])), max(2, min(H, axy[3]))]
                        if axy[2] <= axy[0]:
                            axy[2] = min(W, axy[0] + 2)
                        if axy[3] <= axy[1]:
                            axy[3] = min(H, axy[1] + 2)
                        if not any(b_["cls_name"] == cn and rect_iou_xyxy(b_["xyxy"], axy) >= 0.30 for b_ in out_raw):
                            norm = xyxy_to_norm_box(axy, cn, W, H)
                            out_raw.append({"cls_id": name_to_id[cn], "cls_name": cn, "xyxy": axy, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"], "conf": 1.0})
                            add_interp_cnt += 1

        def _is_true_hp_dup(a_xy: Sequence[int], b_xy: Sequence[int]) -> bool:
            iou = rect_iou_xyxy(a_xy, b_xy)
            dyc = abs(0.5 * (a_xy[1] + a_xy[3]) - 0.5 * (b_xy[1] + b_xy[3]))
            return iou >= 0.70 or (iou >= 0.65 and dyc <= 2.0)

        # Guarantee zero TRUE duplicate HP bars (`IoU>=0.70` or `IoU>=0.65 & |dyc|<=2px`, preserving stacked front-line bars!)
        # and zero same-class body dups (IoU >= 0.55)
        kept_hp: List[Dict[str, Any]] = []
        kept_bd: List[Dict[str, Any]] = []
        for b in sorted(out_raw, key=lambda x: float(x.get("conf", 1.0)), reverse=True):
            if b["cls_name"] == "stu_h_bar":
                if any(_is_true_hp_dup(b["xyxy"], k["xyxy"]) for k in kept_hp):
                    dedup_dropped_hp += 1
                    continue
                kept_hp.append(b)
            else:
                if any(b["cls_name"] == k["cls_name"] and rect_iou_xyxy(b["xyxy"], k["xyxy"]) >= 0.55 for k in kept_bd):
                    dedup_dropped_bd += 1
                    continue
                kept_bd.append(b)
        final_bl = kept_bd + kept_hp

        # Post-dedup audit counts (verify strictly 0!)
        for a_i in range(len(kept_hp)):
            for c_i in range(a_i + 1, len(kept_hp)):
                if _is_true_hp_dup(kept_hp[a_i]["xyxy"], kept_hp[c_i]["xyxy"]):
                    if f in kf_set:
                        kf_dup_hp += 1
                    else:
                        prop_dup_hp += 1
        for a_i in range(len(kept_bd)):
            for c_i in range(a_i + 1, len(kept_bd)):
                if kept_bd[a_i]["cls_name"] == kept_bd[c_i]["cls_name"] and rect_iou_xyxy(kept_bd[a_i]["xyxy"], kept_bd[c_i]["xyxy"]) >= 0.55:
                    if f in kf_set:
                        kf_dup_bd += 1
                    else:
                        prop_dup_bd += 1
        if f in outro_set and kept_hp:
            outro_hp_leaked += len(kept_hp)
        if f in null_set:
            null_leaked += 1

        # Track consecutive frame-to-frame max jump per single-instance class
        bd_cnt = Counter(b["cls_name"] for b in kept_bd)
        for b in kept_bd:
            cn = b["cls_name"]
            if bd_cnt[cn] == 1:
                cxp = 0.5 * (b["xyxy"][0] + b["xyxy"][2])
                cyp = 0.5 * (b["xyxy"][1] + b["xyxy"][3])
                if cn in prev_centers_by_cls:
                    pf, px, py = prev_centers_by_cls[cn]
                    if 0 < (f - pf) <= 3:
                        jp = math.hypot(cxp - px, cyp - py)
                        if jp > max_frame_jump_px:
                            max_frame_jump_px = jp
                        if jp > 80.0:
                            top_jumps.append((round(jp, 1), f, cn))
                prev_centers_by_cls[cn] = (f, cxp, cyp)

        out_boxes = []
        for b in final_bl:
            cn = str(b["cls_name"])
            if cn not in name_to_id:
                bad_cls += 1
            xy = b["xyxy"]
            norm = xyxy_to_norm_box(xy, cn, W, H)
            out_boxes.append({"cls_id": name_to_id[cn], "cls_name": cn, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"], "conf": round(float(b.get("conf", 1.0)), 4)})
            if cn == "stu_h_bar":
                tot_h += 1
                if is_frr and (xy[2] - xy[0]) > 68:
                    frr_wide_gt68 += 1
            else:
                tot_b += 1
                bw, bh = xy[2] - xy[0], xy[3] - xy[1]
                widths.append(bw)
                heights.append(bh)
                if bw > bh:
                    wh_gt += 1

        records.append({
            "schema": "baas.legacy_fix.v1",
            "sample_id": args.sample_id,
            "frame_idx": f,
            "op": "replace_frame_boxes",
            "expand_duplicate_run": False,
            "boxes": out_boxes,
        })

    opt19_kf_final = _scan_opt19_l2(final_kfs, outro_set)
    top_jumps.sort(reverse=True)
    out_jsonl = outbox / f"{args.sample_id}__legacy_final.jsonl"
    sha = write_jsonl_atomic(out_jsonl, records)
    mw = float(np.mean(widths)) if widths else 0.0
    mh = float(np.mean(heights)) if heights else 0.0
    omw = float(np.mean(orig_widths)) if orig_widths else 0.0
    omh = float(np.mean(orig_heights)) if orig_heights else 0.0
    rep = {
        "sample_id": args.sample_id,
        "output_jsonl": str(out_jsonl),
        "sha256": sha,
        "frames_emitted": len(records),
        "null_patch_preserved": len(null_frames),
        "null_patch_leaked": null_leaked,
        "outro_nohp_preserved": len(outro_nohp),
        "outro_hp_leaked": outro_hp_leaked,
        "orig_bodies": orig_b,
        "orig_hps": orig_h,
        "orig_wh_gt_pct": round(orig_wh_gt / max(1, orig_b) * 100.0, 2),
        "orig_mean_w": round(omw, 2),
        "orig_mean_h": round(omh, 2),
        "new_bodies": tot_b,
        "new_hps": tot_h,
        "new_wh_gt_pct": round(wh_gt / max(1, tot_b) * 100.0, 2),
        "mean_w": round(mw, 2),
        "mean_h": round(mh, 2),
        "delta_mean_w": round(mw - omw, 2),
        "delta_mean_h": round(mh - omh, 2),
        "kf_dup_hp": kf_dup_hp,
        "kf_dup_bd": kf_dup_bd,
        "prop_dup_hp": prop_dup_hp,
        "prop_dup_bd": prop_dup_bd,
        "dedup_dropped_hp": dedup_dropped_hp,
        "dedup_dropped_bd": dedup_dropped_bd,
        "unmatched_non_kf_boxes": unmatched_non_kf_boxes,
        "hp_gt_max_w": hp_gt_max_w,
        "bad_cls": bad_cls,
        "frr_wide_gt68": frr_wide_gt68,
        "max_frame_jump_px": round(max_frame_jump_px, 1),
        "top_jumps_gt80": top_jumps[:8],
        "opt19_kf_alarms": len(opt19_kf_final),
        "propagation_stats": {
            "delta_lerp": delta_lerp_cnt,
            "abs_lerp_gt30px": abs_lerp_cnt,
            "drop_interp": drop_interp_cnt,
            "add_interp": add_interp_cnt,
            "relabel_interp": relabel_interp_cnt,
        },
        "elapsed_sec": round(time.perf_counter() - t0, 2),
        "created_at": utc_now_iso(),
    }
    atomic_write_json(sdir / "finalize_report.json", rep)
    print(f"DONE finalize {args.sample_id} -> {out_jsonl.name} SHA={sha[:12]} | f={len(records)} (null={len(null_frames)}/{null_leaked} outro={len(outro_nohp)}/{outro_hp_leaked}) | B={orig_b}->{tot_b} H={orig_h}->{tot_h} w>h={rep['orig_wh_gt_pct']}%->{rep['new_wh_gt_pct']}% dw={rep['delta_mean_w']:+.2f} dh={rep['delta_mean_h']:+.2f} | dup=({kf_dup_hp},{kf_dup_bd},{prop_dup_hp},{prop_dup_bd}) dedup_drop=({dedup_dropped_hp},{dedup_dropped_bd}) unmatch={unmatched_non_kf_boxes} hp>max={hp_gt_max_w} frr>68={frr_wide_gt68} max_jmp={rep['max_frame_jump_px']} opt19_kf={len(opt19_kf_final)} | props={rep['propagation_stats']}")


def main() -> None:
    ap = argparse.ArgumentParser(description="Track L2 legacy continuous-video driver (--seed-from-ai-review + OPT-20)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sp_p = sub.add_parser("prepare")
    sp_p.add_argument("--sample-id", required=True)
    sp_p.add_argument("--stride", type=int, default=24)
    sp_p.add_argument("--min-kf-gap", type=int, default=12)
    sp_p.add_argument("--battle-root", default=str(DEFAULT_BATTLE_ROOT))
    sp_p.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))

    sp_bp = sub.add_parser("batch-prepare")
    sp_bp.add_argument("--stride", type=int, default=24)
    sp_bp.add_argument("--min-kf-gap", type=int, default=12)
    sp_bp.add_argument("--limit", type=int, default=0)
    sp_bp.add_argument("--battle-root", default=str(DEFAULT_BATTLE_ROOT))
    sp_bp.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))

    sp_a = sub.add_parser("apply")
    sp_a.add_argument("--sample-id", required=True)
    sp_a.add_argument("--edits", required=True)
    sp_a.add_argument("--battle-root", default=str(DEFAULT_BATTLE_ROOT))
    sp_a.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))

    sp_v = sub.add_parser("verify-apply")
    sp_v.add_argument("--sample-id", required=True)
    sp_v.add_argument("--verdicts", default=None)
    sp_v.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))

    sp_f = sub.add_parser("finalize")
    sp_f.add_argument("--sample-id", required=True)
    sp_f.add_argument("--battle-root", default=str(DEFAULT_BATTLE_ROOT))
    sp_f.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))

    args = ap.parse_args()
    if args.cmd == "prepare":
        cmd_prepare(args)
    elif args.cmd == "batch-prepare":
        cmd_batch_prepare(args)
    elif args.cmd == "apply":
        cmd_apply(args)
    elif args.cmd == "verify-apply":
        cmd_verify_apply(args)
    elif args.cmd == "finalize":
        cmd_finalize(args)


if __name__ == "__main__":
    main()
