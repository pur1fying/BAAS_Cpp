"""Pixel-exact BAAS_Cpp-parity evaluation engines for ONNX quantization."""

from __future__ import annotations

from abc import ABC, abstractmethod
import logging
import math
from pathlib import Path
import subprocess
import sys
import time
from typing import Any, Dict, List, Optional, Sequence, Tuple, Union

import cv2
import numpy as np
import onnxruntime as ort
from onnxruntime.quantization import CalibrationDataReader
from shapely.geometry import Polygon

if __package__:
    from .model_registry import ModelSpec
else:
    from model_registry import ModelSpec

try:
    import pyclipper  # type: ignore
except ImportError:  # pragma: no cover - optional acceleration/exact clipper
    pyclipper = None

try:
    import yaml  # type: ignore
except ImportError:  # pragma: no cover - fallback parser matches BAAS_yolo.cpp
    yaml = None


# Gate key -> metric key in metrics_public / metrics_baas.
GATE_METRIC_MAP: Dict[str, str] = {
    "precision_drop": "precision",
    "recall_drop": "recall",
    "map50_drop": "map50",
    "worst_class_recall_drop": "worst_class_recall",
    "hmean_drop": "hmean",
    "accuracy_drop": "accuracy",
    "char_precision_drop": "char_precision",
    "char_recall_drop": "char_recall",
    "one_minus_cer_drop": "one_minus_cer",
    "exact_match_drop": "exact_match",
    "battle_digits_exact_drop": "battle_digits_exact_match",
}

TASK_PRIMARY_METRICS: Dict[str, Tuple[str, ...]] = {
    "yolo": ("map50", "precision", "recall", "worst_class_recall"),
    "ocr_det": ("hmean", "precision", "recall"),
    "ocr_cls": ("accuracy", "precision", "recall", "f1"),
    "ocr_rec": (
        "one_minus_cer",
        "exact_match",
        "char_precision",
        "char_recall",
        "battle_digits_exact_match",
    ),
}


def load_image_bgr(image_path: Union[str, Path]) -> np.ndarray:
    """Load an image as 3-channel uint8 BGR supporting non-ASCII Windows paths."""
    path = Path(image_path)
    if not path.is_file():
        raise FileNotFoundError(f"Image file not found: {path}")
    raw = np.fromfile(str(path), dtype=np.uint8)
    img = cv2.imdecode(raw, cv2.IMREAD_COLOR)
    if img is None:
        raise ValueError(f"Failed to decode image with OpenCV: {path}")
    return img


def _ensure_bgr(image: np.ndarray) -> np.ndarray:
    """Ensure image is 3-channel uint8 BGR without altering channel order."""
    if image.ndim == 2:
        return cv2.cvtColor(image, cv2.COLOR_GRAY2BGR)
    if image.ndim == 3 and image.shape[2] == 4:
        return cv2.cvtColor(image, cv2.COLOR_BGRA2BGR)
    if image.ndim == 3 and image.shape[2] == 3:
        return image
    raise ValueError(f"Unsupported image shape for BGR conversion: {image.shape}")


def _subtract_mean_normalize(
    src_bgr: np.ndarray,
    mean_vals: Tuple[float, float, float],
    norm_vals: Tuple[float, float, float],
) -> np.ndarray:
    """Apply BAAS_Cpp OcrUtils::substractMeanNormalize directly on BGR channels.

    Matches src/ocr/OcrUtils.cpp:343-364:
        data = src[pid * 3 + ch] * normVals[ch] - meanVals[ch] * normVals[ch]
    """
    img_f = src_bgr.astype(np.float32)
    mean_arr = np.asarray(mean_vals, dtype=np.float32).reshape(1, 1, 3)
    norm_arr = np.asarray(norm_vals, dtype=np.float32).reshape(1, 1, 3)
    normalized = img_f * norm_arr - (mean_arr * norm_arr)
    chw = np.transpose(normalized, (2, 0, 1))
    return np.ascontiguousarray(chw[np.newaxis, ...], dtype=np.float32)


_logger = logging.getLogger(__name__)

# Cache safe ORT graph optimization level per (resolved_path, size, mtime_ns) for ORT < 1.20.
_SAFE_OPT_LEVEL_CACHE: Dict[Tuple[str, int, int], Any] = {}

_ORT_SESSION_PROBE_CODE = (
    "import sys, onnxruntime as ort; "
    "o = ort.SessionOptions(); "
    "o.intra_op_num_threads = 1; "
    "o.inter_op_num_threads = 1; "
    "o.graph_optimization_level = getattr(ort.GraphOptimizationLevel, sys.argv[2]); "
    "o.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL; "
    "o.log_severity_level = 3; "
    "ort.InferenceSession(sys.argv[1], sess_options=o, providers=['CPUExecutionProvider'])"
)


def _ort_version_tuple() -> Tuple[int, int]:
    parts = str(getattr(ort, "__version__", "0.0")).split(".")
    try:
        return int(parts[0]), int(parts[1])
    except (ValueError, IndexError):
        return 0, 0


def _probe_ort_session_level(path: Path, level_name: str) -> Tuple[int, str]:
    proc = subprocess.run(
        [sys.executable, "-c", _ORT_SESSION_PROBE_CODE, str(path), level_name],
        capture_output=True,
        text=True,
    )
    err = (proc.stderr or proc.stdout or "").strip()
    return int(proc.returncode), err


def _resolve_safe_opt_level(path: Path) -> Any:
    """Select an ORT graph optimization level that does not segfault on ORT < 1.20 QDQ models.

    On Windows with onnxruntime 1.19.2, certain signed-activation QDQ (QInt8) models trigger
    a native access violation (0xC0000005) inside ORT_ENABLE_ALL layout passes during
    InferenceSession creation, while succeeding under ORT_ENABLE_EXTENDED (and under
    production onnxruntime 1.22.1 ORT_ENABLE_ALL). Probing QDQ models in an isolated child
    process converts native crashes into a safe fallback to ORT_ENABLE_EXTENDED or a clean
    Python RuntimeError.
    """
    if _ort_version_tuple() >= (1, 20):
        return ort.GraphOptimizationLevel.ORT_ENABLE_ALL

    resolved = path.resolve()
    st = resolved.stat()
    cache_key = (str(resolved), int(st.st_size), int(st.st_mtime_ns))
    cached = _SAFE_OPT_LEVEL_CACHE.get(cache_key)
    if cached is not None:
        return cached

    # Non-QDQ models (FP32 / FP16 / Dynamic INT8) do not trigger the QDQ layout-pass crash.
    if b"QuantizeLinear" not in resolved.read_bytes():
        level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
        _SAFE_OPT_LEVEL_CACHE[cache_key] = level
        return level

    rc_all, err_all = _probe_ort_session_level(resolved, "ORT_ENABLE_ALL")
    if rc_all == 0:
        level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
        _SAFE_OPT_LEVEL_CACHE[cache_key] = level
        return level

    rc_ext, err_ext = _probe_ort_session_level(resolved, "ORT_ENABLE_EXTENDED")
    if rc_ext == 0:
        _logger.warning(
            "ORT %s failed under ORT_ENABLE_ALL (rc=%d) on %s; falling back to "
            "ORT_ENABLE_EXTENDED for evaluation (Phase 3 benchmarks under ORT 1.22.1 ORT_ENABLE_ALL).",
            getattr(ort, "__version__", "unknown"),
            rc_all,
            resolved.name,
        )
        level = ort.GraphOptimizationLevel.ORT_ENABLE_EXTENDED
        _SAFE_OPT_LEVEL_CACHE[cache_key] = level
        return level

    raise RuntimeError(
        f"ORT {getattr(ort, '__version__', 'unknown')} failed to load {resolved.name} "
        f"under ORT_ENABLE_ALL (rc={rc_all}: {err_all[-200:]}) and "
        f"ORT_ENABLE_EXTENDED (rc={rc_ext}: {err_ext[-200:]})"
    )


def _create_cpu_session(
    onnx_path: Union[str, Path],
    intra_threads: int = 4,
) -> ort.InferenceSession:
    """Create a CPU ORT InferenceSession matching BAAS_Cpp OrtSessionRunner defaults."""
    path = Path(onnx_path)
    if not path.is_file():
        raise FileNotFoundError(f"ONNX model file not found: {path}")
    opt_level = _resolve_safe_opt_level(path)
    opts = ort.SessionOptions()
    opts.intra_op_num_threads = max(1, int(intra_threads))
    opts.inter_op_num_threads = 1
    opts.graph_optimization_level = opt_level
    opts.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
    opts.log_severity_level = 3  # ORT_LOGGING_LEVEL_ERROR
    return ort.InferenceSession(
        str(path),
        sess_options=opts,
        providers=["CPUExecutionProvider"],
    )


def _safe_div(num: float, den: float, empty_value: float = 0.0) -> float:
    """Safely divide num by den, returning empty_value when den == 0."""
    return float(num) / float(den) if den > 0 else float(empty_value)


def _safe_prf(tp: int, fp: int, fn: int) -> Tuple[float, float, float]:
    """Compute micro precision, recall, and F1 handling empty edge cases cleanly."""
    if tp == 0 and fp == 0 and fn == 0:
        return 1.0, 1.0, 1.0
    precision = float(tp) / float(tp + fp) if (tp + fp) > 0 else 0.0
    recall = float(tp) / float(tp + fn) if (tp + fn) > 0 else 0.0
    f1 = (
        2.0 * precision * recall / (precision + recall)
        if (precision + recall) > 0.0
        else 0.0
    )
    return precision, recall, f1


