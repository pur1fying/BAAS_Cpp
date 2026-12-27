"""Structural Head-Top & Smoke-Frame `#12 · stu_h_bar` Outer-Frame Grounder.

Snaps allied Blue Archive overhead student HP bars tightly to their full outer
`[left_white_border .. right_white_border]` container (`~45-74 x 5-11 px` at `1280x720`),
handling all multi-state allied interior fills while deterministically rejecting enemy
armor-colored overhead HP bars (red Light, yellow Heavy, cyan Special, purple Elastic)
that carry the left dark-blue circular demon-eye emblem:
  1. Full / partial allied green HP fill + depleted slate-gray trough;
  2. `80%-100%` pure-white / pale-cyan shield fill & stacked top shield bars;
  3. Depleted slate-gray / blue-gray trough & `Kurokage` gray corrosion;
  4. `0.20x` EX-skill aiming dim-screen (`V` scaled down to `~70-125`);
  5. Mid-bar UI Z-order neighbor buff/debuff icon overlaps (`<= 16 px` bridge);
  6. Three-layer enemy HP bar rejection (interior armor color hard-reject, left dark-blue
     demon-eye badge detector on the full frame, and enemy-only anchor pruning).
"""

from __future__ import annotations

from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

from .schaledb import TS_SUMMON_ALLOWLIST, SchaleDbCatalog
from .tracker_4dof import box_iou_norm


def _is_hud_zone_ref(cx_ref: float, cy_ref: float, slot_count: int = 3) -> bool:
    """Return True if a 1280x720-normalized center falls in static 2D Pause / Boss / Skill-Card HUD."""
    hud_x_cut = 615.0 if slot_count >= 5 else 755.0
    if cy_ref < 92.0:  # Top Boss HP bar & top-right Pause || button
        return True
    if cy_ref > 580.0 and cx_ref > hud_x_cut:  # Bottom-right EX skill cards & Speed/Auto controls
        return True
    if cy_ref > 655.0 and cx_ref < 260.0:  # Bottom-left squad portraits / cost gauge
        return True
    return False


def _has_enemy_left_badge(
    full_img_bgr: np.ndarray,
    x1: float,
    y1: float,
    y2: float,
    *,
    sx: Optional[float] = None,
    sy: Optional[float] = None,
    check_embedded_left: bool = False,
) -> bool:
    """Return True if the dark-blue circular enemy demon-eye emblem sits left of `[x1, y1..y2]`."""
    fh, fw = full_img_bgr.shape[:2]
    eff_sx = sx if sx is not None else max(float(fw) / 1280.0, 0.25)
    eff_sy = sy if sy is not None else max(float(fh) / 720.0, 0.25)
    cy = 0.5 * (float(y1) + float(y2))
    ly0 = max(0, int(round(cy - 8.0 * eff_sy)))
    ly1 = min(fh, int(round(cy + 9.0 * eff_sy)))
    if ly1 <= ly0:
        return False

    def _dark_blue_count(xa: int, xb: int) -> int:
        if xb <= xa:
            return 0
        patch_bgr = full_img_bgr[ly0:ly1, xa:xb]
        if patch_bgr.size == 0:
            return 0
        patch_hsv = cv2.cvtColor(patch_bgr, cv2.COLOR_BGR2HSV)
        dark_blue = (
            (patch_hsv[:, :, 0] >= 95)
            & (patch_hsv[:, :, 0] <= 135)
            & (patch_hsv[:, :, 1] >= 35)
            & (patch_hsv[:, :, 2] >= 30)
            & (patch_hsv[:, :, 2] <= 125)
            & (patch_bgr[:, :, 0].astype(np.int16) > patch_bgr[:, :, 2].astype(np.int16) + 6)
        )
        return int(dark_blue.sum())

    lx0 = max(0, int(round(float(x1) - 18.0 * eff_sx)))
    lx1 = max(0, int(round(float(x1) - 1.0 * eff_sx)))
    min_px = max(12, int(round(55.0 * eff_sx * eff_sy)))
    if _dark_blue_count(lx0, lx1) >= min_px:
        return True
    if check_embedded_left:
        ex0 = max(0, int(round(float(x1))))
        ex1 = min(fw, int(round(float(x1) + 18.0 * eff_sx)))
        if _dark_blue_count(ex0, ex1) >= max(20, int(round(85.0 * eff_sx * eff_sy))):
            return True
    return False


