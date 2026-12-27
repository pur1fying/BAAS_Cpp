#!/usr/bin/env python3
"""Track L1 driver for discrete HUMAN_VERIFIED frames (e.g., `legacy_cvat_yolo_v1_cn_741f`).

Strictly read-only against `<battle-root>`.
Writes ONLY under isolated `<out-root>` (default `<work-root>/legacy_fix`).

Design highlights:
  - Seeds from `ai_review.json` (`3,007B + 2,940H`) by default (already includes ~1,463 weapon
    right-edge expansions & 2,940 HP bar anchors), while cross-referencing `labels.pb`
    to force-flag every `ONLY_RV`, `ONLY_PB`, `SWAP`, `SHRUNK>2px`, and `HP!=student_body` frame.
  - Preserves frozen legacy class `cls_id=13` (`Nighttime Nero`, Shiro&Kuro Jack-in-the-Box, 77 boxes)
    untouched and excludes it from `hp!=student_body` mismatch alarms.
  - **OPT-20 Wide Weapon Padding**: body vernier Delta Grid cells use `pad_x>=48px, pad_y>=32px`
    (48 cells/page, 6x8 or 8x6 nearest-neighbor zoom) with exterior `1/5/10/20/30/40px` ticks and
    pale-gray dashed neighbor boxes so sniper rifles, railguns, and MGs stay 100% visible!
  - **OPT-17/18/18D HP Auto-Tiering**: clean allied lime-green + white-border self-agreement HP bars
    auto-pass as `M4-A`; only suspicious/shifted/zero-green/low-conf bars enter 40/p Q92 `hp_p*.jpg`.
  - **4x4 Full-Frame Diff Audit Pages** per shard highlight all 5 diff categories + `labels.pb`-only
    ghost hints (e.g., `f=215 Eimi`, `f=515`, `f=537`, `f=740` missing HP).
  - Subcommands: `prepare`, `apply`, `verify-apply`, `merge`.
"""

from __future__ import annotations

import argparse
import hashlib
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
import yaml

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
    write_capped_image,
    write_jsonl_atomic,
    xyxy_to_norm_box,
)
from m1_render_delta_grid import _allied_hp_green_ratio

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.assist import snap_hp_bar_in_roi
from baas_annotator.columnar_store import BattleDatasetWorkspace

SAMPLE_ID = "legacy_cvat_yolo_v1_cn_741f"
LEGACY_PROPS = frozenset({"Nighttime Nero"})
DEFAULT_OUT_ROOT = DEFAULT_WORK_ROOT / "legacy_fix"

SHARD_RANGES: Tuple[Tuple[str, int, int], ...] = (
    ("S0", 0, 123),
    ("S1", 124, 247),
    ("S2", 248, 371),
    ("S3", 372, 495),
    ("S4", 496, 618),
    ("S5", 619, 740),
)

DROP_OPS = frozenset({"drop", "del", "delete"})


def _draw_text_outline(
    img: np.ndarray,
    text: str,
    pt: Tuple[int, int],
    color: Tuple[int, int, int],
    scale: float = 0.37,
) -> None:
    cv2.putText(img, text, pt, cv2.FONT_HERSHEY_SIMPLEX, scale, (0, 0, 0), 2, cv2.LINE_AA)
    cv2.putText(img, text, pt, cv2.FONT_HERSHEY_SIMPLEX, scale, color, 1, cv2.LINE_AA)


def _load_yaml_classes(battle_root: Path) -> Tuple[List[str], Dict[str, int]]:
    yc = yaml.safe_load((battle_root / "yolo_classes.yaml").read_text(encoding="utf-8"))
    raw = yc.get("names", {})
    if isinstance(raw, list):
        names = [str(v) for v in raw]
    else:
        max_id = max(int(k) for k in raw.keys())
        names = [""] * (max_id + 1)
        for k, v in raw.items():
            names[int(k)] = str(v)
    return names, {n: i for i, n in enumerate(names) if n}


def _short_name(cls_name: str) -> str:
    s = cls_name.replace(" (Swimsuit)", "Sw").replace(" (Maid)", "Md").replace(" (Track)", "Tr")
    s = s.replace(" (Armed)", "Ar").replace(" (New Year)", "NY").replace("Nighttime Nero", "NeroBox")
    return s