def _load_yolo_class_names(yaml_path: Optional[Path]) -> List[str]:
    """Load class names from YOLO data.yaml matching BAAS_Yolo_v8::_init_yaml."""
    if yaml_path is None or not Path(yaml_path).is_file():
        return []
    path = Path(yaml_path)
    if yaml is not None:
        with path.open("r", encoding="utf-8") as fh:
            data = yaml.safe_load(fh)
        names = data.get("names") if isinstance(data, dict) else None
        if isinstance(names, dict):
            return [str(names[k]) for k in sorted(names.keys(), key=lambda x: int(x))]
        if isinstance(names, list):
            return [str(x) for x in names]

    # Fallback parser matching src/yolo/BAAS_yolo.cpp:_init_yaml
    lines = path.read_text(encoding="utf-8").splitlines()
    start = 0
    end = len(lines)
    for i, line in enumerate(lines):
        if "names:" in line:
            start = i + 1
        elif start > 0 and ":" not in line:
            end = i
            break
    parsed: List[str] = []
    for line in lines[start:end]:
        if ":" not in line:
            continue
        _, val = line.split(":", 1)
        if val.startswith(" "):
            val = val[1:]
        if val:
            parsed.append(val)
    return parsed


def load_crnn_keys(dict_path: Union[str, Path]) -> List[str]:
    """Load CrnnNet character table matching BAAS_Cpp CrnnNet::initModel.

    Matches src/ocr/CrnnNet.cpp:80-108:
        keys = ["#"] + std::getline(dict.txt) + [" "]
    Strictly splits on LF and strips only a single trailing CR so Unicode line
    separators and space-only lines are preserved identically to C++.
    """
    path = Path(dict_path)
    if not path.is_file():
        raise FileNotFoundError(f"CrnnNet dictionary file not found: {path}")
    raw = path.read_bytes()
    if raw.endswith(b"\n"):
        raw = raw[:-1]
    if not raw:
        lines: List[str] = []
    else:
        lines = [
            chunk[:-1].decode("utf-8") if chunk.endswith(b"\r") else chunk.decode("utf-8")
            for chunk in raw.split(b"\n")
        ]
    return ["#"] + lines + [" "]


def _rect_iou_xywh(a: Tuple[int, int, int, int], b: Tuple[int, int, int, int]) -> float:
    """Compute IoU between two (x, y, w, h) integer rectangles matching BAASImageNms.cpp."""
    left = max(a[0], b[0])
    top = max(a[1], b[1])
    right = min(a[0] + a[2], b[0] + b[2])
    bottom = min(a[1] + a[3], b[1] + b[3])
    inter_w = max(0, right - left)
    inter_h = max(0, bottom - top)
    inter_area = float(inter_w) * float(inter_h)
    if inter_area <= 0.0:
        return 0.0
    union_area = float(a[2]) * float(a[3]) + float(b[2]) * float(b[3]) - inter_area
    if union_area <= 0.0:
        return 0.0
    return inter_area / union_area


def baas_nms_boxes(
    boxes_xywh: Sequence[Tuple[int, int, int, int]],
    scores: Sequence[float],
    score_threshold: float,
    nms_threshold: float,
    top_k: int = 0,
) -> List[int]:
    """Greedy NMS matching src/utils/BAASImageNms.cpp::nms_boxes."""
    candidates: List[Tuple[float, int]] = [
        (float(s), idx) for idx, s in enumerate(scores) if float(s) > score_threshold
    ]
    # Stable descending sort by score matching std::stable_sort in C++.
    candidates.sort(key=lambda item: item[0], reverse=True)
    if top_k > 0 and top_k < len(candidates):
        candidates = candidates[:top_k]

    kept: List[int] = []
    for _, cand_idx in candidates:
        cand_box = boxes_xywh[cand_idx]
        keep = True
        for kept_idx in kept:
            if _rect_iou_xywh(cand_box, boxes_xywh[kept_idx]) > nms_threshold:
                keep = False
                break
        if keep:
            kept.append(cand_idx)
    return kept


def _box_iou_matrix_xyxy(boxes_a: np.ndarray, boxes_b: np.ndarray) -> np.ndarray:
    """Compute pairwise IoU matrix between (M, 4) and (N, 4) xyxy float arrays."""
    if boxes_a.size == 0 or boxes_b.size == 0:
        return np.zeros((len(boxes_a), len(boxes_b)), dtype=np.float64)
    a = np.asarray(boxes_a, dtype=np.float64)
    b = np.asarray(boxes_b, dtype=np.float64)
    x1 = np.maximum(a[:, None, 0], b[None, :, 0])
    y1 = np.maximum(a[:, None, 1], b[None, :, 1])
    x2 = np.minimum(a[:, None, 2], b[None, :, 2])
    y2 = np.minimum(a[:, None, 3], b[None, :, 3])
    inter = np.maximum(0.0, x2 - x1) * np.maximum(0.0, y2 - y1)
    area_a = np.maximum(0.0, a[:, 2] - a[:, 0]) * np.maximum(0.0, a[:, 3] - a[:, 1])
    area_b = np.maximum(0.0, b[:, 2] - b[:, 0]) * np.maximum(0.0, b[:, 3] - b[:, 1])
    union = area_a[:, None] + area_b[None, :] - inter
    return np.where(union > 0.0, inter / np.maximum(union, 1e-12), 0.0)


def compute_ap_101(recalls: np.ndarray, precisions: np.ndarray) -> float:
    """Compute COCO-style 101-point interpolated Average Precision."""
    if recalls.size == 0 or precisions.size == 0:
        return 0.0
    mpre = np.maximum.accumulate(precisions[::-1])[::-1]
    recall_thresholds = np.linspace(0.0, 1.0, 101, dtype=np.float64)
    ap_sum = 0.0
    for thr in recall_thresholds:
        idx = int(np.searchsorted(recalls, thr, side="left"))
        if idx < mpre.size:
            ap_sum += float(mpre[idx])
    return ap_sum / 101.0


def compute_yolo_metrics(
    gt_per_image: Sequence[List[Tuple[int, float, float, float, float]]],
    pred_sweep_per_image: Sequence[List[Tuple[int, float, float, float, float, float]]],
    pred_op_per_image: Sequence[List[Tuple[int, float, float, float, float, float]]],
    class_names: Optional[Sequence[str]] = None,
    op_iou_threshold: float = 0.5,
) -> Tuple[Dict[str, Any], List[float]]:
    """Compute YOLO mAP@50, mAP@50-95, operating-point P/R/F1, and per-class Recall.

    Args:
        gt_per_image: Per-image GT list of (cls_id, x1, y1, x2, y2).
        pred_sweep_per_image: Low-conf predictions for mAP: (cls_id, conf, x1, y1, x2, y2).
        pred_op_per_image: Operating-point predictions (conf=0.25): (cls_id, conf, x1, y1, x2, y2).
        class_names: Optional mapping from class index to readable class name.
        op_iou_threshold: IoU threshold for operating-point matching (default 0.5).

    Returns:
        Tuple of (metrics_dict, per_image_f1_scores).
    """
    num_images = len(gt_per_image)
    iou_thresholds = np.linspace(0.50, 0.95, 10, dtype=np.float64)

    # Collect all classes present in GT.
    gt_by_cls_img: Dict[int, Dict[int, np.ndarray]] = {}
    gt_counts_by_cls: Dict[int, int] = {}
    for img_idx, gts in enumerate(gt_per_image):
        grouped: Dict[int, List[Tuple[float, float, float, float]]] = {}
        for cls_id, x1, y1, x2, y2 in gts:
            grouped.setdefault(int(cls_id), []).append((x1, y1, x2, y2))
        for cls_id, boxes in grouped.items():
            gt_by_cls_img.setdefault(cls_id, {})[img_idx] = np.asarray(
                boxes, dtype=np.float64
            )
            gt_counts_by_cls[cls_id] = gt_counts_by_cls.get(cls_id, 0) + len(boxes)

    # Collect sweep predictions grouped by class.
    sweep_by_cls: Dict[int, List[Tuple[float, int, Tuple[float, float, float, float]]]] = {}
    for img_idx, preds in enumerate(pred_sweep_per_image):
        for cls_id, conf, x1, y1, x2, y2 in preds:
            sweep_by_cls.setdefault(int(cls_id), []).append(
                (float(conf), img_idx, (x1, y1, x2, y2))
            )

    ap50_per_cls: Dict[int, float] = {}
    ap50_95_per_cls: Dict[int, float] = {}
    for cls_id, total_gt in sorted(gt_counts_by_cls.items()):
        if total_gt <= 0:
            continue
        cls_preds = sweep_by_cls.get(cls_id, [])
        if not cls_preds:
            ap50_per_cls[cls_id] = 0.0
            ap50_95_per_cls[cls_id] = 0.0
            continue

        cls_preds_sorted = sorted(cls_preds, key=lambda item: item[0], reverse=True)
        n_preds = len(cls_preds_sorted)
        tp_matrix = np.zeros((len(iou_thresholds), n_preds), dtype=np.float64)
        fp_matrix = np.zeros((len(iou_thresholds), n_preds), dtype=np.float64)

        cls_gt_imgs = gt_by_cls_img.get(cls_id, {})
        matched_flags: Dict[Tuple[int, int], np.ndarray] = {
            (t_idx, img_idx): np.zeros(len(boxes), dtype=bool)
            for t_idx in range(len(iou_thresholds))
            for img_idx, boxes in cls_gt_imgs.items()
        }

        for p_idx, (_, img_idx, box_xyxy) in enumerate(cls_preds_sorted):
            gt_boxes = cls_gt_imgs.get(img_idx)
            if gt_boxes is None or len(gt_boxes) == 0:
                fp_matrix[:, p_idx] = 1.0
                continue
            ious = _box_iou_matrix_xyxy(
                np.asarray([box_xyxy], dtype=np.float64), gt_boxes
            )[0]
            for t_idx, thr in enumerate(iou_thresholds):
                flags = matched_flags[(t_idx, img_idx)]
                masked_ious = np.where(flags, -1.0, ious)
                best_gt = int(np.argmax(masked_ious))
                if masked_ious[best_gt] >= thr:
                    flags[best_gt] = True
                    tp_matrix[t_idx, p_idx] = 1.0
                else:
                    fp_matrix[t_idx, p_idx] = 1.0

        aps: List[float] = []
        for t_idx in range(len(iou_thresholds)):
            cum_tp = np.cumsum(tp_matrix[t_idx])
            cum_fp = np.cumsum(fp_matrix[t_idx])
            recalls = cum_tp / float(total_gt)
            precisions = cum_tp / np.maximum(cum_tp + cum_fp, 1e-12)
            aps.append(compute_ap_101(recalls, precisions))
        ap50_per_cls[cls_id] = aps[0]
        ap50_95_per_cls[cls_id] = float(np.mean(aps))

    map50 = float(np.mean(list(ap50_per_cls.values()))) if ap50_per_cls else 0.0
    map50_95 = float(np.mean(list(ap50_95_per_cls.values()))) if ap50_95_per_cls else 0.0

    # Operating-point matching (per image, per class, descending confidence, IoU >= 0.5).
    total_tp = 0
    total_fp = 0
    total_fn = 0
    tp_by_cls: Dict[int, int] = {cls_id: 0 for cls_id in gt_counts_by_cls}
    per_image_f1: List[float] = []

    for img_idx in range(num_images):
        gts = gt_per_image[img_idx]
        preds = pred_op_per_image[img_idx]

        img_gt_by_cls: Dict[int, List[Tuple[float, float, float, float]]] = {}
        for cls_id, x1, y1, x2, y2 in gts:
            img_gt_by_cls.setdefault(int(cls_id), []).append((x1, y1, x2, y2))

        img_pred_by_cls: Dict[int, List[Tuple[float, Tuple[float, float, float, float]]]] = {}
        for cls_id, conf, x1, y1, x2, y2 in preds:
            img_pred_by_cls.setdefault(int(cls_id), []).append(
                (float(conf), (x1, y1, x2, y2))
            )

        img_tp = 0
        img_fp = 0
        img_fn = 0
        all_cls = set(img_gt_by_cls.keys()) | set(img_pred_by_cls.keys())
        for cls_id in sorted(all_cls):
            c_gts = img_gt_by_cls.get(cls_id, [])
            c_preds = sorted(
                img_pred_by_cls.get(cls_id, []), key=lambda item: item[0], reverse=True
            )
            if not c_gts:
                img_fp += len(c_preds)
                continue
            if not c_preds:
                img_fn += len(c_gts)
                continue
            gt_arr = np.asarray(c_gts, dtype=np.float64)
            pred_arr = np.asarray([p[1] for p in c_preds], dtype=np.float64)
            iou_mat = _box_iou_matrix_xyxy(pred_arr, gt_arr)
            matched_gt = np.zeros(len(c_gts), dtype=bool)
            cls_tp = 0
            for p_i in range(len(c_preds)):
                masked = np.where(matched_gt, -1.0, iou_mat[p_i])
                best_g = int(np.argmax(masked))
                if masked[best_g] >= op_iou_threshold:
                    matched_gt[best_g] = True
                    cls_tp += 1
                else:
                    img_fp += 1
            img_tp += cls_tp
            img_fn += len(c_gts) - cls_tp
            tp_by_cls[cls_id] = tp_by_cls.get(cls_id, 0) + cls_tp

        total_tp += img_tp
        total_fp += img_fp
        total_fn += img_fn
        _, _, f1_i = _safe_prf(img_tp, img_fp, img_fn)
        per_image_f1.append(f1_i)

    precision, recall, f1 = _safe_prf(total_tp, total_fp, total_fn)

    per_class_recall: Dict[str, float] = {}
    per_class_ap50: Dict[str, float] = {}
    per_class_gt_count: Dict[str, int] = {}
    for cls_id in sorted(gt_counts_by_cls.keys()):
        label = (
            class_names[cls_id]
            if class_names is not None and 0 <= cls_id < len(class_names)
            else f"class_{cls_id}"
        )
        gt_n = gt_counts_by_cls[cls_id]
        per_class_recall[label] = _safe_div(tp_by_cls.get(cls_id, 0), gt_n, 0.0)
        per_class_ap50[label] = float(ap50_per_cls.get(cls_id, 0.0))
        per_class_gt_count[label] = int(gt_n)

    worst_class_recall = (
        min(per_class_recall.values()) if per_class_recall else 1.0
    )

    metrics: Dict[str, Any] = {
        "precision": float(precision),
        "recall": float(recall),
        "f1": float(f1),
        "map50": float(map50),
        "map50_95": float(map50_95),
        "worst_class_recall": float(worst_class_recall),
        "per_class_recall": per_class_recall,
        "per_class_ap50": per_class_ap50,
        "per_class_gt_count": per_class_gt_count,
        "tp": int(total_tp),
        "fp": int(total_fp),
        "fn": int(total_fn),
        "num_images": int(num_images),
    }
    return metrics, per_image_f1