def snap_hp_bar_in_roi(
    roi_bgr: np.ndarray,
    *,
    roi_x0: int,
    roi_y0: int,
    img_w: int,
    img_h: int,
    expected_cx_px: Optional[float] = None,
    char_bh_ref: Optional[float] = None,
    min_score: float = 0.46,
    full_img_bgr: Optional[np.ndarray] = None,
) -> Optional[Dict[str, Any]]:
    """Locate and snap the best allied `[left_white_border .. right_white_border]` `stu_h_bar` inside `roi_bgr`."""
    rh, rw = roi_bgr.shape[:2]
    sx = max(float(img_w) / 1280.0, 0.25)
    sy = max(float(img_h) / 720.0, 0.25)

    w_min = max(14, int(round(44.0 * sx)))
    w_max = max(w_min + 6, int(round(77.0 * sx)))
    if rw < w_min + 2 or rh < max(6, int(round(6.0 * sy))):
        return None

    if char_bh_ref is not None:
        w_prior = (60.5 if char_bh_ref < 68.0 else 71.0) * sx
        sigma_w = 10.5 * sx
    else:
        w_prior = 65.0 * sx
        sigma_w = 14.0 * sx

    hsv = cv2.cvtColor(roi_bgr, cv2.COLOR_BGR2HSV)
    h_ch = hsv[:, :, 0]
    s_ch = hsv[:, :, 1]
    v_ch = hsv[:, :, 2]
    gray = cv2.cvtColor(roi_bgr, cv2.COLOR_BGR2GRAY).astype(np.float32)

    # Multi-state allied tray pixel classifiers (HSV saturation S stays high under 0.20x EX screen dimming).
    # Blue Archive allied HP remains grass-green + gray trough at low HP (never red/yellow/purple/saturated cyan).
    is_green = (h_ch >= 30) & (h_ch <= 84) & (s_ch >= 155) & (v_ch >= 75)
    is_white_shield = (
        ((s_ch <= 30) & (v_ch >= 198))
        | ((h_ch >= 85) & (h_ch <= 105) & (s_ch <= 45) & (v_ch >= 225))
    )
    is_trough = (
        ((s_ch <= 72) & (v_ch >= 42) & (v_ch <= 172))
        | ((h_ch >= 92) & (h_ch <= 134) & (s_ch <= 190) & (v_ch >= 42) & (v_ch <= 158))
    )
    is_rim_white = (s_ch <= 56) & (v_ch >= 96)

    # Vertical coherence inside 2D UI tray vs vertical step edge at top/bottom container rim
    vert_diff = np.zeros_like(gray)
    vert_diff[:-1, :] = np.max(
        np.abs(roi_bgr[1:, :, :].astype(np.int16) - roi_bgr[:-1, :, :].astype(np.int16)),
        axis=2,
    ).astype(np.float32)
    vert_diff[-1, :] = vert_diff[-2, :]
    vert_flat = vert_diff <= 26.0

    vert_grad = np.zeros_like(gray)
    if rh >= 3:
        vert_grad[1:-1, :] = np.abs(gray[2:, :] - gray[:-2, :])

    # Row-level horizontal allied HP/shield tray score to pick candidate bar center rows `yc`
    shield_flat = is_white_shield & vert_flat
    active_px = (
        is_green.astype(np.float32) * 1.0
        + shield_flat.astype(np.float32) * 0.68
    )
    row_active = active_px.sum(axis=1)
    row_smooth = np.convolve(row_active, np.array([0.28, 0.44, 0.28], dtype=np.float32), mode="same")

    pad_y = max(2, int(round(2.0 * sy)))
    if rh <= 2 * pad_y + 1:
        return None

    # Candidate peak rows with non-maximum suppression across +-4*sy px
    min_active_cols = max(4.0, 5.0 * sx)
    cand_rows: List[int] = []
    work_scores = row_smooth.copy()
    work_scores[:pad_y] = 0.0
    work_scores[rh - pad_y :] = 0.0
    suppress_r = max(2, int(round(4.0 * sy)))
    for _ in range(4):
        yc = int(np.argmax(work_scores))
        peak_val = float(work_scores[yc])
        if peak_val < min_active_cols * 0.65:
            break
        # Center on flat score plateaus (e.g. uniform pure-white shield bars) instead of the top edge.
        p_lo = yc
        p_hi = yc
        while p_lo > pad_y and float(work_scores[p_lo - 1]) >= 0.995 * peak_val:
            p_lo -= 1
        while p_hi + 1 < rh - pad_y and float(work_scores[p_hi + 1]) >= 0.995 * peak_val:
            p_hi += 1
        yc = (p_lo + p_hi) // 2
        cand_rows.append(yc)
        work_scores[max(0, yc - suppress_r) : min(rh, yc + suppress_r + 1)] = 0.0

    if not cand_rows:
        return None

    max_bridge_gap = max(3, int(round(16.0 * sx)))
    best_cand: Optional[Dict[str, Any]] = None
    best_total_score = -1.0

    for yc in cand_rows:
        r0 = max(0, yc - max(1, int(round(1.0 * sy))))
        r1 = min(rh, yc + max(2, int(round(2.0 * sy))))
        if r1 <= r0:
            continue

        col_green = is_green[r0:r1, :].mean(axis=0) >= 0.45
        col_shield = shield_flat[r0:r1, :].mean(axis=0) >= 0.60
        col_active = col_green | col_shield
        if int(col_active.sum()) < int(min_active_cols):
            continue

        col_trough = (is_trough[r0:r1, :].mean(axis=0) >= 0.45) & (vert_flat[r0:r1, :].mean(axis=0) >= 0.45)
        col_tray = col_active | col_trough

        # Top/bottom horizontal border edge profile around `yc`
        yt_a = max(0, r0 - max(2, int(round(2.0 * sy))))
        yt_b = min(rh, r0 + 1)
        yb_a = max(0, r1 - 1)
        yb_b = min(rh, r1 + max(2, int(round(2.5 * sy))))
        top_edge_col = np.max(vert_grad[yt_a:yt_b, :], axis=0) if yt_b > yt_a else np.zeros(rw, dtype=np.float32)
        bot_edge_col = np.max(vert_grad[yb_a:yb_b, :], axis=0) if yb_b > yb_a else np.zeros(rw, dtype=np.float32)
        horiz_border_col = (top_edge_col >= 16.0) & (bot_edge_col >= 16.0)

        # Group active columns into contiguous runs, then bridge <= 16*sx px mid-bar badge cuts only if merged width <= w_max - 2
        act_xs = np.flatnonzero(col_active)
        raw_runs: List[Tuple[int, int]] = []
        seg_s = int(act_xs[0])
        seg_e = int(act_xs[0])
        for x_i in act_xs[1:]:
            xi = int(x_i)
            if xi == seg_e + 1:
                seg_e = xi
            else:
                raw_runs.append((seg_s, seg_e))
                seg_s = xi
                seg_e = xi
        raw_runs.append((seg_s, seg_e))

        runs: List[Tuple[int, int]] = []
        for rs, re in raw_runs:
            if runs:
                ps, pe = runs[-1]
                gap = rs - pe - 1
                merged_w = re - ps + 1
                min_seg = min(pe - ps + 1, re - rs + 1)
                if gap <= max_bridge_gap and merged_w <= (w_max - 2) and (min_seg >= max(3, int(round(3.0 * sx))) or gap <= 2):
                    runs[-1] = (ps, re)
                    continue
            runs.append((rs, re))

        v_band = v_ch[r0:r1, :].mean(axis=0)
        s_band = s_ch[r0:r1, :].mean(axis=0)
        rim_band = is_rim_white[max(0, r0 - 1) : min(rh, r1 + 1), :].mean(axis=0)

        for ax0, ax1 in runs:
            act_span = ax1 - ax0 + 1
            if act_span < max(3, int(round(4.0 * sx))):
                continue
            # Reject overly wide pure-white floor slabs that lack allied green HP pixels & sharp borders
            has_colored_hp = bool(np.any(col_green[ax0 : ax1 + 1]))
            if not has_colored_hp and float(horiz_border_col[ax0 : ax1 + 1].mean()) < 0.65:
                continue

            # --- Step A: Snap Left Outer White Border `xL` ---
            # HP drains right-to-left, so `ax0` is normally 1..2 px right of `xL` (unless left-clipped by badge)
            xl_lo = max(0, ax0 - max(3, int(round(8.0 * sx))))
            xl_hi = min(ax0, rw - w_min - 1)
            if xl_hi < xl_lo:
                continue

            best_xl = max(0, ax0 - 1)
            best_xl_sc = -1e9
            for c_xl in range(xl_lo, xl_hi + 1):
                rim_sc = float(rim_band[c_xl]) * 0.55
                # Outer background -> rim step OR rim -> inner dark groove dip at `c_xl + 1`
                out_step = float(np.clip((v_band[c_xl] - v_band[max(0, c_xl - 1)]) / 55.0, -0.3, 0.8))
                groove_dip = (
                    float(np.clip((min(v_band[c_xl], v_band[min(rw - 1, c_xl + 2)]) - v_band[c_xl + 1]) / 45.0, 0.0, 0.8))
                    if c_xl + 2 < rw
                    else 0.0
                )
                # Against bright white floors (`Yesod f=20`), `c_xl + 1` groove dip below floor V is the crisp anchor
                bright_bg_groove = (
                    float(np.clip((v_band[max(0, c_xl - 1)] - v_band[min(rw - 1, c_xl + 1)]) / 45.0, 0.0, 0.7))
                    if v_band[max(0, c_xl - 1)] >= 195.0
                    else 0.0
                )
                dist_from_fill = abs((ax0 - 1) - c_xl)
                prox_sc = 0.45 * float(np.exp(-0.5 * (dist_from_fill / max(1.5, 2.0 * sx)) ** 2))
                tray_prefix = (
                    float(col_tray[c_xl + 1 : ax0].mean()) * 0.35
                    if ax0 > c_xl + 1
                    else 0.35
                )
                sc_l = rim_sc + max(out_step + 0.5 * groove_dip, bright_bg_groove + 0.4 * groove_dip) + prox_sc + tray_prefix
                if sc_l > best_xl_sc:
                    best_xl_sc = sc_l
                    best_xl = c_xl

            # --- Step B: Snap Right Outer White Border `xR` ---
            # Never truncate inside `[best_xl .. best_xl + w_min - 1]` even when HP is 5% critical stub!
            xr_lo = max(ax1, best_xl + w_min - 1)
            xr_hi = min(rw - 1, best_xl + w_max - 1)
            if xr_hi < xr_lo:
                continue

            # Prefix sums for O(1) tray & border continuity evaluation across candidate `xR`
            tray_ext = (col_tray | horiz_border_col).astype(np.float32)
            csum_tray = np.concatenate(([0.0], np.cumsum(tray_ext)))
            csum_edge = np.concatenate(([0.0], np.cumsum(horiz_border_col.astype(np.float32))))

            best_xr = min(xr_hi, max(xr_lo, ax1 + 1))
            best_xr_sc = -1e9

            # Check if bar tray + top/bottom border continues past `ax1` (partially depleted 65%-95% HP trough!)
            trough_check_end = min(rw, ax1 + max(4, int(round(7.0 * sx))))
            trough_continues = (
                trough_check_end > ax1 + 2
                and float((col_trough[ax1 + 1 : trough_check_end] & horiz_border_col[ax1 + 1 : trough_check_end]).mean()) >= 0.45
            )
            full_fill_anchored = ((ax1 - best_xl + 2) >= w_min) and (not trough_continues)

            for c_xr in range(xr_lo, xr_hi + 1):
                w_cand = c_xr - best_xl + 1
                if w_cand < w_min or w_cand > w_max:
                    continue
                # Must not cut through active green/shield fill belonging to the same bar immediately to the right
                if c_xr + 1 < rw and col_green[c_xr + 1] and (w_cand + 2 <= w_max):
                    continue

                in_a = min(rw - 1, best_xl + 1)
                in_b = max(in_a + 1, c_xr)
                tray_ratio = float((csum_tray[in_b] - csum_tray[in_a]) / max(1, in_b - in_a))
                edge_ratio = float((csum_edge[c_xr + 1] - csum_edge[best_xl]) / max(1, w_cand))

                rim_r = float(rim_band[c_xr]) * 0.55
                out_drop = (
                    float(np.clip((v_band[c_xr] - v_band[min(rw - 1, c_xr + 1)]) / 55.0, -0.25, 0.85))
                    if c_xr + 1 < rw
                    else 0.0
                )
                groove_r = (
                    float(np.clip((min(v_band[c_xr], v_band[max(0, c_xr - 2)]) - v_band[c_xr - 1]) / 45.0, 0.0, 0.8))
                    if c_xr >= 2
                    else 0.0
                )
                bright_bg_r = (
                    float(np.clip((v_band[min(rw - 1, c_xr + 1)] - v_band[max(0, c_xr - 1)]) / 45.0, 0.0, 0.7))
                    if c_xr + 1 < rw and v_band[min(rw - 1, c_xr + 1)] >= 195.0
                    else 0.0
                )
                low_sat_rim = 0.20 if float(s_band[c_xr]) <= 52.0 else -0.10
                prior_sc = -0.32 * float(((w_cand - w_prior) / max(3.0, sigma_w)) ** 2)
                fill_anchor_bonus = (
                    0.45 * float(np.exp(-0.5 * ((c_xr - (ax1 + 1)) / max(1.2, 1.5 * sx)) ** 2))
                    if full_fill_anchored
                    else 0.0
                )

                sc_r = (
                    0.95 * tray_ratio
                    + 0.45 * edge_ratio
                    + rim_r
                    + max(out_drop + 0.5 * groove_r, bright_bg_r + 0.4 * groove_r)
                    + low_sat_rim
                    + prior_sc
                    + fill_anchor_bonus
                )
                if sc_r > best_xr_sc:
                    best_xr_sc = sc_r
                    best_xr = c_xr

            # --- Step C: Snap Tight Top & Bottom Outer Borders `[y_top .. y_bot]` ---
            span_grad = vert_grad[:, best_xl : best_xr + 1].mean(axis=1)
            span_rim = is_rim_white[:, best_xl : best_xr + 1].mean(axis=1)

            yt_min = max(0, yc - max(3, int(round(4.0 * sy))))
            yt_max = max(yt_min, yc - max(1, int(round(1.0 * sy))))
            y_top = yt_min + int(np.argmax(span_grad[yt_min : yt_max + 1] + 18.0 * span_rim[yt_min : yt_max + 1]))

            yb_min = min(rh - 1, yc + max(2, int(round(2.0 * sy))))
            yb_max = min(rh - 1, yc + max(4, int(round(4.5 * sy))))
            if yb_max >= yb_min:
                y_bot = yb_min + int(np.argmax(span_grad[yb_min : yb_max + 1] + 14.0 * span_rim[yb_min : yb_max + 1]))
            else:
                y_bot = min(rh - 1, y_top + max(4, int(round(5.0 * sy))))

            # Enforce crisp student HP bar height (`5..8 px` @ 720p, extending up to `11 px` only for stacked top shield)
            min_bh = max(3, int(round(5.0 * sy)))
            max_bh_base = max(min_bh + 1, int(round(8.0 * sy)))
            if y_bot - y_top + 1 < min_bh:
                y_bot = min(rh - 1, y_top + min_bh - 1)
            elif y_bot - y_top + 1 > max_bh_base:
                y_bot = y_top + max_bh_base - 1

            # Check for stacked pure-white shield strip immediately above `y_top`
            sh_top_cand = max(0, y_top - max(2, int(round(3.0 * sy))))
            if sh_top_cand < y_top:
                upper_shield_cols = shield_flat[sh_top_cand:y_top, best_xl : best_xr + 1].mean(axis=0) >= 0.5
                if float(upper_shield_cols.mean()) >= 0.42:
                    y_top = sh_top_cand

            gx1 = float(roi_x0 + best_xl)
            gy1 = float(roi_y0 + y_top)
            gx2 = float(roi_x0 + best_xr + 1)
            gy2 = float(roi_y0 + y_bot + 1)
            bw_px = gx2 - gx1
            bh_px = gy2 - gy1

            # Guarantee QA-05C_HP_BAR_GEOMETRY compliance by construction (`34..86 x 3..20 px @ 720p`, `w/h >= 3.0`)
            w_ref = bw_px * (1280.0 / float(img_w))
            h_ref = bh_px * (720.0 / float(img_h))
            if not (34.0 <= w_ref <= 86.0 and 3.0 <= h_ref <= 20.0 and (w_ref / max(h_ref, 1.0)) >= 3.0):
                continue

            cx_px = 0.5 * (gx1 + gx2)
            cy_px = 0.5 * (gy1 + gy2)
            if _is_hud_zone_ref(cx_px * (1280.0 / float(img_w)), cy_px * (720.0 / float(img_h))):
                continue

            # Reject borderless white explosion flashes / bright sky gaps that lack allied green HP pixels
            # and lack paired left/right vertical container endcaps (outer step or inner dark groove dip).
            if not has_colored_hp:
                left_outer = abs(float(v_band[best_xl]) - float(v_band[max(0, best_xl - 1)]))
                left_groove = (
                    float(v_band[best_xl]) - float(v_band[best_xl + 1])
                    if best_xl + 1 < rw
                    else 0.0
                )
                right_outer = abs(float(v_band[best_xr]) - float(v_band[min(rw - 1, best_xr + 1)]))
                right_groove = (
                    float(v_band[best_xr]) - float(v_band[best_xr - 1])
                    if best_xr >= 1
                    else 0.0
                )
                if max(left_outer, left_groove) < 24.0 or max(right_outer, right_groove) < 24.0:
                    continue

            # Layer 1: Hard-reject enemy armor interior fills (red Light, yellow Heavy, purple Elastic, saturated cyan Special).
            iy0 = min(max(0, y_bot - 1), y_top + max(1, int(round(2.0 * sy))))
            iy1 = max(iy0 + 1, min(rh, y_bot))
            ix0 = min(max(0, best_xr - 1), best_xl + max(1, int(round(2.0 * sx))))
            ix1 = max(ix0 + 1, min(rw, best_xr - max(1, int(round(1.0 * sx)))))
            in_h = h_ch[iy0:iy1, ix0:ix1]
            in_s = s_ch[iy0:iy1, ix0:ix1]
            in_v = v_ch[iy0:iy1, ix0:ix1]

            ally_green_px = int(((in_h >= 30) & (in_h <= 84) & (in_s >= 150) & (in_v >= 70)).sum())
            warm_enemy = ((in_h <= 29) | (in_h >= 165)) & (in_s >= 120) & (in_v >= 90)
            purple_enemy = (in_h >= 125) & (in_h <= 164) & (in_s >= 90) & (in_v >= 90)
            sat_cyan_enemy = (in_h >= 85) & (in_h <= 118) & (in_s >= 120) & (in_v >= 90)
            enemy_armor_mask = warm_enemy | purple_enemy | sat_cyan_enemy

            # Exempt narrow vertical buff/debuff icons crossing an established allied green bar.
            if ally_green_px >= max(8, int(round(12.0 * sx * sy))) and np.any(enemy_armor_mask):
                above_y0, above_y1 = max(0, y_top - max(2, int(round(2.0 * sy)))), y_top
                below_y0, below_y1 = min(rh, y_bot + 1), min(rh, y_bot + 1 + max(2, int(round(2.0 * sy))))
                if above_y1 > above_y0 and below_y1 > below_y0:
                    def _armor_any_col(r_a: int, r_b: int) -> np.ndarray:
                        ah, as_, av = h_ch[r_a:r_b, ix0:ix1], s_ch[r_a:r_b, ix0:ix1], v_ch[r_a:r_b, ix0:ix1]
                        w_m = ((ah <= 29) | (ah >= 165)) & (as_ >= 120) & (av >= 90)
                        p_m = (ah >= 125) & (ah <= 164) & (as_ >= 90) & (av >= 90)
                        return np.any(w_m | p_m, axis=0)

                    crossing_cols = _armor_any_col(above_y0, above_y1) & _armor_any_col(below_y0, below_y1)
                    if 0 < int(crossing_cols.sum()) <= max_bridge_gap:
                        enemy_armor_mask = enemy_armor_mask & (~crossing_cols[None, :])

            enemy_armor_px = int(enemy_armor_mask.sum())
            min_armor_px = max(3, int(round(6.0 * sx * sy)))
            if enemy_armor_px >= min_armor_px and enemy_armor_px > 0.35 * float(ally_green_px):
                continue

            # Layer 2: Hard-reject enemy HP bars carrying the left dark-blue demon-eye emblem.
            ally_green_guard = max(10, int(round(40.0 * sx * sy)))
            if ally_green_px < ally_green_guard:
                chk_embed = ally_green_px < max(3, int(round(6.0 * sx * sy)))
                if full_img_bgr is not None:
                    has_badge = _has_enemy_left_badge(
                        full_img_bgr, gx1, gy1, gy2, sx=sx, sy=sy, check_embedded_left=chk_embed
                    )
                else:
                    has_badge = _has_enemy_left_badge(
                        roi_bgr,
                        float(best_xl),
                        float(y_top),
                        float(y_bot + 1),
                        sx=sx,
                        sy=sy,
                        check_embedded_left=chk_embed,
                    )
                if has_badge:
                    continue

            # Final confidence score combining active fill evidence, tray continuity, border contrast & horizontal alignment
            in_a = min(rw - 1, best_xl + 1)
            in_b = max(in_a + 1, best_xr)
            tray_cov = float((csum_tray[in_b] - csum_tray[in_a]) / max(1, in_b - in_a))
            active_cov = float(col_active[in_a:in_b].mean())
            border_strength = float(np.clip((span_grad[y_top] + span_grad[y_bot]) / 65.0, 0.0, 1.0))
            align_pen = (
                0.12 * abs(cx_px - expected_cx_px) / max(24.0, 48.0 * sx)
                if expected_cx_px is not None
                else 0.0
            )
            raw_conf = (
                0.34 * min(1.0, active_cov / 0.25)
                + 0.32 * tray_cov
                + 0.22 * border_strength
                + 0.12 * (1.0 if has_colored_hp else 0.65)
                - align_pen
            )
            if raw_conf < min_score:
                continue

            if raw_conf > best_total_score:
                best_total_score = raw_conf
                best_cand = {
                    "cls_name": "stu_h_bar",
                    "cx": round(float(np.clip(cx_px / img_w, 0.0, 1.0)), 6),
                    "cy": round(float(np.clip(cy_px / img_h, 0.0, 1.0)), 6),
                    "w": round(float(np.clip(bw_px / img_w, 0.0, 1.0)), 6),
                    "h": round(float(np.clip(bh_px / img_h, 0.0, 1.0)), 6),
                    "conf": round(float(np.clip(raw_conf, 0.35, 0.99)), 4),
                    "xyxy_px": [round(gx1, 1), round(gy1, 1), round(gx2, 1), round(gy2, 1)],
                }

    return best_cand