def _make_opt20_body_cell(
    frame_bgr: np.ndarray,
    box_xyxy: Sequence[int],
    label: str,
    *,
    neighbor_xyxys: Sequence[Sequence[int]] = (),
    badges: Sequence[str] = (),
    cell_size: Tuple[int, int] = (344, 278),
    pad_x: int = 48,
    pad_y: int = 32,
    compare_old_xyxy: Optional[Sequence[int]] = None,
    is_deleted: bool = False,
) -> np.ndarray:
    """OPT-20 wide-padding nearest-neighbor vernier cell (`pad_x>=48, pad_y>=32`).

    For `compare_old_xyxy` (blind verify mode), draws short red ticks for OLD box
    and long cyan exterior guides for NEW box.
    """
    w_cell, h_cell = cell_size
    hdr_h = 18
    x1, y1, x2, y2 = [int(v) for v in box_xyxy]
    if compare_old_xyxy is not None:
        ox1, oy1, ox2, oy2 = [int(v) for v in compare_old_xyxy]
        ux1, uy1 = min(x1, ox1), min(y1, oy1)
        ux2, uy2 = max(x2, ox2), max(y2, oy2)
    else:
        ux1, uy1, ux2, uy2 = x1, y1, x2, y2

    bw, bh = max(1, ux2 - ux1), max(1, uy2 - uy1)
    scale = min((w_cell - 8) / float(bw + pad_x * 2), (h_cell - hdr_h - 6) / float(bh + pad_y * 2), 2.15)
    dx = w_cell / 2.0 - 0.5 * (ux1 + ux2) * scale
    dy = (h_cell + hdr_h) / 2.0 - 0.5 * (uy1 + uy2) * scale

    mat = np.float32([[scale, 0.0, dx + (scale - 1.0) * 0.5], [0.0, scale, dy + (scale - 1.0) * 0.5]])
    cell = cv2.warpAffine(frame_bgr, mat, (w_cell, h_cell), flags=cv2.INTER_NEAREST, borderValue=(14, 16, 20))

    # Pale-gray dashed neighbor outlines (under target guides, non-obscuring)
    if neighbor_xyxys:
        nb_col = (175, 180, 190)
        for nxy in neighbor_xyxys:
            nx1 = int(round(nxy[0] * scale + dx))
            ny1 = int(round(nxy[1] * scale + dy))
            nx2 = int(round(nxy[2] * scale + dx)) - 1
            ny2 = int(round(nxy[3] * scale + dy)) - 1
            if nx2 <= 0 or nx1 >= w_cell or ny2 <= hdr_h or ny1 >= h_cell:
                continue
            xa, xb = max(0, nx1), min(w_cell - 1, nx2)
            ya, yb = max(hdr_h, ny1), min(h_cell - 1, ny2)
            if hdr_h <= ny1 < h_cell:
                for px in range(xa, xb, 7):
                    cv2.line(cell, (px, ny1), (min(px + 3, xb), ny1), nb_col, 1)
            if hdr_h <= ny2 < h_cell:
                for px in range(xa, xb, 7):
                    cv2.line(cell, (px, ny2), (min(px + 3, xb), ny2), nb_col, 1)
            if 0 <= nx1 < w_cell:
                for py in range(ya, yb, 7):
                    cv2.line(cell, (nx1, py), (nx1, min(py + 3, yb)), nb_col, 1)
            if 0 <= nx2 < w_cell:
                for py in range(ya, yb, 7):
                    cv2.line(cell, (nx2, py), (nx2, min(py + 3, yb)), nb_col, 1)

    # Header bar
    btxt = " ".join(badges)[:20]
    high_alert = any(b in ("SWAP", "+RV", "-PB", "SHK", "OPT19", "TINY", "NOHP", "SIGN?") for b in badges)
    cell[:hdr_h, :] = (28, 22, 145) if high_alert else (20, 22, 28)
    _draw_text_outline(cell, label[:30], (3, 13), (85, 240, 255) if not is_deleted else (95, 110, 255), scale=0.37)
    if btxt:
        (tw, _), _ = cv2.getTextSize(btxt, cv2.FONT_HERSHEY_SIMPLEX, 0.34, 1)
        _draw_text_outline(cell, btxt, (max(3, w_cell - tw - 4), 13), (90, 250, 255) if high_alert else (80, 215, 255), scale=0.34)

    # Exterior vernier ticks (5/10/20/30/40px) relative to NEW/CUR box edges
    c_main = (240, 250, 20)
    c_tick = (75, 200, 240)
    gx1 = int(round(x1 * scale + dx))
    gy1 = int(round(y1 * scale + dy))
    gx2 = int(round(x2 * scale + dx)) - 1
    gy2 = int(round(y2 * scale + dy)) - 1

    tick_offs = (-40, -30, -20, -15, -10, -5, 5, 10, 15, 20, 30, 40)
    for anchor, sign in ((gx1, 1), (gx2, -1)):
        for off in tick_offs:
            p = int(round(anchor + off * sign * scale))
            if 1 <= p < w_cell - 1:
                tlen = 8 if abs(off) in (10, 20, 40) else (6 if abs(off) == 30 else 4)
                cv2.line(cell, (p, hdr_h), (p, hdr_h + tlen), c_tick, 1)
                cv2.line(cell, (p, h_cell - 1), (p, h_cell - 1 - tlen), c_tick, 1)
    for anchor, sign in ((gy1, 1), (gy2, -1)):
        for off in tick_offs:
            p = int(round(anchor + off * sign * scale))
            if hdr_h < p < h_cell - 1:
                tlen = 8 if abs(off) in (10, 20, 40) else (6 if abs(off) == 30 else 4)
                cv2.line(cell, (0, p), (tlen, p), c_tick, 1)
                cv2.line(cell, (w_cell - 1, p), (w_cell - 1 - tlen, p), c_tick, 1)

    # Compare mode: red short ticks for OLD box
    if compare_old_xyxy is not None:
        red = (55, 65, 250)
        rx1 = int(round(ox1 * scale + dx))
        ry1 = int(round(oy1 * scale + dy))
        rx2 = int(round(ox2 * scale + dx)) - 1
        ry2 = int(round(oy2 * scale + dy)) - 1
        for vx in (rx1, rx2):
            if 0 <= vx < w_cell:
                cv2.line(cell, (vx, hdr_h), (vx, min(h_cell - 1, hdr_h + 11)), red, 2)
                cv2.line(cell, (vx, h_cell - 1), (vx, max(hdr_h, h_cell - 12)), red, 2)
        for vy in (ry1, ry2):
            if hdr_h <= vy < h_cell:
                cv2.line(cell, (0, vy), (11, vy), red, 2)
                cv2.line(cell, (w_cell - 1, vy), (w_cell - 12, vy), red, 2)

    # Exterior cyan guide lines (stop 2px outside target box so interior pixels are 100% untouched)
    if not is_deleted:
        for vx in (gx1, gx2):
            if 0 <= vx < w_cell:
                if gy1 - 2 > hdr_h:
                    cv2.line(cell, (vx, hdr_h), (vx, gy1 - 2), c_main, 1)
                if gy2 + 2 < h_cell - 1:
                    cv2.line(cell, (vx, gy2 + 2), (vx, h_cell - 1), c_main, 1)
        for vy in (gy1, gy2):
            if hdr_h <= vy < h_cell:
                if gx1 - 2 > 0:
                    cv2.line(cell, (0, vy), (gx1 - 2, vy), c_main, 1)
                if gx2 + 2 < w_cell - 1:
                    cv2.line(cell, (gx2 + 2, vy), (w_cell - 1, vy), c_main, 1)
        # Subtle sparse 1px dots right outside box edges so exact edge is readable even over busy BG
        if hdr_h <= gy1 - 1 < h_cell:
            cell[gy1 - 1, max(0, gx1) : min(w_cell, gx2 + 1) : 9] = c_main
        if hdr_h <= gy2 + 1 < h_cell:
            cell[gy2 + 1, max(0, gx1) : min(w_cell, gx2 + 1) : 9] = c_main
        if 0 <= gx1 - 1 < w_cell:
            cell[max(hdr_h, gy1) : min(h_cell, gy2 + 1) : 9, gx1 - 1] = c_main
        if 0 <= gx2 + 1 < w_cell:
            cell[max(hdr_h, gy1) : min(h_cell, gy2 + 1) : 9, gx2 + 1] = c_main
    else:
        cv2.line(cell, (gx1, gy1), (gx2, gy2), (70, 80, 255), 2)
        cv2.line(cell, (gx1, gy2), (gx2, gy1), (70, 80, 255), 2)

    cv2.rectangle(cell, (0, 0), (w_cell - 1, h_cell - 1), (42, 46, 56), 1)
    return cell