def _to_valid_polygon(points: Sequence[Sequence[float]]) -> Optional[Polygon]:
    """Build a valid non-degenerate Shapely Polygon from vertex coordinates."""
    if len(points) < 3:
        return None
    poly = Polygon([(float(p[0]), float(p[1])) for p in points])
    if not poly.is_valid:
        poly = poly.buffer(0)
    if poly.is_empty or poly.area <= 1e-6:
        return None
    return poly


def polygon_iou(poly_a: Polygon, poly_b: Polygon) -> float:
    """Compute IoU between two valid Shapely polygons with bbox pre-check."""
    ax1, ay1, ax2, ay2 = poly_a.bounds
    bx1, by1, bx2, by2 = poly_b.bounds
    if ax2 <= bx1 or bx2 <= ax1 or ay2 <= by1 or by2 <= ay1:
        return 0.0
    inter_area = float(poly_a.intersection(poly_b).area)
    if inter_area <= 0.0:
        return 0.0
    union_area = float(poly_a.area) + float(poly_b.area) - inter_area
    if union_area <= 0.0:
        return 0.0
    return inter_area / union_area


def compute_det_metrics(
    gt_polygons_per_image: Sequence[Sequence[Sequence[Sequence[float]]]],
    pred_boxes_per_image: Sequence[Sequence[Tuple[List[List[int]], float]]],
    iou_threshold: float = 0.5,
) -> Tuple[Dict[str, Any], List[Tuple[float, int, int, int]]]:
    """Compute polygon detection Precision, Recall, and Hmean via greedy IoU matching."""
    total_tp = 0
    total_fp = 0
    total_fn = 0
    per_image_stats: List[Tuple[float, int, int, int]] = []

    for gt_raw_list, pred_raw_list in zip(gt_polygons_per_image, pred_boxes_per_image):
        gt_polys: List[Polygon] = []
        for pts in gt_raw_list:
            poly = _to_valid_polygon(pts)
            if poly is not None:
                gt_polys.append(poly)

        pred_polys: List[Tuple[Polygon, float]] = []
        for pts, score in pred_raw_list:
            poly = _to_valid_polygon(pts)
            if poly is not None:
                pred_polys.append((poly, float(score)))

        if not gt_polys and not pred_polys:
            per_image_stats.append((1.0, 0, 0, 0))
            continue
        if not gt_polys:
            fp = len(pred_polys)
            total_fp += fp
            per_image_stats.append((0.0, 0, fp, 0))
            continue
        if not pred_polys:
            fn = len(gt_polys)
            total_fn += fn
            per_image_stats.append((0.0, 0, 0, fn))
            continue

        pairs: List[Tuple[float, float, int, int]] = []
        for p_idx, (p_poly, p_score) in enumerate(pred_polys):
            for g_idx, g_poly in enumerate(gt_polys):
                iou = polygon_iou(p_poly, g_poly)
                if iou >= iou_threshold:
                    pairs.append((iou, p_score, p_idx, g_idx))

        pairs.sort(key=lambda item: (item[0], item[1]), reverse=True)
        matched_pred: set = set()
        matched_gt: set = set()
        img_tp = 0
        for _, _, p_idx, g_idx in pairs:
            if p_idx in matched_pred or g_idx in matched_gt:
                continue
            matched_pred.add(p_idx)
            matched_gt.add(g_idx)
            img_tp += 1

        img_fp = len(pred_polys) - img_tp
        img_fn = len(gt_polys) - img_tp
        total_tp += img_tp
        total_fp += img_fp
        total_fn += img_fn
        _, _, hmean_i = _safe_prf(img_tp, img_fp, img_fn)
        per_image_stats.append((hmean_i, img_tp, img_fp, img_fn))

    precision, recall, hmean = _safe_prf(total_tp, total_fp, total_fn)
    metrics: Dict[str, Any] = {
        "precision": float(precision),
        "recall": float(recall),
        "hmean": float(hmean),
        "f1": float(hmean),
        "tp": int(total_tp),
        "fp": int(total_fp),
        "fn": int(total_fn),
        "num_images": int(len(gt_polygons_per_image)),
    }
    return metrics, per_image_stats


def compute_cls_metrics(
    gt_labels: Sequence[int],
    pred_labels: Sequence[int],
) -> Dict[str, Any]:
    """Compute binary orientation classification Precision, Recall, F1, and Accuracy."""
    tp = 0
    fp = 0
    fn = 0
    tn = 0
    for gt, pred in zip(gt_labels, pred_labels):
        g = int(gt)
        p = int(pred)
        if p == 1 and g == 1:
            tp += 1
        elif p == 1 and g == 0:
            fp += 1
        elif p == 0 and g == 1:
            fn += 1
        else:
            tn += 1

    total = tp + fp + fn + tn
    accuracy = float(tp + tn) / float(total) if total > 0 else 1.0
    precision, recall, f1 = _safe_prf(tp, fp, fn)
    return {
        "precision": float(precision),
        "recall": float(recall),
        "f1": float(f1),
        "accuracy": float(accuracy),
        "tp": int(tp),
        "fp": int(fp),
        "fn": int(fn),
        "tn": int(tn),
        "num_samples": int(total),
    }