def _dedup_hp_bars(
    candidates: Sequence[Mapping[str, Any]],
    existing_hp_bars: Sequence[Mapping[str, Any]] = (),
    iou_threshold: float = 0.32,
    img_w: int = 1280,
    img_h: int = 720,
) -> List[Dict[str, Any]]:
    """Deduplicate snapped `stu_h_bar` boxes against existing HP bars and each other."""
    kept: List[Dict[str, Any]] = []
    sx = max(float(img_w) / 1280.0, 0.25)
    sy = max(float(img_h) / 720.0, 0.25)

    def _overlaps(a: Mapping[str, Any], b: Mapping[str, Any]) -> bool:
        ta = (float(a["cx"]), float(a["cy"]), float(a["w"]), float(a["h"]))
        tb = (float(b["cx"]), float(b["cy"]), float(b["w"]), float(b["h"]))
        if box_iou_norm(ta, tb) >= iou_threshold:
            return True
        dx_px = abs(ta[0] - tb[0]) * img_w
        dy_px = abs(ta[1] - tb[1]) * img_h
        return dx_px <= 22.0 * sx and dy_px <= 5.5 * sy

    ordered = sorted(candidates, key=lambda x: float(x.get("conf", 0.0)), reverse=True)
    for cand in ordered:
        if any(_overlaps(cand, ex) for ex in existing_hp_bars):
            continue
        if any(_overlaps(cand, prev) for prev in kept):
            continue
        out = {k: v for k, v in cand.items() if k != "xyxy_px"}
        kept.append(out)
    return kept


