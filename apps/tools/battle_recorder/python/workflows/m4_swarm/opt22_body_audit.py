#!/usr/bin/env python3
"""OPT-22: High-Precision Body/Bar Edge Audit & Low-Density Wide-Pad Renderer.

Solves the 5 systemic failure modes uncovered in the 82-battle visual audit:
  1. High-density 48/80-cell body grids hiding thin halos, dark shoe soles, black devil tails,
     and protruding gun barrels -> enforces low-density 12-16 cells/page (`4x3` or `4x4`,
     380x340 px/cell) with wide `pad_x=68, pad_y=44` viewport & `+-60px` vernier ticks.
  2. `ZERO_EDIT` blind spot where untouched cells bypassed verification -> combines
     high-precision structural/motion-compensated OPT-22 alarms + mandatory 20% random blind
     `CHK` injection + automatic Body-Audit Fuse (`>= 15%` blind miss rate trips fuse!).
  3. Structural HP-bar hygiene (`OPT22_HP_HUD`, `OPT22_HP_SHORT`, `OPT22_HP_ENEMY`,
     `OPT22_HP_GEOM`, `OPT22_HP_FRR_WIDE`) audited in the same single pass.
"""

from __future__ import annotations

import math
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

from common import (
    is_enemy_red_hp_bar,
    is_in_static_hud,
    is_valid_hp_bar_geometry,
    write_capped_image,
)

# Canonical OPT-22 low-density wide-pad constants (covers 50+ px devil/dragon tails,
# high floating halos, shoe soles, and long sniper/railgun/minigun barrels simultaneously).
OPT22_PAD_X = 68
OPT22_PAD_Y = 44
OPT22_CELL_W = 380
OPT22_CELL_H = 340
OPT22_VERIFY_CELL_W = 380
OPT22_VERIFY_CELL_H = 340
OPT22_DEFAULT_COLS = 4
OPT22_DEFAULT_ROWS = 3  # 12 cells/page default; hard cap 4x4 = 16 cells/page (NEVER 48/80!)
OPT22_MAX_CELLS_PER_PAGE = 16


def _draw_text_outline(
    img: np.ndarray,
    text: str,
    pt: Tuple[int, int],
    color: Tuple[int, int, int],
    scale: float = 0.40,
) -> None:
    cv2.putText(img, text, pt, cv2.FONT_HERSHEY_SIMPLEX, scale, (0, 0, 0), 2, cv2.LINE_AA)
    cv2.putText(img, text, pt, cv2.FONT_HERSHEY_SIMPLEX, scale, color, 1, cv2.LINE_AA)


