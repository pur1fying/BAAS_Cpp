"""Read-only, half-open pixel measurements for visual annotation review."""

from __future__ import annotations

import math
from typing import Any, Mapping

import cv2
import numpy as np

from ..calibration_metrics import box_xyxy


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


def inspect_box(
    frame_bgr: np.ndarray,
    box: Mapping[str, Any],
    *,
    zoom: int = 6,
    padding: int = 12,
    reference_box: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    """Inspect normalized input in native pixels. Returned PNGs never affect the estimate."""
    if not isinstance(frame_bgr, np.ndarray) or frame_bgr.dtype != np.uint8 or (
        frame_bgr.ndim != 3 or frame_bgr.shape[2] != 3 or not frame_bgr.size
    ):
        raise ValueError("A decoded 8-bit BGR frame is required.")
    if type(zoom) is not int or not 1 <= zoom <= 16 or type(padding) is not int or not 0 <= padding <= 128:
        raise ValueError("Expected integer zoom in 1..16 and padding in 0..128.")
    height, width = frame_bgr.shape[:2]
    original = box_xyxy(box, width, height)
    reference = box_xyxy(reference_box, width, height) if reference_box is not None else None
    name = box.get("cls_name")
    if not isinstance(name, str) or not name or name != name.strip():
        raise ValueError("cls_name is required for pixel review.")
    cls_id = box.get("cls_id")
    if cls_id is not None and (type(cls_id) is not int or cls_id < 0):
        raise ValueError("cls_id must be a nonnegative integer.")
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

    layers = [original, estimate, reference]
    bounds = [rect for rect in layers if rect is not None]
    left = max(0, min(item[0] for item in bounds) - padding)
    top = max(0, min(item[1] for item in bounds) - padding)
    right = min(width, max(item[2] for item in bounds) + padding)
    bottom = min(height, max(item[3] for item in bounds) + padding)
    zoom = min(zoom, math.isqrt(2_500_000 // ((right - left) * (bottom - top))))
    if not zoom:
        raise ValueError("Pixel review region exceeds the image budget.")
    image = cv2.resize(
        frame_bgr[top:bottom, left:right], None, fx=zoom, fy=zoom, interpolation=cv2.INTER_NEAREST
    )
    raw = _png(image)
    # Solid blue, dashed orange and dotted purple. Pixel upper bounds are exclusive.
    for rect, color, dash in zip(layers, ((255, 147, 34), (31, 167, 255), (227, 83, 186)), (0, 7, 2)):
        if rect is None:
            continue
        x1, y1, x2, y2 = rect
        xa, ya = (x1 - left) * zoom, (y1 - top) * zoom
        xb, yb = (x2 - left) * zoom - 1, (y2 - top) * zoom - 1
        if not dash:
            cv2.rectangle(image, (xa, ya), (xb, yb), color, 1)
        else:
            for x in range(xa, xb + 1, 2 * dash):
                image[[ya, yb], x : min(x + dash, xb + 1)] = color
            for y in range(ya, yb + 1, 2 * dash):
                image[y : min(y + dash, yb + 1), [xa, xb]] = color
    return {
        "kind": "hp_bar" if is_bar else "body", "original_xyxy": original,
        "estimated_xyxy": estimate, "reference_xyxy": reference, "estimated_box": estimated_box,
        "status": "suggested" if estimate is not None else "uncertain", "reason": reason,
        "evidence": evidence, "roi_xyxy": [left, top, right, bottom], "zoom": zoom,
        "png": raw, "comparison_png": _png(image),
    }