def ground_hp_bars_on_frame(
    frame_bgr: np.ndarray,
    *,
    existing_boxes: Sequence[Mapping[str, Any]] = (),
    seed_points: Optional[Sequence[Sequence[float]]] = None,
    dataset_classes: Sequence[str] = (),
    formation: Sequence[str] = (),
    ally_formation: Optional[Sequence[str]] = None,
    enemy_formation: Sequence[str] = (),
    slot_count: int = 3,
    schaledb: Optional[SchaleDbCatalog] = None,
    scan_unanchored: Optional[bool] = None,
    min_score: float = 0.46,
) -> List[Dict[str, Any]]:
    """Ground new allied `#12 · stu_h_bar` outer-frame boxes on one combat frame.

    - Anchors above existing/predicted allied student character boxes (`top_y - 36*sy .. top_y + 20*sy`),
      pruning enemy-only classes (`enemy_formation - ally_formation`) while letting mirror classes rely
      on interior armor color and left dark-blue demon-eye badge rejection.
    - Also supports explicit `seed_points` (`[[x_norm, y_norm], ...]`) and automatic full-battlefield
      unanchored scanning on heavy-smoke frames (`0` character boxes) when `scan_unanchored` is True
      (or `None` and `len(char_boxes) == 0`).
    - Returns ONLY newly grounded allied `stu_h_bar` boxes (deduplicated against `existing_hp_bars`).
    """
    img_h, img_w = frame_bgr.shape[:2]
    sx = max(float(img_w) / 1280.0, 0.25)
    sy = max(float(img_h) / 720.0, 0.25)

    ds_id_by_name = {str(name): idx for idx, name in enumerate(dataset_classes)}
    hbar_cid = ds_id_by_name.get("stu_h_bar")
    ally_seq = formation if ally_formation is None else ally_formation
    ally_canon: set[str] = set()
    enemy_canon: set[str] = set()
    if schaledb is not None:
        for fn in ally_seq:
            ally_canon.add(schaledb.canonicalize_name(fn) or str(fn))
            ally_canon.add(str(fn))
        for ef in enemy_formation:
            enemy_canon.add(schaledb.canonicalize_name(ef) or str(ef))
            enemy_canon.add(str(ef))
    else:
        ally_canon = {str(fn) for fn in ally_seq}
        enemy_canon = {str(ef) for ef in enemy_formation}
    enemy_only_classes = enemy_canon - ally_canon

    existing_hp_bars: List[Mapping[str, Any]] = []
    char_boxes: List[Mapping[str, Any]] = []
    for b in existing_boxes:
        cid = b.get("cls_id") if b.get("cls_id") is not None else b.get("cls")
        cname = str(b.get("cls_name") or (
            dataset_classes[int(cid)] if cid is not None and 0 <= int(cid) < len(dataset_classes) else ""
        ))
        if cname == "stu_h_bar" or (hbar_cid is not None and cid is not None and int(cid) == hbar_cid):
            existing_hp_bars.append(b)
            continue
        if cname in TS_SUMMON_ALLOWLIST:
            # Exclude ~92 px gold-framed TS vehicle bars (e.g. Toramaru)
            continue
        canon_c = (schaledb.canonicalize_name(cname) or cname) if (cname and schaledb is not None) else cname
        if enemy_only_classes and (cname in enemy_only_classes or canon_c in enemy_only_classes):
            # Layer 3: Fast-path anchor pruning for known enemy-only classes.
            continue
        if cname and schaledb is not None and schaledb.is_loaded:
            if ally_canon and cname not in ally_canon and not schaledb.is_known_student(cname):
                # Skip non-student Bosses (e.g. Nighttime Nero, Binah, Yesod)
                continue
            if not ally_canon and not schaledb.is_known_student(cname):
                continue
        char_boxes.append(b)

    raw_candidates: List[Dict[str, Any]] = []

    # 1) Head-Top Character-Anchored ROI Snapping
    for cb in char_boxes:
        cx_px = float(cb["cx"]) * img_w
        cy_px = float(cb["cy"]) * img_h
        bw_px = float(cb["w"]) * img_w
        bh_px = float(cb["h"]) * img_h
        top_y = cy_px - 0.5 * bh_px
        bh_ref = bh_px / sy

        half_rx = max(int(round(68.0 * sx)), int(round(0.65 * bw_px + 34.0 * sx)))
        rx0 = max(0, int(round(cx_px - half_rx)))
        rx1 = min(img_w, int(round(cx_px + half_rx)))
        ry0 = max(0, int(round(top_y - 36.0 * sy)))
        ry1 = min(img_h, int(round(top_y + min(22.0 * sy, 0.35 * bh_px))))
        if rx1 - rx0 < int(round(46.0 * sx)) or ry1 - ry0 < int(round(8.0 * sy)):
            continue

        snapped = snap_hp_bar_in_roi(
            frame_bgr[ry0:ry1, rx0:rx1],
            roi_x0=rx0,
            roi_y0=ry0,
            img_w=img_w,
            img_h=img_h,
            expected_cx_px=cx_px,
            char_bh_ref=bh_ref,
            min_score=min_score,
            full_img_bgr=frame_bgr,
        )
        if snapped is not None:
            if hbar_cid is not None:
                snapped["cls_id"] = int(hbar_cid)
            raw_candidates.append(snapped)

    # 2) Explicit `(x_norm, y_norm)` Seed Points (for targeted MCP / UI smoke-bar clicking)
    if seed_points:
        for pt in seed_points:
            if not isinstance(pt, (list, tuple)) or len(pt) < 2:
                continue
            px = float(pt[0]) * img_w if float(pt[0]) <= 1.5 else float(pt[0])
            py = float(pt[1]) * img_h if float(pt[1]) <= 1.5 else float(pt[1])
            rx0 = max(0, int(round(px - 64.0 * sx)))
            rx1 = min(img_w, int(round(px + 64.0 * sx)))
            ry0 = max(0, int(round(py - 20.0 * sy)))
            ry1 = min(img_h, int(round(py + 20.0 * sy)))
            snapped = snap_hp_bar_in_roi(
                frame_bgr[ry0:ry1, rx0:rx1],
                roi_x0=rx0,
                roi_y0=ry0,
                img_w=img_w,
                img_h=img_h,
                expected_cx_px=px,
                min_score=min_score,
                full_img_bgr=frame_bgr,
            )
            if snapped is not None:
                if hbar_cid is not None:
                    snapped["cls_id"] = int(hbar_cid)
                raw_candidates.append(snapped)

    # 3) Unanchored Full-Battlefield Scan (auto-enabled on 0-char smoke frames or when requested)
    do_unanchored = (len(char_boxes) == 0 and not seed_points) if scan_unanchored is None else bool(scan_unanchored)
    if do_unanchored:
        hsv_full = cv2.cvtColor(frame_bgr, cv2.COLOR_BGR2HSV)
        # Seed strictly from allied green HP fill outside static 2D HUD zones (avoids enemy armor & fire false seeds)
        seed_mask = (
            (hsv_full[:, :, 0] >= 30)
            & (hsv_full[:, :, 0] <= 84)
            & (hsv_full[:, :, 1] >= 155)
            & (hsv_full[:, :, 2] >= 88)
        ).astype(np.uint8)
        y_top_cut = int(round(108.0 * sy))
        y_bot_cut = int(round(655.0 * sy))
        seed_mask[:y_top_cut, :] = 0
        seed_mask[y_bot_cut:, :] = 0
        hud_x = int(round((615.0 if slot_count >= 5 else 755.0) * sx))
        hud_y = int(round(580.0 * sy))
        seed_mask[hud_y:, hud_x:] = 0

        # Bridge horizontal mid-bar badge cuts (`<= 14*sx` px) via 1D horizontal morphological close
        k_w = max(3, int(round(13.0 * sx)))
        closed = cv2.morphologyEx(seed_mask, cv2.MORPH_CLOSE, np.ones((1, k_w), dtype=np.uint8))
        num_cc, _lbl, stats, _ = cv2.connectedComponentsWithStats(closed)
        for ci in range(1, num_cc):
            cx0, cy0, cw, ch, area = (int(stats[ci, j]) for j in range(5))
            if cw < max(8, int(round(10.0 * sx))) or cw > int(round(82.0 * sx)):
                continue
            if ch > max(8, int(round(13.0 * sy))) or area < max(12, int(round(16.0 * sx * sy))):
                continue
            # Reject slices of tall green environmental objects: pixels 3..6 px above & below bar must not be green fill
            ya_chk0 = max(0, cy0 - int(round(6.0 * sy)))
            ya_chk1 = max(0, cy0 - int(round(2.0 * sy)))
            yb_chk0 = min(img_h, cy0 + ch + int(round(2.0 * sy)))
            yb_chk1 = min(img_h, cy0 + ch + int(round(6.0 * sy)))
            if ya_chk1 > ya_chk0 and float(seed_mask[ya_chk0:ya_chk1, cx0 : cx0 + cw].mean()) > 0.25:
                continue
            if yb_chk1 > yb_chk0 and float(seed_mask[yb_chk0:yb_chk1, cx0 : cx0 + cw].mean()) > 0.25:
                continue

            mid_x = cx0 + 0.5 * cw
            mid_y = cy0 + 0.5 * ch
            if _is_hud_zone_ref(mid_x * (1280.0 / float(img_w)), mid_y * (720.0 / float(img_h)), slot_count=slot_count):
                continue
            rx0 = max(0, int(round(cx0 - 12.0 * sx)))
            rx1 = min(img_w, int(round(cx0 + cw + 68.0 * sx)))
            ry0 = max(0, int(round(cy0 - 9.0 * sy)))
            ry1 = min(img_h, int(round(cy0 + ch + 9.0 * sy)))
            snapped = snap_hp_bar_in_roi(
                frame_bgr[ry0:ry1, rx0:rx1],
                roi_x0=rx0,
                roi_y0=ry0,
                img_w=img_w,
                img_h=img_h,
                min_score=max(min_score, 0.55),
                full_img_bgr=frame_bgr,
            )
            if snapped is not None:
                if hbar_cid is not None:
                    snapped["cls_id"] = int(hbar_cid)
                raw_candidates.append(snapped)

    return _dedup_hp_bars(raw_candidates, existing_hp_bars=existing_hp_bars, img_w=img_w, img_h=img_h)
