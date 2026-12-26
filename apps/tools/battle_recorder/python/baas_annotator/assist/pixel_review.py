"""Read-only, half-open pixel measurements, high-risk triage, and vernier edge-audit rendering."""

from __future__ import annotations

import math
from typing import Any, Mapping, Sequence

import cv2
import numpy as np

from ..calibration_metrics import box_xyxy

# Default high-risk review trigger thresholds (resolution-normalized to 1280x720).
DEFAULT_OPENING_FRAME_LIMIT = 15
DEFAULT_OVERLAP_IOU_THRESHOLD = 0.08
DEFAULT_EDGE_GAP_PX = 4.0
DEFAULT_UI_EDGE_MARGIN_PX = 6.0
DEFAULT_FLASH_MEAN_LUMA = 205.0
DEFAULT_FLASH_WHITE_RATIO = 0.28

_RULER_PAD_LEFT = 46
_RULER_PAD_RIGHT = 44
_RULER_PAD_TOP = 32
_RULER_PAD_BOTTOM = 30
_RULER_BG_BGR = (20, 22, 28)


def _bar_edges(
    frame: np.ndarray, box: list[int], evidence: dict[str, Any]
) -> tuple[list[int] | None, str]:
    """Require two rim peaks on the same slot and independent evidence at both endcaps."""
    x1, y1, x2, y2 = box
    h, w = frame.shape[:2]
    sx, sy = w / 1280, h / 720
    bw, bh = x2 - x1, y2 - y1
    if not (max(12, 34 * sx) <= bw <= 86 * sx and 3 <= bh <= 20 * sy and bw >= 3 * bh):
        return None, "bar_geometry"
    dx, dy = max(2, round(4 * sx)), max(2, round(4 * sy))
    left, top = max(0, x1 - dx - 1), max(0, y1 - dy)
    roi = frame[top : y2 + dy, left : x2 + dx + 1].astype(np.int16)
    lo, hi = roi.min(axis=2), roi.max(axis=2)
    # Use neutral brightness rather than a gradient maximum on a neighboring row.
    signal = np.where(hi - lo <= np.maximum(22, hi * 0.22), lo, 0)
    rows = signal[:, x1 - left + 1 : x2 - left - 1]
    threshold = max(70, round(float(np.percentile(rows, 70, axis=1).max()) * 0.68))
    coverage = (rows >= threshold).mean(axis=1)
    strong = np.flatnonzero(coverage >= 0.55)
    bands = np.split(strong, np.flatnonzero(np.diff(strong) > 1) + 1)
    # Wide neutral bands can be shields or bright backgrounds. Do not infer hidden edges.
    peaks = [
        int(band[np.argmax(rows[band].mean(axis=1))])
        for band in bands if 1 <= len(band) <= max(2, round(2 * sy))
    ]
    evidence["rim_rows"] = [top + i for i in peaks]
    pairs = [
        (a, b) for a in peaks for b in peaks
        if top + a < (y1 + y2) / 2 < top + b
        and abs(top + a - y1) <= dy and abs(top + b + 1 - y2) <= dy
        and max(4, round(4 * sy)) <= b - a + 1 <= round(12 * sy)
    ]
    if len(pairs) != 1:
        return None, "bar_ambiguous_rims" if pairs else "bar_missing_rims"
    a, b = pairs[0]
    evidence.update(top_support=round(float(coverage[a]), 3), bottom_support=round(float(coverage[b]), 3))

    # A sloped, antialiased endcap usually covers only part of its column.
    interior = signal[a + 1 : b]
    cap_support = (interior >= 0.75 * threshold).mean(axis=0)
    cap_signal = interior.mean(axis=0)

    def endcap(anchor: int, direction: int, name: str) -> int | None:
        indices = np.arange(max(1, anchor - dx), min(len(cap_signal) - 1, anchor + dx + 1))
        if not len(indices):
            return None
        outward = cap_signal[indices] - cap_signal[indices + direction]
        scores = cap_signal[indices] + 0.25 * outward - 3 * np.abs(indices - anchor)
        best = int(np.argmax(scores))
        col = int(indices[best])
        evidence[name + "_support"] = round(float(cap_support[col]), 3)
        if cap_support[col] < 0.3 or outward[best] < 12:
            return None
        return left + col

    xl = endcap(x1 - left, -1, "left")
    xr = endcap(x2 - 1 - left, 1, "right")
    if xl is None or xr is None:
        return None, "bar_missing_endcap"
    if not (34 * sx <= xr - xl + 1 <= 86 * sx and xr - xl + 1 >= 3 * (b - a + 1)):
        return None, "bar_geometry"
    return [xl, top + a, xr + 1, top + b + 1], "bar_paired_rims"


def _stable_contour(patch: np.ndarray, gap: int) -> list[int] | None:
    """Find a silhouette stable at two contrasts, including detached gear and halos."""
    height, width = patch.shape[:2]
    bw, bh = width - 2 * gap, height - 2 * gap
    blurred = cv2.GaussianBlur(patch, (3, 3), 0.85)
    candidates = []
    for low, high in ((74, 156), (105, 215)):
        edges = cv2.Canny(blurred, low, high, L2gradient=True)
        edges = cv2.morphologyEx(edges, cv2.MORPH_CLOSE, np.ones((3, 3), np.uint8))
        components = cv2.connectedComponentsWithStats(edges)[2][1:]
        parts = []
        large = 0
        for comp in components:
            x, y, cw, ch, count = map(int, comp)
            x2, y2 = x + cw, y + ch
            iw = min(x2, width - gap) - max(x, gap)
            ih = min(y2, height - gap) - max(y, gap)
            if iw <= 0 or ih <= 0 or count < max(6, min(bw, bh) * 0.18):
                continue
            if min(x, y, width - x2, height - y2) == 0:
                # A contour running off the crop through the subject may be a
                # neighboring student, occluder or effect. Do not trim it away.
                if iw * ih > 0.08 * bw * bh:
                    return None
                continue
            large += int(cw * ch > 0.30 * bw * bh and count > bw + bh)
            parts.append((x, y, x2, y2))
        if large != 1:
            return None
        left, top, right, bottom = zip(*parts)
        candidates.append([min(left), min(top), max(right), max(bottom)])
    if any(abs(x - y) > 2 for x, y in zip(*candidates)):
        return None
    return candidates[0]


def _body_edges(
    frame: np.ndarray, box: list[int], evidence: dict[str, Any]
) -> tuple[list[int] | None, str]:
    """Estimate only a clean, isolated silhouette. Identity always needs visual review."""
    x1, y1, x2, y2 = box
    h, w = frame.shape[:2]
    bw, bh = x2 - x1, y2 - y1
    if min(bw, bh) < 8 or not 0.3 <= bw / bh <= 1.5:
        return None, "body_geometry"
    gap = max(4, round(min(bw, bh) * 0.15))
    if min(x1, y1, w - x2, h - y2) < gap:
        return None, "body_clipped"
    # Even when the background is too complex to segment, report the fraction
    # of pixels with a visible contrast step across each submitted edge.
    sides = {
        "left": (frame[y1:y2, x1 - 1], frame[y1:y2, x1]),
        "right": (frame[y1:y2, x2 - 1], frame[y1:y2, x2]),
        "top": (frame[y1 - 1, x1:x2], frame[y1, x1:x2]),
        "bottom": (frame[y2 - 1, x1:x2], frame[y2, x1:x2]),
    }
    for name, (first, second) in sides.items():
        step = np.abs(first.astype(np.int16) - second).max(axis=1)
        evidence[name + "_support"] = round(float((step >= 26).mean()), 3)
    patch = frame[y1 - gap : y2 + gap, x1 - gap : x2 + gap]
    ring = np.concatenate((patch[0], patch[-1], patch[:, 0], patch[:, -1]))
    background = np.median(ring, axis=0)
    spread = float(np.percentile(np.abs(ring - background).max(axis=1), 90))
    evidence["background_spread"] = round(spread, 1)
    mask = (np.abs(patch - background).max(axis=2) > max(26, spread + 12)).astype(np.uint8)
    _, _, stats, _ = cv2.connectedComponentsWithStats(mask)
    components = stats[1:]
    components = components[components[:, cv2.CC_STAT_AREA] >= max(4, 0.006 * bw * bh)]
    evidence["components"] = len(components)
    if spread <= 55 and len(components) == 1:
        x, y, cw, ch, size = map(int, components[0])
        evidence["foreground_fraction"] = round(size / (bw * bh), 3)
        if size < 0.16 * bw * bh or min(x, y, patch.shape[1] - x - cw, patch.shape[0] - y - ch) <= 0:
            return None, "body_incomplete_contour"
        estimate = [x, y, x + cw, y + ch]
        reason = "body_isolated_contour"
    else:
        estimate = _stable_contour(patch, gap)
        if estimate is None:
            if spread > 55:
                return None, "body_busy_background"
            return None, "body_ambiguous_contour" if len(components) else "body_no_contour"
        reason = "body_stable_edges"
    estimate = [v + start - gap for v, start in zip(estimate, (x1, y1, x1, y1))]
    if any(abs(v - old) > max(2, 0.1 * span) for v, old, span in zip(estimate, box, (bw, bh, bw, bh))):
        return None, "body_incomplete_contour"
    return estimate, reason