def levenshtein_alignment(gt: str, pred: str) -> Tuple[int, int, int, int]:
    """Compute Levenshtein edit distance and optimal-alignment char TP/FP/FN.

    Among all minimum-edit-distance alignments, maximizes matched characters (TP)
    so TP + FP == len(pred) and TP + FN == len(gt).

    Returns:
        Tuple of (edit_dist, tp, fp, fn).
    """
    m = len(gt)
    n = len(pred)
    if gt == pred:
        return 0, m, 0, 0
    if m == 0:
        return n, 0, n, 0
    if n == 0:
        return m, 0, 0, m

    bias = min(m, n)
    shift = max(16, (bias + 2).bit_length())
    mask = (1 << shift) - 1
    step_cost = 1 << shift

    prev = [(j << shift) + bias for j in range(n + 1)]
    for i, gc in enumerate(gt, 1):
        curr = [0] * (n + 1)
        curr[0] = (i << shift) + bias
        for j, pc in enumerate(pred, 1):
            diag = prev[j - 1] - 1 if gc == pc else prev[j - 1] + step_cost
            delete = prev[j] + step_cost
            insert = curr[j - 1] + step_cost
            best = diag if diag <= delete else delete
            if insert < best:
                best = insert
            curr[j] = best
        prev = curr

    final = prev[n]
    edit_dist = final >> shift
    tp = bias - (final & mask)
    fp = n - tp
    fn = m - tp
    return int(edit_dist), int(tp), int(fp), int(fn)


def compute_rec_metrics(
    gt_texts: Sequence[str],
    pred_texts: Sequence[str],
    subsets: Optional[Sequence[Optional[str]]] = None,
) -> Tuple[Dict[str, Any], List[Tuple[int, float]]]:
    """Compute OCR recognition char P/R, 1-CER, 1-NED, Exact Match, and battle_digits."""
    total_tp = 0
    total_fp = 0
    total_fn = 0
    total_edit_dist = 0
    total_gt_len = 0
    total_pred_len = 0
    ned_sims: List[float] = []
    exact_hits = 0
    per_sample_errors: List[Tuple[int, float]] = []

    battle_total = 0
    battle_exact = 0

    for idx, (gt, pred) in enumerate(zip(gt_texts, pred_texts)):
        edit_dist, tp, fp, fn = levenshtein_alignment(gt, pred)
        total_tp += tp
        total_fp += fp
        total_fn += fn
        total_edit_dist += edit_dist
        total_gt_len += len(gt)
        total_pred_len += len(pred)

        max_len = max(len(gt), len(pred))
        ned = float(edit_dist) / float(max_len) if max_len > 0 else 0.0
        ned_sims.append(1.0 - ned)
        is_exact = pred == gt
        if is_exact:
            exact_hits += 1
        per_sample_errors.append((edit_dist, ned))

        if subsets is not None and subsets[idx] == "battle_digits":
            battle_total += 1
            if is_exact:
                battle_exact += 1

    num_samples = len(gt_texts)
    char_precision, char_recall, char_f1 = _safe_prf(total_tp, total_fp, total_fn)
    cer = float(total_edit_dist) / float(max(1, total_gt_len))
    one_minus_cer = 1.0 - cer
    one_minus_ned = float(np.mean(ned_sims)) if ned_sims else 1.0
    exact_match = float(exact_hits) / float(num_samples) if num_samples > 0 else 1.0

    metrics: Dict[str, Any] = {
        "char_precision": float(char_precision),
        "char_recall": float(char_recall),
        "char_f1": float(char_f1),
        "cer": float(cer),
        "one_minus_cer": float(one_minus_cer),
        "one_minus_ned": float(one_minus_ned),
        "exact_match": float(exact_match),
        "num_samples": int(num_samples),
        "total_gt_chars": int(total_gt_len),
        "total_pred_chars": int(total_pred_len),
        "total_edit_dist": int(total_edit_dist),
    }
    if battle_total > 0:
        metrics["battle_digits_exact_match"] = float(battle_exact) / float(battle_total)
        metrics["battle_digits_count"] = int(battle_total)
        metrics["battle_digits_mismatches"] = int(battle_total - battle_exact)

    return metrics, per_sample_errors


class ImageCalibrationDataReader(CalibrationDataReader):
    """Rewindable ONNX Runtime CalibrationDataReader backed by BaseEvaluator.preprocess."""

    def __init__(
        self,
        evaluator: BaseEvaluator,
        input_name: str,
        calib_items: Sequence[Dict[str, Any]],
        max_samples: Optional[int] = None,
    ) -> None:
        self._evaluator = evaluator
        self._input_name = str(input_name)
        items = list(calib_items)
        if max_samples is not None and max_samples > 0 and len(items) > max_samples:
            # Uniform strided subsampling preserves public/BAAS domain balance.
            n = len(items)
            indices = [int(i * n / max_samples) for i in range(max_samples)]
            items = [items[idx] for idx in indices]
        self._items: List[Dict[str, Any]] = items
        self._start = 0
        self._end = len(self._items)
        self._idx = 0

    def get_next(self) -> Optional[Dict[str, np.ndarray]]:
        if self._idx >= self._end:
            return None
        item = self._items[self._idx]
        self._idx += 1
        img = load_image_bgr(item["image_path"])
        tensor = self._evaluator.preprocess(img)
        return {self._input_name: tensor}

    def rewind(self) -> None:
        """Reset iteration cursor to the start of the active calibration range."""
        self._idx = self._start

    def __len__(self) -> int:
        return max(0, self._end - self._start)

    def set_range(self, start_index: int, end_index: int) -> None:
        n = len(self._items)
        self._start = max(0, min(int(start_index), n))
        self._end = max(self._start, min(int(end_index), n))
        self._idx = self._start

    def get_item_ids(self) -> List[str]:
        return [str(item.get("id", idx)) for idx, item in enumerate(self._items[self._start:self._end])]