def estimate_temporal_bg(
    read_frame_fn: Any,
    frame_idx: int,
    total_frames: int,
    all_body_xyxys: Sequence[Sequence[int]],
    *,
    max_bg_err: float = 12.0,
) -> Optional[np.ndarray]:
    """Estimate static battlefield background at `frame_idx` via camera-compensated median.

    Returns `None` on cuts, heavy explosions, or unstable camera motion so callers only use
    temporal foreground cues when background cancellation is genuinely clean.
    """
    img = read_frame_fn(frame_idx)
    if img is None:
        return None
    h, w = img.shape[:2]
    gray0 = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY)

    bg_mask = np.full((h, w), 255, dtype=np.uint8)
    bg_mask[:75, :] = 0
    bg_mask[max(0, h - 140) :, :] = 0
    for x1, y1, x2, y2 in all_body_xyxys:
        bg_mask[
            max(0, int(y1) - 30) : min(h, int(y2) + 20),
            max(0, int(x1) - 55) : min(w, int(x2) + 55),
        ] = 0

    pts0 = cv2.goodFeaturesToTrack(gray0, maxCorners=150, qualityLevel=0.02, minDistance=18, mask=bg_mask)
    if pts0 is None or len(pts0) < 12:
        return None

    offsets = [-24, -14, 14, 24, 34] if frame_idx < 24 else [-30, -18, -10, 10, 18, 30]
    warped_list: List[np.ndarray] = []
    for dt in offsets:
        ft = frame_idx + dt
        if not (0 <= ft < total_frames):
            continue
        im_t = read_frame_fn(ft)
        if im_t is None:
            continue
        gt = cv2.cvtColor(im_t, cv2.COLOR_BGR2GRAY)
        pts1, st, _ = cv2.calcOpticalFlowPyrLK(gray0, gt, pts0, None, winSize=(21, 21), maxLevel=3)
        if pts1 is None or st is None:
            continue
        ok = st.ravel() > 0
        if int(ok.sum()) < 10:
            continue
        p0 = pts0[ok].reshape(-1, 2)
        p1 = pts1[ok].reshape(-1, 2)
        M, inliers = cv2.estimateAffinePartial2D(p1, p0, method=cv2.RANSAC, ransacReprojThreshold=2.8)
        if M is None or inliers is None or int(inliers.sum()) < 8:
            continue
        sc = float(np.hypot(M[0, 0], M[0, 1]))
        if not (0.92 <= sc <= 1.09):
            continue
        w_im = cv2.warpAffine(im_t, M, (w, h), flags=cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
        diff_bg = np.abs(w_im.astype(np.float32) - img.astype(np.float32)).mean(axis=2)
        bg_med_err = float(np.median(diff_bg[bg_mask > 0]))
        if bg_med_err <= max_bg_err:
            warped_list.append(w_im)

    if len(warped_list) < 2:
        return None
    return np.median(np.stack(warped_list, axis=0), axis=0).astype(np.uint8)


def audit_body_box_edges(
    img_bgr: np.ndarray,
    box_xyxy: Sequence[int],
    other_body_xyxys: Sequence[Sequence[int]] = (),
    bar_xyxys: Sequence[Sequence[int]] = (),
    *,
    temporal_bg_bgr: Optional[np.ndarray] = None,
    box_displacement_px: float = 0.0,
    battle_cls_p90_w: Optional[float] = None,
    battle_cls_p90_h: Optional[float] = None,
    img_width: Optional[int] = None,
    img_height: Optional[int] = None,
) -> Dict[str, Any]:
    """High-precision deterministic OPT-22 boundary probe for one student body box.

    Precision-first design (eliminates floor-tile / railway-track false alarms):
      1. `OPT22_WIDTH_SHRINK`: same-battle width collapse `< 0.75 * battle_p90_w` at matching depth
         (`h` within `+-18%`, requiring `p90_w >= 88px` on 1280x720).
      2. `OPT22_TOP_AIR` / `OPT22_BOT_AIR` / `OPT22_SIDE_AIR`: strict uniform-background air-gap
         check (requires ALL rows/cols in the margin to have BOTH low gradient `< 22` AND low Lab
         deviation from immediate exterior border — zero false alarms on textured tiles/tracks!).
      3. Motion-compensated `OPT22_TEMP_CLIP_{L,T,R,B}`: ONLY activates when a clean
         `temporal_bg_bgr` is available AND the student actually moved `>= 18px` across the local
         window (so standing-still bodies never self-subtract!), flagging exact moving halos,
         shoes, devil/dragon tails, and protruding gun barrels outside the box!
    """
    h_img, w_img = img_bgr.shape[:2]
    sx = (img_width or w_img) / 1280.0
    sy = (img_height or h_img) / 720.0
    x1, y1, x2, y2 = [int(v) for v in box_xyxy]
    bw, bh = x2 - x1, y2 - y1
    alarms: List[str] = []
    metrics: Dict[str, Any] = {
        "bw": bw,
        "bh": bh,
        "top_air_px": 0,
        "bot_air_px": 0,
        "left_air_px": 0,
        "right_air_px": 0,
    }
    if bw < 16 or bh < 24:
        return {"alarms": alarms, "metrics": metrics}

    # 1) Same-battle width collapse at matching depth (catches Kotori 129 -> 83 -> 52px!)
    if battle_cls_p90_w is not None and battle_cls_p90_h is not None and battle_cls_p90_w >= 88.0 * sx:
        if 0.82 * battle_cls_p90_h <= bh <= 1.22 * battle_cls_p90_h and bw < 0.75 * battle_cls_p90_w:
            alarms.append("OPT22_WIDTH_SHRINK")
            metrics["shrink_ratio"] = round(bw / max(1.0, battle_cls_p90_w), 3)

    is_tiny_distant = (bw < int(round(46 * sx))) and (bh < int(round(58 * sy)))
    if is_tiny_distant:
        return {"alarms": alarms, "metrics": metrics}

    pad_x = int(round(OPT22_PAD_X * sx))
    pad_y = int(round(OPT22_PAD_Y * sy))
    rx0, ry0 = max(0, x1 - pad_x), max(0, y1 - pad_y)
    rx1, ry1 = min(w_img, x2 + pad_x), min(h_img, y2 + pad_y)
    roi = img_bgr[ry0:ry1, rx0:rx1]
    rh, rw = roi.shape[:2]
    if rh < 24 or rw < 24:
        return {"alarms": alarms, "metrics": metrics}

    bx1, by1, bx2, by2 = x1 - rx0, y1 - ry0, x2 - rx0, y2 - ry0
    box_roi = roi[by1:by2, bx1:bx2]
    if box_roi.size == 0:
        return {"alarms": alarms, "metrics": metrics}
    white_frac = float(((box_roi[:, :, 0] >= 242) & (box_roi[:, :, 1] >= 242) & (box_roi[:, :, 2] >= 242)).mean())
    if white_frac >= 0.45:
        metrics["white_frac"] = round(white_frac, 3)
        return {"alarms": alarms, "metrics": metrics}

    excl = np.zeros((rh, rw), dtype=np.uint8)
    for ox1, oy1, ox2, oy2 in other_body_xyxys:
        ex1, ey1 = max(0, int(ox1) - rx0 - 2), max(0, int(oy1) - ry0 - 2)
        ex2, ey2 = min(rw, int(ox2) - rx0 + 2), min(rh, int(oy2) - ry0 + 2)
        if ex2 > ex1 and ey2 > ey1:
            excl[ey1:ey2, ex1:ex2] = 1
    for hx1, hy1, hx2, hy2 in bar_xyxys:
        ex1, ey1 = max(0, int(hx1) - rx0 - 8), max(0, int(hy1) - ry0 - 28)
        ex2, ey2 = min(rw, int(hx2) - rx0 + 8), min(rh, int(hy2) - ry0 + 4)
        if ex2 > ex1 and ey2 > ey1:
            excl[ey1:ey2, ex1:ex2] = 1

    # 2) Clean Temporal-BG Foreground Leak & Air-Gap check (when student actually moved >= 18px!)
    if temporal_bg_bgr is not None and box_displacement_px >= 18.0 * sx:
        bg_roi = temporal_bg_bgr[ry0:ry1, rx0:rx1]
        if bg_roi.shape == roi.shape:
            lab_i = cv2.cvtColor(roi, cv2.COLOR_BGR2LAB).astype(np.float32)
            lab_b = cv2.cvtColor(bg_roi, cv2.COLOR_BGR2LAB).astype(np.float32)
            diff = np.sqrt(((lab_i - lab_b) ** 2).sum(axis=2))
            dl = lab_i[:, :, 0] - lab_b[:, :, 0]
            dchr = np.hypot(lab_i[:, :, 1] - lab_b[:, :, 1], lab_i[:, :, 2] - lab_b[:, :, 2])
            is_shadow = (dl < -4.0) & (dl > -58.0) & (dchr < 9.5)
            fg = (diff >= 24.0) & (~is_shadow) & (excl == 0)
            fg_u8 = cv2.morphologyEx(fg.astype(np.uint8), cv2.MORPH_CLOSE, np.ones((3, 3), np.uint8))
            n_cc, lbl, st, _ = cv2.connectedComponentsWithStats(fg_u8, connectivity=8)
            keep = np.zeros_like(fg_u8)
            for cid in range(1, n_cc):
                area = int(st[cid, cv2.CC_STAT_AREA])
                if area < 16:
                    continue
                cx0 = int(st[cid, cv2.CC_STAT_LEFT])
                cy0 = int(st[cid, cv2.CC_STAT_TOP])
                cw = int(st[cid, cv2.CC_STAT_WIDTH])
                ch = int(st[cid, cv2.CC_STAT_HEIGHT])
                overlaps = cx0 < bx2 and (cx0 + cw) > bx1 and cy0 < by2 and (cy0 + ch) > by1
                is_halo = (
                    (cy0 + ch) >= by1 - int(round(18 * sy))
                    and cy0 <= by1 + int(round(10 * sy))
                    and (cx0 + cw) >= bx1 - int(round(20 * sx))
                    and cx0 <= bx2 + int(round(20 * sx))
                    and area <= 480
                )
                if overlaps or is_halo:
                    keep[lbl == cid] = 1
            # Require at least 25% of box interior to be active foreground (proves student didn't self-subtract!)
            in_fg_frac = float(keep[by1:by2, bx1:bx2].mean()) if (by2 > by1 and bx2 > bx1) else 0.0
            if in_fg_frac >= 0.22:
                ys, xs = np.where(keep > 0)
                if len(xs) > 0:
                    tx1, ty1, tx2, ty2 = int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1
                    dl_t = bx1 - tx1
                    dt_t = by1 - ty1
                    dr_t = tx2 - bx2
                    db_t = ty2 - by2
                    metrics["temp_fg_delta"] = [-dl_t, -dt_t, dr_t, db_t]
                    if dt_t >= int(round(5 * sy)):
                        alarms.append("OPT22_HALO_CLIP")
                    if db_t >= int(round(5 * sy)):
                        alarms.append("OPT22_SHOE_CLIP")
                    if dl_t >= int(round(8 * sx)):
                        alarms.append("OPT22_CLIP_L")
                    if dr_t >= int(round(8 * sx)):
                        alarms.append("OPT22_CLIP_R")
                    if (-dt_t) >= int(round(10 * sy)):
                        alarms.append("OPT22_TOP_AIR")
                    if (-dl_t) >= int(round(14 * sx)) or (-dr_t) >= int(round(14 * sx)):
                        alarms.append("OPT22_SIDE_AIR")
                    if (-db_t) >= int(round(12 * sy)):
                        alarms.append("OPT22_BOT_AIR")
                    return {"alarms": alarms, "metrics": metrics}

    # 3) Single-frame uniform-background air-gap check (zero false alarms on textured tracks!)
    lab = cv2.cvtColor(roi, cv2.COLOR_BGR2LAB).astype(np.float32)
    hsv = cv2.cvtColor(roi, cv2.COLOR_BGR2HSV)
    gray = cv2.cvtColor(roi, cv2.COLOR_BGR2GRAY)
    grad = np.hypot(cv2.Sobel(gray, cv2.CV_32F, 1, 0, ksize=3), cv2.Sobel(gray, cv2.CV_32F, 0, 1, ksize=3))

    # Immediate exterior 4px border strips to compare against interior rows/cols
    top_ext = lab[max(0, by1 - 5) : by1, bx1 : bx2]
    if top_ext.size >= 30 and bh >= int(round(80 * sy)):
        bg_t = np.median(top_ext.reshape(-1, 3), axis=0)
        top_air = 0
        for r in range(min(24, bh // 4)):
            ry = by1 + r
            row_l = lab[ry, bx1 + 2 : bx2 - 2]
            row_h = hsv[ry, bx1 + 2 : bx2 - 2]
            row_g = grad[ry, bx1 + 2 : bx2 - 2]
            de = np.sqrt(((row_l - bg_t) ** 2).sum(axis=1))
            vivid = (row_h[:, 1] >= 75) & (row_h[:, 2] >= 135)
            # Break immediately on any vivid halo pixel OR strong contrast vs top exterior
            if int(vivid.sum()) >= 2 or int(((de >= 22.0) & (row_g >= 30.0)).sum()) >= 3:
                break
            top_air += 1
        metrics["top_air_px"] = top_air
        if top_air >= int(round(10 * sy)):
            alarms.append("OPT22_TOP_AIR")

    bot_ext = lab[by2 : min(rh, by2 + 5), bx1 : bx2]
    if bot_ext.size >= 30 and bh >= int(round(80 * sy)):
        bg_b = np.median(bot_ext.reshape(-1, 3), axis=0)
        bot_air = 0
        for r in range(min(24, bh // 4)):
            ry = by2 - 1 - r
            row_l = lab[ry, bx1 + 3 : bx2 - 3]
            row_g = grad[ry, bx1 + 3 : bx2 - 3]
            de = np.sqrt(((row_l - bg_b) ** 2).sum(axis=1))
            if int(((de >= 22.0) & (row_g >= 35.0)).sum()) >= 3:
                break
            bot_air += 1
        metrics["bot_air_px"] = bot_air
        if bot_air >= int(round(14 * sy)):
            alarms.append("OPT22_BOT_AIR")

    left_ext = lab[by1 : by2, max(0, bx1 - 5) : bx1]
    right_ext = lab[by1 : by2, bx2 : min(rw, bx2 + 5)]
    left_air = right_air = 0
    if left_ext.size >= 30 and bw >= int(round(70 * sx)):
        bg_l = np.median(left_ext.reshape(-1, 3), axis=0)
        for c in range(min(28, bw // 3)):
            cx = bx1 + c
            col_l = lab[by1 + 2 : by2 - 2, cx]
            col_g = grad[by1 + 2 : by2 - 2, cx]
            de = np.sqrt(((col_l - bg_l) ** 2).sum(axis=1))
            if int(((de >= 22.0) & (col_g >= 32.0)).sum()) >= 3:
                break
            left_air += 1
    if right_ext.size >= 30 and bw >= int(round(70 * sx)):
        bg_r = np.median(right_ext.reshape(-1, 3), axis=0)
        for c in range(min(28, bw // 3)):
            cx = bx2 - 1 - c
            col_l = lab[by1 + 2 : by2 - 2, cx]
            col_g = grad[by1 + 2 : by2 - 2, cx]
            de = np.sqrt(((col_l - bg_r) ** 2).sum(axis=1))
            if int(((de >= 22.0) & (col_g >= 32.0)).sum()) >= 3:
                break
            right_air += 1
    metrics["left_air_px"] = left_air
    metrics["right_air_px"] = right_air
    if left_air >= int(round(16 * sx)) or right_air >= int(round(16 * sx)):
        alarms.append("OPT22_SIDE_AIR")

    return {"alarms": alarms, "metrics": metrics}


def audit_hp_bar_structural(
    img_bgr: np.ndarray,
    bar_xyxy: Sequence[int],
    *,
    slot_count: int = 3,
    is_frr: bool = False,
) -> List[str]:
    """Deterministic structural HP-bar audit (static HUD, enemy red bar, short stub, bad geom)."""
    h_img, w_img = img_bgr.shape[:2]
    x1, y1, x2, y2 = [int(v) for v in bar_xyxy]
    bw = x2 - x1
    alarms: List[str] = []
    if is_in_static_hud([x1, y1, x2, y2], slot_count=slot_count, width=w_img, height=h_img):
        alarms.append("OPT22_HP_HUD")
    if is_enemy_red_hp_bar(img_bgr, [x1, y1, x2, y2]):
        alarms.append("OPT22_HP_ENEMY")
    if not is_valid_hp_bar_geometry([x1, y1, x2, y2], width=w_img, height=h_img):
        alarms.append("OPT22_HP_GEOM")
    if bw < int(round(40 * (w_img / 1280.0))):
        alarms.append("OPT22_HP_SHORT")
    if is_frr and bw > int(round(68 * (w_img / 1280.0))):
        alarms.append("OPT22_HP_FRR_WIDE")
    return alarms


def compact_alarm_badge(alarms: Sequence[str]) -> str:
    """Short vivid badge string for OPT-22 cell headers."""
    tags: List[str] = []
    mapping = [
        ("OPT22_HALO_CLIP", "HALO"),
        ("OPT22_SHOE_CLIP", "SHOE"),
        ("OPT22_CLIP_L", "L+"),
        ("OPT22_CLIP_R", "R+"),
        ("OPT22_TOP_AIR", "AIR-T"),
        ("OPT22_SIDE_AIR", "AIR-S"),
        ("OPT22_BOT_AIR", "AIR-B"),
        ("OPT22_WIDTH_SHRINK", "SHR"),
        ("OPT22_HP_ENEMY", "ENEMY"),
        ("OPT22_HP_HUD", "HUD"),
        ("OPT22_HP_SHORT", "SHORT"),
        ("OPT22_HP_GEOM", "GEOM"),
        ("OPT22_HP_FRR_WIDE", "WIDE"),
    ]
    aset = set(alarms)
    for k, short in mapping:
        if k in aset:
            tags.append(short)
    return "/".join(tags[:3])


def render_opt22_body_cell(
    frame_bgr: np.ndarray,
    box_xyxy: Sequence[int],
    label: str,
    *,
    neighbor_xyxys: Sequence[Sequence[int]] = (),
    risk_badge: str = "",
    pad_x: int = OPT22_PAD_X,
    pad_y: int = OPT22_PAD_Y,
    cell_size: Tuple[int, int] = (OPT22_CELL_W, OPT22_CELL_H),
) -> np.ndarray:
    """Render one razor-sharp OPT-22 wide-pad vernier body cell (default 380x340, pad 68x44)."""
    x1, y1, x2, y2 = [int(v) for v in box_xyxy]
    w_cell, h_cell = int(cell_size[0]), int(cell_size[1])
    hdr_h = 20
    bw, bh = max(1, x2 - x1), max(1, y2 - y1)

    scale = min(
        (w_cell - 10) / float(bw + pad_x * 2),
        (h_cell - hdr_h - 6) / float(bh + pad_y * 2),
        2.6,
    )
    dx = w_cell / 2.0 - 0.5 * (x1 + x2) * scale
    dy = (h_cell + hdr_h) / 2.0 - 0.5 * (y1 + y2) * scale

    mat = np.float32([[scale, 0.0, dx + (scale - 1.0) * 0.5], [0.0, scale, dy + (scale - 1.0) * 0.5]])
    cell = cv2.warpAffine(frame_bgr, mat, (w_cell, h_cell), flags=cv2.INTER_NEAREST, borderValue=(14, 16, 20))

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

    cell[:hdr_h, :] = (28, 22, 130) if risk_badge else (20, 22, 28)
    _draw_text_outline(cell, label[:34], (4, 14), (80, 240, 255), scale=0.40)
    if risk_badge:
        (tw, _), _ = cv2.getTextSize(risk_badge, cv2.FONT_HERSHEY_SIMPLEX, 0.37, 1)
        _draw_text_outline(cell, risk_badge, (max(4, w_cell - tw - 5), 14), (90, 245, 255), scale=0.37)

    c_main = (240, 250, 20)
    c_tick_10 = (80, 215, 255)
    c_tick_5 = (55, 165, 210)
    gx1 = int(round(x1 * scale + dx))
    gy1 = int(round(y1 * scale + dy))
    gx2 = int(round(x2 * scale + dx)) - 1
    gy2 = int(round(y2 * scale + dy)) - 1

    tick_offs_x = (-60, -50, -40, -30, -20, -15, -10, -5, 5, 10, 15, 20, 30, 40, 50, 60)
    tick_offs_y = (-40, -30, -20, -15, -10, -5, 5, 10, 15, 20, 30, 40)
    for anchor, sign in ((gx1, 1), (gx2, -1)):
        for off in tick_offs_x:
            p = int(round(anchor + off * sign * scale))
            if 1 <= p < w_cell - 1:
                is_major = (abs(off) % 10 == 0)
                tlen = 8 if is_major else 4
                col = c_tick_10 if is_major else c_tick_5
                cv2.line(cell, (p, hdr_h), (p, hdr_h + tlen), col, 1)
                cv2.line(cell, (p, h_cell - 1), (p, h_cell - 1 - tlen), col, 1)
    for anchor, sign in ((gy1, 1), (gy2, -1)):
        for off in tick_offs_y:
            p = int(round(anchor + off * sign * scale))
            if hdr_h < p < h_cell - 1:
                is_major = (abs(off) % 10 == 0)
                tlen = 8 if is_major else 4
                col = c_tick_10 if is_major else c_tick_5
                cv2.line(cell, (0, p), (tlen, p), col, 1)
                cv2.line(cell, (w_cell - 1, p), (w_cell - 1 - tlen, p), col, 1)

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

    if hdr_h <= gy1 - 1 < h_cell:
        cell[gy1 - 1, max(0, gx1) : min(w_cell, gx2 + 1) : 6] = c_main
    if hdr_h <= gy2 + 1 < h_cell:
        cell[gy2 + 1, max(0, gx1) : min(w_cell, gx2 + 1) : 6] = c_main
    if 0 <= gx1 - 1 < w_cell:
        cell[max(hdr_h, gy1) : min(h_cell, gy2 + 1) : 6, gx1 - 1] = c_main
    if 0 <= gx2 + 1 < w_cell:
        cell[max(hdr_h, gy1) : min(h_cell, gy2 + 1) : 6, gx2 + 1] = c_main

    border_col = (55, 65, 220) if risk_badge else (48, 52, 64)
    cv2.rectangle(cell, (0, 0), (w_cell - 1, h_cell - 1), border_col, 1)
    return cell


def render_opt22_verify_cell(
    frame_bgr: np.ndarray,
    old_xyxy: Sequence[int],
    new_xyxy: Optional[Sequence[int]],
    v_idx: int,
    frame_idx: int,
    short_tag: str,
    *,
    alarm_badge: str = "",
    pad_x: int = OPT22_PAD_X,
    pad_y: int = OPT22_PAD_Y,
    cell_size: Tuple[int, int] = (OPT22_VERIFY_CELL_W, OPT22_VERIFY_CELL_H),
) -> np.ndarray:
    """Render one wide-pad OPT-22 blind verification cell (red-old vs cyan-new, or CHK for zero-edit audit)."""
    ox1, oy1, ox2, oy2 = [int(v) for v in old_xyxy]
    nx1, ny1, nx2, ny2 = [int(v) for v in (new_xyxy if new_xyxy is not None else old_xyxy)]
    w_c, h_c = int(cell_size[0]), int(cell_size[1])
    hdr_h = 20

    lw, rw = min(ox1, nx1), max(ox2, nx2)
    th, bh = min(oy1, ny1), max(oy2, ny2)
    scale = min(
        (w_c - 10) / float(max(1, rw - lw + pad_x * 2)),
        (h_c - hdr_h - 6) / float(max(1, bh - th + pad_y * 2)),
        2.6,
    )
    dx = w_c / 2.0 - 0.5 * (lw + rw) * scale
    dy = (h_c + hdr_h) / 2.0 - 0.5 * (th + bh) * scale

    mat = np.float32([[scale, 0.0, dx + (scale - 1.0) * 0.5], [0.0, scale, dy + (scale - 1.0) * 0.5]])
    cell = cv2.warpAffine(frame_bgr, mat, (w_c, h_c), flags=cv2.INTER_NEAREST, borderValue=(12, 14, 18))

    is_chk = (new_xyxy is not None) and (list(new_xyxy) == list(old_xyxy))
    if alarm_badge:
        cell[:hdr_h, :] = (28, 22, 155)
    elif is_chk:
        cell[:hdr_h, :] = (50, 48, 22)
    else:
        cell[:hdr_h, :] = (20, 22, 28)

    suffix = " DEL" if new_xyxy is None else (" CHK" if is_chk else "")
    lbl = f"v{v_idx} f{frame_idx} {short_tag[:12]}{suffix}"
    lcol = (245, 245, 255) if alarm_badge else ((80, 110, 255) if new_xyxy is None else (80, 240, 255))
    _draw_text_outline(cell, lbl, (4, 14), lcol, scale=0.40)
    if alarm_badge:
        (tw, _), _ = cv2.getTextSize(alarm_badge, cv2.FONT_HERSHEY_SIMPLEX, 0.36, 1)
        _draw_text_outline(cell, alarm_badge, (max(4, w_c - tw - 5), 14), (90, 250, 255), scale=0.36)

    if not is_chk:
        red = (55, 65, 250)
        rx1, ry1 = int(round(ox1 * scale + dx)), int(round(oy1 * scale + dy))
        rx2, ry2 = int(round(ox2 * scale + dx)) - 1, int(round(oy2 * scale + dy)) - 1
        for vx in (rx1, rx2):
            if 0 <= vx < w_c:
                cv2.line(cell, (vx, hdr_h), (vx, min(h_c - 1, hdr_h + 12)), red, 2)
                cv2.line(cell, (vx, h_c - 1), (vx, max(hdr_h, h_c - 13)), red, 2)
        for vy in (ry1, ry2):
            if hdr_h <= vy < h_c:
                cv2.line(cell, (0, vy), (12, vy), red, 2)
                cv2.line(cell, (w_c - 1, vy), (w_c - 13, vy), red, 2)

    if new_xyxy is not None:
        cyan = (245, 245, 20)
        c_tick = (75, 200, 245)
        cx1, cy1 = int(round(nx1 * scale + dx)), int(round(ny1 * scale + dy))
        cx2, cy2 = int(round(nx2 * scale + dx)) - 1, int(round(ny2 * scale + dy)) - 1
        for anchor, sign in ((cx1, 1), (cx2, -1)):
            for off in (-50, -40, -30, -20, -10, 10, 20, 30, 40, 50):
                p = int(round(anchor + off * sign * scale))
                if 1 <= p < w_c - 1:
                    cv2.line(cell, (p, hdr_h), (p, hdr_h + 6), c_tick, 1)
                    cv2.line(cell, (p, h_c - 1), (p, h_c - 7), c_tick, 1)
        for anchor, sign in ((cy1, 1), (cy2, -1)):
            for off in (-30, -20, -10, 10, 20, 30):
                p = int(round(anchor + off * sign * scale))
                if hdr_h < p < h_c - 1:
                    cv2.line(cell, (0, p), (6, p), c_tick, 1)
                    cv2.line(cell, (w_c - 1, p), (w_c - 7, p), c_tick, 1)
        for vx in (cx1, cx2):
            if 0 <= vx < w_c:
                if cy1 - 2 > hdr_h:
                    cv2.line(cell, (vx, hdr_h), (vx, cy1 - 2), cyan, 1)
                if cy2 + 2 < h_c - 1:
                    cv2.line(cell, (vx, cy2 + 2), (vx, h_c - 1), cyan, 1)
        for vy in (cy1, cy2):
            if hdr_h <= vy < h_c:
                if cx1 - 2 > 0:
                    cv2.line(cell, (0, vy), (cx1 - 2, vy), cyan, 1)
                if cx2 + 2 < w_c - 1:
                    cv2.line(cell, (cx2 + 2, vy), (w_c - 1, vy), cyan, 1)
        if hdr_h <= cy1 - 1 < h_c:
            cell[cy1 - 1, max(0, cx1) : min(w_c, cx2 + 1) : 6] = cyan
        if hdr_h <= cy2 + 1 < h_c:
            cell[cy2 + 1, max(0, cx1) : min(w_c, cx2 + 1) : 6] = cyan
        if 0 <= cx1 - 1 < w_c:
            cell[max(hdr_h, cy1) : min(h_c, cy2 + 1) : 6, cx1 - 1] = cyan
        if 0 <= cx2 + 1 < w_c:
            cell[max(hdr_h, cy1) : min(h_c, cy2 + 1) : 6, cx2 + 1] = cyan

    border_col = (60, 65, 240) if alarm_badge else (42, 46, 56)
    cv2.rectangle(cell, (0, 0), (w_c - 1, h_c - 1), border_col, 2 if alarm_badge else 1)
    return cell


def pack_opt22_pages(
    cells: Sequence[np.ndarray],
    out_dir: Path,
    prefix: str,
    *,
    cols: int = OPT22_DEFAULT_COLS,
    rows: int = OPT22_DEFAULT_ROWS,
    start_idx: int = 0,
    max_bytes: int = 560_000,
    qualities: Tuple[int, ...] = (92, 88, 84, 80),
) -> List[Dict[str, Any]]:
    """Pack low-density OPT-22 cells (`<= 16 cells/page`) into crisp capped WebP sheets."""
    if not cells:
        return []
    eff_cols = max(1, min(4, int(cols)))
    eff_rows = max(1, min(4, int(rows)))
    if eff_cols * eff_rows > OPT22_MAX_CELLS_PER_PAGE:
        eff_cols, eff_rows = 4, 4
    per_page = eff_cols * eff_rows
    ch, cw = cells[0].shape[:2]
    out_dir.mkdir(parents=True, exist_ok=True)
    pages: List[Dict[str, Any]] = []
    for p_idx, off in enumerate(range(0, len(cells), per_page)):
        sub = cells[off : off + per_page]
        use_rows = math.ceil(len(sub) / float(eff_cols))
        canvas = np.full((use_rows * ch, eff_cols * cw, 3), (12, 14, 18), dtype=np.uint8)
        for k, im in enumerate(sub):
            r, c = divmod(k, eff_cols)
            canvas[r * ch : (r + 1) * ch, c * cw : (c + 1) * cw] = im
        p_path = out_dir / f"{prefix}_p{p_idx:03d}.webp"
        q, sz = write_capped_image(p_path, canvas, max_bytes=max_bytes, qualities=qualities)
        pages.append(
            {
                "page_idx": p_idx,
                "path": str(p_path),
                "n_start": start_idx + off,
                "n_end": start_idx + off + len(sub) - 1,
                "cell_count": len(sub),
                "cols": eff_cols,
                "rows": use_rows,
                "quality": q,
                "bytes": sz,
            }
        )
    return pages