def _png(image: np.ndarray) -> bytes:
    ok, data = cv2.imencode(".png", image)
    if not ok:
        raise ValueError("Pixel review image encoding failed.")
    return data.tobytes()


def _validate_frame_bgr(frame_bgr: np.ndarray) -> tuple[int, int]:
    if not isinstance(frame_bgr, np.ndarray) or frame_bgr.dtype != np.uint8 or (
        frame_bgr.ndim != 3 or frame_bgr.shape[2] != 3 or not frame_bgr.size
    ):
        raise ValueError("A decoded 8-bit BGR frame is required.")
    return int(frame_bgr.shape[0]), int(frame_bgr.shape[1])


def _coerce_box_xyxy(box: Mapping[str, Any], width: int, height: int) -> list[int]:
    """Parse either normalized `{cx, cy, w, h}` or native half-open `{box_xyxy}` / `{xyxy}`."""
    raw_xyxy = box.get("box_xyxy") if box.get("box_xyxy") is not None else box.get("xyxy")
    if raw_xyxy is not None:
        if not isinstance(raw_xyxy, (list, tuple)) or len(raw_xyxy) != 4:
            raise ValueError("box_xyxy must be a 4-element [x1, y1, x2, y2] sequence.")
        vals: list[float] = []
        for v in raw_xyxy:
            if type(v) not in (int, float) or not math.isfinite(float(v)):
                raise ValueError("box_xyxy coordinates must be finite numbers.")
            vals.append(float(v))
        x1 = int(np.clip(round(min(vals[0], vals[2])), 0, width))
        y1 = int(np.clip(round(min(vals[1], vals[3])), 0, height))
        x2 = int(np.clip(round(max(vals[0], vals[2])), 0, width))
        y2 = int(np.clip(round(max(vals[1], vals[3])), 0, height))
        if x2 <= x1 or y2 <= y1:
            raise ValueError("Degenerate box_xyxy bounds.")
        return [x1, y1, x2, y2]
    return box_xyxy(box, width, height)


def _rect_iou(a: Sequence[int], b: Sequence[int]) -> float:
    ix1, iy1 = max(a[0], b[0]), max(a[1], b[1])
    ix2, iy2 = min(a[2], b[2]), min(a[3], b[3])
    iw, ih = max(0, ix2 - ix1), max(0, iy2 - iy1)
    inter = iw * ih
    if inter <= 0:
        return 0.0
    area_a = max(1, (a[2] - a[0]) * (a[3] - a[1]))
    area_b = max(1, (b[2] - b[0]) * (b[3] - b[1]))
    return float(inter) / float(area_a + area_b - inter)


def _rect_edge_gap(a: Sequence[int], b: Sequence[int], *, sx: float = 1.0, sy: float = 1.0) -> float:
    """Nearest edge distance between two half-open rects, normalized to 1280x720 pixels."""
    dx = max(0.0, float(max(a[0] - b[2], b[0] - a[2]))) / max(sx, 1e-6)
    dy = max(0.0, float(max(a[1] - b[3], b[1] - a[3]))) / max(sy, 1e-6)
    return float(math.hypot(dx, dy))


def _bubble_near_box_edges(
    target: Sequence[int],
    bubble: Sequence[int],
    *,
    margin_px: float = DEFAULT_UI_EDGE_MARGIN_PX,
    sx: float = 1.0,
    sy: float = 1.0,
) -> tuple[float, list[str]]:
    """Return minimum 720p-normalized distance from `bubble` to any of `target`'s 4 edges."""
    tx1, ty1, tx2, ty2 = target
    bx1, by1, bx2, by2 = bubble
    edge_dists: dict[str, float] = {}

    # Left & right vertical edges
    vy = max(0.0, float(max(ty1 - by2, by1 - ty2))) / max(sy, 1e-6)
    for name, ex in (("left", tx1), ("right", tx2)):
        hx = 0.0 if bx1 <= ex <= bx2 else min(abs(ex - bx1), abs(ex - bx2)) / max(sx, 1e-6)
        edge_dists[name] = float(math.hypot(hx, vy))

    # Top & bottom horizontal edges
    hx_span = max(0.0, float(max(tx1 - bx2, bx1 - tx2))) / max(sx, 1e-6)
    for name, ey in (("top", ty1), ("bottom", ty2)):
        vy_e = 0.0 if by1 <= ey <= by2 else min(abs(ey - by1), abs(ey - by2)) / max(sy, 1e-6)
        edge_dists[name] = float(math.hypot(hx_span, vy_e))

    min_dist = min(edge_dists.values())
    near_edges = [edge for edge, d in edge_dists.items() if d <= margin_px]
    return min_dist, near_edges


def enhance_crop_clahe(
    crop_bgr: np.ndarray,
    *,
    clip_limit: float = 3.6,
    tile_grid_size: tuple[int, int] = (4, 4),
    chroma_boost: float = 1.18,
) -> np.ndarray:
    """Apply LAB-space CLAHE + mild chroma boost to surface faint halos, gun barrels, and shoes."""
    _validate_frame_bgr(crop_bgr)
    lab = cv2.cvtColor(crop_bgr, cv2.COLOR_BGR2LAB)
    l_chan, a_chan, b_chan = cv2.split(lab)
    clahe = cv2.createCLAHE(clipLimit=float(clip_limit), tileGridSize=tile_grid_size)
    l_enh = clahe.apply(l_chan)
    if chroma_boost != 1.0:
        a_enh = np.clip(128.0 + (a_chan.astype(np.float32) - 128.0) * float(chroma_boost), 0, 255).astype(np.uint8)
        b_enh = np.clip(128.0 + (b_chan.astype(np.float32) - 128.0) * float(chroma_boost), 0, 255).astype(np.uint8)
    else:
        a_enh, b_enh = a_chan, b_chan
    merged = cv2.merge((l_enh, a_enh, b_enh))
    return cv2.cvtColor(merged, cv2.COLOR_LAB2BGR)