class BaseEvaluator(ABC):
    """Abstract base class for BAAS_Cpp-parity ONNX model evaluators."""

    def __init__(self, spec: ModelSpec) -> None:
        self.spec = spec

    @abstractmethod
    def preprocess(self, image_bgr: np.ndarray) -> np.ndarray:
        """Convert BGR uint8 image to (1, 3, H, W) float32 NCHW tensor."""

    @abstractmethod
    def _default_dummy_input(self) -> np.ndarray:
        """Return a valid dummy input tensor when no sample inputs are supplied."""

    @abstractmethod
    def _evaluate_split(
        self,
        session: ort.InferenceSession,
        input_name: str,
        items: Sequence[Dict[str, Any]],
        split_name: str,
        teacher_cache: Optional[Dict[str, Any]],
        capture_inputs: List[np.ndarray],
        max_capture: int,
    ) -> Tuple[Dict[str, Any], Dict[str, Any], List[Tuple[float, str]], List[Dict[str, Any]]]:
        """Evaluate one split and return (metrics, outputs_by_id, scored_errors, diffs)."""

    def make_calibration_reader(
        self,
        input_name: str,
        calib_items: List[Dict[str, Any]],
        max_samples: Optional[int] = None,
    ) -> ImageCalibrationDataReader:
        """Create a reusable, rewindable ORT CalibrationDataReader."""
        return ImageCalibrationDataReader(
            evaluator=self,
            input_name=input_name,
            calib_items=calib_items,
            max_samples=max_samples,
        )

    def _benchmark_session(
        self,
        session: ort.InferenceSession,
        sample_inputs: Sequence[np.ndarray],
        warmup: int = 10,
        runs: int = 50,
    ) -> Dict[str, float]:
        """Run warmup and timed inference passes on an existing ORT session."""
        if runs <= 0:
            return {"mean": 0.0, "p50": 0.0, "p90": 0.0}
        inputs = list(sample_inputs) if sample_inputs else [self._default_dummy_input()]
        input_name = session.get_inputs()[0].name
        n_inputs = len(inputs)

        for i in range(max(0, int(warmup))):
            session.run(None, {input_name: inputs[i % n_inputs]})

        times_ms: List[float] = []
        for i in range(int(runs)):
            inp = inputs[i % n_inputs]
            t0 = time.perf_counter()
            session.run(None, {input_name: inp})
            times_ms.append((time.perf_counter() - t0) * 1000.0)

        arr = np.asarray(times_ms, dtype=np.float64)
        return {
            "mean": float(np.mean(arr)),
            "p50": float(np.percentile(arr, 50.0)),
            "p90": float(np.percentile(arr, 90.0)),
        }

    def benchmark_latency(
        self,
        onnx_path: Path,
        sample_inputs: List[np.ndarray],
        intra_threads: int = 4,
        warmup: int = 10,
        runs: int = 50,
    ) -> Dict[str, float]:
        """Measure CPU inference latency (mean, p50, p90 ms) for an ONNX model."""
        session = _create_cpu_session(onnx_path, intra_threads=intra_threads)
        return self._benchmark_session(
            session=session,
            sample_inputs=sample_inputs,
            warmup=warmup,
            runs=runs,
        )

    def evaluate(
        self,
        onnx_path: Path,
        eval_public: List[Dict[str, Any]],
        eval_baas: List[Dict[str, Any]],
        fp32_teacher_cache: Optional[Dict[str, Any]] = None,
        intra_threads: int = 4,
        latency_runs: int = 30,
    ) -> Dict[str, Any]:
        """Evaluate an ONNX model on public and BAAS splits plus CPU latency."""
        model_path = Path(onnx_path)
        session = _create_cpu_session(model_path, intra_threads=intra_threads)
        input_name = session.get_inputs()[0].name

        captured_inputs: List[np.ndarray] = []
        all_scored_errors: List[Tuple[float, str]] = []
        all_diffs: List[Dict[str, Any]] = []
        teacher_outputs: Dict[str, Any] = {}

        metrics_public: Dict[str, Any] = {}
        if eval_public:
            metrics_public, pub_outputs, pub_errors, pub_diffs = self._evaluate_split(
                session=session,
                input_name=input_name,
                items=eval_public,
                split_name="public",
                teacher_cache=fp32_teacher_cache,
                capture_inputs=captured_inputs,
                max_capture=4,
            )
            all_scored_errors.extend(pub_errors)
            all_diffs.extend(pub_diffs)
            # Only populate teacher_outputs from public if items requested fp32_teacher.
            for item in eval_public:
                if item.get("gt_mode") == "fp32_teacher":
                    item_id = str(item["id"])
                    if item_id in pub_outputs:
                        teacher_outputs[item_id] = pub_outputs[item_id]

        metrics_baas: Dict[str, Any] = {}
        if eval_baas:
            metrics_baas, baas_outputs, baas_errors, baas_diffs = self._evaluate_split(
                session=session,
                input_name=input_name,
                items=eval_baas,
                split_name="baas",
                teacher_cache=fp32_teacher_cache,
                capture_inputs=captured_inputs,
                max_capture=8,
            )
            teacher_outputs.update(baas_outputs)
            all_scored_errors.extend(baas_errors)
            all_diffs.extend(baas_diffs)

        warmup_iters = min(10, max(3, latency_runs // 3)) if latency_runs > 0 else 0
        latency_ms = self._benchmark_session(
            session=session,
            sample_inputs=captured_inputs,
            warmup=warmup_iters,
            runs=latency_runs,
        )

        # Sort worst errors descending by severity; keep unique top 50 sample IDs.
        all_scored_errors.sort(key=lambda item: item[0], reverse=True)
        worst_sample_ids: List[str] = []
        seen_ids: set = set()
        for err_score, item_id in all_scored_errors:
            if item_id in seen_ids:
                continue
            seen_ids.add(item_id)
            worst_sample_ids.append(item_id)
            if len(worst_sample_ids) >= 50:
                break

        # Sort sample_diffs by explicit severity key descending and export top 20.
        all_diffs.sort(key=lambda d: float(d.get("_severity", 0.0)), reverse=True)
        sample_diffs: List[Dict[str, Any]] = []
        for diff in all_diffs[:20]:
            cleaned = {k: v for k, v in diff.items() if not k.startswith("_")}
            sample_diffs.append(cleaned)

        return {
            "metrics_public": metrics_public,
            "metrics_baas": metrics_baas,
            "latency_ms": latency_ms,
            "size_bytes": int(model_path.stat().st_size),
            "teacher_outputs": teacher_outputs,
            "worst_sample_ids": worst_sample_ids,
            "sample_diffs": sample_diffs,
        }

    @staticmethod
    def check_gates(
        fp32_result: Dict[str, Any],
        cand_result: Dict[str, Any],
        spec: ModelSpec,
        check_latency: bool = True,
    ) -> Dict[str, Any]:
        """Evaluate candidate quantization results against ModelSpec acceptance gates."""
        eps = 1e-12
        deltas: Dict[str, float] = {}
        failures: List[str] = []
        accuracy_passed = True

        splits = (
            ("public", "metrics_public"),
            ("baas", "metrics_baas"),
        )

        for gate_key, max_drop in spec.gates.items():
            metric_key = GATE_METRIC_MAP.get(gate_key)
            if metric_key is None:
                raise KeyError(f"Unsupported gate key in ModelSpec.gates: {gate_key}")

            split_drops: List[float] = []
            for split_label, result_key in splits:
                fp32_m = fp32_result.get(result_key) or {}
                cand_m = cand_result.get(result_key) or {}
                if not fp32_m or not cand_m:
                    continue

                if gate_key == "worst_class_recall_drop":
                    fp32_pcr = fp32_m.get("per_class_recall")
                    cand_pcr = cand_m.get("per_class_recall")
                    if isinstance(fp32_pcr, dict) and isinstance(cand_pcr, dict) and fp32_pcr:
                        common_cls = [c for c in fp32_pcr if c in cand_pcr]
                        if not common_cls:
                            continue
                        worst_cls = max(
                            common_cls,
                            key=lambda c: float(fp32_pcr[c]) - float(cand_pcr[c]),
                        )
                        fp32_val = float(fp32_pcr[worst_cls])
                        cand_val = float(cand_pcr[worst_cls])
                        drop = fp32_val - cand_val
                        detail_tag = f" class={worst_cls}"
                    elif metric_key in fp32_m and metric_key in cand_m:
                        fp32_val = float(fp32_m[metric_key])
                        cand_val = float(cand_m[metric_key])
                        drop = fp32_val - cand_val
                        detail_tag = ""
                    else:
                        continue
                else:
                    if metric_key not in fp32_m or metric_key not in cand_m:
                        continue
                    fp32_val = float(fp32_m[metric_key])
                    cand_val = float(cand_m[metric_key])
                    drop = fp32_val - cand_val
                    detail_tag = ""

                deltas[f"{split_label}.{gate_key}"] = float(drop)
                split_drops.append(float(drop))
                if drop > float(max_drop) + eps:
                    accuracy_passed = False
                    failures.append(
                        f"{split_label}.{gate_key}: drop={drop:.6f} > limit={float(max_drop):.6f} "
                        f"(fp32={fp32_val:.6f}, cand={cand_val:.6f}{detail_tag})"
                    )

            if split_drops:
                deltas[gate_key] = float(max(split_drops))

        fp32_lat = float((fp32_result.get("latency_ms") or {}).get("mean", 0.0))
        cand_lat = float((cand_result.get("latency_ms") or {}).get("mean", 0.0))
        if fp32_lat > 0.0 and cand_lat > 0.0:
            ratio = cand_lat / fp32_lat
            deltas["latency_mean_ms_fp32"] = fp32_lat
            deltas["latency_mean_ms_cand"] = cand_lat
            deltas["latency_ratio"] = float(ratio)
            deltas["latency_speedup"] = float(fp32_lat / cand_lat)
            deltas["latency_delta_ms"] = float(cand_lat - fp32_lat)
            if check_latency:
                latency_passed = cand_lat <= fp32_lat + 1e-9
                if not latency_passed:
                    failures.append(
                        f"latency: cand_mean={cand_lat:.3f}ms > fp32_mean={fp32_lat:.3f}ms "
                        f"(ratio={ratio:.3f}x)"
                    )
            else:
                latency_passed = True
        else:
            latency_passed = True

        # Compute higher-is-better composite primary_score across active splits.
        primary_keys = TASK_PRIMARY_METRICS.get(spec.task, ())
        split_scores: List[float] = []
        for _, result_key in splits:
            cand_m = cand_result.get(result_key) or {}
            if not cand_m:
                continue
            vals = [float(cand_m[k]) for k in primary_keys if k in cand_m]
            if vals:
                split_scores.append(float(np.mean(vals)))
        primary_score = float(np.mean(split_scores)) if split_scores else 0.0

        return {
            "passed": bool(accuracy_passed and latency_passed),
            "accuracy_passed": bool(accuracy_passed),
            "latency_passed": bool(latency_passed),
            "deltas": deltas,
            "failures": failures,
            "primary_score": primary_score,
        }


class YoloEvaluator(BaseEvaluator):
    """Pixel-exact BAAS_Yolo_v8 evaluator matching src/yolo/BAAS_yolo.cpp."""

    IMG_SIZE = 640
    OP_CONF_THRESHOLD = 0.25
    SWEEP_CONF_THRESHOLD = 0.001
    IOU_THRESHOLD = 0.45
    MAX_SWEEP_DETS_PER_IMAGE = 300

    def __init__(self, spec: ModelSpec) -> None:
        super().__init__(spec)
        self.class_names: List[str] = _load_yolo_class_names(spec.yaml_path)

    def _preprocess_with_scale(self, image_bgr: np.ndarray) -> Tuple[np.ndarray, float]:
        """Preprocess matching BAAS_Yolo_v8::preprocess_input_image + fill_blob_from_image."""
        if image_bgr.ndim == 2:
            rgb = cv2.cvtColor(image_bgr, cv2.COLOR_GRAY2RGB)
        elif image_bgr.ndim == 3 and image_bgr.shape[2] == 4:
            rgb = cv2.cvtColor(image_bgr, cv2.COLOR_BGRA2RGB)
        elif image_bgr.ndim == 3 and image_bgr.shape[2] == 3:
            rgb = cv2.cvtColor(image_bgr, cv2.COLOR_BGR2RGB)
        else:
            raise ValueError(f"Unsupported YOLO image shape: {image_bgr.shape}")

        orig_h, orig_w = image_bgr.shape[:2]
        target = np.float32(self.IMG_SIZE)
        if orig_w >= orig_h:
            resize_scale = np.float32(orig_w) / target
            new_w = self.IMG_SIZE
            new_h = max(1, int(np.float32(orig_h) / resize_scale))
        else:
            resize_scale = np.float32(orig_h) / target
            new_w = max(1, int(np.float32(orig_w) / resize_scale))
            new_h = self.IMG_SIZE

        resized = cv2.resize(rgb, (new_w, new_h), interpolation=cv2.INTER_LINEAR)
        canvas = np.zeros((self.IMG_SIZE, self.IMG_SIZE, 3), dtype=np.uint8)
        canvas[:new_h, :new_w] = resized

        blob = canvas.astype(np.float32) / np.float32(255.0)
        chw = np.transpose(blob, (2, 0, 1))
        return np.ascontiguousarray(chw[np.newaxis, ...], dtype=np.float32), float(resize_scale)

    def preprocess(self, image_bgr: np.ndarray) -> np.ndarray:
        tensor, _ = self._preprocess_with_scale(image_bgr)
        return tensor

    def _default_dummy_input(self) -> np.ndarray:
        return np.zeros((1, 3, self.IMG_SIZE, self.IMG_SIZE), dtype=np.float32)

    def postprocess(
        self,
        raw_output: np.ndarray,
        resize_scale: float,
        conf_threshold: float,
        iou_threshold: float = IOU_THRESHOLD,
        max_dets: int = 0,
    ) -> List[Tuple[int, float, float, float, float, float]]:
        """Decode [1, 21, N] output with per-class GROUP_NMS matching BAAS_yolo.cpp."""
        # Transpose [1, 4+C, N] -> [N, 4+C] matching cv::Mat(signalResultNum, strideNum).t()
        out = np.asarray(raw_output, dtype=np.float32)
        if out.ndim == 3:
            out = out[0]
        transposed = out.T  # [N, signalResultNum]
        num_classes = (
            len(self.class_names)
            if self.class_names
            else int(transposed.shape[1] - 4)
        )
        cls_scores = transposed[:, 4 : 4 + num_classes]
        cls_ids = np.argmax(cls_scores, axis=1)
        max_scores = cls_scores[np.arange(transposed.shape[0]), cls_ids]

        keep_mask = max_scores > np.float32(conf_threshold)
        if not np.any(keep_mask):
            return []

        kept_rows = transposed[keep_mask]
        kept_cls = cls_ids[keep_mask]
        kept_scores = max_scores[keep_mask]

        scale_f = np.float32(resize_scale)
        cx = kept_rows[:, 0]
        cy = kept_rows[:, 1]
        bw = kept_rows[:, 2]
        bh = kept_rows[:, 3]

        # Match C++ static_cast<int>(...) truncation toward zero.
        lefts = np.trunc((cx - np.float32(0.5) * bw) * scale_f).astype(np.int32)
        tops = np.trunc((cy - np.float32(0.5) * bh) * scale_f).astype(np.int32)
        widths = np.trunc(bw * scale_f).astype(np.int32)
        heights = np.trunc(bh * scale_f).astype(np.int32)

        # Group by class_id in ascending class order matching std::map<int, ...>.
        detections: List[Tuple[int, float, float, float, float, float]] = []
        unique_classes = np.unique(kept_cls)
        for cls_id in unique_classes:
            idx = np.where(kept_cls == cls_id)[0]
            cls_boxes = [
                (int(lefts[i]), int(tops[i]), int(widths[i]), int(heights[i]))
                for i in idx
            ]
            cls_confs = [float(kept_scores[i]) for i in idx]
            nms_indices = baas_nms_boxes(
                cls_boxes,
                cls_confs,
                score_threshold=conf_threshold,
                nms_threshold=iou_threshold,
            )
            for keep_i in nms_indices:
                x, y, w, h = cls_boxes[keep_i]
                detections.append(
                    (
                        int(cls_id),
                        float(cls_confs[keep_i]),
                        float(x),
                        float(y),
                        float(x + w),
                        float(y + h),
                    )
                )

        if max_dets > 0 and len(detections) > max_dets:
            detections.sort(key=lambda item: item[1], reverse=True)
            detections = detections[:max_dets]
        return detections

    @staticmethod
    def _parse_gt_boxes(
        item: Dict[str, Any],
        orig_w: int,
        orig_h: int,
        teacher_entry: Optional[Dict[str, Any]],
    ) -> List[Tuple[int, float, float, float, float]]:
        """Extract GT pixel xyxy boxes from manifest item or FP32 teacher cache."""
        if item.get("gt_mode") == "fp32_teacher" and teacher_entry is not None:
            return [
                (int(b[0]), float(b[1]), float(b[2]), float(b[3]), float(b[4]))
                for b in teacher_entry.get("boxes", [])
            ]
        gt_boxes: List[Tuple[int, float, float, float, float]] = []
        for row in item.get("boxes", []):
            cls_id = int(row[0])
            cx = float(row[1]) * float(orig_w)
            cy = float(row[2]) * float(orig_h)
            bw = float(row[3]) * float(orig_w)
            bh = float(row[4]) * float(orig_h)
            gt_boxes.append(
                (cls_id, cx - 0.5 * bw, cy - 0.5 * bh, cx + 0.5 * bw, cy + 0.5 * bh)
            )
        return gt_boxes

    def _evaluate_split(
        self,
        session: ort.InferenceSession,
        input_name: str,
        items: Sequence[Dict[str, Any]],
        split_name: str,
        teacher_cache: Optional[Dict[str, Any]],
        capture_inputs: List[np.ndarray],
        max_capture: int,
    ) -> Tuple[Dict[str, Any], Dict[str, Any], List[Tuple[float, str]], List[Dict[str, Any]]]:
        gt_per_image: List[List[Tuple[int, float, float, float, float]]] = []
        pred_sweep_per_image: List[List[Tuple[int, float, float, float, float, float]]] = []
        pred_op_per_image: List[List[Tuple[int, float, float, float, float, float]]] = []
        outputs_by_id: Dict[str, Any] = {}
        item_meta: List[Tuple[str, str]] = []

        for item in items:
            item_id = str(item["id"])
            img_path = str(item["image_path"])
            img = load_image_bgr(img_path)
            orig_h, orig_w = img.shape[:2]
            tensor, resize_scale = self._preprocess_with_scale(img)
            if len(capture_inputs) < max_capture:
                capture_inputs.append(tensor)

            raw_out = session.run(None, {input_name: tensor})[0]
            sweep_dets = self.postprocess(
                raw_out,
                resize_scale=resize_scale,
                conf_threshold=self.SWEEP_CONF_THRESHOLD,
                iou_threshold=self.IOU_THRESHOLD,
                max_dets=self.MAX_SWEEP_DETS_PER_IMAGE,
            )
            op_dets = self.postprocess(
                raw_out,
                resize_scale=resize_scale,
                conf_threshold=self.OP_CONF_THRESHOLD,
                iou_threshold=self.IOU_THRESHOLD,
            )

            serialized_op = {
                "boxes": [
                    [int(c), float(x1), float(y1), float(x2), float(y2), float(conf)]
                    for c, conf, x1, y1, x2, y2 in op_dets
                ]
            }
            outputs_by_id[item_id] = serialized_op

            teacher_entry = (
                teacher_cache.get(item_id)
                if teacher_cache is not None
                else serialized_op
            )
            gt_boxes = self._parse_gt_boxes(item, orig_w, orig_h, teacher_entry)

            gt_per_image.append(gt_boxes)
            pred_sweep_per_image.append(sweep_dets)
            pred_op_per_image.append(op_dets)
            item_meta.append((item_id, img_path))

        metrics, per_image_f1 = compute_yolo_metrics(
            gt_per_image=gt_per_image,
            pred_sweep_per_image=pred_sweep_per_image,
            pred_op_per_image=pred_op_per_image,
            class_names=self.class_names,
            op_iou_threshold=0.5,
        )

        scored_errors: List[Tuple[float, str]] = []
        diffs: List[Dict[str, Any]] = []
        for idx, (item_id, img_path) in enumerate(item_meta):
            err = 1.0 - per_image_f1[idx]
            scored_errors.append((err, item_id))
            if err > 1e-6:
                diffs.append(
                    {
                        "_severity": err,
                        "id": item_id,
                        "split": split_name,
                        "image_path": img_path,
                        "f1": float(per_image_f1[idx]),
                        "gt_count": len(gt_per_image[idx]),
                        "pred_count": len(pred_op_per_image[idx]),
                    }
                )

        return metrics, outputs_by_id, scored_errors, diffs


class OcrDetEvaluator(BaseEvaluator):
    """Pixel-exact DbNet evaluator matching OcrLite.cpp, DbNet.cpp, and OcrUtils.cpp."""

    PADDING = 50
    MAX_SIDE_LEN = 1024
    BOX_SCORE_THRESH = 0.5
    BOX_THRESH = 0.3
    UNCLIP_RATIO = 1.6
    LONG_SIDE_THRESH = 3
    MAX_CANDIDATES = 1000
    MEAN_VALUES: Tuple[float, float, float] = (
        0.485 * 255.0,
        0.456 * 255.0,
        0.406 * 255.0,
    )
    NORM_VALUES: Tuple[float, float, float] = (
        1.0 / 0.229 / 255.0,
        1.0 / 0.224 / 255.0,
        1.0 / 0.225 / 255.0,
    )

    @staticmethod
    def _make_padding(src_bgr: np.ndarray, padding: int) -> np.ndarray:
        """White constant border padding matching OcrLite.cpp::makePadding."""
        if padding <= 0:
            return src_bgr.copy()
        return cv2.copyMakeBorder(
            src_bgr,
            padding,
            padding,
            padding,
            padding,
            cv2.BORDER_ISOLATED,
            value=(255, 255, 255),
        )

    @staticmethod
    def _get_scale_param(padded_bgr: np.ndarray, target_size: int) -> Dict[str, Any]:
        """Compute resize dimensions matching OcrUtils.cpp::getScaleParam."""
        src_h, src_w = padded_bgr.shape[:2]
        if src_w > src_h:
            ratio = np.float32(target_size) / np.float32(src_w)
        else:
            ratio = np.float32(target_size) / np.float32(src_h)
        dst_w = int(np.float32(src_w) * ratio)
        dst_h = int(np.float32(src_h) * ratio)
        if dst_w % 32 != 0:
            dst_w = max((dst_w // 32) * 32, 32)
        if dst_h % 32 != 0:
            dst_h = max((dst_h // 32) * 32, 32)
        ratio_w = float(np.float32(dst_w) / np.float32(src_w))
        ratio_h = float(np.float32(dst_h) / np.float32(src_h))
        return {
            "src_w": src_w,
            "src_h": src_h,
            "dst_w": dst_w,
            "dst_h": dst_h,
            "ratio_w": ratio_w,
            "ratio_h": ratio_h,
        }

    def _preprocess_with_meta(
        self, image_bgr: np.ndarray
    ) -> Tuple[np.ndarray, Dict[str, Any]]:
        """Preprocess BGR image directly (NO BGR->RGB!) matching OcrLite + DbNet."""
        src = _ensure_bgr(image_bgr)
        orig_h, orig_w = src.shape[:2]
        origin_max_side = max(orig_w, orig_h)
        if self.MAX_SIDE_LEN <= 0 or self.MAX_SIDE_LEN > origin_max_side:
            resize = origin_max_side
        else:
            resize = self.MAX_SIDE_LEN
        resize += 2 * self.PADDING

        padded = self._make_padding(src, self.PADDING)
        scale = self._get_scale_param(padded, resize)
        scale["orig_w"] = orig_w
        scale["orig_h"] = orig_h

        src_resize = cv2.resize(
            padded,
            (scale["dst_w"], scale["dst_h"]),
            interpolation=cv2.INTER_LINEAR,
        )
        tensor = _subtract_mean_normalize(
            src_resize, self.MEAN_VALUES, self.NORM_VALUES
        )
        return tensor, scale

    def preprocess(self, image_bgr: np.ndarray) -> np.ndarray:
        tensor, _ = self._preprocess_with_meta(image_bgr)
        return tensor

    def _default_dummy_input(self) -> np.ndarray:
        return np.zeros((1, 3, 736, 1280), dtype=np.float32)

    @staticmethod
    def _get_min_boxes(
        rotated_rect: Tuple[Tuple[float, float], Tuple[float, float], float],
    ) -> Tuple[List[Tuple[float, float]], float]:
        """Order RotatedRect vertices matching OcrUtils.cpp::getMinBoxes."""
        max_side_len = float(max(rotated_rect[1][0], rotated_rect[1][1]))
        pts = cv2.boxPoints(rotated_rect)  # (4, 2) float32
        ordered = sorted(
            [(float(p[0]), float(p[1])) for p in pts],
            key=lambda pt: pt[0],
        )
        if ordered[1][1] > ordered[0][1]:
            index1, index4 = 0, 1
        else:
            index1, index4 = 1, 0
        if ordered[3][1] > ordered[2][1]:
            index2, index3 = 2, 3
        else:
            index2, index3 = 3, 2
        min_box = [ordered[index1], ordered[index2], ordered[index3], ordered[index4]]
        return min_box, max_side_len

    @staticmethod
    def _box_score_fast(
        box: Sequence[Tuple[float, float]],
        pred_mat: np.ndarray,
    ) -> float:
        """Compute mean probability inside box matching OcrUtils.cpp::boxScoreFast."""
        height, width = pred_mat.shape[:2]
        xs = [p[0] for p in box]
        ys = [p[1] for p in box]
        min_x = max(0, min(int(math.floor(min(xs))), width - 1))
        max_x = max(0, min(int(math.ceil(max(xs))), width - 1))
        min_y = max(0, min(int(math.floor(min(ys))), height - 1))
        max_y = max(0, min(int(math.ceil(max(ys))), height - 1))

        mask = np.zeros((max_y - min_y + 1, max_x - min_x + 1), dtype=np.uint8)
        poly = np.asarray(
            [[int(p[0]) - min_x, int(p[1]) - min_y] for p in box],
            dtype=np.int32,
        )
        cv2.fillPoly(mask, [poly], 1)
        cropped = pred_mat[min_y : max_y + 1, min_x : max_x + 1]
        return float(cv2.mean(cropped, mask)[0])

    @staticmethod
    def _get_contour_unclip_distance(
        box: Sequence[Tuple[float, float]],
        unclip_ratio: float,
    ) -> float:
        """Compute polygon unclip distance matching OcrUtils.cpp::getContourArea."""
        size = len(box)
        area = 0.0
        dist = 0.0
        for i in range(size):
            x1, y1 = box[i]
            x2, y2 = box[(i + 1) % size]
            area += x1 * y2 - y1 * x2
            dist += math.hypot(x1 - x2, y1 - y2)
        area = abs(area / 2.0)
        if dist <= 1e-6:
            return 0.0
        return float(area * unclip_ratio / dist)

    @classmethod
    def _unclip(
        cls,
        box: Sequence[Tuple[float, float]],
        unclip_ratio: float,
    ) -> Tuple[Tuple[float, float], Tuple[float, float], float]:
        """Expand box outward matching OcrUtils.cpp::unClip (ClipperOffset::jtRound)."""
        distance = cls._get_contour_unclip_distance(box, unclip_ratio)
        int_pts = [(int(p[0]), int(p[1])) for p in box]
        if distance <= 0.0:
            return ((0.0, 0.0), (1.0, 1.0), 0.0)

        if pyclipper is not None:
            offset = pyclipper.PyclipperOffset()
            offset.AddPath(
                int_pts,
                pyclipper.JT_ROUND,
                pyclipper.ET_CLOSEDPOLYGON,
            )
            soln = offset.Execute(distance)
            pts: List[List[float]] = []
            for path in soln:
                for pt in path:
                    pts.append([float(pt[0]), float(pt[1])])
            if not pts:
                return ((0.0, 0.0), (1.0, 1.0), 0.0)
            return cv2.minAreaRect(np.asarray(pts, dtype=np.float32))

        poly = Polygon(int_pts)
        if not poly.is_valid:
            poly = poly.buffer(0)
        if poly.is_empty:
            return ((0.0, 0.0), (1.0, 1.0), 0.0)
        expanded = poly.buffer(distance, join_style=1)
        if expanded.is_empty:
            return ((0.0, 0.0), (1.0, 1.0), 0.0)

        coords: List[Tuple[float, float]] = []
        if expanded.geom_type == "Polygon":
            coords.extend(list(expanded.exterior.coords))
        elif expanded.geom_type == "MultiPolygon":
            for geom in expanded.geoms:
                coords.extend(list(geom.exterior.coords))
        if len(coords) < 3:
            return ((0.0, 0.0), (1.0, 1.0), 0.0)
        return cv2.minAreaRect(np.asarray(coords, dtype=np.float32))

    def postprocess(
        self,
        raw_output: np.ndarray,
        scale: Dict[str, Any],
    ) -> List[Tuple[List[List[int]], float]]:
        """Extract original-image text polygons matching DbNet.cpp + OcrLite.cpp."""
        pred_mat = np.ascontiguousarray(raw_output[0, 0], dtype=np.float32)
        cbuf_mat = np.clip(pred_mat * np.float32(255.0), 0.0, 255.0).astype(np.uint8)
        _, threshold_mat = cv2.threshold(
            cbuf_mat,
            float(self.BOX_THRESH) * 255.0,
            255.0,
            cv2.THRESH_BINARY,
        )
        dilate_elem = cv2.getStructuringElement(cv2.MORPH_RECT, (2, 2))
        dilate_mat = cv2.dilate(threshold_mat, dilate_elem)

        contours, _ = cv2.findContours(
            dilate_mat,
            cv2.RETR_LIST,
            cv2.CHAIN_APPROX_SIMPLE,
        )

        num_contours = min(len(contours), self.MAX_CANDIDATES)
        rs_boxes: List[Tuple[List[List[int]], float]] = []
        src_w = int(scale["src_w"])
        src_h = int(scale["src_h"])
        orig_w = int(scale["orig_w"])
        orig_h = int(scale["orig_h"])
        ratio_w = float(scale["ratio_w"])
        ratio_h = float(scale["ratio_h"])

        for i in range(num_contours):
            contour = contours[i]
            if len(contour) <= 2:
                continue
            min_area_rect = cv2.minAreaRect(contour)
            min_boxes, long_side = self._get_min_boxes(min_area_rect)
            if long_side < self.LONG_SIDE_THRESH:
                continue

            box_score = self._box_score_fast(min_boxes, pred_mat)
            if box_score < self.BOX_SCORE_THRESH:
                continue

            clip_rect = self._unclip(min_boxes, self.UNCLIP_RATIO)
            if clip_rect[1][1] < 1.001 and clip_rect[1][0] < 1.001:
                continue

            clip_min_boxes, clip_long_side = self._get_min_boxes(clip_rect)
            if clip_long_side < self.LONG_SIDE_THRESH + 2:
                continue

            box_pts: List[List[int]] = []
            for pt_x_f, pt_y_f in clip_min_boxes:
                # Map from resized padded coords back to padded coords (DbNet.cpp:71-75)
                pad_x = min(max(int(pt_x_f / ratio_w), 0), src_w - 1)
                pad_y = min(max(int(pt_y_f / ratio_h), 0), src_h - 1)
                # Strip padding back to original image coords (OcrLite.cpp:204-205)
                orig_x = min(max(pad_x - self.PADDING, 0), orig_w - 1)
                orig_y = min(max(pad_y - self.PADDING, 0), orig_h - 1)
                box_pts.append([int(orig_x), int(orig_y)])

            rs_boxes.append((box_pts, float(box_score)))

        rs_boxes.reverse()
        return rs_boxes

    def _evaluate_split(
        self,
        session: ort.InferenceSession,
        input_name: str,
        items: Sequence[Dict[str, Any]],
        split_name: str,
        teacher_cache: Optional[Dict[str, Any]],
        capture_inputs: List[np.ndarray],
        max_capture: int,
    ) -> Tuple[Dict[str, Any], Dict[str, Any], List[Tuple[float, str]], List[Dict[str, Any]]]:
        gt_polygons_per_image: List[List[List[List[float]]]] = []
        pred_boxes_per_image: List[List[Tuple[List[List[int]], float]]] = []
        outputs_by_id: Dict[str, Any] = {}
        item_meta: List[Tuple[str, str]] = []

        for item in items:
            item_id = str(item["id"])
            img_path = str(item["image_path"])
            img = load_image_bgr(img_path)
            tensor, scale = self._preprocess_with_meta(img)
            if len(capture_inputs) < max_capture:
                capture_inputs.append(tensor)

            raw_out = session.run(None, {input_name: tensor})[0]
            pred_boxes = self.postprocess(raw_out, scale)

            serialized = {
                "polygons": [pts for pts, _ in pred_boxes],
                "scores": [float(score) for _, score in pred_boxes],
            }
            outputs_by_id[item_id] = serialized

            if item.get("gt_mode") == "fp32_teacher":
                teacher_entry = (
                    teacher_cache.get(item_id)
                    if teacher_cache is not None
                    else serialized
                )
                gt_polys = teacher_entry.get("polygons", []) if teacher_entry else []
            else:
                gt_polys = item.get("polygons", [])

            gt_polygons_per_image.append(gt_polys)
            pred_boxes_per_image.append(pred_boxes)
            item_meta.append((item_id, img_path))

        metrics, per_image_stats = compute_det_metrics(
            gt_polygons_per_image=gt_polygons_per_image,
            pred_boxes_per_image=pred_boxes_per_image,
            iou_threshold=0.5,
        )

        scored_errors: List[Tuple[float, str]] = []
        diffs: List[Dict[str, Any]] = []
        for idx, (item_id, img_path) in enumerate(item_meta):
            hmean_i, img_tp, img_fp, img_fn = per_image_stats[idx]
            err = 1.0 - hmean_i
            scored_errors.append((err, item_id))
            if err > 1e-6:
                diffs.append(
                    {
                        "_severity": err,
                        "id": item_id,
                        "split": split_name,
                        "image_path": img_path,
                        "hmean": float(hmean_i),
                        "tp": int(img_tp),
                        "fp": int(img_fp),
                        "fn": int(img_fn),
                        "gt_count": len(gt_polygons_per_image[idx]),
                        "pred_count": len(pred_boxes_per_image[idx]),
                    }
                )

        return metrics, outputs_by_id, scored_errors, diffs


class OcrClsEvaluator(BaseEvaluator):
    """Pixel-exact AngleNet evaluator matching AngleNet.cpp and AngleNet.h."""

    DST_WIDTH = 192
    DST_HEIGHT = 48
    MEAN_VALUES: Tuple[float, float, float] = (127.5, 127.5, 127.5)
    NORM_VALUES: Tuple[float, float, float] = (
        1.0 / 127.5,
        1.0 / 127.5,
        1.0 / 127.5,
    )

    def preprocess(self, image_bgr: np.ndarray) -> np.ndarray:
        """Resize BGR image to (192, 48) and normalize matching AngleNet.cpp."""
        src = _ensure_bgr(image_bgr)
        resized = cv2.resize(
            src,
            (self.DST_WIDTH, self.DST_HEIGHT),
            interpolation=cv2.INTER_LINEAR,
        )
        return _subtract_mean_normalize(resized, self.MEAN_VALUES, self.NORM_VALUES)

    def _default_dummy_input(self) -> np.ndarray:
        return np.zeros((1, 3, self.DST_HEIGHT, self.DST_WIDTH), dtype=np.float32)

    @staticmethod
    def postprocess(raw_output: np.ndarray) -> Tuple[int, float]:
        """Decode class index and max score matching AngleNet.cpp::scoreToAngle."""
        flat = np.asarray(raw_output, dtype=np.float32).reshape(-1)
        max_index = 0
        max_score = 0.0
        for idx, val in enumerate(flat):
            score = float(val)
            if score > max_score:
                max_score = score
                max_index = idx
        return max_index, max_score

    def _evaluate_split(
        self,
        session: ort.InferenceSession,
        input_name: str,
        items: Sequence[Dict[str, Any]],
        split_name: str,
        teacher_cache: Optional[Dict[str, Any]],
        capture_inputs: List[np.ndarray],
        max_capture: int,
    ) -> Tuple[Dict[str, Any], Dict[str, Any], List[Tuple[float, str]], List[Dict[str, Any]]]:
        gt_labels: List[int] = []
        pred_labels: List[int] = []
        outputs_by_id: Dict[str, Any] = {}
        scored_errors: List[Tuple[float, str]] = []
        diffs: List[Dict[str, Any]] = []

        for item in items:
            item_id = str(item["id"])
            img_path = str(item["image_path"])
            img = load_image_bgr(img_path)
            tensor = self.preprocess(img)
            if len(capture_inputs) < max_capture:
                capture_inputs.append(tensor)

            raw_out = session.run(None, {input_name: tensor})[0]
            pred_idx, pred_score = self.postprocess(raw_out)
            serialized = {"label": int(pred_idx), "score": float(pred_score)}
            outputs_by_id[item_id] = serialized

            if "label" in item and item.get("gt_mode") != "fp32_teacher":
                gt_idx = int(item["label"])
            elif teacher_cache is not None and item_id in teacher_cache:
                gt_idx = int(teacher_cache[item_id]["label"])
            else:
                gt_idx = int(item.get("label", pred_idx))

            gt_labels.append(gt_idx)
            pred_labels.append(pred_idx)

            is_wrong = pred_idx != gt_idx
            flat = np.asarray(raw_out, dtype=np.float32).reshape(-1)
            margin = abs(float(flat[0]) - float(flat[1])) if flat.size >= 2 else 1.0
            severity = (1.0 + (1.0 - margin)) if is_wrong else (1.0 - margin) * 0.1
            scored_errors.append((severity, item_id))
            if is_wrong:
                diffs.append(
                    {
                        "_severity": severity,
                        "id": item_id,
                        "split": split_name,
                        "image_path": img_path,
                        "gt_label": int(gt_idx),
                        "pred_label": int(pred_idx),
                        "pred_score": float(pred_score),
                    }
                )

        metrics = compute_cls_metrics(gt_labels=gt_labels, pred_labels=pred_labels)
        return metrics, outputs_by_id, scored_errors, diffs


class OcrRecEvaluator(BaseEvaluator):
    """Pixel-exact CrnnNet evaluator matching CrnnNet.cpp and CrnnNet.h."""

    DST_HEIGHT = 48
    MEAN_VALUES: Tuple[float, float, float] = (127.5, 127.5, 127.5)
    NORM_VALUES: Tuple[float, float, float] = (
        1.0 / 127.5,
        1.0 / 127.5,
        1.0 / 127.5,
    )

    def __init__(self, spec: ModelSpec) -> None:
        super().__init__(spec)
        if spec.dict_path is None:
            raise ValueError(f"OcrRecEvaluator requires dict_path for {spec.model_id}")
        self.keys: List[str] = load_crnn_keys(spec.dict_path)

    def preprocess(self, image_bgr: np.ndarray) -> np.ndarray:
        """Resize BGR crop to height=48 preserving aspect ratio matching CrnnNet.cpp."""
        src = _ensure_bgr(image_bgr)
        orig_h, orig_w = src.shape[:2]
        scale = np.float32(self.DST_HEIGHT) / np.float32(orig_h)
        dst_width = max(1, int(np.float32(orig_w) * scale))
        resized = cv2.resize(
            src,
            (dst_width, self.DST_HEIGHT),
            interpolation=cv2.INTER_LINEAR,
        )
        return _subtract_mean_normalize(resized, self.MEAN_VALUES, self.NORM_VALUES)

    def _default_dummy_input(self) -> np.ndarray:
        return np.zeros((1, 3, self.DST_HEIGHT, 320), dtype=np.float32)

    def decode_ctc(self, raw_output: np.ndarray) -> Tuple[str, float]:
        """Greedy CTC decode matching src/ocr/CrnnNet.cpp::scoreToTextLine."""
        arr = np.asarray(raw_output, dtype=np.float32)
        if arr.ndim == 3:
            logits = arr[0]  # [T, C]
        elif arr.ndim == 2:
            logits = arr
        else:
            raise ValueError(f"Unexpected CrnnNet output shape: {arr.shape}")

        h, w = logits.shape
        key_size = len(self.keys)
        chars: List[str] = []
        scores: List[float] = []
        last_index = 0

        for i in range(h):
            # Match CrnnNet.cpp:124-127 boundary clamp on the final timestep.
            row = logits[i, : w - 1] if (i == h - 1 and w > 1) else logits[i]
            max_index = int(np.argmax(row))
            max_value = float(row[max_index])
            if (
                max_index > 0
                and max_index < key_size
                and not (i > 0 and max_index == last_index)
            ):
                scores.append(max_value)
                chars.append(self.keys[max_index])
            last_index = max_index

        mean_score = float(np.mean(scores)) if scores else 0.0
        return "".join(chars), mean_score

    def _evaluate_split(
        self,
        session: ort.InferenceSession,
        input_name: str,
        items: Sequence[Dict[str, Any]],
        split_name: str,
        teacher_cache: Optional[Dict[str, Any]],
        capture_inputs: List[np.ndarray],
        max_capture: int,
    ) -> Tuple[Dict[str, Any], Dict[str, Any], List[Tuple[float, str]], List[Dict[str, Any]]]:
        gt_texts: List[str] = []
        pred_texts: List[str] = []
        subsets: List[Optional[str]] = []
        outputs_by_id: Dict[str, Any] = {}
        item_meta: List[Tuple[str, str, Optional[str]]] = []

        for item in items:
            item_id = str(item["id"])
            img_path = str(item["image_path"])
            subset = item.get("subset")
            img = load_image_bgr(img_path)
            tensor = self.preprocess(img)
            if len(capture_inputs) < max_capture:
                capture_inputs.append(tensor)

            raw_out = session.run(None, {input_name: tensor})[0]
            pred_text, mean_score = self.decode_ctc(raw_out)
            serialized = {"text": pred_text, "mean_score": float(mean_score)}
            outputs_by_id[item_id] = serialized

            if item.get("gt_mode") == "fp32_teacher":
                if teacher_cache is not None and item_id in teacher_cache:
                    ref_text = str(teacher_cache[item_id]["text"])
                else:
                    ref_text = pred_text
            else:
                ref_text = str(item.get("text", ""))

            gt_texts.append(ref_text)
            pred_texts.append(pred_text)
            subsets.append(str(subset) if subset is not None else None)
            item_meta.append((item_id, img_path, str(subset) if subset is not None else None))

        metrics, per_sample_errors = compute_rec_metrics(
            gt_texts=gt_texts,
            pred_texts=pred_texts,
            subsets=subsets,
        )

        scored_errors: List[Tuple[float, str]] = []
        diffs: List[Dict[str, Any]] = []
        for idx, (item_id, img_path, subset) in enumerate(item_meta):
            edit_dist, ned = per_sample_errors[idx]
            # Prioritize battle_digits regressions above ordinary NED mismatches.
            priority_boost = 10.0 if (subset == "battle_digits" and edit_dist > 0) else 0.0
            severity = priority_boost + ned + (0.01 * edit_dist)
            scored_errors.append((severity, item_id))
            if edit_dist > 0:
                diffs.append(
                    {
                        "_severity": severity,
                        "id": item_id,
                        "split": split_name,
                        "subset": subset,
                        "image_path": img_path,
                        "gt": gt_texts[idx],
                        "pred": pred_texts[idx],
                        "edit_dist": int(edit_dist),
                        "ned": float(ned),
                    }
                )

        return metrics, outputs_by_id, scored_errors, diffs


def create_evaluator(spec: ModelSpec) -> BaseEvaluator:
    """Instantiate the task-specific BaseEvaluator for a ModelSpec."""
    task = spec.task
    if task == "yolo":
        return YoloEvaluator(spec)
    if task == "ocr_det":
        return OcrDetEvaluator(spec)
    if task == "ocr_cls":
        return OcrClsEvaluator(spec)
    if task == "ocr_rec":
        return OcrRecEvaluator(spec)
    raise ValueError(f"Unsupported ModelSpec.task '{task}' for model '{spec.model_id}'")
