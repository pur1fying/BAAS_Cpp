"""4-DoF Bidirectional Multi-Anchor Box Tracker (`(cx, cy, w, h)`).

Extends `data_cleanup_ui/backend/auto_match.py` from 2-DoF single-point tracking
to 4-DoF chibi bounding boxes across 30 FPS Blue Archive MCAP frames:
- Samples a 5x5 interior grid inside the inner 70% torso core of each seed box.
- Tracks forward & backward via Pyramidal Lucas-Kanade optical flow (`winSize=(21,21)`,
  `maxLevel=3`) with Forward-Backward round-trip consistency (`< 4.0 px` good,
  `< 8.0 px` marginal).
- Estimates robust median translation `(dx, dy)` + pairwise isotropic scale ratio `s`
  (clamped per step to `[0.97, 1.03]`), verified by Gaussian-weighted NCC template
  matching (`TM_CCOEFF_NORMED`).
- Skips optical flow in `0 ms` across consecutive ticks sharing the same MCAP
  `ref_frame` entity ID.
- Fuses bidirectional keyframe tracks with distance-decayed confidence weights and
  bridges short 1..4-frame VFX flash dropouts via linear interpolation.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Callable, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

_LK_PARAMS: Dict[str, Any] = dict(
    winSize=(21, 21),
    maxLevel=3,
    criteria=(cv2.TERM_CRITERIA_EPS | cv2.TERM_CRITERIA_COUNT, 25, 0.01),
)

_FB_GOOD_PX = 4.0
_FB_SOFT_PX = 8.0
_NCC_ACCEPT = 0.32
_MIN_CONF = 0.05


@dataclass(frozen=True)
class SeedBox:
    """Normalized `[0, 1]` YOLO box seed at a specific keyframe."""

    frame_idx: int
    cx: float
    cy: float
    w: float
    h: float
    cls_id: Optional[int] = None
    cls_name: Optional[str] = None
    conf: float = 1.0
    track_id: int = 0


@dataclass
class TrackedBox:
    """Predicted normalized `[0, 1]` YOLO box on a target frame."""

    frame_idx: int
    cx: float
    cy: float
    w: float
    h: float
    conf: float
    cls_id: Optional[int] = None
    cls_name: Optional[str] = None
    track_id: int = 0
    interpolated: bool = False

    def to_dict(self) -> Dict[str, Any]:
        d: Dict[str, Any] = {
            "cx": round(float(self.cx), 6),
            "cy": round(float(self.cy), 6),
            "w": round(float(self.w), 6),
            "h": round(float(self.h), 6),
            "conf": round(float(np.clip(self.conf, 0.0, 1.0)), 4),
        }
        if self.cls_id is not None and self.cls_id >= 0:
            d["cls_id"] = int(self.cls_id)
        if self.cls_name:
            d["cls_name"] = str(self.cls_name)
        return d


def box_iou_norm(
    a: Tuple[float, float, float, float],
    b: Tuple[float, float, float, float],
) -> float:
    """Compute IoU between two `(cx, cy, w, h)` boxes."""
    ax1, ay1 = a[0] - 0.5 * a[2], a[1] - 0.5 * a[3]
    ax2, ay2 = a[0] + 0.5 * a[2], a[1] + 0.5 * a[3]
    bx1, by1 = b[0] - 0.5 * b[2], b[1] - 0.5 * b[3]
    bx2, by2 = b[0] + 0.5 * b[2], b[1] + 0.5 * b[3]

    ix1, iy1 = max(ax1, bx1), max(ay1, by1)
    ix2, iy2 = min(ax2, bx2), min(ay2, by2)
    iw, ih = max(0.0, ix2 - ix1), max(0.0, iy2 - iy1)
    inter = iw * ih
    if inter <= 0.0:
        return 0.0
    union = max(0.0, a[2] * a[3]) + max(0.0, b[2] * b[3]) - inter
    return float(inter / union) if union > 1e-12 else 0.0


def _sample_interior_grid(
    cx_px: float,
    cy_px: float,
    w_px: float,
    h_px: float,
    img_w: int,
    img_h: int,
    grid_n: int = 5,
    core_ratio: float = 0.70,
) -> np.ndarray:
    """Sample a `grid_n x grid_n` point grid inside the inner core of a box (supports thin 5-8 px UI bars)."""
    hw = max(1.0, min(0.45 * max(w_px, 2.0), max(4.0, 0.5 * w_px * core_ratio)))
    hh = max(1.0, min(0.45 * max(h_px, 2.0), max(4.0, 0.5 * h_px * core_ratio)))
    xs = np.linspace(
        np.clip(cx_px - hw, 1.0, img_w - 2.0),
        np.clip(cx_px + hw, 1.0, img_w - 2.0),
        grid_n,
        dtype=np.float32,
    )
    ys = np.linspace(
        np.clip(cy_px - hh, 1.0, img_h - 2.0),
        np.clip(cy_px + hh, 1.0, img_h - 2.0),
        grid_n,
        dtype=np.float32,
    )
    gx, gy = np.meshgrid(xs, ys)
    pts = np.stack([gx.ravel(), gy.ravel()], axis=-1).reshape((-1, 1, 2))
    return pts


def _extract_weighted_patch(
    gray: np.ndarray,
    cx_px: float,
    cy_px: float,
    w_px: float,
    h_px: float,
) -> Optional[np.ndarray]:
    """Extract Gaussian-weighted template patch for NCC verification (adapts to thin UI HP bars)."""
    img_h, img_w = gray.shape[:2]
    if h_px < 20.0:
        pw = int(np.clip(round(w_px * 0.85), 8, 88))
        ph = int(np.clip(round(max(h_px, 4.0)), 4, 20))
    else:
        pw = int(np.clip(round(w_px * 0.65), 16, 88))
        ph = int(np.clip(round(h_px * 0.65), 20, 104))
    x1 = int(np.clip(round(cx_px - pw / 2.0), 0, img_w - 1))
    y1 = int(np.clip(round(cy_px - ph / 2.0), 0, img_h - 1))
    x2 = int(np.clip(x1 + pw, x1 + 1, img_w))
    y2 = int(np.clip(y1 + ph, y1 + 1, img_h))
    patch = gray[y1:y2, x1:x2]
    if patch.shape[0] < 3 or patch.shape[1] < 6:
        return None
    gy = cv2.getGaussianKernel(patch.shape[0], -1)
    gx = cv2.getGaussianKernel(patch.shape[1], -1)
    gauss = gy @ gx.T
    gauss_u8 = (gauss / max(float(gauss.max()), 1e-6) * 255.0).astype(np.uint8)
    return cv2.multiply(patch, gauss_u8, scale=1.0 / 255.0).astype(np.uint8)


def _ncc_verify(
    dst_gray: np.ndarray,
    patch_weighted: Optional[np.ndarray],
    search_cx: float,
    search_cy: float,
    search_radius: int = 72,
) -> Tuple[Tuple[float, float], float]:
    if patch_weighted is None:
        return (search_cx, search_cy), 0.0
    img_h, img_w = dst_gray.shape[:2]
    ph, pw = patch_weighted.shape[:2]
    margin = max(search_radius, max(pw, ph) + 16)
    sx1 = int(max(0, round(search_cx - margin)))
    sy1 = int(max(0, round(search_cy - margin)))
    sx2 = int(min(img_w, round(search_cx + margin)))
    sy2 = int(min(img_h, round(search_cy + margin)))
    roi = dst_gray[sy1:sy2, sx1:sx2]
    if roi.shape[0] < ph or roi.shape[1] < pw:
        return (search_cx, search_cy), 0.0
    res = cv2.matchTemplate(roi, patch_weighted, cv2.TM_CCOEFF_NORMED)
    _, max_val, _, max_loc = cv2.minMaxLoc(res)
    mx = float(sx1 + max_loc[0] + pw / 2.0)
    my = float(sy1 + max_loc[1] + ph / 2.0)
    return (mx, my), float(max_val)


def _step_4dof_lk(
    src_gray: np.ndarray,
    dst_gray: np.ndarray,
    cx_px: float,
    cy_px: float,
    w_px: float,
    h_px: float,
    ref_patch: Optional[np.ndarray],
) -> Tuple[float, float, float, float, float, bool]:
    """Track one `(cx, cy, w, h)` box by 1 frame step in pixel coordinates."""
    img_h, img_w = src_gray.shape[:2]
    pts_a = _sample_interior_grid(cx_px, cy_px, w_px, h_px, img_w, img_h)
    pts_b, st_fwd, _ = cv2.calcOpticalFlowPyrLK(src_gray, dst_gray, pts_a, None, **_LK_PARAMS)
    if pts_b is None or st_fwd is None:
        return cx_px, cy_px, w_px, h_px, 0.0, False

    pts_a_back, st_bwd, _ = cv2.calcOpticalFlowPyrLK(dst_gray, src_gray, pts_b, None, **_LK_PARAMS)
    if pts_a_back is None or st_bwd is None:
        return cx_px, cy_px, w_px, h_px, 0.0, False

    a_xy = pts_a.reshape((-1, 2))
    b_xy = pts_b.reshape((-1, 2))
    ab_xy = pts_a_back.reshape((-1, 2))
    ok_mask = (st_fwd.ravel() > 0) & (st_bwd.ravel() > 0)
    fb_err = np.linalg.norm(a_xy - ab_xy, axis=1)
    fb_err = np.where(ok_mask, fb_err, np.inf)

    inliers = fb_err < _FB_GOOD_PX
    soft_mode = False
    if int(inliers.sum()) < 4:
        inliers = fb_err < _FB_SOFT_PX
        soft_mode = True

    n_in = int(inliers.sum())
    lk_ok = n_in >= 3
    if lk_ok:
        a_in = a_xy[inliers]
        b_in = b_xy[inliers]
        deltas = b_in - a_in
        dx = float(np.median(deltas[:, 0]))
        dy = float(np.median(deltas[:, 1]))
        med_fb = float(np.median(fb_err[inliers]))

        # Pairwise isotropic scale estimation when >= 6 inliers have sufficient baseline (skip on fixed-size thin UI bars)
        scale = 1.0
        if n_in >= 6 and h_px >= 16.0:
            diff_a = a_in[:, None, :] - a_in[None, :, :]
            diff_b = b_in[:, None, :] - b_in[None, :, :]
            dist_a = np.linalg.norm(diff_a, axis=-1)
            dist_b = np.linalg.norm(diff_b, axis=-1)
            tri = np.triu(dist_a >= 10.0, k=1)
            if np.any(tri):
                ratios = dist_b[tri] / dist_a[tri]
                scale = float(np.clip(np.median(ratios), 0.97, 1.03))

        pred_cx = cx_px + dx
        pred_cy = cy_px + dy
        pred_w = w_px * scale
        pred_h = h_px * scale
        fb_conf = float(np.exp(-med_fb / _FB_GOOD_PX))
    else:
        pred_cx, pred_cy, pred_w, pred_h = cx_px, cy_px, w_px, h_px
        fb_conf = 0.0

    (tm_x, tm_y), tm_score = _ncc_verify(dst_gray, ref_patch, pred_cx, pred_cy)

    if lk_ok and not soft_mode:
        if tm_score >= _NCC_ACCEPT:
            dist = float(np.hypot(pred_cx - tm_x, pred_cy - tm_y))
            if tm_score >= 0.65 and dist < 12.0:
                pred_cx = 0.65 * pred_cx + 0.35 * tm_x
                pred_cy = 0.65 * pred_cy + 0.35 * tm_y
            step_conf = (0.55 * fb_conf + 0.45 * tm_score) if dist < 18.0 else (0.55 * fb_conf)
        else:
            step_conf = 0.60 * fb_conf
    elif lk_ok and soft_mode:
        if tm_score >= _NCC_ACCEPT and float(np.hypot(pred_cx - tm_x, pred_cy - tm_y)) < 14.0:
            step_conf = 0.45 * fb_conf + 0.35 * tm_score
        else:
            step_conf = 0.35 * fb_conf
    elif tm_score >= _NCC_ACCEPT + 0.08:
        pred_cx, pred_cy = tm_x, tm_y
        step_conf = 0.45 * tm_score
        lk_ok = True
    else:
        return cx_px, cy_px, w_px, h_px, 0.0, False

    min_w = min(16.0, max(4.0, w_px * 0.75))
    min_h = min(20.0, max(3.0, h_px * 0.75))
    pred_w = float(np.clip(pred_w, min_w, img_w * 0.85))
    pred_h = float(np.clip(pred_h, min_h, img_h * 0.90))
    pred_cx = float(np.clip(pred_cx, 0.5 * pred_w, img_w - 0.5 * pred_w))
    pred_cy = float(np.clip(pred_cy, 0.5 * pred_h, img_h - 0.5 * pred_h))
    return pred_cx, pred_cy, pred_w, pred_h, float(np.clip(step_conf, _MIN_CONF, 1.0)), True


def filter_boxes_by_class_filter(
    boxes: Sequence[Mapping[str, Any]],
    *,
    only_classes: Optional[Sequence[Any]] = None,
    exclude_classes: Optional[Sequence[Any]] = None,
    class_names: Sequence[str] = (),
) -> List[Dict[str, Any]]:
    """Filter box dicts by `only_classes` / `exclude_classes` (accepts class names or integer class IDs)."""
    if not only_classes and not exclude_classes:
        return [dict(b) for b in boxes]

    def _norm_tokens(raw_seq: Optional[Sequence[Any]]) -> Tuple[set[int], set[str]]:
        cids: set[int] = set()
        cnames: set[str] = set()
        for item in raw_seq or ():
            if isinstance(item, (int, np.integer)) and not isinstance(item, bool):
                ci = int(item)
                cids.add(ci)
                if 0 <= ci < len(class_names):
                    cnames.add(str(class_names[ci]).strip().lower())
            else:
                s = str(item).strip()
                if not s:
                    continue
                if s.isdigit():
                    ci = int(s)
                    cids.add(ci)
                    if 0 <= ci < len(class_names):
                        cnames.add(str(class_names[ci]).strip().lower())
                else:
                    cnames.add(s.lower())
                    for idx, cn in enumerate(class_names):
                        if str(cn).strip().lower() == s.lower():
                            cids.add(idx)
        return cids, cnames

    only_cids, only_names = _norm_tokens(only_classes)
    excl_cids, excl_names = _norm_tokens(exclude_classes)
    has_only = bool(only_cids or only_names)

    out: List[Dict[str, Any]] = []
    for b in boxes:
        cid_raw = b.get("cls_id") if b.get("cls_id") is not None else b.get("cls")
        cid_int = int(cid_raw) if cid_raw is not None and int(cid_raw) >= 0 else None
        cname_raw = b.get("cls_name")
        if not cname_raw and cid_int is not None and 0 <= cid_int < len(class_names):
            cname_raw = class_names[cid_int]
        cname_low = str(cname_raw).strip().lower() if cname_raw else ""

        if (cid_int is not None and cid_int in excl_cids) or (cname_low and cname_low in excl_names):
            continue
        if has_only:
            matched = (cid_int is not None and cid_int in only_cids) or (bool(cname_low) and cname_low in only_names)
            if not matched:
                continue
        out.append(dict(b))
    return out


class BoxTracker4DoF:
    """Bidirectional multi-keyframe 4-DoF `(cx, cy, w, h)` tracker & gap interpolator."""

    def __init__(self, max_occlusion_gap: int = 4) -> None:
        self.max_occlusion_gap = int(max_occlusion_gap)

    def propagate_single_track(
        self,
        seeds: Sequence[SeedBox],
        start_frame: int,
        end_frame: int,
        get_gray_fn: Callable[[int], Optional[np.ndarray]],
        img_width: int = 1280,
        img_height: int = 720,
        ref_frame: Optional[Sequence[int] | np.ndarray] = None,
    ) -> Dict[int, TrackedBox]:
        """Propagate one physical object's `seeds` across `[start_frame, end_frame]` inclusive."""
        if not seeds or end_frame < start_frame:
            return {}

        seed_by_f: Dict[int, SeedBox] = {
            int(s.frame_idx): s for s in sorted(seeds, key=lambda x: x.frame_idx)
            if start_frame <= int(s.frame_idx) <= end_frame
        }
        if not seed_by_f:
            # Keep external seeds too so we can track into `[start_frame, end_frame]`
            seed_by_f = {int(s.frame_idx): s for s in sorted(seeds, key=lambda x: x.frame_idx)}

        exemplar = next(iter(seed_by_f.values()))
        gray_cache: Dict[int, Optional[np.ndarray]] = {}

        def _gray(t: int) -> Optional[np.ndarray]:
            key = (
                f"e:{int(ref_frame[t])}"
                if (ref_frame is not None and 0 <= t < len(ref_frame) and int(ref_frame[t]) >= 0)
                else f"f:{t}"
            )
            if key not in gray_cache:
                gray_cache[key] = get_gray_fn(t)
                if len(gray_cache) > 96:
                    oldest = next(iter(gray_cache))
                    if oldest != key:
                        gray_cache.pop(oldest, None)
            return gray_cache[key]

        # candidates[t] = list of (cx_px, cy_px, w_px, h_px, weight)
        candidates: Dict[int, List[Tuple[float, float, float, float, float]]] = {
            t: [] for t in range(start_frame, end_frame + 1) if t not in seed_by_f
        }

        all_min = min(start_frame, min(seed_by_f))
        all_max = max(end_frame, max(seed_by_f))

        for rf, seed in seed_by_f.items():
            ref_gray = _gray(rf)
            if ref_gray is None:
                continue
            ref_cx = seed.cx * img_width
            ref_cy = seed.cy * img_height
            ref_w = seed.w * img_width
            ref_h = seed.h * img_height
            ref_patch = _extract_weighted_patch(ref_gray, ref_cx, ref_cy, ref_w, ref_h)

            for direction in (+1, -1):
                cx_cur, cy_cur, w_cur, h_cur = ref_cx, ref_cy, ref_w, ref_h
                cur_f = rf
                steps = 0
                cur_patch = ref_patch
                base_conf = float(np.clip(seed.conf, 0.2, 1.0))

                while True:
                    nxt_f = cur_f + direction
                    if nxt_f < all_min or nxt_f > all_max:
                        break
                    if direction > 0 and nxt_f > end_frame and nxt_f > max(seed_by_f):
                        break
                    if direction < 0 and nxt_f < start_frame and nxt_f < min(seed_by_f):
                        break

                    # O(1) 0-ms fast path when consecutive ticks share the same MCAP entity PNG
                    same_entity = (
                        ref_frame is not None
                        and 0 <= cur_f < len(ref_frame)
                        and 0 <= nxt_f < len(ref_frame)
                        and int(ref_frame[cur_f]) >= 0
                        and int(ref_frame[cur_f]) == int(ref_frame[nxt_f])
                    )
                    if same_entity:
                        pred_cx, pred_cy, pred_w, pred_h = cx_cur, cy_cur, w_cur, h_cur
                        step_conf = 1.0
                        ok = True
                    else:
                        g_src = _gray(cur_f)
                        g_dst = _gray(nxt_f)
                        if g_src is None or g_dst is None:
                            break
                        pred_cx, pred_cy, pred_w, pred_h, step_conf, ok = _step_4dof_lk(
                            g_src, g_dst, cx_cur, cy_cur, w_cur, h_cur, cur_patch
                        )
                        steps += 1

                    if not ok:
                        break

                    dist_w = 1.0 / (1.0 + 0.08 * steps)
                    weight = float(base_conf * step_conf * dist_w)
                    if nxt_f in candidates:
                        candidates[nxt_f].append((pred_cx, pred_cy, pred_w, pred_h, weight))

                    # Snap to next known keyframe seed if encountered (resets drift!)
                    if nxt_f in seed_by_f and nxt_f != rf:
                        other = seed_by_f[nxt_f]
                        cx_cur = other.cx * img_width
                        cy_cur = other.cy * img_height
                        w_cur = other.w * img_width
                        h_cur = other.h * img_height
                        g_other = _gray(nxt_f)
                        if g_other is not None:
                            cur_patch = _extract_weighted_patch(g_other, cx_cur, cy_cur, w_cur, h_cur)
                        steps = 0
                        base_conf = float(np.clip(other.conf, 0.2, 1.0))
                    else:
                        cx_cur, cy_cur, w_cur, h_cur = pred_cx, pred_cy, pred_w, pred_h

                    cur_f = nxt_f

        out: Dict[int, TrackedBox] = {}
        for rf, seed in seed_by_f.items():
            if start_frame <= rf <= end_frame:
                out[rf] = TrackedBox(
                    frame_idx=rf,
                    cx=seed.cx,
                    cy=seed.cy,
                    w=seed.w,
                    h=seed.h,
                    conf=seed.conf,
                    cls_id=seed.cls_id,
                    cls_name=seed.cls_name,
                    track_id=seed.track_id,
                    interpolated=False,
                )

        for t, cands in sorted(candidates.items()):
            if not cands:
                continue
            arr = np.asarray(cands, dtype=np.float64)
            ws = arr[:, 4]
            wsum = float(ws.sum())
            if wsum <= 1e-12:
                continue
            fused_cx = float(np.dot(ws, arr[:, 0]) / wsum)
            fused_cy = float(np.dot(ws, arr[:, 1]) / wsum)
            fused_w = float(np.dot(ws, arr[:, 2]) / wsum)
            fused_h = float(np.dot(ws, arr[:, 3]) / wsum)

            mean_w = wsum / len(cands)
            if len(cands) >= 2:
                spread = float(
                    np.sqrt(
                        np.average(
                            (arr[:, 0] - fused_cx) ** 2 + (arr[:, 1] - fused_cy) ** 2,
                            weights=ws,
                        )
                    )
                )
                agree = float(np.exp(-spread / 6.0))
            else:
                agree = 1.0
            conf = float(np.clip(np.sqrt(mean_w * agree), _MIN_CONF, 1.0))
            out[t] = TrackedBox(
                frame_idx=t,
                cx=float(np.clip(fused_cx / img_width, 0.0, 1.0)),
                cy=float(np.clip(fused_cy / img_height, 0.0, 1.0)),
                w=float(np.clip(fused_w / img_width, 0.002, 1.0)),
                h=float(np.clip(fused_h / img_height, 0.002, 1.0)),
                conf=conf,
                cls_id=exemplar.cls_id,
                cls_name=exemplar.cls_name,
                track_id=exemplar.track_id,
                interpolated=False,
            )

        # Bridge short 1..max_occlusion_gap VFX flash dropouts via linear interpolation
        present_frames = sorted(out.keys())
        for i in range(len(present_frames) - 1):
            fa, fb = present_frames[i], present_frames[i + 1]
            gap = fb - fa - 1
            if 1 <= gap <= self.max_occlusion_gap:
                ba, bb = out[fa], out[fb]
                thin_bar = min(ba.h, bb.h) * img_height <= 16.0
                center_shift_px = float(np.hypot((ba.cx - bb.cx) * img_width, (ba.cy - bb.cy) * img_height))
                if (
                    box_iou_norm((ba.cx, ba.cy, ba.w, ba.h), (bb.cx, bb.cy, bb.w, bb.h)) >= 0.30
                    or (thin_bar and center_shift_px <= 24.0)
                ):
                    for g in range(1, gap + 1):
                        alpha = g / float(gap + 1)
                        ft = fa + g
                        out[ft] = TrackedBox(
                            frame_idx=ft,
                            cx=(1.0 - alpha) * ba.cx + alpha * bb.cx,
                            cy=(1.0 - alpha) * ba.cy + alpha * bb.cy,
                            w=(1.0 - alpha) * ba.w + alpha * bb.w,
                            h=(1.0 - alpha) * ba.h + alpha * bb.h,
                            conf=min(ba.conf, bb.conf) * 0.65,
                            cls_id=exemplar.cls_id,
                            cls_name=exemplar.cls_name,
                            track_id=exemplar.track_id,
                            interpolated=True,
                        )
        return out

    def associate_and_propagate_keyframes(
        self,
        keyframe_boxes: Mapping[int, Sequence[Mapping[str, Any]]],
        start_frame: int,
        end_frame: int,
        get_gray_fn: Callable[[int], Optional[np.ndarray]],
        img_width: int = 1280,
        img_height: int = 720,
        ref_frame: Optional[Sequence[int] | np.ndarray] = None,
        only_classes: Optional[Sequence[Any]] = None,
        exclude_classes: Optional[Sequence[Any]] = None,
        class_names: Sequence[str] = (),
    ) -> Dict[int, List[TrackedBox]]:
        """Associate multi-object keyframe boxes into tracks and propagate across `[start_frame, end_frame]`."""
        filtered_kf: Dict[int, List[Dict[str, Any]]] = {}
        for kf_k, raw_bxs in keyframe_boxes.items():
            kept_bxs = filter_boxes_by_class_filter(
                raw_bxs,
                only_classes=only_classes,
                exclude_classes=exclude_classes,
                class_names=class_names,
            )
            filtered_kf[int(kf_k)] = kept_bxs

        tracks: Dict[int, List[SeedBox]] = {}
        next_tid = 1

        # Detect multi-instance anonymous classes (e.g. `stu_h_bar` with 4-6 bars per frame)
        multi_cids: set[int] = set()
        multi_cnames: set[str] = {"stu_h_bar"}
        for idx_cn, cn_v in enumerate(class_names):
            if str(cn_v) == "stu_h_bar":
                multi_cids.add(idx_cn)
        for raw_kf_boxes in filtered_kf.values():
            seen_cids: set[int] = set()
            seen_cnames: set[str] = set()
            for b in raw_kf_boxes:
                c_raw = b.get("cls_id") if b.get("cls_id") is not None else b.get("cls")
                if c_raw is not None and int(c_raw) >= 0:
                    ci = int(c_raw)
                    if ci in seen_cids:
                        multi_cids.add(ci)
                    seen_cids.add(ci)
                cn = b.get("cls_name")
                if cn:
                    cns = str(cn)
                    if cns in seen_cnames:
                        multi_cnames.add(cns)
                    seen_cnames.add(cns)

        for kf in sorted(filtered_kf.keys()):
            raw_list = list(filtered_kf[kf])
            if not raw_list:
                continue

            # Global best-pair assignment `(score, box_idx, tid)` prevents parallel multi-bar track stealing
            parsed_kf: List[Tuple[Optional[int], Optional[str], float, float, float, float, float, bool]] = []
            pair_candidates: List[Tuple[float, int, int]] = []
            for b_idx, b in enumerate(raw_list):
                cid = b.get("cls_id") if b.get("cls_id") is not None else b.get("cls")
                cid_int = int(cid) if cid is not None and int(cid) >= 0 else None
                cname = b.get("cls_name") or (
                    class_names[cid_int] if cid_int is not None and 0 <= cid_int < len(class_names) else None
                )
                cx, cy, bw, bh = float(b["cx"]), float(b["cy"]), float(b["w"]), float(b["h"])
                conf = float(b.get("conf", 1.0))
                is_multi_cls = (
                    (cid_int is not None and cid_int in multi_cids)
                    or (bool(cname) and str(cname) in multi_cnames)
                )
                parsed_kf.append((cid_int, str(cname) if cname else None, cx, cy, bw, bh, conf, is_multi_cls))

                for tid, tseeds in tracks.items():
                    last = tseeds[-1]
                    dt = kf - last.frame_idx
                    max_dt = 60 if is_multi_cls else 90
                    if dt <= 0 or dt > max_dt:
                        continue
                    same_cls = (
                        (cid_int is not None and last.cls_id == cid_int)
                        or (bool(cname) and last.cls_name == str(cname))
                    )
                    unassigned_pair = (
                        not is_multi_cls
                        and cid_int is None
                        and last.cls_id is None
                        and not cname
                        and not last.cls_name
                    )
                    if not (same_cls or unassigned_pair):
                        continue
                    iou = box_iou_norm((cx, cy, bw, bh), (last.cx, last.cy, last.w, last.h))
                    dist = float(np.hypot(cx - last.cx, cy - last.cy))
                    if is_multi_cls:
                        max_dist = min(0.22, 0.06 + 0.004 * dt)
                        if same_cls and (iou > 0.05 or dist < max_dist):
                            score = 2.0 + iou - 3.5 * dist
                            pair_candidates.append((score, b_idx, tid))
                    else:
                        score = (2.0 + iou - dist) if same_cls else (iou - 1.5 * dist)
                        if (same_cls and dist < 0.35) or (unassigned_pair and (iou > 0.20 or dist < 0.12)):
                            pair_candidates.append((score, b_idx, tid))

            pair_candidates.sort(key=lambda x: x[0], reverse=True)
            assigned_tid_by_box: Dict[int, int] = {}
            used_tids: set[int] = set()
            for _sc, b_idx, tid in pair_candidates:
                if b_idx in assigned_tid_by_box or tid in used_tids:
                    continue
                assigned_tid_by_box[b_idx] = tid
                used_tids.add(tid)

            for b_idx, (cid_int, cname_str, cx, cy, bw, bh, conf, _is_m) in enumerate(parsed_kf):
                best_tid = assigned_tid_by_box.get(b_idx)
                if best_tid is None:
                    best_tid = next_tid
                    next_tid += 1
                tracks.setdefault(best_tid, []).append(
                    SeedBox(
                        frame_idx=int(kf),
                        cx=cx,
                        cy=cy,
                        w=bw,
                        h=bh,
                        cls_id=cid_int,
                        cls_name=cname_str,
                        conf=conf,
                        track_id=best_tid,
                    )
                )

        per_frame: Dict[int, List[TrackedBox]] = {t: [] for t in range(start_frame, end_frame + 1)}
        for tid, tseeds in tracks.items():
            propagated = self.propagate_single_track(
                seeds=tseeds,
                start_frame=start_frame,
                end_frame=end_frame,
                get_gray_fn=get_gray_fn,
                img_width=img_width,
                img_height=img_height,
                ref_frame=ref_frame,
            )
            for t, tbox in propagated.items():
                if start_frame <= t <= end_frame:
                    per_frame.setdefault(t, []).append(tbox)

        # Final per-frame same-class NMS (`IoU >= 0.45`) prevents duplicate tracks from double-boxing one bar/unit
        for t, tboxes in per_frame.items():
            if len(tboxes) <= 1:
                continue
            ordered = sorted(tboxes, key=lambda tb: (not tb.interpolated, tb.conf), reverse=True)
            deduped: List[TrackedBox] = []
            for cand in ordered:
                dup = False
                for prev in deduped:
                    same_c = (
                        (cand.cls_id is not None and cand.cls_id == prev.cls_id)
                        or (bool(cand.cls_name) and cand.cls_name == prev.cls_name)
                    )
                    if same_c and box_iou_norm((cand.cx, cand.cy, cand.w, cand.h), (prev.cx, prev.cy, prev.w, prev.h)) >= 0.45:
                        dup = True
                        break
                if not dup:
                    deduped.append(cand)
            per_frame[t] = deduped

        return per_frame