def detect_ui_distractions(
    frame_bgr: np.ndarray,
    *,
    roi_xyxy: Sequence[int] | None = None,
    roi_margin_px: int = 8,
) -> list[dict[str, Any]]:
    """Detect combat mood/smiley speech bubbles and opaque white reload/UI bubbles on a frame."""
    h, w = _validate_frame_bgr(frame_bgr)
    sx, sy = w / 1280.0, h / 720.0
    hsv = cv2.cvtColor(frame_bgr, cv2.COLOR_BGR2HSV)
    H, S, V = hsv[:, :, 0], hsv[:, :, 1], hsv[:, :, 2]

    # Exclude static 2D combat HUD regions (bottom-right skill cards, pause button, top-left speaker icon).
    arena = np.ones((h, w), dtype=bool)
    arena[int(round(545 * sy)) :, int(round(605 * sx)) :] = False
    arena[: int(round(82 * sy)), int(round(1185 * sx)) :] = False
    arena[: int(round(110 * sy)), : int(round(135 * sx))] = False

    white = (S <= 30) & (V >= 230)
    detections: list[dict[str, Any]] = []

    # 1) Combat mood/smiley bubbles: circular saturated green/yellow/red face surrounded by white shell.
    color_masks = {
        "green_smile": arena & (S >= 65) & (V >= 135) & (H >= 36) & (H <= 86),
        "yellow_mood": arena & (S >= 70) & (V >= 150) & (H >= 16) & (H <= 36),
        "red_mood": arena & (S >= 65) & (V >= 135) & ((H <= 15) | (H >= 162)),
    }
    ring_px = max(2, round(6 * sx))
    inner_px = max(1, round(2 * sx))
    k_outer = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (2 * ring_px + 1, 2 * ring_px + 1))
    k_inner = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (2 * inner_px + 1, 2 * inner_px + 1))
    k_close = np.ones((max(3, round(5 * sx)) | 1, max(3, round(5 * sy)) | 1), np.uint8)

    for kind, mask in color_masks.items():
        if not np.any(mask):
            continue
        closed = cv2.morphologyEx(mask.astype(np.uint8), cv2.MORPH_CLOSE, k_close)
        n_cc, lbl, stats, _ = cv2.connectedComponentsWithStats(closed)
        for i in range(1, n_cc):
            x, y, cw, ch, area = map(int, stats[i])
            nw, nh = cw / sx, ch / sy
            if not (14.0 <= nw <= 46.0 and 14.0 <= nh <= 46.0):
                continue
            aspect = nw / max(nh, 1e-3)
            if not (0.72 <= aspect <= 1.38):
                continue
            if area / float(max(1, cw * ch)) < 0.52:
                continue
            pad = ring_px + 3
            rx1, ry1 = max(0, x - pad), max(0, y - pad)
            rx2, ry2 = min(w, x + cw + pad), min(h, y + ch + pad)
            comp = (lbl[ry1:ry2, rx1:rx2] == i).astype(np.uint8)
            ring = (cv2.dilate(comp, k_outer) > 0) & (cv2.dilate(comp, k_inner) == 0)
            if int(ring.sum()) < 20:
                continue
            white_ratio = float(white[ry1:ry2, rx1:rx2][ring].mean())
            if white_ratio >= 0.55:
                ex = max(3, round(8 * sx))
                ey = max(3, round(7 * sy))
                xyxy = [max(0, x - ex), max(0, y - ey), min(w, x + cw + ex), min(h, y + ch + ey)]
                detections.append(
                    {
                        "kind": kind,
                        "xyxy": xyxy,
                        "white_ring_ratio": round(white_ratio, 3),
                    }
                )

    # 2) Opaque dark-outlined white reload / speech bubbles enclosing a compact non-white icon hole.
    white_arena = (arena & (S <= 28) & (V >= 235)).astype(np.uint8)
    if np.any(white_arena):
        white_closed = cv2.morphologyEx(white_arena, cv2.MORPH_CLOSE, np.ones((3, 3), np.uint8))
        contours, hier = cv2.findContours(white_closed, cv2.RETR_CCOMP, cv2.CHAIN_APPROX_SIMPLE)
        if hier is not None:
            hier0 = hier[0]
            k_rim = np.ones((5, 5), np.uint8)
            for idx, cnt in enumerate(contours):
                child = int(hier0[idx][2])
                if child < 0:
                    continue
                x, y, cw, ch = cv2.boundingRect(cnt)
                nw, nh = cw / sx, ch / sy
                if not (22.0 <= nw <= 72.0 and 20.0 <= nh <= 66.0):
                    continue
                if not (0.72 <= nw / max(nh, 1e-3) <= 1.55):
                    continue
                outer_area = float(cv2.contourArea(cnt))
                if outer_area < 280.0 * sx * sy:
                    continue
                hole_mask = np.zeros((ch, cw), dtype=np.uint8)
                c_idx = child
                while c_idx >= 0:
                    cv2.drawContours(hole_mask, contours, c_idx, 255, -1, offset=(-x, -y))
                    c_idx = int(hier0[c_idx][0])
                hole_ratio = float((hole_mask > 0).sum()) / max(outer_area, 1.0)
                if not (0.15 <= hole_ratio <= 0.68):
                    continue
                # Verify crisp dark UI outline around the outer white contour so white clothes do not match.
                pad = 4
                rx1, ry1 = max(0, x - pad), max(0, y - pad)
                rx2, ry2 = min(w, x + cw + pad), min(h, y + ch + pad)
                blob = np.zeros((ry2 - ry1, rx2 - rx1), dtype=np.uint8)
                cv2.drawContours(blob, contours, idx, 255, -1, offset=(-rx1, -ry1))
                rim = (cv2.dilate(blob, k_rim) > 0) & (blob == 0)
                if int(rim.sum()) < 24:
                    continue
                rim_v = V[ry1:ry2, rx1:rx2][rim]
                dark_border_ratio = float((rim_v <= 115).mean())
                if dark_border_ratio < 0.42:
                    continue
                cand_xyxy = [x, y, x + cw, y + ch]
                if any(_rect_iou(cand_xyxy, existing["xyxy"]) >= 0.30 for existing in detections):
                    continue
                detections.append(
                    {
                        "kind": "reload_or_ui_bubble",
                        "xyxy": cand_xyxy,
                        "white_ring_ratio": round(1.0 - hole_ratio, 3),
                        "dark_border_ratio": round(dark_border_ratio, 3),
                    }
                )

    detections.sort(key=lambda d: (d["xyxy"][1], d["xyxy"][0], d["kind"]))
    if roi_xyxy is not None:
        rx1, ry1, rx2, ry2 = map(int, roi_xyxy)
        m = int(max(0, roi_margin_px))
        detections = [
            d for d in detections
            if not (
                d["xyxy"][2] < rx1 - m
                or d["xyxy"][0] > rx2 + m
                or d["xyxy"][3] < ry1 - m
                or d["xyxy"][1] > ry2 + m
            )
        ]
    return detections