def _make_hp_cell(
    frame_bgr: np.ndarray,
    box_xyxy: Sequence[int],
    label: str,
    *,
    alarm_badge: str = "",
    compare_old_xyxy: Optional[Sequence[int]] = None,
    is_deleted: bool = False,
) -> np.ndarray:
    """Large 310x112 HP vernier cell (40/page Q92, OPT-18 standard)."""
    w_c, h_c = 310, 112
    hdr_h = 18
    pad = 20
    x1, y1, x2, y2 = [int(v) for v in box_xyxy]
    if compare_old_xyxy is not None:
        ox1, oy1, ox2, oy2 = [int(v) for v in compare_old_xyxy]
        lx, rx = min(x1, ox1), max(x2, ox2)
        ty, by = min(y1, oy1), max(y2, oy2)
    else:
        lx, ty, rx, by = x1, y1, x2, y2
    scale = min((w_c - 6) / float(max(1, rx - lx + pad * 2)), (h_c - hdr_h - 4) / float(max(1, by - ty + pad * 2)), 3.8)
    dx = w_c / 2.0 - 0.5 * (lx + rx) * scale
    dy = (h_c + hdr_h) / 2.0 - 0.5 * (ty + by) * scale
    mat = np.float32([[scale, 0.0, dx + (scale - 1.0) * 0.5], [0.0, scale, dy + (scale - 1.0) * 0.5]])
    cell = cv2.warpAffine(frame_bgr, mat, (w_c, h_c), flags=cv2.INTER_NEAREST, borderValue=(12, 14, 18))

    cell[:hdr_h, :] = (28, 22, 155) if alarm_badge else (20, 22, 28)
    cv2.putText(cell, label[:26], (3, hdr_h - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.37, (245, 245, 255) if alarm_badge else (80, 235, 255), 1, cv2.LINE_AA)
    if alarm_badge:
        (tw, _), _ = cv2.getTextSize(alarm_badge, cv2.FONT_HERSHEY_SIMPLEX, 0.35, 1)
        cv2.putText(cell, alarm_badge, (max(3, w_c - tw - 4), hdr_h - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (90, 250, 255), 1, cv2.LINE_AA)

    gx1 = int(round(x1 * scale + dx))
    gy1 = int(round(y1 * scale + dy))
    gx2 = int(round(x2 * scale + dx)) - 1
    gy2 = int(round(y2 * scale + dy)) - 1
    c_tick = (75, 200, 240)
    for anchor, sign in ((gx1, 1), (gx2, -1)):
        for off in (-15, -10, -5, 5, 10, 15):
            p = int(round(anchor + off * sign * scale))
            if 1 <= p < w_c - 1:
                tlen = 6 if abs(off) == 10 else 3
                cv2.line(cell, (p, hdr_h), (p, hdr_h + tlen), c_tick, 1)
                cv2.line(cell, (p, h_c - 1), (p, h_c - 1 - tlen), c_tick, 1)

    if compare_old_xyxy is not None:
        red = (55, 65, 250)
        rx1 = int(round(ox1 * scale + dx))
        ry1 = int(round(oy1 * scale + dy))
        rx2 = int(round(ox2 * scale + dx)) - 1
        ry2 = int(round(oy2 * scale + dy)) - 1
        for vx in (rx1, rx2):
            if 0 <= vx < w_c:
                cv2.line(cell, (vx, hdr_h), (vx, min(h_c - 1, hdr_h + 10)), red, 2)
                cv2.line(cell, (vx, h_c - 1), (vx, max(hdr_h, h_c - 11)), red, 2)
        for vy in (ry1, ry2):
            if hdr_h <= vy < h_c:
                cv2.line(cell, (0, vy), (10, vy), red, 2)
                cv2.line(cell, (w_c - 1, vy), (w_c - 11, vy), red, 2)

    if not is_deleted:
        cyan = (245, 245, 20)
        for vx in (gx1, gx2):
            if 0 <= vx < w_c:
                if gy1 - 2 > hdr_h:
                    cv2.line(cell, (vx, hdr_h), (vx, gy1 - 2), cyan, 2)
                if gy2 + 2 < h_c - 1:
                    cv2.line(cell, (vx, gy2 + 2), (vx, h_c - 1), cyan, 2)
        for vy in (gy1, gy2):
            if hdr_h <= vy < h_c:
                if gx1 - 2 > 0:
                    cv2.line(cell, (0, vy), (gx1 - 2, vy), cyan, 2)
                if gx2 + 2 < w_c - 1:
                    cv2.line(cell, (gx2 + 2, vy), (w_c - 1, vy), cyan, 2)
    else:
        cv2.line(cell, (gx1, gy1), (gx2, gy2), (70, 80, 255), 2)
        cv2.line(cell, (gx1, gy2), (gx2, gy1), (70, 80, 255), 2)

    cv2.rectangle(cell, (0, 0), (w_c - 1, h_c - 1), (42, 46, 56), 1)
    return cell


def _pack_grid(cells: Sequence[np.ndarray], cols: int, out_path: Path, *, max_bytes: int = 850_000, qualities: Sequence[int] = (92, 86, 80, 74)) -> Tuple[int, int]:
    if not cells:
        return 0, 0
    ch, cw = cells[0].shape[:2]
    rows = (len(cells) + cols - 1) // cols
    canvas = np.full((rows * ch, cols * cw, 3), 12, dtype=np.uint8)
    for i, c in enumerate(cells):
        r, col = divmod(i, cols)
        canvas[r * ch : (r + 1) * ch, col * cw : (col + 1) * cw] = c
    return write_capped_image(out_path, canvas, max_bytes=max_bytes, qualities=qualities)


def _check_hp_bar_opt17_18(img: np.ndarray, xy: List[int], other_bars: Sequence[List[int]], W: int, H: int) -> Tuple[bool, str, Optional[List[int]]]:
    """Return `(is_auto_pass_m4a, reason, snap_xyxy)` under OPT-17/18/18D rules."""
    if not is_valid_hp_bar_geometry(xy, W, H):
        return False, "BAD_GEOM", None
    if is_enemy_red_hp_bar(img, xy):
        return False, "ENEMY_RED", None
    if is_in_static_hud(xy, slot_count=4, width=W, height=H):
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

    # Snap around bar to verify full-outer-border self-agreement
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
                and (cand[2] - cand[0]) <= 84
                and c_gr >= 0.12
                and not is_enemy_red_hp_bar(img, cand)
                and not is_in_static_hud(cand, slot_count=4, width=W, height=H)
                and not any(rect_iou_xyxy(cand, ob) >= 0.30 for ob in other_bars)
            ):
                sxy = cand
                s_gr = c_gr

    # Strict OPT-18D asymmetric left-shift guard
    if sxy is not None:
        dl_x1 = int(sxy[0] - xy[0])
        sw = int(sxy[2] - sxy[0])
        cur_w = int(xy[2] - xy[0])
        is_low_hp_stub_fp = (abs(xy[0] - sxy[0]) <= 4) and (abs(xy[3] - sxy[3]) <= 3) and (sw < cur_w - 6)
        if (not is_low_hp_stub_fp) and dl_x1 >= 10 and sw >= 54 and s_gr >= 0.35 and abs(sxy[3] - xy[3]) <= 4:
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
                if sw >= 68 or strict_g < 0.12:
                    return False, "OPT18_SHIFT", sxy
        if strict_g >= 0.45 and iou >= 0.55 and max_edge <= 2:
            return True, "M4A_SNAP_OK", sxy
        if strict_g >= 0.45 and is_low_hp_stub_fp:
            # damaged bar with green stub ok only if edge <=2? send to review if strict_g<0.60
            if strict_g >= 0.65:
                return True, "M4A_GREEN_OK", sxy

    if strict_g < 0.05 and loose_g < 0.38:
        return False, "OPT18_ZERO_G", sxy

    # Conservative gate: anything without strong snap agreement goes to 40/p HP review
    if sxy is not None:
        iou = rect_iou_xyxy(xy, sxy)
        max_edge = max(abs(xy[k] - sxy[k]) for k in range(4))
        if iou >= 0.72 and max_edge <= 3 and strict_g >= 0.25:
            return True, "M4A_AGREE", sxy
        if iou < 0.70:
            return False, "HP_EDGE_DIFF", sxy
    return False, "HP_UNVERIFIED", sxy


def _scan_opt19_l1(boxes_by_f: Mapping[int, Sequence[Mapping[str, Any]]], W: int = 1280, H: int = 720) -> List[Dict[str, Any]]:
    """OPT-19 body self-check tailored for discrete L1 frames (skips Nighttime Nero prop)."""
    stats_by_cls: Dict[str, List[Tuple[float, float, float]]] = {}
    for fi, bl in boxes_by_f.items():
        for b in bl:
            cn = str(b.get("cls_name") or "")
            if cn == "stu_h_bar" or cn in LEGACY_PROPS:
                continue
            xy = b["xyxy"]
            bw, bh = float(max(1, xy[2] - xy[0])), float(max(1, xy[3] - xy[1]))
            stats_by_cls.setdefault(cn, []).append((bw, bh, bw * bh))
    med = {cn: (statistics.median(v[0] for v in vs), statistics.median(v[1] for v in vs), statistics.median(v[2] for v in vs)) for cn, vs in stats_by_cls.items() if len(vs) >= 3}

    alarms = []
    for fi in sorted(boxes_by_f.keys()):
        bl = boxes_by_f[fi]
        hps = [b["xyxy"] for b in bl if str(b.get("cls_name")) == "stu_h_bar"]
        for bi, b in enumerate(bl):
            cn = str(b.get("cls_name") or "")
            if cn == "stu_h_bar" or cn in LEGACY_PROPS:
                continue
            xy = b["xyxy"]
            bw, bh = float(max(1, xy[2] - xy[0])), float(max(1, xy[3] - xy[1]))
            area = bw * bh
            reasons = []
            if len(hps) >= 2:
                bcx = 0.5 * (xy[0] + xy[2])
                by1 = float(xy[1])
                cands = [hxy for hxy in hps if -20.0 <= (by1 - float(hxy[3])) <= 65.0]
                min_dx = min((abs(bcx - 0.5 * (hxy[0] + hxy[2])) for hxy in cands), default=9999.0)
                if (not cands) or min_dx > 32.0:
                    reasons.append("NOHP")
            if cn in med:
                mw, mh, ma = med[cn]
                if bw < 0.62 * mw or bh < 0.62 * mh or area < 0.45 * ma:
                    reasons.append("TINY")
            if reasons:
                alarms.append({"frame_idx": int(fi), "box_idx": int(bi), "cls_name": cn, "xyxy": xy, "reasons": reasons})
    return alarms


def _render_full_frame_4x4(
    store: Any,
    frame_items: Sequence[Dict[str, Any]],
    out_path: Path,
) -> Tuple[int, int]:
    """Render 4x4 (16 frames/page) compact full-frame diff & miss/swap audit sheet."""
    TW, TH = 620, 366
    cells = []
    for item in frame_items:
        f = int(item["frame_idx"])
        img = store.read_frame_bgr(f)
        if img is None:
            canvas = np.full((TH, TW, 3), 24, dtype=np.uint8)
            cv2.putText(canvas, f"f={f} MISSING", (12, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 0, 255), 2)
            cells.append(canvas)
            continue
        ov = img.copy()
        boxes = item["boxes"]
        pb_only = item.get("pb_only_boxes", [])
        flags = item.get("flags", [])
        # Draw current seed boxes
        for bi, b in enumerate(boxes):
            x1, y1, x2, y2 = b["xyxy"]
            cn = b["cls_name"]
            if cn == "stu_h_bar":
                cv2.rectangle(ov, (x1, y1), (x2, y2), (255, 220, 0), 2)
            elif cn in LEGACY_PROPS:
                cv2.rectangle(ov, (x1, y1), (x2, y2), (0, 230, 255), 2)
                cv2.putText(ov, "NeroBox", (x1, max(14, y1 - 4)), cv2.FONT_HERSHEY_SIMPLEX, 0.52, (0, 230, 255), 2, cv2.LINE_AA)
            else:
                cv2.rectangle(ov, (x1, y1), (x2, y2), (80, 255, 90), 2)
                cv2.putText(ov, f"b{bi}:{_short_name(cn)[:8]}", (x1, max(14, y1 - 4)), cv2.FONT_HERSHEY_SIMPLEX, 0.52, (80, 255, 90), 2, cv2.LINE_AA)
        # Draw labels.pb-only ghost hints in bright magenta/red dashed outline
        for gb in pb_only:
            x1, y1, x2, y2 = gb["xyxy"]
            cv2.rectangle(ov, (x1, y1), (x2, y2), (255, 0, 255), 3)
            cv2.putText(ov, f"PB_ONLY:{_short_name(gb['cls_name'])[:8]}", (x1, min(710, y2 + 16)), cv2.FONT_HERSHEY_SIMPLEX, 0.55, (255, 0, 255), 2, cv2.LINE_AA)

        # Fit into TW x (TH - 20)
        canvas = np.full((TH, TW, 3), 18, dtype=np.uint8)
        is_red = any(fl.startswith(("SWAP", "+RV", "-PB", "SHK", "HP!=")) for fl in flags)
        canvas[:20, :] = (28, 22, 165) if is_red else (22, 26, 34)
        n_stu = sum(1 for b in boxes if b["cls_name"] != "stu_h_bar" and b["cls_name"] not in LEGACY_PROPS)
        n_hp = sum(1 for b in boxes if b["cls_name"] == "stu_h_bar")
        hdr = f"f={f:03d} B={n_stu} H={n_hp}" + (" " + ",".join(flags[:5]) if flags else " OK")
        cv2.putText(canvas, hdr[:72], (5, 14), cv2.FONT_HERSHEY_SIMPLEX, 0.42, (240, 248, 255), 1, cv2.LINE_AA)
        resized = cv2.resize(ov, (TW - 2, TH - 22), interpolation=cv2.INTER_AREA)
        canvas[21 : 21 + resized.shape[0], 1 : 1 + resized.shape[1]] = resized
        cells.append(canvas)
    return _pack_grid(cells, cols=4, out_path=out_path, max_bytes=900_000, qualities=(88, 82, 76, 70))


def cmd_prepare(args: argparse.Namespace) -> None:
    t0 = time.perf_counter()
    battle_root = Path(args.battle_root)
    out_root = Path(args.out_root)
    l1_dir = out_root / "l1_cvat"
    l1_dir.mkdir(parents=True, exist_ok=True)
    seed_src = str(args.seed)

    names, name_to_id = _load_yaml_classes(battle_root)
    ws = BattleDatasetWorkspace(battle_root)
    try:
        store = ws.get_sample_store(SAMPLE_ID)
        W, H, T = store.width, store.height, store.frame_count
        labels_sha = store.labels_sha256

        # Load labels.pb
        pb_by_f: Dict[int, List[Dict[str, Any]]] = {}
        for f in range(T):
            b0, b1 = int(store.yolo_box_offset[f]), int(store.yolo_box_offset[f + 1])
            lst = []
            for bi in range(b0, b1):
                cid = int(store.yolo_cls[bi])
                cn = store.yolo_class_names[cid]
                cx, cy, bw, bh = float(store.yolo_cx[bi]), float(store.yolo_cy[bi]), float(store.yolo_w[bi]), float(store.yolo_h[bi])
                xy = [int(round((cx - bw / 2) * W)), int(round((cy - bh / 2) * H)), int(round((cx + bw / 2) * W)), int(round((cy + bh / 2) * H))]
                lst.append({"cls_id": cid, "cls_name": cn, "xyxy": xy, "cx": round(cx, 6), "cy": round(cy, 6), "w": round(bw, 6), "h": round(bh, 6), "conf": round(float(store.yolo_conf[bi]), 4)})
            pb_by_f[f] = lst

        # Load ai_review.json
        rv_path = battle_root / "samples" / SAMPLE_ID / "ai_review.json"
        rv_doc = json.loads(rv_path.read_text(encoding="utf-8"))
        rv_by_f: Dict[int, List[Dict[str, Any]]] = {}
        for iss in rv_doc.get("issues", []):
            f = int(iss.get("anchor_frame", -1))
            raw_b = (iss.get("proposed_patch") or {}).get("boxes") or []
            lst = []
            for b in raw_b:
                cn = str(b.get("cls_name") or "")
                cid = int(b.get("cls_id", name_to_id.get(cn, -1)))
                cx, cy, bw, bh = float(b["cx"]), float(b["cy"]), float(b["w"]), float(b["h"])
                xy = [int(round((cx - bw / 2) * W)), int(round((cy - bh / 2) * H)), int(round((cx + bw / 2) * W)), int(round((cy + bh / 2) * H))]
                lst.append({"cls_id": cid, "cls_name": cn, "xyxy": xy, "cx": round(cx, 6), "cy": round(cy, 6), "w": round(bw, 6), "h": round(bh, 6), "conf": round(float(b.get("conf", 1.0)), 4)})
            rv_by_f[f] = lst

        seed_by_f = rv_by_f if seed_src == "ai_review" else pb_by_f

        # Cross-reference diff flags (seed vs labels.pb) per frame and per box
        box_flags: Dict[Tuple[int, int], List[str]] = {}
        frame_flags: Dict[int, List[str]] = {}
        pb_only_by_f: Dict[int, List[Dict[str, Any]]] = {}

        for f in range(T):
            sb = seed_by_f.get(f, [])
            pb = pb_by_f.get(f, [])
            s_stu = [(bi, b) for bi, b in enumerate(sb) if b["cls_name"] != "stu_h_bar"]
            p_stu = [(pi, b) for pi, b in enumerate(pb) if b["cls_name"] != "stu_h_bar"]
            n_stu_nonprop = sum(1 for _, b in s_stu if b["cls_name"] not in LEGACY_PROPS)
            n_hp = sum(1 for b in sb if b["cls_name"] == "stu_h_bar")
            ffl = []
            if n_hp != n_stu_nonprop:
                ffl.append(f"HP!={n_stu_nonprop}")

            pairs = []
            for bi, a in s_stu:
                for pi, c in p_stu:
                    iou = rect_iou_xyxy(a["xyxy"], c["xyxy"])
                    if iou >= 0.30:
                        pairs.append((iou, bi, pi))
            pairs.sort(reverse=True)
            used_b, used_p = set(), set()
            for iou, bi, pi in pairs:
                if bi in used_b or pi in used_p:
                    continue
                used_b.add(bi)
                used_p.add(pi)
                a = sb[bi]
                c = pb[pi]
                fl = []
                if a["cls_name"] != c["cls_name"]:
                    fl.append("SWAP")
                    if "SWAP" not in ffl:
                        ffl.append("SWAP")
                dl = a["xyxy"][0] - c["xyxy"][0]
                dt = a["xyxy"][1] - c["xyxy"][1]
                dr = a["xyxy"][2] - c["xyxy"][2]
                db = a["xyxy"][3] - c["xyxy"][3]
                if dl > 2 or dt > 2 or dr < -2 or db < -2:
                    fl.append("SHK")
                    if "SHK" not in ffl:
                        ffl.append("SHK")
                if a["cls_name"] in LEGACY_PROPS:
                    fl.append("NERO")
                    if "NERO" not in ffl:
                        ffl.append("NERO")
                if fl:
                    box_flags[(f, bi)] = fl
            for bi, a in s_stu:
                if bi not in used_b:
                    box_flags.setdefault((f, bi), []).append("+RV")
                    if "+RV" not in ffl:
                        ffl.append("+RV")
            pbo = []
            for pi, c in p_stu:
                if pi not in used_p:
                    pbo.append(c)
                    if "-PB" not in ffl:
                        ffl.append("-PB")
            if pbo:
                pb_only_by_f[f] = pbo
            if ffl:
                frame_flags[f] = ffl

        # Global OPT-19 scan
        opt19 = _scan_opt19_l1(seed_by_f, W, H)
        for al in opt19:
            k = (al["frame_idx"], al["box_idx"])
            fl = box_flags.setdefault(k, [])
            for r in al["reasons"]:
                if r not in fl:
                    fl.append(r)

        # Save immutable seed snapshot
        seed_snapshot_path = l1_dir / "seed_boxes.json"
        atomic_write_json(seed_snapshot_path, {str(f): seed_by_f.get(f, []) for f in range(T)})

        # Render all 6 shards
        summary_shards = []
        tot_hp_m4a = 0
        tot_hp_rev = 0
        tot_bodies = 0
        tot_body_pages = 0
        tot_hp_pages = 0
        tot_frame_pages = 0

        for shard_name, sf, ef in SHARD_RANGES:
            sdir = l1_dir / shard_name
            sdir.mkdir(parents=True, exist_ok=True)
            body_cells_meta: List[Dict[str, Any]] = []
            hp_cells_meta: List[Dict[str, Any]] = []
            hp_m4a_list: List[Dict[str, Any]] = []
            body_imgs: List[np.ndarray] = []
            hp_imgs: List[np.ndarray] = []
            diff_frame_items: List[Dict[str, Any]] = []
            all_frame_items: List[Dict[str, Any]] = []

            # Cache decoded frames for this shard
            for f in range(sf, ef + 1):
                img = store.read_frame_bgr(f)
                if img is None:
                    continue
                bl = seed_by_f.get(f, [])
                item = {
                    "frame_idx": f,
                    "boxes": bl,
                    "pb_only_boxes": pb_only_by_f.get(f, []),
                    "flags": frame_flags.get(f, []),
                }
                all_frame_items.append(item)
                if item["flags"] and any(fl != "NERO" for fl in item["flags"]):
                    diff_frame_items.append(item)

                stu_xy = [(bi, b["xyxy"]) for bi, b in enumerate(bl) if b["cls_name"] != "stu_h_bar"]
                hp_xy = [(bi, b["xyxy"]) for bi, b in enumerate(bl) if b["cls_name"] == "stu_h_bar"]

                # Body cells (exclude legacy prop from body edit? Still include NeroBox ONLY if user wants check;
                # coordinator #723 says keep Nighttime Nero untouched, so skip rendering NeroBox in edit grid to save effort)
                for bi, b in enumerate(bl):
                    cn = b["cls_name"]
                    if cn == "stu_h_bar" or cn in LEGACY_PROPS:
                        continue
                    xy = b["xyxy"]
                    fl = list(box_flags.get((f, bi), []))
                    # Check neighbor overlap
                    nb_xy = []
                    for obi, oxy in stu_xy:
                        if obi == bi:
                            continue
                        if rect_iou_xyxy(xy, oxy) > 0.01 or (
                            min(abs(xy[2] - oxy[0]), abs(oxy[2] - xy[0])) < 18
                            and min(abs(xy[3] - oxy[1]), abs(oxy[3] - xy[1])) < 18
                        ):
                            nb_xy.append(oxy)
                    if any(rect_iou_xyxy(xy, oxy) > 0.08 for oxy in nb_xy) and "OVL" not in fl:
                        fl.append("OVL")
                    n_idx = len(body_cells_meta)
                    lbl = f"{n_idx} f{f} b{bi} {_short_name(cn)}"
                    cell = _make_opt20_body_cell(img, xy, lbl, neighbor_xyxys=nb_xy, badges=fl, pad_x=48, pad_y=32)
                    body_imgs.append(cell)
                    body_cells_meta.append({
                        "n": n_idx,
                        "frame_idx": f,
                        "box_idx": bi,
                        "cls_name": cn,
                        "cls_id": b["cls_id"],
                        "xyxy": xy,
                        "flags": fl,
                    })

                # HP auto-tiering (OPT-17/18/18D)
                for bi, xy in hp_xy:
                    others = [oxy for obi, oxy in hp_xy if obi != bi]
                    ok_m4a, reason, sxy = _check_hp_bar_opt17_18(img, xy, others, W, H)
                    if ok_m4a:
                        hp_m4a_list.append({"frame_idx": f, "box_idx": bi, "xyxy": xy, "reason": reason})
                    else:
                        n_idx = len(hp_cells_meta)
                        lbl = f"{n_idx} f{f} b{bi} HP"
                        cell = _make_hp_cell(img, xy, lbl, alarm_badge=reason)
                        hp_imgs.append(cell)
                        hp_cells_meta.append({
                            "n": n_idx,
                            "frame_idx": f,
                            "box_idx": bi,
                            "cls_name": "stu_h_bar",
                            "xyxy": xy,
                            "reason": reason,
                            "snap_xyxy": sxy,
                        })

            # Pack Body pages: 48 cells/page (6x8 for crisp vertical readability)
            body_pages = []
            for p_idx in range(0, len(body_imgs), 48):
                chunk = body_imgs[p_idx : p_idx + 48]
                pn = p_idx // 48
                op = sdir / f"body_p{pn:02d}.jpg"
                q, sz = _pack_grid(chunk, cols=6, out_path=op, max_bytes=920_000, qualities=(90, 84, 78, 72))
                body_pages.append({"page": pn, "path": str(op), "count": len(chunk), "q": q, "bytes": sz})

            # Pack HP review pages: 40 cells/page (4x10 Q92)
            hp_pages = []
            for p_idx in range(0, len(hp_imgs), 40):
                chunk = hp_imgs[p_idx : p_idx + 40]
                pn = p_idx // 40
                op = sdir / f"hp_p{pn:02d}.jpg"
                q, sz = _pack_grid(chunk, cols=4, out_path=op, max_bytes=820_000, qualities=(92, 88, 82, 76))
                hp_pages.append({"page": pn, "path": str(op), "count": len(chunk), "q": q, "bytes": sz})

            # Pack 4x4 Full-Frame Diff Audit pages (16/p) — all flagged diff frames first!
            frame_pages = []
            for p_idx in range(0, len(diff_frame_items), 16):
                chunk = diff_frame_items[p_idx : p_idx + 16]
                pn = p_idx // 16
                op = sdir / f"diff_frames_p{pn:02d}.jpg"
                q, sz = _render_full_frame_4x4(store, chunk, op)
                frame_pages.append({"page": pn, "path": str(op), "count": len(chunk), "q": q, "bytes": sz, "frames": [x["frame_idx"] for x in chunk]})

            manifest = {
                "schema": "baas.l1_cvat_shard.v1",
                "sample_id": SAMPLE_ID,
                "shard": shard_name,
                "frame_range": [sf, ef],
                "frame_count": ef - sf + 1,
                "seed_source": seed_src,
                "labels_sha256": labels_sha,
                "body_count": len(body_cells_meta),
                "hp_m4a_count": len(hp_m4a_list),
                "hp_review_count": len(hp_cells_meta),
                "diff_frame_count": len(diff_frame_items),
                "body_pages": body_pages,
                "hp_pages": hp_pages,
                "diff_frame_pages": frame_pages,
                "body_cells": body_cells_meta,
                "hp_cells": hp_cells_meta,
                "hp_m4a": hp_m4a_list,
                "diff_frames": [{"frame_idx": x["frame_idx"], "flags": x["flags"], "pb_only": x["pb_only_boxes"]} for x in diff_frame_items],
                "created_at": utc_now_iso(),
            }
            atomic_write_json(sdir / "manifest.json", manifest)
            tot_bodies += len(body_cells_meta)
            tot_hp_m4a += len(hp_m4a_list)
            tot_hp_rev += len(hp_cells_meta)
            tot_body_pages += len(body_pages)
            tot_hp_pages += len(hp_pages)
            tot_frame_pages += len(frame_pages)
            summary_shards.append({
                "shard": shard_name,
                "range": [sf, ef],
                "bodies": len(body_cells_meta),
                "body_pages": len(body_pages),
                "hp_m4a": len(hp_m4a_list),
                "hp_review": len(hp_cells_meta),
                "hp_pages": len(hp_pages),
                "diff_frames": len(diff_frame_items),
                "diff_pages": len(frame_pages),
            })
            print(f"  {shard_name} [{sf:3d}..{ef:3d}]: bodies={len(body_cells_meta):3d} ({len(body_pages):2d}p) | hp_m4a={len(hp_m4a_list):3d} hp_rev={len(hp_cells_meta):3d} ({len(hp_pages)}p) | diff_f={len(diff_frame_items):2d} ({len(frame_pages)}p)")

        dt = time.perf_counter() - t0
        ov = {
            "sample_id": SAMPLE_ID,
            "seed_source": seed_src,
            "labels_sha256": labels_sha,
            "frame_count": T,
            "total_bodies_rendered": tot_bodies,
            "total_body_pages": tot_body_pages,
            "total_hp_m4a": tot_hp_m4a,
            "total_hp_review": tot_hp_rev,
            "total_hp_pages": tot_hp_pages,
            "total_diff_frame_pages": tot_frame_pages,
            "opt19_alarm_count": len(opt19),
            "elapsed_sec": round(dt, 2),
            "shards": summary_shards,
            "created_at": utc_now_iso(),
        }
        atomic_write_json(l1_dir / "prepare_summary.json", ov)
        print(f"\nDONE prepare in {dt:.2f}s | bodies={tot_bodies} ({tot_body_pages}p) | hp_m4a={tot_hp_m4a} ({tot_hp_m4a/max(1,tot_hp_m4a+tot_hp_rev)*100:.1f}%) hp_rev={tot_hp_rev} ({tot_hp_pages}p) | diff_pages={tot_frame_pages} | opt19={len(opt19)}")
    finally:
        ws.close_all()


def _parse_edit_entry(ed: Any) -> Dict[str, Any]:
    """Normalize dict or compact list edit entry `[n, dl, dt, dr, db, why]` / `[n, 'drop', why]`."""
    if isinstance(ed, Mapping):
        op = str(ed.get("op") or "delta").strip().lower()
        return {
            "n": int(ed["n"]),
            "op": "drop" if op in DROP_OPS else op,
            "dxyxy": [int(v) for v in ed.get("dxyxy", [0, 0, 0, 0])],
            "xyxy": [int(v) for v in ed["xyxy"]] if ed.get("xyxy") is not None else None,
            "cls_name": str(ed["cls_name"]) if ed.get("cls_name") else None,
            "why": str(ed.get("why") or ed.get("reason") or ""),
        }
    n = int(ed[0])
    if isinstance(ed[1], str) and ed[1].strip().lower() in DROP_OPS:
        return {"n": n, "op": "drop", "dxyxy": [0, 0, 0, 0], "xyxy": None, "cls_name": None, "why": str(ed[2] if len(ed) > 2 else "")}
    return {"n": n, "op": "delta", "dxyxy": [int(ed[1]), int(ed[2]), int(ed[3]), int(ed[4])], "xyxy": None, "cls_name": None, "why": str(ed[5] if len(ed) > 5 else "")}


def cmd_apply(args: argparse.Namespace) -> None:
    t0 = time.perf_counter()
    battle_root = Path(args.battle_root)
    out_root = Path(args.out_root)
    l1_dir = out_root / "l1_cvat"
    sdir = l1_dir / args.shard
    manifest = json.loads((sdir / "manifest.json").read_text(encoding="utf-8"))
    seed_all = json.loads((l1_dir / "seed_boxes.json").read_text(encoding="utf-8"))
    edits_doc = json.loads(Path(args.edits).read_text(encoding="utf-8"))
    names, name_to_id = _load_yaml_classes(battle_root)
    W, H = 1280, 720

    sign_warns = lint_direction_sign_contradictions(edits_doc)
    sign_warn_by_kind_n = {(w["kind"], w["n"]) for w in sign_warns}
    if sign_warns:
        print(f"  [OPT-18 SIGN WARN] {len(sign_warns)} potential sign contradictions: {sign_warns[:6]}")

    sf, ef = manifest["frame_range"]
    post_by_f: Dict[int, List[Optional[Dict[str, Any]]]] = {
        f: [dict(b) for b in seed_all.get(str(f), [])] for f in range(sf, ef + 1)
    }

    body_by_n = {int(c["n"]): c for c in manifest["body_cells"]}
    hp_by_n = {int(c["n"]): c for c in manifest["hp_cells"]}

    verify_body_items: List[Dict[str, Any]] = []
    verify_hp_items: List[Dict[str, Any]] = []

    def _apply_one(kind: str, raw_ed: Any) -> None:
        ed = _parse_edit_entry(raw_ed)
        meta = (body_by_n if kind == "body" else hp_by_n).get(ed["n"])
        if meta is None:
            raise ValueError(f"Unknown {kind} cell n={ed['n']} in {args.shard}")
        f, bi = int(meta["frame_idx"]), int(meta["box_idx"])
        old_xy = [int(v) for v in meta["xyxy"]]
        cur_b = post_by_f[f][bi]
        if cur_b is None:
            return
        badges = []
        if (kind, ed["n"]) in sign_warn_by_kind_n:
            badges.append("SIGN?")

        if ed["op"] == "drop":
            post_by_f[f][bi] = None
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
            upd = dict(cur_b)
            norm = xyxy_to_norm_box(new_xy, ed["cls_name"] or upd["cls_name"], W, H)
            upd.update({"xyxy": new_xy, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"], "cls_name": norm["cls_name"]})
            if ed["cls_name"]:
                upd["cls_id"] = name_to_id[ed["cls_name"]]
                badges.append("RECLS")
            post_by_f[f][bi] = upd

        rec = {
            "v_idx": len(verify_body_items if kind == "body" else verify_hp_items),
            "kind": kind,
            "n": ed["n"],
            "frame_idx": f,
            "box_idx": bi,
            "cls_name": (ed["cls_name"] or meta["cls_name"]),
            "old_xyxy": old_xy,
            "new_xyxy": new_xy,
            "badges": badges,
            "why": ed["why"],
        }
        (verify_body_items if kind == "body" else verify_hp_items).append(rec)

    for ed in edits_doc.get("body_edits") or ():
        _apply_one("body", ed)
    for ed in edits_doc.get("hp_edits") or ():
        _apply_one("hp", ed)

    # Support explicit `relabel`: `[{"f": 123, "b": 0, "cls_name": "Aru"}]`
    for rl in edits_doc.get("relabel") or ():
        f, bi = int(rl["f"]), int(rl["b"])
        cn = str(rl["cls_name"])
        if cn not in name_to_id:
            raise ValueError(f"Unknown cls_name={cn!r}")
        cur_b = post_by_f[f][bi]
        if cur_b is not None:
            old_xy = [int(v) for v in cur_b["xyxy"]]
            cur_b["cls_name"] = cn
            cur_b["cls_id"] = name_to_id[cn]
            verify_body_items.append({
                "v_idx": len(verify_body_items),
                "kind": "body",
                "n": -1,
                "frame_idx": f,
                "box_idx": bi,
                "cls_name": cn,
                "old_xyxy": old_xy,
                "new_xyxy": old_xy,
                "badges": ["RECLS"],
                "why": str(rl.get("why") or "relabel"),
            })

    # Support explicit `add_boxes`: `[{"f": 123, "cls_name": "stu_h_bar", "xyxy": [..]}]`
    added_count = 0
    for ab in edits_doc.get("add_boxes") or ():
        f = int(ab["f"])
        cn = str(ab["cls_name"])
        if cn not in name_to_id:
            raise ValueError(f"Unknown cls_name={cn!r}")
        xy = [int(v) for v in ab["xyxy"]]
        xy = [max(0, xy[0]), max(0, xy[1]), min(W, xy[2]), min(H, xy[3])]
        norm = xyxy_to_norm_box(xy, cn, W, H)
        nb = {"cls_id": name_to_id[cn], "cls_name": cn, "xyxy": xy, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"], "conf": 1.0}
        bi = len(post_by_f[f])
        post_by_f[f].append(nb)
        added_count += 1
        target_list = verify_hp_items if cn == "stu_h_bar" else verify_body_items
        target_list.append({
            "v_idx": len(target_list),
            "kind": "hp" if cn == "stu_h_bar" else "body",
            "n": -1,
            "frame_idx": f,
            "box_idx": bi,
            "cls_name": cn,
            "old_xyxy": xy,
            "new_xyxy": xy,
            "badges": ["ADD"],
            "why": str(ab.get("why") or "add"),
        })

    # Render blind verify grids (red-old vs cyan-new)
    ws = BattleDatasetWorkspace(battle_root)
    try:
        store = ws.get_sample_store(SAMPLE_ID)
        vb_imgs = []
        for rec in verify_body_items:
            img = store.read_frame_bgr(rec["frame_idx"])
            if img is None:
                continue
            disp_xy = rec["new_xyxy"] if rec["new_xyxy"] is not None else rec["old_xyxy"]
            lbl = f"{rec['v_idx']} f{rec['frame_idx']} {_short_name(rec['cls_name'])}"
            if rec["new_xyxy"] is None:
                lbl += " DEL"
            vb_imgs.append(_make_opt20_body_cell(
                img, disp_xy, lbl, badges=rec["badges"], pad_x=48, pad_y=32,
                compare_old_xyxy=rec["old_xyxy"], is_deleted=(rec["new_xyxy"] is None),
            ))
        vh_imgs = []
        for rec in verify_hp_items:
            img = store.read_frame_bgr(rec["frame_idx"])
            if img is None:
                continue
            disp_xy = rec["new_xyxy"] if rec["new_xyxy"] is not None else rec["old_xyxy"]
            lbl = f"{rec['v_idx']} f{rec['frame_idx']} HP"
            if rec["new_xyxy"] is None:
                lbl += " DEL"
            vh_imgs.append(_make_hp_cell(
                img, disp_xy, lbl, alarm_badge=" ".join(rec["badges"]),
                compare_old_xyxy=rec["old_xyxy"], is_deleted=(rec["new_xyxy"] is None),
            ))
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

    atomic_write_json(sdir / f"{args.shard}_post_boxes.json", {str(k): v for k, v in post_by_f.items()})
    atomic_write_json(sdir / f"{args.shard}_verify_index.json", {
        "shard": args.shard,
        "edits_file": str(args.edits),
        "sign_warnings": sign_warns,
        "added_count": added_count,
        "verify_body": verify_body_items,
        "verify_hp": verify_hp_items,
        "verify_body_pages": vb_pages,
        "verify_hp_pages": vh_pages,
        "created_at": utc_now_iso(),
    })
    print(f"DONE apply {args.shard} in {time.perf_counter()-t0:.2f}s | body_edits={len(verify_body_items)} ({len(vb_pages)}p) | hp_edits={len(verify_hp_items)} ({len(vh_pages)}p) | added={added_count} | sign_warns={len(sign_warns)}")


def cmd_verify_apply(args: argparse.Namespace) -> None:
    out_root = Path(args.out_root)
    sdir = out_root / "l1_cvat" / args.shard
    post_raw = json.loads((sdir / f"{args.shard}_post_boxes.json").read_text(encoding="utf-8"))
    vidx = json.loads((sdir / f"{args.shard}_verify_index.json").read_text(encoding="utf-8"))
    verdicts = json.loads(Path(args.verdicts).read_text(encoding="utf-8-sig")) if args.verdicts else {}
    allowed_keys = {"reject_body", "partial_body", "reject_hp", "partial_hp", "override_body", "override_hp", "notes", "sample_id", "shard", "verifier", "summary"}
    bad_keys = sorted(k for k in verdicts.keys() if k not in allowed_keys)
    if bad_keys:
        raise ValueError(
            f"Unsupported verdicts.json keys {bad_keys}! Expected ONLY: reject_body, partial_body, reject_hp, partial_hp, override_body, override_hp "
            "(4-bit LTRB mask '1'=keep cyan/new, '0'=revert red/old; override=[v_idx,dl,dt,dr,db,why] relative to current new box)."
        )

    def _revert(kind: str, v_i: int, mask: Optional[str] = None) -> None:
        items = vidx["verify_body"] if kind == "body" else vidx["verify_hp"]
        rec = next((x for x in items if int(x["v_idx"]) == v_i), None)
        if rec is None:
            raise ValueError(f"Unknown {kind} v_idx={v_i}")
        fk = str(rec["frame_idx"])
        bi = int(rec["box_idx"])
        if mask is None:
            # full reject -> restore old box (or delete if it was an ADD)
            if "ADD" in rec.get("badges", []):
                post_raw[fk][bi] = None
            else:
                ox = rec["old_xyxy"]
                norm = xyxy_to_norm_box(ox, rec["cls_name"], 1280, 720)
                cur = post_raw[fk][bi] or {"cls_name": rec["cls_name"], "conf": 1.0}
                cur.update({"xyxy": ox, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"]})
                post_raw[fk][bi] = cur
        else:
            # 4-bit LTRB edge selector: 1=keep cyan/new, 0=revert to red/old
            if len(mask) != 4 or any(c not in "01" for c in mask):
                raise ValueError(f"Bad 4-bit mask {mask!r}")
            ox = rec["old_xyxy"]
            nx = rec["new_xyxy"] or ox
            merged = [nx[k] if mask[k] == "1" else ox[k] for k in range(4)]
            norm = xyxy_to_norm_box(merged, rec["cls_name"], 1280, 720)
            cur = post_raw[fk][bi] or {"cls_name": rec["cls_name"], "conf": 1.0}
            cur.update({"xyxy": merged, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"]})
            post_raw[fk][bi] = cur

    rej_cnt = 0
    for kind, key_r, key_p in (("body", "reject_body", "partial_body"), ("hp", "reject_hp", "partial_hp")):
        for entry in verdicts.get(key_r) or ():
            _revert(kind, int(entry[0] if isinstance(entry, list) else entry), mask=None)
            rej_cnt += 1
        for entry in verdicts.get(key_p) or ():
            _revert(kind, int(entry[0]), mask=str(entry[1]))
            rej_cnt += 1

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
            nxy = [max(0, min(1278, base_xy[0] + dl)), max(0, min(718, base_xy[1] + dt)), 0, 0]
            nxy[2] = max(nxy[0] + 2, min(1280, base_xy[2] + dr))
            nxy[3] = max(nxy[1] + 2, min(720, base_xy[3] + db))
            norm = xyxy_to_norm_box(nxy, rec["cls_name"], 1280, 720)
            upd = dict(cur) if cur is not None else {"cls_name": rec["cls_name"], "conf": 1.0}
            upd.update({"xyxy": nxy, "cx": norm["cx"], "cy": norm["cy"], "w": norm["w"], "h": norm["h"]})
            post_raw[fk][bi] = upd
            ovr_recs.append((kind, rec, nxy))
            ovr_cnt += 1

    if ovr_recs:
        ws = BattleDatasetWorkspace(DEFAULT_BATTLE_ROOT)
        try:
            store = ws.get_sample_store(SAMPLE_ID)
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

    # Compact out None entries
    final_by_f = {fk: [b for b in bl if b is not None] for fk, bl in post_raw.items()}
    atomic_write_json(sdir / f"{args.shard}_final_boxes.json", final_by_f)
    print(f"DONE verify-apply {args.shard} | reverted_or_partial={rej_cnt} | overridden={ovr_cnt} | frames={len(final_by_f)} | boxes={sum(len(v) for v in final_by_f.values())}")


def cmd_merge(args: argparse.Namespace) -> None:
    battle_root = Path(args.battle_root)
    out_root = Path(args.out_root)
    l1_dir = out_root / "l1_cvat"
    outbox_dir = out_root / "outbox"
    outbox_dir.mkdir(parents=True, exist_ok=True)
    names, name_to_id = _load_yaml_classes(battle_root)
    W, H = 1280, 720

    merged_by_f: Dict[int, List[Dict[str, Any]]] = {}
    for shard_name, sf, ef in SHARD_RANGES:
        sdir = l1_dir / shard_name
        fp = sdir / f"{shard_name}_final_boxes.json"
        if not fp.exists():
            fp = sdir / f"{shard_name}_post_boxes.json"
        if not fp.exists():
            raise FileNotFoundError(f"Missing final/post boxes for {shard_name}")
        raw = json.loads(fp.read_text(encoding="utf-8"))
        for f in range(sf, ef + 1):
            bl = [b for b in raw.get(str(f), []) if b is not None]
            merged_by_f[f] = bl

    # Audit metrics
    tot_b = tot_h = tot_nero = 0
    wh_gt = 0
    widths, heights = [], []
    dup_hp = dup_bd = 0
    bad_cls = 0
    records = []
    for f in range(741):
        bl = merged_by_f[f]
        hps = [b["xyxy"] for b in bl if b["cls_name"] == "stu_h_bar"]
        bds = [(b["cls_name"], b["xyxy"]) for b in bl if b["cls_name"] != "stu_h_bar"]
        for a in range(len(hps)):
            for c in range(a + 1, len(hps)):
                if rect_iou_xyxy(hps[a], hps[c]) >= 0.50:
                    dup_hp += 1
        for a in range(len(bds)):
            for c in range(a + 1, len(bds)):
                if bds[a][0] == bds[c][0] and rect_iou_xyxy(bds[a][1], bds[c][1]) >= 0.50:
                    dup_bd += 1

        out_boxes = []
        for b in bl:
            cn = str(b["cls_name"])
            if cn not in name_to_id:
                bad_cls += 1
            cid = name_to_id[cn]
            xy = [int(v) for v in b["xyxy"]]
            norm = xyxy_to_norm_box(xy, cn, W, H)
            out_boxes.append({
                "cls_id": cid,
                "cls_name": cn,
                "cx": norm["cx"],
                "cy": norm["cy"],
                "w": norm["w"],
                "h": norm["h"],
                "conf": round(float(b.get("conf", 1.0)), 4),
            })
            if cn == "stu_h_bar":
                tot_h += 1
            elif cn in LEGACY_PROPS:
                tot_nero += 1
            else:
                tot_b += 1
                bw, bh = xy[2] - xy[0], xy[3] - xy[1]
                widths.append(bw)
                heights.append(bh)
                if bw > bh:
                    wh_gt += 1

        records.append({
            "schema": "baas.legacy_fix.v1",
            "sample_id": SAMPLE_ID,
            "frame_idx": f,
            "op": "replace_frame_boxes",
            "expand_duplicate_run": False,
            "boxes": out_boxes,
        })

    opt19_left = _scan_opt19_l1(merged_by_f, W, H)
    out_jsonl = outbox_dir / f"{SAMPLE_ID}__legacy_final.jsonl"
    sha = write_jsonl_atomic(out_jsonl, records)

    rep = {
        "sample_id": SAMPLE_ID,
        "output_jsonl": str(out_jsonl),
        "sha256": sha,
        "frames": len(records),
        "student_bodies": tot_b,
        "nighttime_nero_props": tot_nero,
        "stu_h_bars": tot_h,
        "total_boxes": tot_b + tot_nero + tot_h,
        "wh_gt_count": wh_gt,
        "wh_gt_pct": round(wh_gt / max(1, tot_b) * 100.0, 2),
        "mean_w": round(float(np.mean(widths)) if widths else 0.0, 2),
        "mean_h": round(float(np.mean(heights)) if heights else 0.0, 2),
        "dup_hp_iou50": dup_hp,
        "dup_same_cls_body_iou50": dup_bd,
        "bad_cls_count": bad_cls,
        "opt19_alarms_remaining": len(opt19_left),
        "created_at": utc_now_iso(),
    }
    atomic_write_json(l1_dir / "l1_merge_report.json", rep)
    print(f"DONE merge -> {out_jsonl} SHA256={sha[:16]}")
    print(f"  student_B={tot_b} nero={tot_nero} H={tot_h} w>h={rep['wh_gt_pct']}% mean={rep['mean_w']}x{rep['mean_h']} dup_hp={dup_hp} dup_bd={dup_bd} bad_cls={bad_cls} opt19={len(opt19_left)}")


def main() -> None:
    ap = argparse.ArgumentParser(description="Track L1 legacy_cvat_yolo_v1_cn_741f driver")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sp_p = sub.add_parser("prepare")
    sp_p.add_argument("--battle-root", default=str(DEFAULT_BATTLE_ROOT))
    sp_p.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))
    sp_p.add_argument("--seed", choices=["ai_review", "labels_pb"], default="ai_review")

    sp_a = sub.add_parser("apply")
    sp_a.add_argument("--shard", required=True, choices=[s[0] for s in SHARD_RANGES])
    sp_a.add_argument("--edits", required=True)
    sp_a.add_argument("--battle-root", default=str(DEFAULT_BATTLE_ROOT))
    sp_a.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))

    sp_v = sub.add_parser("verify-apply")
    sp_v.add_argument("--shard", required=True, choices=[s[0] for s in SHARD_RANGES])
    sp_v.add_argument("--verdicts", default=None)
    sp_v.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))

    sp_m = sub.add_parser("merge")
    sp_m.add_argument("--battle-root", default=str(DEFAULT_BATTLE_ROOT))
    sp_m.add_argument("--out-root", default=str(DEFAULT_OUT_ROOT))

    args = ap.parse_args()
    if args.cmd == "prepare":
        cmd_prepare(args)
    elif args.cmd == "apply":
        cmd_apply(args)
    elif args.cmd == "verify-apply":
        cmd_verify_apply(args)
    elif args.cmd == "merge":
        cmd_merge(args)


if __name__ == "__main__":
    main()