def detect_high_risk_review_targets(
    frame_bgr: np.ndarray,
    boxes: Sequence[Mapping[str, Any]],
    *,
    frame_idx: int | None = None,
    opening_frame_limit: int = DEFAULT_OPENING_FRAME_LIMIT,
    overlap_iou_threshold: float = DEFAULT_OVERLAP_IOU_THRESHOLD,
    edge_gap_px: float = DEFAULT_EDGE_GAP_PX,
    ui_edge_margin_px: float = DEFAULT_UI_EDGE_MARGIN_PX,
    flash_mean_luma: float = DEFAULT_FLASH_MEAN_LUMA,
    flash_white_ratio: float = DEFAULT_FLASH_WHITE_RATIO,
    baseline_luma: float | None = None,
) -> dict[str, Any]:
    """Deterministically detect high-risk frames and targets requiring 3-panel edge audit.

    Triggers:
    - `OVERLAP_CROWDED`: any two non-HP-bar character boxes with `IoU > 0.08` or nearest-edge gap `< 4 px`.
    - `UI_BUBBLE_NEAR_EDGE`: combat mood/smiley or opaque UI bubble within `6 px` of a target box edge.
    - `OPENING_OR_FLASH_FRAME`: opening frame (`frame_idx < 15`) or globally overexposed strong-flash frame.
    """
    h, w = _validate_frame_bgr(frame_bgr)
    sx, sy = w / 1280.0, h / 720.0

    # 1) Frame-level opening / strong flash metrics
    gray = cv2.cvtColor(frame_bgr, cv2.COLOR_BGR2GRAY)
    mean_luma = float(gray.mean())
    white_ratio = float((gray >= 242).mean())
    v_chan = frame_bgr.max(axis=2)
    mean_v = float(v_chan.mean())
    bright_v_ratio = float((v_chan >= 240).mean())

    is_opening = frame_idx is not None and int(frame_idx) < int(opening_frame_limit)
    flash_reasons: list[str] = []
    if is_opening:
        flash_reasons.append("opening_frame")
    if mean_luma >= float(flash_mean_luma):
        flash_reasons.append("high_mean_luma")
    if white_ratio >= float(flash_white_ratio):
        flash_reasons.append("high_white_ratio")
    if mean_v >= 202.0 and bright_v_ratio >= 0.35:
        flash_reasons.append("bright_skill_flash")
    if baseline_luma is not None and mean_luma >= 180.0 and (mean_luma - float(baseline_luma)) >= 45.0:
        flash_reasons.append("luma_spike_vs_baseline")
    is_flash = any(r != "opening_frame" for r in flash_reasons)

    frame_triggers: list[str] = []
    if is_opening or is_flash:
        frame_triggers.append("OPENING_OR_FLASH_FRAME")

    # 2) Detect arena UI mood/reload bubbles once per frame
    ui_bubbles = detect_ui_distractions(frame_bgr)

    # 3) Normalize input boxes
    parsed: list[dict[str, Any]] = []
    for idx, raw in enumerate(boxes):
        name = str(raw.get("cls_name") or raw.get("class_name") or f"class_{raw.get('cls_id', idx)}")
        xyxy = _coerce_box_xyxy(raw, w, h)
        parsed.append(
            {
                "box_idx": idx,
                "cls_name": name,
                "xyxy": xyxy,
                "is_hp_bar": name == "stu_h_bar",
            }
        )

    # 4) Pairwise non-HP-bar character overlap & crowded edge spacing
    crowded_by_idx: dict[int, list[dict[str, Any]]] = {i: [] for i in range(len(parsed))}
    overlap_pairs: list[dict[str, Any]] = []
    char_indices = [i for i, p in enumerate(parsed) if not p["is_hp_bar"]]
    for pos, ia in enumerate(char_indices):
        pa = parsed[ia]
        for ib in char_indices[pos + 1 :]:
            pb = parsed[ib]
            iou = _rect_iou(pa["xyxy"], pb["xyxy"])
            gap = _rect_edge_gap(pa["xyxy"], pb["xyxy"], sx=sx, sy=sy)
            if iou > float(overlap_iou_threshold) or gap < float(edge_gap_px):
                pair_info = {
                    "idx_a": ia,
                    "cls_a": pa["cls_name"],
                    "idx_b": ib,
                    "cls_b": pb["cls_name"],
                    "iou": round(iou, 4),
                    "edge_gap_px": round(gap, 2),
                }
                overlap_pairs.append(pair_info)
                crowded_by_idx[ia].append(
                    {"neighbor_idx": ib, "cls_name": pb["cls_name"], "iou": round(iou, 4), "edge_gap_px": round(gap, 2)}
                )
                crowded_by_idx[ib].append(
                    {"neighbor_idx": ia, "cls_name": pa["cls_name"], "iou": round(iou, 4), "edge_gap_px": round(gap, 2)}
                )

    # 5) Assemble per-target trigger report
    targets: list[dict[str, Any]] = []
    triggered_rules: set[str] = set(frame_triggers)
    high_risk_indices: list[int] = []

    for item in parsed:
        i = item["box_idx"]
        triggers: list[str] = []
        nearby_bubbles: list[dict[str, Any]] = []
        if crowded_by_idx[i]:
            triggers.append("OVERLAP_CROWDED")
        for b in ui_bubbles:
            dist_px, near_edges = _bubble_near_box_edges(
                item["xyxy"], b["xyxy"], margin_px=float(ui_edge_margin_px), sx=sx, sy=sy
            )
            if near_edges:
                nearby_bubbles.append(
                    {
                        "kind": b["kind"],
                        "xyxy": b["xyxy"],
                        "edge_distance_px": round(dist_px, 2),
                        "near_edges": near_edges,
                        "white_ring_ratio": b["white_ring_ratio"],
                    }
                )
        if nearby_bubbles:
            triggers.append("UI_BUBBLE_NEAR_EDGE")
        if frame_triggers:
            triggers.extend(frame_triggers)

        triggered_rules.update(triggers)
        if triggers:
            high_risk_indices.append(i)
        targets.append(
            {
                "box_idx": i,
                "cls_name": item["cls_name"],
                "xyxy": item["xyxy"],
                "is_hp_bar": item["is_hp_bar"],
                "triggers": triggers,
                "requires_triplet_audit": bool(triggers),
                "evidence": {
                    "crowded_neighbors": crowded_by_idx[i],
                    "nearby_ui_bubbles": nearby_bubbles,
                    "frame_reasons": list(flash_reasons),
                },
            }
        )

    return {
        "frame_idx": int(frame_idx) if frame_idx is not None else None,
        "is_high_risk": bool(frame_triggers or high_risk_indices),
        "frame_triggers": frame_triggers,
        "frame_metrics": {
            "mean_luma": round(mean_luma, 2),
            "white_pixel_ratio": round(white_ratio, 4),
            "mean_v": round(mean_v, 2),
            "bright_v_ratio": round(bright_v_ratio, 4),
            "is_opening_frame": is_opening,
            "is_flash_frame": is_flash,
            "flash_reasons": flash_reasons,
            "ui_bubbles_detected": len(ui_bubbles),
        },
        "ui_bubbles": ui_bubbles,
        "overlap_pairs": overlap_pairs,
        "targets": targets,
        "high_risk_box_indices": high_risk_indices,
        "triggered_rules": sorted(triggered_rules),
    }


def _shorten_label(name: str, max_len: int = 14) -> str:
    short = name.replace("(New Year)", "(NY)").replace("(Swimsuit)", "(Sw)").replace("(Pop Idol)", "(Idol)")
    short = short.replace("(Dress)", "(Dr)").replace("(Track)", "(Tr)").replace("(Armed)", "(Arm)")
    if len(short) <= max_len:
        return short
    return short[: max_len - 1] + "."


def _draw_dashed_segment(
    canvas: np.ndarray,
    p1: tuple[int, int],
    p2: tuple[int, int],
    color: tuple[int, int, int],
    *,
    dash_px: int = 6,
    gap_px: int = 4,
    thickness: int = 1,
    halo_color: tuple[int, int, int] | None = None,
    alpha: float = 1.0,
) -> None:
    """Draw a crisp axis-aligned dashed segment clipped within canvas bounds."""
    h, w = canvas.shape[:2]
    x1, y1 = p1
    x2, y2 = p2
    step = max(2, dash_px + gap_px)
    target = canvas.copy() if alpha < 1.0 else canvas
    if y1 == y2:
        if not (0 <= y1 < h):
            return
        xa, xb = max(0, min(x1, x2)), min(w - 1, max(x1, x2))
        if xb < xa:
            return
        for x in range(xa, xb + 1, step):
            xe = min(x + dash_px - 1, xb)
            if halo_color is not None and y1 + 1 < h:
                cv2.line(target, (x, y1 + 1), (xe, y1 + 1), halo_color, 1)
            cv2.line(target, (x, y1), (xe, y1), color, thickness)
        if alpha < 1.0:
            y_lo, y_hi = max(0, y1 - thickness), min(h, y1 + thickness + 2)
            cv2.addWeighted(target[y_lo:y_hi, xa : xb + 1], alpha, canvas[y_lo:y_hi, xa : xb + 1], 1.0 - alpha, 0.0,
                            dst=canvas[y_lo:y_hi, xa : xb + 1])
    elif x1 == x2:
        if not (0 <= x1 < w):
            return
        ya, yb = max(0, min(y1, y2)), min(h - 1, max(y1, y2))
        if yb < ya:
            return
        for y in range(ya, yb + 1, step):
            ye = min(y + dash_px - 1, yb)
            if halo_color is not None and x1 + 1 < w:
                cv2.line(target, (x1 + 1, y), (x1 + 1, ye), halo_color, 1)
            cv2.line(target, (x1, y), (x1, ye), color, thickness)
        if alpha < 1.0:
            x_lo, x_hi = max(0, x1 - thickness), min(w, x1 + thickness + 2)
            cv2.addWeighted(target[ya : yb + 1, x_lo:x_hi], alpha, canvas[ya : yb + 1, x_lo:x_hi], 1.0 - alpha, 0.0,
                            dst=canvas[ya : yb + 1, x_lo:x_hi])


def _draw_clipped_dashed_rect(
    canvas: np.ndarray,
    rect_xyxy: Sequence[int],
    roi_xyxy: Sequence[int],
    zoom: int,
    color: tuple[int, int, int],
    *,
    dash_px: int = 6,
    gap_px: int = 5,
    thickness: int = 1,
    halo_color: tuple[int, int, int] | None = None,
    alpha: float = 1.0,
) -> tuple[int, int, int, int] | None:
    """Draw only the true edges of `rect_xyxy` that fall inside `roi_xyxy`."""
    rx1, ry1, rx2, ry2 = rect_xyxy
    left, top, right, bottom = roi_xyxy
    if rx2 <= left or rx1 >= right or ry2 <= top or ry1 >= bottom:
        return None
    h, w = canvas.shape[:2]
    xa = max(0, (max(rx1, left) - left) * zoom)
    ya = max(0, (max(ry1, top) - top) * zoom)
    xb = min(w - 1, (min(rx2, right) - left) * zoom - 1)
    yb = min(h - 1, (min(ry2, bottom) - top) * zoom - 1)
    if xb <= xa or yb <= ya:
        return None
    if ry1 >= top:
        _draw_dashed_segment(canvas, (xa, ya), (xb, ya), color, dash_px=dash_px, gap_px=gap_px,
                             thickness=thickness, halo_color=halo_color, alpha=alpha)
    if ry2 <= bottom:
        _draw_dashed_segment(canvas, (xa, yb), (xb, yb), color, dash_px=dash_px, gap_px=gap_px,
                             thickness=thickness, halo_color=halo_color, alpha=alpha)
    if rx1 >= left:
        _draw_dashed_segment(canvas, (xa, ya), (xa, yb), color, dash_px=dash_px, gap_px=gap_px,
                             thickness=thickness, halo_color=halo_color, alpha=alpha)
    if rx2 <= right:
        _draw_dashed_segment(canvas, (xb, ya), (xb, yb), color, dash_px=dash_px, gap_px=gap_px,
                             thickness=thickness, halo_color=halo_color, alpha=alpha)
    return xa, ya, xb, yb


def _draw_pill(
    canvas: np.ndarray,
    text: str,
    x: int,
    y: int,
    fg: tuple[int, int, int],
    bg: tuple[int, int, int],
    border: tuple[int, int, int],
    *,
    font_scale: float = 0.36,
    alpha: float = 0.78,
) -> None:
    """Draw a compact translucent label chip clamped inside `canvas`."""
    h, w = canvas.shape[:2]
    (tw, th), baseline = cv2.getTextSize(text, cv2.FONT_HERSHEY_SIMPLEX, font_scale, 1)
    pw, ph = tw + 8, th + baseline + 6
    x1 = int(np.clip(x, 2, max(2, w - pw - 2)))
    y1 = int(np.clip(y, 2, max(2, h - ph - 2)))
    x2, y2 = min(w - 1, x1 + pw), min(h - 1, y1 + ph)
    if x2 <= x1 + 2 or y2 <= y1 + 2:
        return
    roi = canvas[y1:y2, x1:x2]
    bg_patch = np.full_like(roi, bg, dtype=np.uint8)
    cv2.addWeighted(bg_patch, float(alpha), roi, 1.0 - float(alpha), 0.0, dst=roi)
    cv2.rectangle(canvas, (x1, y1), (x2 - 1, y2 - 1), border, 1)
    cv2.putText(canvas, text, (x1 + 4, y2 - baseline - 3), cv2.FONT_HERSHEY_SIMPLEX,
                font_scale, fg, 1, cv2.LINE_AA)


def _draw_exterior_vernier_ruler(
    zoomed_bgr: np.ndarray,
    roi_xyxy: Sequence[int],
    zoom: int,
    *,
    target_xyxy: Sequence[int] | None = None,
    show_target_callouts: bool = True,
    draw_ticks: bool = True,
    pad_left: int = _RULER_PAD_LEFT,
    pad_right: int = _RULER_PAD_RIGHT,
    pad_top: int = _RULER_PAD_TOP,
    pad_bottom: int = _RULER_PAD_BOTTOM,
) -> np.ndarray:
    """Mount `zoomed_bgr` inside an exterior vernier ruler (1px/5px/10px ticks, 0 interior pixels covered)."""
    zh, zw = zoomed_bgr.shape[:2]
    left, top, right, bottom = map(int, roi_xyxy)
    cw = zw + pad_left + pad_right
    ch = zh + pad_top + pad_bottom
    canvas = np.full((ch, cw, 3), _RULER_BG_BGR, dtype=np.uint8)
    canvas[pad_top : pad_top + zh, pad_left : pad_left + zw] = zoomed_bgr

    # 1px crisp frame immediately outside the ROI (never overwrites interior ROI pixels)
    cv2.rectangle(canvas, (pad_left - 1, pad_top - 1), (pad_left + zw, pad_top + zh), (112, 122, 138), 1)
    if not draw_ticks:
        return canvas

    major_col = (236, 240, 248)
    mid_col = (168, 178, 194)
    fine_col = (94, 102, 118)
    min_x_label_gap = 28
    min_y_label_gap = 14

    # Horizontal top & bottom vernier ticks (exact native half-open boundary x)
    last_lbl_x = -999
    for x in range(left, right + 1):
        px = pad_left + (x - left) * zoom
        if px >= cw:
            continue
        if x % 10 == 0:
            cv2.line(canvas, (px, pad_top - 1), (px, pad_top - 11), major_col, 1)
            cv2.line(canvas, (px, pad_top + zh), (px, pad_top + zh + 10), major_col, 1)
            if px - last_lbl_x >= min_x_label_gap:
                lbl = str(x)
                (tw, _), _ = cv2.getTextSize(lbl, cv2.FONT_HERSHEY_SIMPLEX, 0.34, 1)
                tx = int(np.clip(px - tw // 2, 2, cw - tw - 2))
                cv2.putText(canvas, lbl, (tx, pad_top - 14), cv2.FONT_HERSHEY_SIMPLEX,
                            0.34, major_col, 1, cv2.LINE_AA)
                last_lbl_x = px
        elif x % 5 == 0:
            cv2.line(canvas, (px, pad_top - 1), (px, pad_top - 8), mid_col, 1)
            cv2.line(canvas, (px, pad_top + zh), (px, pad_top + zh + 7), mid_col, 1)
        elif zoom >= 2:
            cv2.line(canvas, (px, pad_top - 1), (px, pad_top - 4), fine_col, 1)
            cv2.line(canvas, (px, pad_top + zh), (px, pad_top + zh + 4), fine_col, 1)

    # Vertical left & right vernier ticks (exact native half-open boundary y)
    last_lbl_y = -999
    for y in range(top, bottom + 1):
        py = pad_top + (y - top) * zoom
        if py >= ch:
            continue
        if y % 10 == 0:
            cv2.line(canvas, (pad_left - 1, py), (pad_left - 11, py), major_col, 1)
            cv2.line(canvas, (pad_left + zw, py), (pad_left + zw + 10, py), major_col, 1)
            if py - last_lbl_y >= min_y_label_gap:
                lbl = str(y)
                (tw, th), _ = cv2.getTextSize(lbl, cv2.FONT_HERSHEY_SIMPLEX, 0.34, 1)
                ty = int(np.clip(py + th // 2, th + 2, ch - 3))
                cv2.putText(canvas, lbl, (max(2, pad_left - 13 - tw), ty), cv2.FONT_HERSHEY_SIMPLEX,
                            0.34, major_col, 1, cv2.LINE_AA)
                last_lbl_y = py
        elif y % 5 == 0:
            cv2.line(canvas, (pad_left - 1, py), (pad_left - 8, py), mid_col, 1)
            cv2.line(canvas, (pad_left + zw, py), (pad_left + zw + 7, py), mid_col, 1)
        elif zoom >= 2:
            cv2.line(canvas, (pad_left - 1, py), (pad_left - 4, py), fine_col, 1)
            cv2.line(canvas, (pad_left + zw, py), (pad_left + zw + 4, py), fine_col, 1)

    # Target exact half-open coordinate callout markers strictly in the exterior bottom & right strips
    if target_xyxy is not None and show_target_callouts:
        tx1, ty1, tx2, ty2 = map(int, target_xyxy)
        accent = (255, 200, 45)  # vivid cyan-blue in BGR
        for tag, x_val in ((f"L{tx1}", tx1), (f"R{tx2}", tx2)):
            if left <= x_val <= right:
                px = pad_left + (x_val - left) * zoom
                cv2.line(canvas, (px, pad_top + zh), (px, pad_top + zh + 13), accent, 2)
                tri = np.array([[px, pad_top + zh], [px - 3, pad_top + zh + 5], [px + 3, pad_top + zh + 5]], np.int32)
                cv2.fillConvexPoly(canvas, tri, accent)
                (tw, _), _ = cv2.getTextSize(tag, cv2.FONT_HERSHEY_SIMPLEX, 0.34, 1)
                lx = int(np.clip(px - tw // 2, 2, cw - tw - 2))
                cv2.putText(canvas, tag, (lx, ch - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.34, accent, 1, cv2.LINE_AA)
        for tag, y_val in ((f"T{ty1}", ty1), (f"B{ty2}", ty2)):
            if top <= y_val <= bottom:
                py = pad_top + (y_val - top) * zoom
                cv2.line(canvas, (pad_left + zw, py), (pad_left + zw + 11, py), accent, 2)
                tri = np.array([[pad_left + zw, py], [pad_left + zw + 5, py - 3], [pad_left + zw + 5, py + 3]], np.int32)
                cv2.fillConvexPoly(canvas, tri, accent)
                cv2.putText(canvas, tag, (pad_left + zw + 12, int(np.clip(py + 4, 12, ch - 4))),
                            cv2.FONT_HERSHEY_SIMPLEX, 0.33, accent, 1, cv2.LINE_AA)

    return canvas


def _render_overlay_crop(
    zoomed_raw: np.ndarray,
    roi_xyxy: Sequence[int],
    zoom: int,
    *,
    original_xyxy: Sequence[int],
    estimated_xyxy: Sequence[int] | None = None,
    reference_xyxy: Sequence[int] | None = None,
    neighbor_items: Sequence[tuple[str, list[int]]] = (),
    ui_alerts: Sequence[Mapping[str, Any]] = (),
    enhanced_target_halo: bool = False,
) -> np.ndarray:
    """Render overlay panel: isolated pale-gray dashed neighbors, UI alerts, and highlighted single target."""
    image = zoomed_raw.copy()
    left, top, right, bottom = map(int, roi_xyxy)
    h, w = image.shape[:2]

    # 1) Isolated neighbor boxes in soft translucent pale-gray dashed lines + muted short tags
    nbr_color = (212, 218, 226)
    nbr_halo = (42, 46, 54)
    ox1, oy1, ox2, oy2 = original_xyxy
    tcx = ((ox1 + ox2) * 0.5 - left) * zoom
    tcy = ((oy1 + oy2) * 0.5 - top) * zoom
    for nbr_name, nbr_rect in neighbor_items:
        clipped = _draw_clipped_dashed_rect(
            image, nbr_rect, roi_xyxy, zoom, nbr_color,
            dash_px=max(5, zoom + 2), gap_px=max(5, zoom + 2), thickness=1, halo_color=nbr_halo, alpha=0.68,
        )
        if clipped is not None:
            nxa, nya, nxb, nyb = clipped
            if (nxb - nxa) < 28 or (nyb - nya) < 16:
                continue
            # Place muted neighbor pill on the corner farthest from the inspected target center
            corners = [(nxa + 2, nya + 2), (nxb - 82, nya + 2), (nxa + 2, nyb - 18), (nxb - 82, nyb - 18)]
            best_x, best_y = max(corners, key=lambda pt: (pt[0] - tcx) ** 2 + (pt[1] - tcy) ** 2)
            tag = "HP" if nbr_name == "stu_h_bar" else _shorten_label(nbr_name, 13)
            _draw_pill(image, f"NBR:{tag}", best_x, best_y, (212, 218, 226), (28, 32, 40), (140, 148, 160),
                       font_scale=0.33, alpha=0.66)

    # 2) Auxiliary UI distraction alert layer (amber-gold dotted outline, NEVER drawn on raw crop)
    ui_color = (30, 195, 255)
    ui_halo = (26, 24, 18)
    kind_tags = {
        "green_smile": "UI:MOOD(G)",
        "yellow_mood": "UI:MOOD(Y)",
        "red_mood": "UI:MOOD(R)",
        "reload_or_ui_bubble": "UI:BUBBLE",
    }
    for alert in ui_alerts:
        axyxy = alert["xyxy"]
        clipped = _draw_clipped_dashed_rect(
            image, axyxy, roi_xyxy, zoom, ui_color,
            dash_px=max(3, zoom), gap_px=max(3, zoom), thickness=1, halo_color=ui_halo, alpha=0.88,
        )
        if clipped is not None:
            uxa, uya, uxb, uyb = clipped
            tag = kind_tags.get(str(alert.get("kind")), "UI:ALERT")
            pill_y = uya - 17 if uya >= 20 else min(h - 18, uyb + 3)
            _draw_pill(image, tag, uxa, pill_y, (70, 225, 255), (32, 26, 14), ui_color, font_scale=0.33, alpha=0.78)

    # 3) Foreground single inspected target, optional estimate, and optional reference
    layers = [original_xyxy, estimated_xyxy, reference_xyxy]
    colors = ((255, 147, 34), (31, 167, 255), (227, 83, 186))
    dashes = (0, 7, 2)
    for idx, (rect, color, dash) in enumerate(zip(layers, colors, dashes)):
        if rect is None:
            continue
        x1, y1, x2, y2 = rect
        xa, ya = (x1 - left) * zoom, (y1 - top) * zoom
        xb, yb = (x2 - left) * zoom - 1, (y2 - top) * zoom - 1
        if not dash:
            if enhanced_target_halo and zoom >= 3:
                # Outward-biased vivid cyan-blue double rim + 1px dark contrast halo strictly OUTSIDE
                # so the single inspected target dominates visually without covering interior edge pixels.
                cv2.rectangle(image, (max(0, xa - 2), max(0, ya - 2)),
                              (min(w - 1, xb + 2), min(h - 1, yb + 2)), (14, 16, 22), 1)
                cv2.rectangle(image, (max(0, xa - 1), max(0, ya - 1)),
                              (min(w - 1, xb + 1), min(h - 1, yb + 1)), (255, 215, 30), 1)
                cv2.rectangle(image, (xa, ya), (xb, yb), (255, 225, 65), 1)
            else:
                cv2.rectangle(image, (xa, ya), (xb, yb), color, 1)
        else:
            for x in range(xa, xb + 1, 2 * dash):
                image[[ya, yb], x : min(x + dash, xb + 1)] = color
            for y in range(ya, yb + 1, 2 * dash):
                image[y : min(y + dash, yb + 1), [xa, xb]] = color
    return image


def render_edge_audit_triplet(
    frame_bgr: np.ndarray,
    box: Mapping[str, Any],
    *,
    neighbor_boxes: Sequence[Mapping[str, Any]] | None = None,
    reference_box: Mapping[str, Any] | None = None,
    estimated_xyxy: Sequence[int] | None = None,
    frame_idx: int | None = None,
    zoom: int = 4,
    padding: int = 24,
    include_ui_alerts: bool = True,
    adjacent_frame_bgr: np.ndarray | None = None,
    right_panel_mode: str = "clahe",
    high_risk_report: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    """Render 3-panel high-risk audit image: Raw Unmarked | Vernier Ruler + Isolated Overlay | CLAHE/Adjacent."""
    height, width = _validate_frame_bgr(frame_bgr)
    if type(zoom) is not int or not 1 <= zoom <= 16 or type(padding) is not int or not 0 <= padding <= 128:
        raise ValueError("Expected integer zoom in 1..16 and padding in 0..128.")
    name = box.get("cls_name") or box.get("class_name")
    if not isinstance(name, str) or not name or name != name.strip():
        raise ValueError("cls_name is required for triplet edge audit.")

    original = _coerce_box_xyxy(box, width, height)
    reference = _coerce_box_xyxy(reference_box, width, height) if reference_box is not None else None
    estimate = [int(v) for v in estimated_xyxy] if estimated_xyxy is not None else None

    neighbor_items: list[tuple[str, list[int]]] = []
    for idx, nb in enumerate(neighbor_boxes or ()):
        n_name = str(nb.get("cls_name") or nb.get("class_name") or f"nbr_{idx}")
        n_xyxy = _coerce_box_xyxy(nb, width, height)
        if n_xyxy == original and n_name == name:
            continue
        neighbor_items.append((n_name, n_xyxy))

    bounds = [rect for rect in (original, estimate, reference) if rect is not None]
    left = max(0, min(item[0] for item in bounds) - padding)
    top = max(0, min(item[1] for item in bounds) - padding)
    right = min(width, max(item[2] for item in bounds) + padding)
    bottom = min(height, max(item[3] for item in bounds) + padding)
    roi_xyxy = [left, top, right, bottom]

    # Maintain lossless nearest-neighbor scale >= 3x whenever within per-panel image budget.
    desired_zoom = max(3, zoom) if zoom < 3 else zoom
    max_zoom = max(1, math.isqrt(2_500_000 // max(1, (right - left) * (bottom - top))))
    eff_zoom = min(desired_zoom, max_zoom)

    crop_raw = frame_bgr[top:bottom, left:right]
    zoomed_raw = cv2.resize(crop_raw, None, fx=eff_zoom, fy=eff_zoom, interpolation=cv2.INTER_NEAREST)

    ui_alerts = (
        detect_ui_distractions(frame_bgr, roi_xyxy=roi_xyxy, roi_margin_px=8)
        if include_ui_alerts
        else []
    )
    if high_risk_report is None:
        all_boxes = [{"cls_name": name, "box_xyxy": original}] + [
            {"cls_name": n_name, "box_xyxy": n_rect} for n_name, n_rect in neighbor_items
        ]
        hr_report = detect_high_risk_review_targets(frame_bgr, all_boxes, frame_idx=frame_idx)
        target_triggers = list(hr_report["targets"][0]["triggers"]) if hr_report["targets"] else []
    else:
        hr_report = dict(high_risk_report)
        target_triggers = []
        for t in hr_report.get("targets") or ():
            if t.get("xyxy") == original and t.get("cls_name") == name:
                target_triggers = list(t.get("triggers") or ())
                break
        if not target_triggers:
            target_triggers = list(hr_report.get("triggered_rules") or ())

    # Panel 1 (Left): 100% untouched unmarked lossless raw crop inside matching dark frame
    panel_left = _draw_exterior_vernier_ruler(
        zoomed_raw, roi_xyxy, eff_zoom, draw_ticks=False, show_target_callouts=False
    )

    # Panel 2 (Center): Exterior 1/5/10px vernier ruler + single-target highlight + neighbor dashed isolation + UI alerts
    overlay_inner = _render_overlay_crop(
        zoomed_raw,
        roi_xyxy,
        eff_zoom,
        original_xyxy=original,
        estimated_xyxy=estimate,
        reference_xyxy=reference,
        neighbor_items=neighbor_items,
        ui_alerts=ui_alerts,
        enhanced_target_halo=True,
    )
    panel_center = _draw_exterior_vernier_ruler(
        overlay_inner, roi_xyxy, eff_zoom, target_xyxy=original, show_target_callouts=True, draw_ticks=True
    )

    # Panel 3 (Right): CLAHE local contrast enhanced crop (or adjacent frame comparison), unmarked inside
    use_adjacent = (
        adjacent_frame_bgr is not None
        and right_panel_mode in ("adjacent", "auto")
        and adjacent_frame_bgr.shape == frame_bgr.shape
    )
    if use_adjacent:
        right_crop = adjacent_frame_bgr[top:bottom, left:right]  # type: ignore[index]
        right_mode_used = "adjacent"
        right_title = "3. ADJACENT FRAME (TEMPORAL CHECK)"
    else:
        right_crop = enhance_crop_clahe(crop_raw)
        right_mode_used = "clahe"
        right_title = "3. CLAHE CONTRAST (HALOS / BARRELS / SHOES)"
    zoomed_right = cv2.resize(right_crop, None, fx=eff_zoom, fy=eff_zoom, interpolation=cv2.INTER_NEAREST)
    panel_right = _draw_exterior_vernier_ruler(
        zoomed_right, roi_xyxy, eff_zoom, target_xyxy=original, show_target_callouts=False, draw_ticks=True
    )

    # Add concise per-panel headers and stitch horizontally with clean dividers
    sub_hdr_h = 26
    div_w = 4
    panel_w = panel_left.shape[1]
    panel_h = panel_left.shape[0]
    total_w = panel_w * 3 + div_w * 2

    panel_titles = (
        ("1. RAW UNMARKED (LOSSLESS - INSPECT FIRST)", (225, 232, 242)),
        ("2. VERNIER RULER (1/5/10px) + ISOLATED OVERLAY", (255, 205, 70)),
        (right_title, (130, 235, 195)),
    )
    titled_panels: list[np.ndarray] = []
    for pnl, (title_txt, title_col) in zip((panel_left, panel_center, panel_right), panel_titles):
        hdr = np.full((sub_hdr_h, panel_w, 3), (28, 32, 40), dtype=np.uint8)
        cv2.line(hdr, (0, sub_hdr_h - 1), (panel_w - 1, sub_hdr_h - 1), (62, 70, 84), 1)
        cv2.putText(hdr, title_txt, (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.44, title_col, 1, cv2.LINE_AA)
        titled_panels.append(np.vstack([hdr, pnl]))

    divider = np.full((panel_h + sub_hdr_h, div_w, 3), (48, 54, 66), dtype=np.uint8)
    body = np.hstack([titled_panels[0], divider, titled_panels[1], divider, titled_panels[2]])

    # Global top banner (target metadata + high-risk trigger badges)
    visible_neighbors = sum(
        1 for _, nr in neighbor_items
        if not (nr[2] <= left or nr[0] >= right or nr[3] <= top or nr[1] >= bottom)
    )
    top_banner_h = 44
    banner = np.full((top_banner_h, total_w, 3), (18, 20, 26), dtype=np.uint8)
    cv2.line(banner, (0, top_banner_h - 1), (total_w - 1, top_banner_h - 1), (70, 78, 94), 1)
    f_str = f"f={frame_idx} | " if frame_idx is not None else ""
    bw, bh = original[2] - original[0], original[3] - original[1]
    meta_txt = (
        f"TARGET: {name} | {f_str}XYXY=[{original[0]}, {original[1]}, {original[2]}, {original[3]}] "
        f"({bw}x{bh}px) | {eff_zoom}x NEAREST | VisibleNbrs={visible_neighbors} | UI_Alerts={len(ui_alerts)}"
    )
    cv2.putText(banner, meta_txt, (12, 27), cv2.FONT_HERSHEY_SIMPLEX, 0.50, (240, 244, 250), 1, cv2.LINE_AA)

    # High-risk badges right-aligned on the top banner
    bx_cursor = total_w - 12
    for trig in reversed(target_triggers):
        badge_txt = f"! {trig}"
        (tw, _), _ = cv2.getTextSize(badge_txt, cv2.FONT_HERSHEY_SIMPLEX, 0.40, 1)
        bw_pill = tw + 14
        bx_cursor -= bw_pill
        if bx_cursor < total_w // 2:
            break
        cv2.rectangle(banner, (bx_cursor, 9), (bx_cursor + bw_pill, 34), (42, 30, 82), -1)
        cv2.rectangle(banner, (bx_cursor, 9), (bx_cursor + bw_pill, 34), (80, 130, 255), 1)
        cv2.putText(banner, badge_txt, (bx_cursor + 7, 26), cv2.FONT_HERSHEY_SIMPLEX,
                    0.40, (120, 205, 255), 1, cv2.LINE_AA)
        bx_cursor -= 8

    # Global bottom legend bar
    footer_h = 28
    footer = np.full((footer_h, total_w, 3), (18, 20, 26), dtype=np.uint8)
    cv2.line(footer, (0, 0), (total_w - 1, 0), (62, 70, 84), 1)
    legend_txt = (
        "CYAN SOLID = Target (Include Halo + Held Weapon/Barrel)  |  GRAY DASHED = Isolated Neighbor  |  "
        "AMBER DOTTED = UI Bubble Alert (Exclude Rim)  |  Ruler = 1px/5px/10px Native Coords  |  "
        "Audit Raw -> T / B / L / R"
    )
    cv2.putText(footer, legend_txt, (12, 19), cv2.FONT_HERSHEY_SIMPLEX, 0.40, (186, 194, 208), 1, cv2.LINE_AA)

    triplet = np.vstack([banner, body, footer])
    return {
        "cls_name": name,
        "frame_idx": frame_idx,
        "target_xyxy": original,
        "roi_xyxy": roi_xyxy,
        "zoom": eff_zoom,
        "panel_mode": right_mode_used,
        "neighbor_count": visible_neighbors,
        "total_neighbor_count": len(neighbor_items),
        "ui_alerts": ui_alerts,
        "high_risk_triggers": target_triggers,
        "width": int(triplet.shape[1]),
        "height": int(triplet.shape[0]),
        "raw_png": _png(zoomed_raw),
        "overlay_png": _png(panel_center),
        "right_panel_png": _png(panel_right),
        "triplet_png": _png(triplet),
    }


def inspect_box(
    frame_bgr: np.ndarray,
    box: Mapping[str, Any],
    *,
    zoom: int = 6,
    padding: int = 12,
    reference_box: Mapping[str, Any] | None = None,
    neighbor_boxes: Sequence[Mapping[str, Any]] | None = None,
    include_ruler: bool = False,
    include_ui_alerts: bool = False,
    include_clahe: bool = False,
    include_triplet: bool = False,
    frame_idx: int | None = None,
    adjacent_frame_bgr: np.ndarray | None = None,
    enhanced_view: bool = False,
) -> dict[str, Any]:
    """Inspect normalized input in native pixels. Returned PNGs never affect the estimate."""
    height, width = _validate_frame_bgr(frame_bgr)
    if type(zoom) is not int or not 1 <= zoom <= 16 or type(padding) is not int or not 0 <= padding <= 128:
        raise ValueError("Expected integer zoom in 1..16 and padding in 0..128.")
    original = box_xyxy(box, width, height)
    reference = box_xyxy(reference_box, width, height) if reference_box is not None else None
    name = box.get("cls_name")
    if not isinstance(name, str) or not name or name != name.strip():
        raise ValueError("cls_name is required for pixel review.")
    cls_id = box.get("cls_id")
    if cls_id is not None and (type(cls_id) is not int or cls_id < 0):
        raise ValueError("cls_id must be a nonnegative integer.")

    if enhanced_view:
        include_ruler = True
        include_ui_alerts = True
        include_triplet = True

    is_bar = name == "stu_h_bar"
    evidence: dict[str, Any] = {}
    estimate, reason = (_bar_edges if is_bar else _body_edges)(frame_bgr, original, evidence)
    estimated_box = None
    if estimate is not None:
        x1, y1, x2, y2 = estimate
        estimated_box = {
            "cls_name": name, "cx": (x1 + x2) / (2 * width), "cy": (y1 + y2) / (2 * height),
            "w": (x2 - x1) / width, "h": (y2 - y1) / height,
        }
        if cls_id is not None:
            estimated_box["cls_id"] = cls_id
        evidence["delta_xyxy"] = [v - old for v, old in zip(estimate, original)]

    neighbor_items: list[tuple[str, list[int]]] = []
    if neighbor_boxes:
        for idx, nb in enumerate(neighbor_boxes):
            n_name = str(nb.get("cls_name") or nb.get("class_name") or f"nbr_{idx}")
            n_rect = _coerce_box_xyxy(nb, width, height)
            if n_rect == original and n_name == name:
                continue
            neighbor_items.append((n_name, n_rect))

    layers = [original, estimate, reference]
    bounds = [rect for rect in layers if rect is not None]
    left = max(0, min(item[0] for item in bounds) - padding)
    top = max(0, min(item[1] for item in bounds) - padding)
    right = min(width, max(item[2] for item in bounds) + padding)
    bottom = min(height, max(item[3] for item in bounds) + padding)
    roi_xyxy = [left, top, right, bottom]

    zoom = min(zoom, math.isqrt(2_500_000 // ((right - left) * (bottom - top))))
    if not zoom:
        raise ValueError("Pixel review region exceeds the image budget.")
    crop_raw = frame_bgr[top:bottom, left:right]
    zoomed_raw = cv2.resize(crop_raw, None, fx=zoom, fy=zoom, interpolation=cv2.INTER_NEAREST)
    raw = _png(zoomed_raw)

    ui_alerts: list[dict[str, Any]] = []
    if include_ui_alerts:
        ui_alerts = detect_ui_distractions(frame_bgr, roi_xyxy=roi_xyxy, roi_margin_px=8)
        evidence["ui_alerts"] = ui_alerts

    overlay = _render_overlay_crop(
        zoomed_raw,
        roi_xyxy,
        zoom,
        original_xyxy=original,
        estimated_xyxy=estimate,
        reference_xyxy=reference,
        neighbor_items=neighbor_items,
        ui_alerts=ui_alerts,
        enhanced_target_halo=bool(include_ruler or neighbor_items or include_ui_alerts),
    )
    if include_ruler:
        comparison_img = _draw_exterior_vernier_ruler(
            overlay, roi_xyxy, zoom, target_xyxy=original, show_target_callouts=True, draw_ticks=True
        )
    else:
        comparison_img = overlay

    result: dict[str, Any] = {
        "kind": "hp_bar" if is_bar else "body", "original_xyxy": original,
        "estimated_xyxy": estimate, "reference_xyxy": reference, "estimated_box": estimated_box,
        "status": "suggested" if estimate is not None else "uncertain", "reason": reason,
        "evidence": evidence, "roi_xyxy": roi_xyxy, "zoom": zoom,
        "png": raw, "comparison_png": _png(comparison_img),
    }

    hr_report: dict[str, Any] | None = None
    if enhanced_view or include_ui_alerts or neighbor_items or include_triplet:
        all_boxes = [{"cls_name": name, "box_xyxy": original}] + [
            {"cls_name": n_name, "box_xyxy": n_rect} for n_name, n_rect in neighbor_items
        ]
        hr_report = detect_high_risk_review_targets(frame_bgr, all_boxes, frame_idx=frame_idx)
        target_hr = hr_report["targets"][0] if hr_report["targets"] else {}
        result["high_risk"] = {
            "is_high_risk": bool(target_hr.get("triggers")),
            "triggers": list(target_hr.get("triggers") or ()),
            "frame_metrics": hr_report["frame_metrics"],
            "evidence": target_hr.get("evidence") or {},
        }

    if include_clahe:
        clahe_crop = enhance_crop_clahe(crop_raw)
        zoomed_clahe = cv2.resize(clahe_crop, None, fx=zoom, fy=zoom, interpolation=cv2.INTER_NEAREST)
        if include_ruler:
            zoomed_clahe = _draw_exterior_vernier_ruler(
                zoomed_clahe, roi_xyxy, zoom, target_xyxy=original, show_target_callouts=False, draw_ticks=True
            )
        result["clahe_png"] = _png(zoomed_clahe)

    if include_triplet:
        triplet_res = render_edge_audit_triplet(
            frame_bgr,
            {"cls_name": name, "box_xyxy": original},
            neighbor_boxes=[{"cls_name": n_name, "box_xyxy": n_rect} for n_name, n_rect in neighbor_items],
            reference_box={"cls_name": name, "box_xyxy": reference} if reference is not None else None,
            estimated_xyxy=estimate,
            frame_idx=frame_idx,
            zoom=max(3, zoom) if zoom < 3 else zoom,
            padding=padding,
            include_ui_alerts=include_ui_alerts,
            adjacent_frame_bgr=adjacent_frame_bgr,
            right_panel_mode="auto" if adjacent_frame_bgr is not None else "clahe",
            high_risk_report=hr_report,
        )
        result["triplet_png"] = triplet_res["triplet_png"]

    return result
