#!/usr/bin/env python3
"""Full quantization, layer-sensitivity, mixed-precision recovery, and single-CCD ORT 1.22.1
latency / Slim-ORT operator benchmark for all 4 BAAS_Cpp Scheme M OCR models:

1. `scheme_m_det`         : PP-OCRv6_tiny_det_infer.onnx (1.71 MiB)
2. `scheme_m_rec_digits`  : PP-OCRv6_small_rec_digits_infer.onnx (11.54 MiB, 16 cls, Auto-Fight)
3. `scheme_m_rec_unified` : PP-OCRv6_small_rec_infer.onnx (20.17 MiB, 18,710 cls, CN/TW/EN/JP)
4. `scheme_m_rec_ko`      : korean_PP-OCRv5_rec_infer.onnx (12.78 MiB, 11,947 cls, KR)

Outputs all quantized ONNX models, sensitivity tables, and JSON reports to an external
workspace (`D:\\github\\datasets\\baas_scheme_m_quant\\`) so the git repo stays clean.
"""

from __future__ import annotations

import argparse
import ctypes
import gc
import json
import logging
import math
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Optional

import cv2
import numpy as np
import onnx
import onnxruntime as ort
from onnxruntime.quantization import CalibrationDataReader, QuantType, quantize_dynamic

_THIS_FILE = Path(__file__).resolve()
_REPO_ROOT = _THIS_FILE.parents[2]
if str(_REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT))

from tools.quantization.evaluators import (
    OcrDetEvaluator,
    OcrRecEvaluator,
    compute_det_metrics,
    compute_rec_metrics,
    load_crnn_keys,
)
from tools.quantization.model_registry import ModelSpec
from tools.quantization.quantizer import (
    COMPUTE_QDQ_OP_TYPES,
    calibrate_tensors_range,
    list_quantizable_nodes,
    prepare_model,
    quantize_dynamic_int8,
    quantize_fp16,
    quantize_static_qdq,
)
from tools.quantization.run_model_experiment import (
    DEFAULT_ORT122_PYDEPS,
    DEFAULT_ORT122_PYTHON,
    probe_slim_ort_delta,
    resolve_ort122_python,
)
from tools.quantization.sensitivity import (
    run_end_to_end_attribution,
    run_qdq_loss_debug,
)

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(message)s",
    datefmt="%H:%M:%S",
)
logger = logging.getLogger("scheme_m_quant")

OCR_MODELS_DIR = Path(
    r"D:\github\BAAS_Cpp\build\conan-windows-msvc-release-baas\baas-resources\resource\ocr_models"
)
DATASET_MANIFEST = Path(r"D:\github\datasets\baas_quant_bench\dataset_manifest.json")
BATTLE_DIGITS_GT = Path(r"D:\github\datasets\baas_ocr_bench\results\battle_digits_verified_gt.json")
NEGATIVES_MANIFEST = Path(r"D:\github\datasets\baas_ocr_bench\negatives\negatives_manifest.json")
DEFAULT_OUT_ROOT = Path(r"D:\github\datasets\baas_scheme_m_quant")

SCHEME_M_SPECS: dict[str, dict[str, Any]] = {
    "scheme_m_det": {
        "task": "ocr_det",
        "onnx": OCR_MODELS_DIR / "PP-OCRv6_tiny_det_infer.onnx",
        "dict": None,
        "latency_sizes": [
            ("320x192", [1, 3, 192, 320]),
            ("640x384", [1, 3, 384, 640]),
            ("1280x736", [1, 3, 736, 1280]),
        ],
    },
    "scheme_m_rec_digits": {
        "task": "ocr_rec_digits",
        "onnx": OCR_MODELS_DIR / "PP-OCRv6_small_rec_digits_infer.onnx",
        "dict": OCR_MODELS_DIR / "dict_auto_fight_digits.txt",
        "latency_sizes": [
            ("55x48_b1", [1, 3, 48, 55]),
            ("55x48_b3", [3, 3, 48, 55]),
            ("152x48_b1", [1, 3, 48, 152]),
            ("302x48_b1", [1, 3, 48, 302]),
            ("638x48_b1", [1, 3, 48, 638]),
        ],
    },
    "scheme_m_rec_unified": {
        "task": "ocr_rec_unified",
        "onnx": OCR_MODELS_DIR / "PP-OCRv6_small_rec_infer.onnx",
        "dict": OCR_MODELS_DIR / "dict_ppocr_v6_small.txt",
        "latency_sizes": [
            ("55x48_b1", [1, 3, 48, 55]),
            ("55x48_b3", [3, 3, 48, 55]),
            ("152x48_b1", [1, 3, 48, 152]),
            ("302x48_b1", [1, 3, 48, 302]),
            ("480x48_b1", [1, 3, 48, 480]),
            ("638x48_b1", [1, 3, 48, 638]),
        ],
    },
    "scheme_m_rec_ko": {
        "task": "ocr_rec_ko",
        "onnx": OCR_MODELS_DIR / "korean_PP-OCRv5_rec_infer.onnx",
        "dict": OCR_MODELS_DIR / "dict_korean_v5.txt",
        "latency_sizes": [
            ("55x48_b1", [1, 3, 48, 55]),
            ("152x48_b1", [1, 3, 48, 152]),
            ("302x48_b1", [1, 3, 48, 302]),
            ("480x48_b1", [1, 3, 48, 480]),
            ("638x48_b1", [1, 3, 48, 638]),
        ],
    },
}


def _category_candidates(category: str) -> str:
    if category in ("time_0", "time_1"):
        return "0123456789:."
    if category == "boss_all":
        return "0123456789/"
    return "0123456789"


def _parse_battle_category(image_path: str) -> str:
    stem = Path(image_path).stem
    for suffix in ("boss_cur", "boss_max", "boss_all", "time_0", "time_1", "slot0_cost", "slot1_cost", "slot2_cost"):
        if stem.endswith("_" + suffix):
            return suffix
    return "other"


def _make_session(onnx_path: Path, threads: int = 4) -> ort.InferenceSession:
    opts = ort.SessionOptions()
    opts.intra_op_num_threads = threads
    opts.inter_op_num_threads = 1
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
    opts.enable_cpu_mem_arena = False
    opts.log_severity_level = 3
    return ort.InferenceSession(str(onnx_path), sess_options=opts, providers=["CPUExecutionProvider"])


class _ListCalibrationReader(CalibrationDataReader):
    """Streaming single-sample calibration reader backed by image paths."""

    def __init__(self, image_paths: list[str], input_name: str, is_det: bool, det_eval: Optional[OcrDetEvaluator] = None, rec_eval: Optional[OcrRecEvaluator] = None) -> None:
        self._paths = list(image_paths)
        self._input_name = input_name
        self._is_det = is_det
        self._det_eval = det_eval
        self._rec_eval = rec_eval
        self._idx = 0

    def rewind(self) -> None:
        self._idx = 0

    def get_next(self) -> Optional[dict[str, np.ndarray]]:
        while self._idx < len(self._paths):
            path = self._paths[self._idx]
            self._idx += 1
            img = cv2.imread(path, cv2.IMREAD_COLOR)
            if img is None or img.size == 0:
                continue
            if self._is_det:
                assert self._det_eval is not None
                tensor, _ = self._det_eval._preprocess_with_meta(img)
            else:
                assert self._rec_eval is not None
                tensor = self._rec_eval.preprocess(img)
            return {self._input_name: tensor}
        return None


def _build_calib_paths(model_id: str, manifest: dict[str, Any]) -> list[str]:
    models = manifest["models"]
    if model_id == "scheme_m_det":
        c1 = [x["image_path"] for x in models["ocr-det-v4"]["calib"][:60]]
        c2 = [x["image_path"] for x in models["ocr-det-v3"]["calib"][:60]]
        return c1 + c2
    if model_id == "scheme_m_rec_digits":
        return [x["image_path"] for x in models["ocr-rec-en-us"]["calib"][:160]]
    if model_id == "scheme_m_rec_unified":
        paths: list[str] = []
        for k in ("ocr-rec-zh-cn", "ocr-rec-zh-tw", "ocr-rec-en-us", "ocr-rec-ja-jp"):
            paths.extend(x["image_path"] for x in models[k]["calib"][:40])
        return paths
    if model_id == "scheme_m_rec_ko":
        return [x["image_path"] for x in models["ocr-rec-ko-kr"]["calib"][:160]]
    raise ValueError(f"Unknown model_id: {model_id}")


def _decode_with_candidates(
    out_2d: np.ndarray,
    keys: list[str],
    char_to_idx: dict[str, int],
    candidates: str = "",
) -> tuple[str, list[float]]:
    if not candidates:
        t_steps = out_2d.shape[0]
        out_chars: list[str] = []
        scores: list[float] = []
        last_idx = 0
        key_len = len(keys)
        for t in range(t_steps):
            row = out_2d[t]
            max_idx = int(np.argmax(row))
            score = float(row[max_idx])
            if max_idx > 0 and max_idx < key_len and not (t > 0 and max_idx == last_idx):
                out_chars.append(keys[max_idx])
                scores.append(score)
            last_idx = max_idx
        return "".join(out_chars), scores
    enabled: list[int] = [0]
    seen = {0}
    for ch in candidates:
        idx = char_to_idx.get(ch)
        if idx is not None and idx not in seen:
            seen.add(idx)
            enabled.append(idx)
    enabled.sort()
    sub = out_2d[:, enabled]
    t_steps = sub.shape[0]
    out_chars = []
    scores = []
    last_idx = 0
    for t in range(t_steps):
        row = sub[t]
        local_idx = int(np.argmax(row))
        score = float(row[local_idx])
        if local_idx > 0 and not (t > 0 and local_idx == last_idx):
            orig_idx = enabled[local_idx]
            if orig_idx < len(keys):
                out_chars.append(keys[orig_idx])
                scores.append(score)
        last_idx = local_idx
    return "".join(out_chars), scores


def _eval_rec_slice(
    sess: ort.InferenceSession,
    input_name: str,
    rec_eval: OcrRecEvaluator,
    samples: list[dict[str, Any]],
    keys: list[str],
    char_to_idx: dict[str, int],
    max_samples: Optional[int] = None,
) -> dict[str, Any]:
    subset = samples[:max_samples] if max_samples is not None else samples
    gts: list[str] = []
    preds: list[str] = []
    ids: list[str] = []
    for item in subset:
        img = cv2.imread(item["image_path"], cv2.IMREAD_COLOR)
        if img is None:
            continue
        tensor = rec_eval.preprocess(img)
        out = sess.run(None, {input_name: tensor})[0]
        pred, _ = _decode_with_candidates(out[0], keys, char_to_idx, "")
        gts.append(str(item["text"]))
        preds.append(pred)
        ids.append(item["id"])
    metrics, per_sample = compute_rec_metrics(gts, preds)
    worst = sorted(zip(per_sample, ids), key=lambda x: -x[0][1])
    exact_count = sum(1 for g, p in zip(gts, preds) if g == p)
    return {
        "count": len(gts),
        "one_minus_cer": round(float(metrics["one_minus_cer"]), 6),
        "exact_match": round(float(metrics["exact_match"]), 6),
        "exact_count": exact_count,
        "worst_ids": [wid for _, wid in worst[:30]],
    }


def _eval_battle_digits(
    sess: ort.InferenceSession,
    input_name: str,
    rec_eval: OcrRecEvaluator,
    baas_cost_samples: list[dict[str, Any]],
    bd_gt: dict[str, Any],
    keys: list[str],
    char_to_idx: dict[str, int],
) -> dict[str, Any]:
    clean_ids = set(bd_gt["clean_ids"])
    gt_map = bd_gt["gt_all_200"]
    gts: list[str] = []
    preds: list[str] = []
    errors: list[dict[str, Any]] = []
    for item in baas_cost_samples:
        iid = item["id"]
        if iid not in clean_ids:
            continue
        img = cv2.imread(item["image_path"], cv2.IMREAD_COLOR)
        if img is None:
            continue
        cat = _parse_battle_category(item["image_path"])
        cands = _category_candidates(cat)
        tensor = rec_eval.preprocess(img)
        out = sess.run(None, {input_name: tensor})[0]
        pred, scores = _decode_with_candidates(out[0], keys, char_to_idx, cands)
        if cat.startswith("slot"):
            pred = "".join(ch for ch, sc in zip(pred, scores) if sc >= 0.95)
        gt = str(gt_map[iid])
        gts.append(gt)
        preds.append(pred)
        if pred != gt:
            errors.append({"id": iid, "cat": cat, "gt": gt, "pred": pred})
    metrics, _ = compute_rec_metrics(gts, preds)
    exact_count = sum(1 for g, p in zip(gts, preds) if g == p)
    return {
        "count": len(gts),
        "exact_count": exact_count,
        "exact_match": round(float(metrics["exact_match"]), 6),
        "one_minus_cer": round(float(metrics["one_minus_cer"]), 6),
        "errors": errors,
    }


def _eval_negatives(
    sess: ort.InferenceSession,
    input_name: str,
    rec_eval: OcrRecEvaluator,
    neg_items: list[dict[str, Any]],
    keys: list[str],
    char_to_idx: dict[str, int],
) -> dict[str, Any]:
    thresholds = (0.30, 0.70, 0.90, 0.95)
    fp_counts = {f"{t:.2f}": 0 for t in thresholds}
    empty_slot_fp_095 = 0
    empty_slot_total = 0
    for item in neg_items:
        img = cv2.imread(item["image_path"], cv2.IMREAD_COLOR)
        if img is None:
            continue
        cat = item.get("category", "")
        if cat == "real_cost_slot_empty":
            empty_slot_total += 1
        tensor = rec_eval.preprocess(img)
        out = sess.run(None, {input_name: tensor})[0]
        pred, scores = _decode_with_candidates(out[0], keys, char_to_idx, "0123456789")
        for t in thresholds:
            kept = [ch for ch, sc in zip(pred, scores) if sc >= t]
            if kept:
                fp_counts[f"{t:.2f}"] += 1
                if t == 0.95 and cat == "real_cost_slot_empty":
                    empty_slot_fp_095 += 1
    n = max(1, len(neg_items))
    return {
        "count": len(neg_items),
        "fp_030": round(fp_counts["0.30"] / n, 6),
        "fp_095": round(fp_counts["0.95"] / n, 6),
        "fp_095_count": fp_counts["0.95"],
        "empty_slot_fp_095": empty_slot_fp_095,
        "empty_slot_total": empty_slot_total,
        "sweep": {k: {"fp_count": v, "fp_rate": round(v / n, 6)} for k, v in fp_counts.items()},
    }


def _eval_det_full(
    sess: ort.InferenceSession,
    input_name: str,
    det_eval: OcrDetEvaluator,
    manifest: dict[str, Any],
    teacher_boxes: Optional[dict[str, list[list[list[int]]]]] = None,
    fast_limit: Optional[int] = None,
) -> tuple[dict[str, Any], Optional[dict[str, list[list[list[int]]]]]]:
    rects = manifest["models"]["ocr-det-v4"]["eval_public"]
    mlt = manifest["models"]["ocr-det-v3"]["eval_public"]
    baas_ui = manifest["models"]["ocr-det-v4"]["eval_baas"]

    if fast_limit is not None:
        rects = rects[:fast_limit]
        mlt = mlt[:fast_limit]
        baas_ui = baas_ui[: min(20, fast_limit)]

    def _run_set(items: list[dict[str, Any]], use_gt: bool) -> dict[str, Any]:
        gt_all: list[Any] = []
        pred_all: list[Any] = []
        ids: list[str] = []
        for item in items:
            img = cv2.imread(item["image_path"], cv2.IMREAD_COLOR)
            if img is None:
                continue
            tensor, scale_info = det_eval._preprocess_with_meta(img)
            out = sess.run(None, {input_name: tensor})[0]
            pred_boxes = det_eval.postprocess(out, scale_info)
            gt_polys = item.get("polygons", []) if use_gt else (teacher_boxes or {}).get(item["id"], [])
            gt_all.append(gt_polys)
            pred_all.append(pred_boxes)
            ids.append(item["id"])
        metrics, per_img = compute_det_metrics(gt_all, pred_all)
        worst = sorted(zip(per_img, ids), key=lambda x: x[0][0])
        return {
            "count": len(ids),
            "precision": round(float(metrics["precision"]), 6),
            "recall": round(float(metrics["recall"]), 6),
            "hmean": round(float(metrics["hmean"]), 6),
            "worst_ids": [wid for _, wid in worst[:24]],
        }

    m_rects = _run_set(rects, use_gt=True)
    m_mlt = _run_set(mlt, use_gt=True)
    if teacher_boxes is None:
        captured_baas: dict[str, list[list[list[int]]]] = {}
        for item in baas_ui:
            img = cv2.imread(item["image_path"], cv2.IMREAD_COLOR)
            if img is None:
                continue
            tensor, scale_info = det_eval._preprocess_with_meta(img)
            out = sess.run(None, {input_name: tensor})[0]
            captured_baas[item["id"]] = [box for box, _ in det_eval.postprocess(out, scale_info)]
        m_baas = {"count": len(captured_baas), "precision": 1.0, "recall": 1.0, "hmean": 1.0, "worst_ids": []}
        teacher_out = captured_baas
    else:
        m_baas = _run_set(baas_ui, use_gt=False)
        teacher_out = None

    macro_hmean = 0.5 * (m_rects["hmean"] + m_mlt["hmean"])
    metrics = {
        "rects": m_rects,
        "mlt2019": m_mlt,
        "macro_hmean": round(macro_hmean, 6),
        "baas_ui_vs_fp32": m_baas,
        "primary_score": round(macro_hmean, 6),
    }
    return metrics, teacher_out


def evaluate_variant(
    model_id: str,
    onnx_path: Path,
    manifest: dict[str, Any],
    bd_gt: dict[str, Any],
    neg_items: list[dict[str, Any]],
    teacher_det_boxes: Optional[dict[str, list[list[list[int]]]]] = None,
    fast_subset: bool = False,
) -> tuple[dict[str, Any], Optional[dict[str, list[list[list[int]]]]]]:
    spec = SCHEME_M_SPECS[model_id]
    sess = _make_session(onnx_path, threads=4)
    input_name = sess.get_inputs()[0].name
    size_bytes = onnx_path.stat().st_size

    if spec["task"] == "ocr_det":
        det_eval = OcrDetEvaluator(ModelSpec(model_id=model_id, task="ocr_det", onnx_path=onnx_path))
        det_m, captured = _eval_det_full(
            sess,
            input_name,
            det_eval,
            manifest,
            teacher_boxes=teacher_det_boxes,
            fast_limit=80 if fast_subset else None,
        )
        det_m["size_bytes"] = size_bytes
        det_m["size_mib"] = round(size_bytes / 1048576.0, 4)
        return det_m, captured

    rec_eval = OcrRecEvaluator(
        ModelSpec(model_id=model_id, task="ocr_rec", onnx_path=onnx_path, dict_path=spec["dict"])
    )
    keys = load_crnn_keys(spec["dict"])
    char_to_idx = {ch: idx for idx, ch in enumerate(keys)}
    baas_cost = [x for x in manifest["models"]["ocr-rec-en-us"]["eval_baas"] if x.get("source") == "baas_cost"]

    if spec["task"] == "ocr_rec_digits":
        bd = _eval_battle_digits(sess, input_name, rec_eval, baas_cost, bd_gt, keys, char_to_idx)
        negs = _eval_negatives(sess, input_name, rec_eval, neg_items[:60] if fast_subset else neg_items, keys, char_to_idx)
        return {
            "size_bytes": size_bytes,
            "size_mib": round(size_bytes / 1048576.0, 4),
            "battle_digits": bd,
            "negatives": negs,
            "primary_score": bd["exact_match"],
        }, None

    if spec["task"] == "ocr_rec_unified":
        per_srv: dict[str, Any] = {}
        lim = 100 if fast_subset else None
        for lang, mkey in (
            ("zh-cn", "ocr-rec-zh-cn"),
            ("zh-tw", "ocr-rec-zh-tw"),
            ("en-us", "ocr-rec-en-us"),
            ("ja-jp", "ocr-rec-ja-jp"),
        ):
            per_srv[lang] = _eval_rec_slice(
                sess, input_name, rec_eval, manifest["models"][mkey]["eval_public"], keys, char_to_idx, max_samples=lim
            )
        macro_1m_cer = sum(v["one_minus_cer"] for v in per_srv.values()) / len(per_srv)
        macro_em = sum(v["exact_match"] for v in per_srv.values()) / len(per_srv)
        bd = _eval_battle_digits(sess, input_name, rec_eval, baas_cost, bd_gt, keys, char_to_idx)
        return {
            "size_bytes": size_bytes,
            "size_mib": round(size_bytes / 1048576.0, 4),
            "per_server": per_srv,
            "macro_one_minus_cer": round(macro_1m_cer, 6),
            "macro_exact_match": round(macro_em, 6),
            "battle_digits": bd,
            "primary_score": round(macro_1m_cer, 6),
        }, None

    if spec["task"] == "ocr_rec_ko":
        lim = 120 if fast_subset else None
        ko_pub = _eval_rec_slice(
            sess, input_name, rec_eval, manifest["models"]["ocr-rec-ko-kr"]["eval_public"], keys, char_to_idx, max_samples=lim
        )
        return {
            "size_bytes": size_bytes,
            "size_mib": round(size_bytes / 1048576.0, 4),
            "ko_kr": ko_pub,
            "primary_score": ko_pub["one_minus_cer"],
        }, None

    raise ValueError(f"Unsupported task: {spec['task']}")


def check_accuracy_gates(model_id: str, fp32_m: dict[str, Any], cand_m: dict[str, Any]) -> dict[str, Any]:
    failures: list[str] = []
    if model_id == "scheme_m_det":
        for ds in ("rects", "mlt2019"):
            drop = fp32_m[ds]["hmean"] - cand_m[ds]["hmean"]
            if drop > 0.005:
                failures.append(f"{ds} hmean drop {drop:.4f} > 0.005")
        baas_h = cand_m["baas_ui_vs_fp32"]["hmean"]
        if baas_h < 0.990:
            failures.append(f"baas_ui vs fp32 hmean {baas_h:.4f} < 0.990")
    elif model_id == "scheme_m_rec_digits":
        bd_drop = fp32_m["battle_digits"]["exact_match"] - cand_m["battle_digits"]["exact_match"]
        if bd_drop > 0.0:
            failures.append(
                f"battle_digits EM drop {bd_drop:.4f} ({cand_m['battle_digits']['exact_count']}/{cand_m['battle_digits']['count']})"
            )
        if cand_m["negatives"]["fp_095_count"] > max(3, fp32_m["negatives"]["fp_095_count"] + 1):
            failures.append(f"negatives FP@0.95={cand_m['negatives']['fp_095_count']}/180")
        if cand_m["negatives"]["empty_slot_fp_095"] > 0:
            failures.append(f"empty_slot FP@0.95={cand_m['negatives']['empty_slot_fp_095']}/35")
    elif model_id == "scheme_m_rec_unified":
        for lang in ("zh-cn", "zh-tw", "en-us", "ja-jp"):
            d_cer = fp32_m["per_server"][lang]["one_minus_cer"] - cand_m["per_server"][lang]["one_minus_cer"]
            d_em = fp32_m["per_server"][lang]["exact_match"] - cand_m["per_server"][lang]["exact_match"]
            if d_cer > 0.005:
                failures.append(f"{lang} 1-CER drop {d_cer:.4f} > 0.005")
            if d_em > 0.010:
                failures.append(f"{lang} EM drop {d_em:.4f} > 0.010")
        bd_drop = fp32_m["battle_digits"]["exact_match"] - cand_m["battle_digits"]["exact_match"]
        if bd_drop > 0.0:
            failures.append(f"battle_digits EM drop {bd_drop:.4f}")
    elif model_id == "scheme_m_rec_ko":
        d_cer = fp32_m["ko_kr"]["one_minus_cer"] - cand_m["ko_kr"]["one_minus_cer"]
        d_em = fp32_m["ko_kr"]["exact_match"] - cand_m["ko_kr"]["exact_match"]
        if d_cer > 0.005:
            failures.append(f"ko-kr 1-CER drop {d_cer:.4f} > 0.005")
        if d_em > 0.010:
            failures.append(f"ko-kr EM drop {d_em:.4f} > 0.010")
    return {"passed": len(failures) == 0, "failures": failures}


def quantize_dynamic_matmul_only(src_onnx: Path, dst_onnx: Path, weight_type: QuantType) -> Path:
    dst_onnx.parent.mkdir(parents=True, exist_ok=True)
    quantize_dynamic(
        model_input=str(src_onnx),
        model_output=str(dst_onnx),
        op_types_to_quantize=["MatMul", "Gemm"],
        weight_type=weight_type,
        per_channel=True,
    )
    # Probe load
    _ = _make_session(dst_onnx, threads=1)
    return dst_onnx


def run_model_quant(model_id: str, out_root: Path) -> dict[str, Any]:
    spec = SCHEME_M_SPECS[model_id]
    src_onnx = spec["onnx"]
    manifest = json.loads(DATASET_MANIFEST.read_text(encoding="utf-8"))
    bd_gt = json.loads(BATTLE_DIGITS_GT.read_text(encoding="utf-8"))
    neg_items = json.loads(NEGATIVES_MANIFEST.read_text(encoding="utf-8"))["items"]

    run_dir = out_root / "runs" / model_id
    models_dir = run_dir / "models"
    models_dir.mkdir(parents=True, exist_ok=True)

    logger.info("=== [%s] Step 1: Prepare & Evaluate FP32 Baseline (%s) ===", model_id, src_onnx.name)
    fp32_metrics, teacher_det = evaluate_variant(model_id, src_onnx, manifest, bd_gt, neg_items)
    logger.info("[%s] FP32 primary=%.4f size=%.2f MiB", model_id, fp32_metrics["primary_score"], fp32_metrics["size_mib"])

    prep_onnx = prepare_model(src_onnx, models_dir / "prepared_fp32.onnx")
    q_nodes_info = list_quantizable_nodes(prep_onnx)
    total_q_nodes = len(q_nodes_info)
    logger.info("[%s] Prepared graph has %d quantizable compute nodes.", model_id, total_q_nodes)

    variants: dict[str, dict[str, Any]] = {
        "fp32": {
            "onnx_path": str(src_onnx),
            "metrics": fp32_metrics,
            "gate": {"passed": True, "failures": []},
        }
    }

    # Step 2: FP16
    logger.info("=== [%s] Step 2a: FP16 ===", model_id)
    try:
        fp16_path = quantize_fp16(src_onnx, models_dir / "fp16.onnx")
        m_fp16, _ = evaluate_variant(model_id, fp16_path, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det)
        g_fp16 = check_accuracy_gates(model_id, fp32_metrics, m_fp16)
        variants["fp16"] = {"onnx_path": str(fp16_path), "metrics": m_fp16, "gate": g_fp16}
        logger.info("[%s] fp16 primary=%.4f size=%.2f MiB pass=%s", model_id, m_fp16["primary_score"], m_fp16["size_mib"], g_fp16["passed"])
    except Exception as exc:
        variants["fp16"] = {"error": f"{type(exc).__name__}: {exc}"}

    # Step 2b: Dynamic INT8 (MatMul/Gemm only — tailored for SVTRv2 / CTC head!)
    if spec["task"] != "ocr_det":
        for tag, wtype in (("dynamic_int8_matmul_s8", QuantType.QInt8), ("dynamic_int8_matmul_u8", QuantType.QUInt8)):
            logger.info("=== [%s] Step 2b: %s ===", model_id, tag)
            try:
                p = quantize_dynamic_matmul_only(prep_onnx, models_dir / f"{tag}.onnx", wtype)
                m, _ = evaluate_variant(model_id, p, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det)
                g = check_accuracy_gates(model_id, fp32_metrics, m)
                variants[tag] = {"onnx_path": str(p), "metrics": m, "gate": g}
                logger.info("[%s] %s primary=%.4f size=%.2f MiB pass=%s %s", model_id, tag, m["primary_score"], m["size_mib"], g["passed"], g["failures"])
            except Exception as exc:
                variants[tag] = {"error": f"{type(exc).__name__}: {exc}"}

    # Step 2c: Dynamic INT8 (all supported ops)
    logger.info("=== [%s] Step 2c: dynamic_int8_all ===", model_id)
    try:
        dyn_path = quantize_dynamic_int8(prep_onnx, models_dir / "dynamic_int8_all.onnx", per_channel=True)
        m_dyn, _ = evaluate_variant(model_id, dyn_path, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det)
        g_dyn = check_accuracy_gates(model_id, fp32_metrics, m_dyn)
        variants["dynamic_int8_all"] = {"onnx_path": str(dyn_path), "metrics": m_dyn, "gate": g_dyn}
        logger.info("[%s] dynamic_int8_all primary=%.4f size=%.2f MiB pass=%s", model_id, m_dyn["primary_score"], m_dyn["size_mib"], g_dyn["passed"])
    except Exception as exc:
        variants["dynamic_int8_all"] = {"error": f"{type(exc).__name__}: {exc}"}

    # Step 3: Static Compute-Only QDQ Grid (MinMax/Percentile/Entropy x QUInt8/QInt8)
    logger.info("=== [%s] Step 3: Static Compute-Only QDQ Calibration & Grid ===", model_id)
    is_det = spec["task"] == "ocr_det"
    prep_sess = _make_session(prep_onnx, threads=2)
    prep_input_name = prep_sess.get_inputs()[0].name
    del prep_sess
    calib_paths = _build_calib_paths(model_id, manifest)
    det_eval_cal = OcrDetEvaluator(ModelSpec(model_id=model_id, task="ocr_det", onnx_path=prep_onnx)) if is_det else None
    rec_eval_cal = OcrRecEvaluator(ModelSpec(model_id=model_id, task="ocr_rec", onnx_path=prep_onnx, dict_path=spec["dict"])) if not is_det else None
    calib_reader = _ListCalibrationReader(calib_paths, prep_input_name, is_det=is_det, det_eval=det_eval_cal, rec_eval=rec_eval_cal)

    ranges_by_method: dict[str, Any] = {}
    for method in ("MinMax", "Percentile", "Entropy"):
        t0 = time.perf_counter()
        logger.info("[%s] Calibrating %s on %d zero-leakage samples...", model_id, method, len(calib_paths))
        ranges_by_method[method] = calibrate_tensors_range(
            prep_onnx,
            calib_reader,
            calibrate_method=method,
            calib_percentile=99.99,
        )
        logger.info("[%s] Calibrated %s in %.1fs", model_id, method, time.perf_counter() - t0)

    best_r0_key: Optional[str] = None
    best_r0_score = -1.0
    best_r0_meta: dict[str, Any] = {}

    for method in ("MinMax", "Percentile", "Entropy"):
        for act_type in ("QUInt8", "QInt8"):
            tag = f"static_{method.lower()}_{act_type.lower()}"
            try:
                dst = models_dir / f"{tag}.onnx"
                quantize_static_qdq(
                    prep_onnx=prep_onnx,
                    dst_onnx=dst,
                    calib_reader=None,
                    calibrate_method=method,
                    activation_type=act_type,
                    weight_type="QInt8",
                    per_channel=True,
                    tensors_range=ranges_by_method[method],
                    op_types_to_quantize=list(COMPUTE_QDQ_OP_TYPES),
                )
                m, _ = evaluate_variant(model_id, dst, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det)
                g = check_accuracy_gates(model_id, fp32_metrics, m)
                variants[tag] = {
                    "onnx_path": str(dst),
                    "calibrate_method": method,
                    "activation_type": act_type,
                    "metrics": m,
                    "gate": g,
                }
                logger.info("[%s] %s primary=%.4f size=%.2f MiB pass=%s %s", model_id, tag, m["primary_score"], m["size_mib"], g["passed"], g["failures"])
                rank_val = m["primary_score"] + (1.0 if g["passed"] else 0.0) + (0.0005 if act_type == "QUInt8" else 0.0)
                if rank_val > best_r0_score:
                    best_r0_score = rank_val
                    best_r0_key = tag
                    best_r0_meta = {"method": method, "act_type": act_type}
            except Exception as exc:
                variants[tag] = {"error": f"{type(exc).__name__}: {exc}"}
                logger.warning("[%s] %s failed: %s", model_id, tag, exc)

    # Step 3b: Diagnostic all_compute_w8a16 (separates weight vs A8 activation bottleneck!)
    logger.info("=== [%s] Step 3b: Diagnostic all_compute_w8a16 ===", model_id)
    if best_r0_meta:
        try:
            all_node_names = [n["name"] for n in q_nodes_info]
            w8a16_path = models_dir / "all_compute_w8a16.onnx"
            quantize_static_qdq(
                prep_onnx=prep_onnx,
                dst_onnx=w8a16_path,
                calib_reader=None,
                calibrate_method=best_r0_meta["method"],
                activation_type="QUInt8",
                weight_type="QInt8",
                per_channel=True,
                w8a16_nodes=all_node_names,
                tensors_range=ranges_by_method[best_r0_meta["method"]],
                op_types_to_quantize=list(COMPUTE_QDQ_OP_TYPES),
            )
            m_w16, _ = evaluate_variant(model_id, w8a16_path, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det)
            g_w16 = check_accuracy_gates(model_id, fp32_metrics, m_w16)
            variants["all_compute_w8a16"] = {"onnx_path": str(w8a16_path), "metrics": m_w16, "gate": g_w16}
            logger.info("[%s] all_compute_w8a16 primary=%.4f size=%.2f MiB pass=%s %s", model_id, m_w16["primary_score"], m_w16["size_mib"], g_w16["passed"], g_w16["failures"])
        except Exception as exc:
            variants["all_compute_w8a16"] = {"error": f"{type(exc).__name__}: {exc}"}

    # Step 4: Stage A/B Layer Sensitivity & Mixed-Precision FP32 Recovery (if best static R0 failed gate)
    sensitivity_report: dict[str, Any] = {}
    mixed_rounds: list[dict[str, Any]] = []
    if best_r0_key and not variants[best_r0_key]["gate"]["passed"]:
        logger.info("=== [%s] Step 4: Layer Sensitivity & Mixed-Precision Recovery from %s ===", model_id, best_r0_key)
        r0_path = Path(variants[best_r0_key]["onnx_path"])
        debug_reader = _ListCalibrationReader(calib_paths[:20], prep_input_name, is_det=is_det, det_eval=det_eval_cal, rec_eval=rec_eval_cal)
        try:
            stage_a = run_qdq_loss_debug(
                prep_fp32_onnx=prep_onnx,
                qdq_int8_onnx=r0_path,
                calib_reader=debug_reader,
                out_dir=run_dir / "stage_a",
                max_samples=16,
            )
            ranked_nodes = stage_a.get("nodes_ranked", stage_a.get("ranked_nodes", []))
            top_a_names = [n["node_name"] for n in ranked_nodes[:20]]
            boundary_names = [
                n["name"]
                for n in q_nodes_info
                if n.get("is_boundary") or n.get("structural_role") in ("stem", "head", "attention", "layernorm_neighbor")
            ]
            # Merge unique candidates preserving sensitivity priority
            cand_nodes: list[str] = []
            seen_c: set[str] = set()
            for nm in top_a_names + boundary_names:
                if nm and nm not in seen_c:
                    seen_c.add(nm)
                    cand_nodes.append(nm)
            cand_nodes = cand_nodes[:24]
            logger.info("[%s] Stage A done (%d nodes); running fast Stage B single-node ablation on %d nodes...", model_id, len(ranked_nodes), len(cand_nodes))

            # Fast Stage B: test single-node FP32 protection on fast subset
            r0_fast_m, _ = evaluate_variant(
                model_id, r0_path, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det, fast_subset=True
            )
            r0_fast_score = float(r0_fast_m["primary_score"])
            ablation_rows: list[dict[str, Any]] = []
            with tempfile.TemporaryDirectory(prefix="baas_sb_") as tmp_dir:
                tmp_onnx = Path(tmp_dir) / "probe.onnx"
                for node_name in cand_nodes:
                    quantize_static_qdq(
                        prep_onnx=prep_onnx,
                        dst_onnx=tmp_onnx,
                        calib_reader=None,
                        calibrate_method=best_r0_meta["method"],
                        activation_type=best_r0_meta["act_type"],
                        weight_type="QInt8",
                        per_channel=True,
                        fp32_nodes=[node_name],
                        tensors_range=ranges_by_method[best_r0_meta["method"]],
                        op_types_to_quantize=list(COMPUTE_QDQ_OP_TYPES),
                    )
                    pm, _ = evaluate_variant(
                        model_id, tmp_onnx, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det, fast_subset=True
                    )
                    delta = float(pm["primary_score"]) - r0_fast_score
                    ablation_rows.append({"node_name": node_name, "fast_score": pm["primary_score"], "delta": round(delta, 6)})
            ablation_rows.sort(key=lambda r: (-r["delta"], cand_nodes.index(r["node_name"])))
            sensitivity_report = {
                "base_variant": best_r0_key,
                "stage_a_top10": ranked_nodes[:10],
                "stage_b_top15": ablation_rows[:15],
            }

            # Iterative mixed-precision FP32 protection rounds: 2, 4, 8, 14, 22 nodes (capped at 35%)
            max_cap = max(2, int(math.ceil(0.35 * total_q_nodes)))
            ordered_protect = [r["node_name"] for r in ablation_rows]
            for nm in [n["node_name"] for n in ranked_nodes]:
                if nm not in ordered_protect:
                    ordered_protect.append(nm)

            k_schedule = sorted({k for k in (2, 4, 8, 14, max_cap) if k <= max_cap})
            for r_idx, k in enumerate(k_schedule, 1):
                fp32_set = ordered_protect[:k]
                tag = f"mixed_r{r_idx}_fp32_{k}"
                dst = models_dir / f"{tag}.onnx"
                quantize_static_qdq(
                    prep_onnx=prep_onnx,
                    dst_onnx=dst,
                    calib_reader=None,
                    calibrate_method=best_r0_meta["method"],
                    activation_type=best_r0_meta["act_type"],
                    weight_type="QInt8",
                    per_channel=True,
                    fp32_nodes=fp32_set,
                    tensors_range=ranges_by_method[best_r0_meta["method"]],
                    op_types_to_quantize=list(COMPUTE_QDQ_OP_TYPES),
                )
                m_mix, _ = evaluate_variant(model_id, dst, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det)
                g_mix = check_accuracy_gates(model_id, fp32_metrics, m_mix)
                round_info = {
                    "tag": tag,
                    "onnx_path": str(dst),
                    "fp32_node_count": k,
                    "fp32_ratio": round(k / max(1, total_q_nodes), 4),
                    "fp32_nodes": fp32_set,
                    "metrics": m_mix,
                    "gate": g_mix,
                }
                mixed_rounds.append(round_info)
                variants[tag] = {
                    "onnx_path": str(dst),
                    "fp32_node_count": k,
                    "fp32_ratio": round(k / max(1, total_q_nodes), 4),
                    "metrics": m_mix,
                    "gate": g_mix,
                }
                logger.info(
                    "[%s] %s (%d/%d FP32) primary=%.4f size=%.2f MiB pass=%s %s",
                    model_id,
                    tag,
                    k,
                    total_q_nodes,
                    m_mix["primary_score"],
                    m_mix["size_mib"],
                    g_mix["passed"],
                    g_mix["failures"],
                )
                if g_mix["passed"]:
                    break
        except Exception as exc:
            sensitivity_report["error"] = f"{type(exc).__name__}: {exc}"
            logger.warning("[%s] Sensitivity/mixed recovery failed: %s", model_id, exc)

    summary = {
        "model_id": model_id,
        "source_onnx": str(src_onnx),
        "total_quantizable_nodes": total_q_nodes,
        "best_static_r0_key": best_r0_key,
        "variants": variants,
        "sensitivity": sensitivity_report,
        "mixed_rounds": mixed_rounds,
    }
    (run_dir / "quant_summary.json").write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
    gc.collect()
    return summary


_LATENCY_WORKER_CODE = r'''
import ctypes, json, sys, time
import numpy as np
import onnxruntime as ort

cfg = json.loads(sys.stdin.read())
# Pin process strictly to CCD0 (cores 0-7) on Ryzen 9 9950X.
kernel32 = ctypes.windll.kernel32
kernel32.GetCurrentProcess.restype = ctypes.c_void_p
kernel32.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
kernel32.SetProcessAffinityMask.restype = ctypes.c_int
handle = kernel32.GetCurrentProcess()
ok_aff = bool(kernel32.SetProcessAffinityMask(handle, 0x00FF))
if not ok_aff:
    raise RuntimeError("Failed to pin latency worker to CCD0 (affinity mask 0x00FF)")

out = {"ort_version": ort.__version__, "affinity_0xff": ok_aff, "models": {}}
for item in cfg["jobs"]:
    key = item["key"]
    path = item["onnx_path"]
    sizes = item["sizes"]
    warmup = int(item.get("warmup", 12))
    runs = int(item.get("runs", 60))
    entry = {"onnx_path": path, "ok": True, "threads": {}}
    try:
        for th in (1, 4):
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = th
            opts.inter_op_num_threads = 1
            opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
            opts.enable_cpu_mem_arena = False
            opts.log_severity_level = 3
            sess = ort.InferenceSession(path, sess_options=opts, providers=["CPUExecutionProvider"])
            inp_name = sess.get_inputs()[0].name
            th_res = {}
            for sname, shape in sizes:
                arr = np.random.RandomState(42).uniform(-1.0, 1.0, size=shape).astype(np.float32)
                for _ in range(warmup):
                    y = sess.run(None, {inp_name: arr})[0]
                finite = bool(np.all(np.isfinite(y)))
                times = []
                for _ in range(runs):
                    t0 = time.perf_counter()
                    sess.run(None, {inp_name: arr})
                    times.append((time.perf_counter() - t0) * 1000.0)
                t_arr = np.asarray(times, dtype=np.float64)
                th_res[sname] = {
                    "p50_ms": round(float(np.percentile(t_arr, 50)), 4),
                    "p95_ms": round(float(np.percentile(t_arr, 95)), 4),
                    "mean_ms": round(float(np.mean(t_arr)), 4),
                    "finite": finite,
                }
            entry["threads"][f"{th}T"] = th_res
    except Exception as exc:
        entry["ok"] = False
        entry["error"] = f"{type(exc).__name__}: {exc}"
    out["models"][key] = entry
print(json.dumps(out))
'''


def run_latency_and_ops_phase(out_root: Path, model_ids: list[str]) -> dict[str, Any]:
    """Run exclusive CCD0 ORT 1.22.1 latency & Slim ORT op-diff on key variants of all models."""
    jobs: list[dict[str, Any]] = []
    op_probe_targets: dict[str, Path] = {}

    for mid in model_ids:
        summ_path = out_root / "runs" / mid / "quant_summary.json"
        if not summ_path.is_file():
            continue
        summ = json.loads(summ_path.read_text(encoding="utf-8"))
        variants = summ["variants"]
        # Pick key variants to time: fp32, fp16, dynamic_int8_matmul_s8/u8, dynamic_int8_all,
        # best static R0, all_compute_w8a16, and best/last mixed round.
        picked: list[str] = ["fp32", "fp16", "dynamic_int8_matmul_s8", "dynamic_int8_matmul_u8", "dynamic_int8_all"]
        r0 = summ.get("best_static_r0_key")
        if r0:
            picked.append(r0)
        picked.append("all_compute_w8a16")
        if summ.get("mixed_rounds"):
            best_mix = max(
                summ["mixed_rounds"],
                key=lambda r: (float(r["metrics"]["primary_score"]), -int(r["fp32_node_count"])),
            )
            picked.append(best_mix["tag"])
            if summ["mixed_rounds"][-1]["tag"] != best_mix["tag"]:
                picked.append(summ["mixed_rounds"][-1]["tag"])
        # Also include any variant that PASSED accuracy gate!
        for vk, vv in variants.items():
            if isinstance(vv, dict) and vv.get("gate", {}).get("passed") and vk not in picked:
                picked.append(vk)

        seen: set[str] = set()
        for vk in picked:
            if vk in seen or vk not in variants:
                continue
            vv = variants[vk]
            if not isinstance(vv, dict) or "onnx_path" not in vv:
                continue
            seen.add(vk)
            job_key = f"{mid}::{vk}"
            jobs.append(
                {
                    "key": job_key,
                    "onnx_path": vv["onnx_path"],
                    "sizes": SCHEME_M_SPECS[mid]["latency_sizes"],
                    "warmup": 12,
                    "runs": 60 if SCHEME_M_SPECS[mid]["task"] != "ocr_det" else 40,
                }
            )
            if vk != "fp32":
                op_probe_targets[job_key] = Path(vv["onnx_path"])

    logger.info("Launching exclusive CCD0 ORT 1.22.1 latency sweep for %d model variants...", len(jobs))
    py_exe = resolve_ort122_python(DEFAULT_ORT122_PYTHON)
    env = os.environ.copy()
    env["PYTHONPATH"] = str(DEFAULT_ORT122_PYDEPS)
    proc = subprocess.run(
        [str(py_exe), "-c", _LATENCY_WORKER_CODE],
        input=json.dumps({"jobs": jobs}),
        capture_output=True,
        text=True,
        env=env,
        check=True,
    )
    lat_data = json.loads(proc.stdout)

    logger.info("Running Slim ORT 1.22.1 operator delta probe on %d quantized variants...", len(op_probe_targets))
    op_deltas: dict[str, Any] = {}
    for job_key, path in op_probe_targets.items():
        op_deltas[job_key] = probe_slim_ort_delta([path], repo_root=_REPO_ROOT)

    result = {
        "ort_version": lat_data.get("ort_version"),
        "affinity_0xff": lat_data.get("affinity_0xff"),
        "latency": lat_data.get("models", {}),
        "slim_ort_deltas": op_deltas,
    }
    (out_root / "scheme_m_latency_and_ops.json").write_text(
        json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    return result


def aggregate_all(out_root: Path, model_ids: list[str]) -> dict[str, Any]:
    lat_ops = json.loads((out_root / "scheme_m_latency_and_ops.json").read_text(encoding="utf-8"))
    agg: dict[str, Any] = {
        "ort_version": lat_ops["ort_version"],
        "affinity_0xff": lat_ops["affinity_0xff"],
        "models": {},
    }
    for mid in model_ids:
        summ = json.loads((out_root / "runs" / mid / "quant_summary.json").read_text(encoding="utf-8"))
        for vk, vv in summ["variants"].items():
            jkey = f"{mid}::{vk}"
            if jkey in lat_ops["latency"]:
                vv["ort122_latency"] = lat_ops["latency"][jkey]
            if jkey in lat_ops["slim_ort_deltas"]:
                vv["slim_ort_delta"] = lat_ops["slim_ort_deltas"][jkey]
        agg["models"][mid] = summ
    (out_root / "scheme_m_quant_final_summary.json").write_text(
        json.dumps(agg, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    return agg


def run_sensitivity_recovery_only(model_id: str, out_root: Path) -> dict[str, Any]:
    """Run Stage A/B sensitivity + iterative FP32 mixed-precision recovery on an existing quant_summary.json."""
    spec = SCHEME_M_SPECS[model_id]
    run_dir = out_root / "runs" / model_id
    models_dir = run_dir / "models"
    summ_path = run_dir / "quant_summary.json"
    summary = json.loads(summ_path.read_text(encoding="utf-8"))
    best_r0_key = summary.get("best_static_r0_key")
    if not best_r0_key:
        return summary
    variants = summary["variants"]
    if variants[best_r0_key]["gate"]["passed"]:
        logger.info("[%s] %s already passed; skipping recovery.", model_id, best_r0_key)
        return summary

    manifest = json.loads(DATASET_MANIFEST.read_text(encoding="utf-8"))
    bd_gt = json.loads(BATTLE_DIGITS_GT.read_text(encoding="utf-8"))
    neg_items = json.loads(NEGATIVES_MANIFEST.read_text(encoding="utf-8"))["items"]
    prep_onnx = models_dir / "prepared_fp32.onnx"
    r0_path = Path(variants[best_r0_key]["onnx_path"])
    method = variants[best_r0_key]["calibrate_method"]
    act_type = variants[best_r0_key]["activation_type"]
    fp32_metrics = variants["fp32"]["metrics"]
    is_det = spec["task"] == "ocr_det"
    teacher_det = None
    if is_det:
        _, teacher_det = evaluate_variant(model_id, spec["onnx"], manifest, bd_gt, neg_items)

    q_nodes_info = list_quantizable_nodes(prep_onnx)
    total_q_nodes = len(q_nodes_info)
    prep_sess = _make_session(prep_onnx, threads=2)
    prep_input_name = prep_sess.get_inputs()[0].name
    del prep_sess

    calib_paths = _build_calib_paths(model_id, manifest)
    det_eval_cal = OcrDetEvaluator(ModelSpec(model_id=model_id, task="ocr_det", onnx_path=prep_onnx)) if is_det else None
    rec_eval_cal = OcrRecEvaluator(ModelSpec(model_id=model_id, task="ocr_rec", onnx_path=prep_onnx, dict_path=spec["dict"])) if not is_det else None
    calib_reader = _ListCalibrationReader(calib_paths, prep_input_name, is_det=is_det, det_eval=det_eval_cal, rec_eval=rec_eval_cal)

    logger.info("[%s] Re-calibrating %s for mixed-precision recovery...", model_id, method)
    t_range = calibrate_tensors_range(prep_onnx, calib_reader, calibrate_method=method, calib_percentile=99.99)

    debug_reader = _ListCalibrationReader(calib_paths[:20], prep_input_name, is_det=is_det, det_eval=det_eval_cal, rec_eval=rec_eval_cal)
    stage_a = run_qdq_loss_debug(
        prep_fp32_onnx=prep_onnx,
        qdq_int8_onnx=r0_path,
        calib_reader=debug_reader,
        out_dir=run_dir / "stage_a",
        max_samples=16,
    )
    ranked_nodes = stage_a.get("nodes_ranked", stage_a.get("ranked_nodes", []))
    top_a_names = [n["node_name"] for n in ranked_nodes[:20]]
    boundary_names = [
        n["name"]
        for n in q_nodes_info
        if n.get("is_boundary") or n.get("structural_role") in ("stem", "head", "attention", "layernorm_neighbor")
    ]
    cand_nodes: list[str] = []
    seen_c: set[str] = set()
    for nm in top_a_names + boundary_names:
        if nm and nm not in seen_c:
            seen_c.add(nm)
            cand_nodes.append(nm)
    cand_nodes = cand_nodes[:24]
    logger.info("[%s] Stage A done (%d nodes); running Stage B single-node ablation on %d nodes...", model_id, len(ranked_nodes), len(cand_nodes))

    r0_fast_m, _ = evaluate_variant(model_id, r0_path, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det, fast_subset=True)
    r0_fast_score = float(r0_fast_m["primary_score"])
    ablation_rows: list[dict[str, Any]] = []
    with tempfile.TemporaryDirectory(prefix="baas_sb_") as tmp_dir:
        tmp_onnx = Path(tmp_dir) / "probe.onnx"
        for node_name in cand_nodes:
            quantize_static_qdq(
                prep_onnx=prep_onnx,
                dst_onnx=tmp_onnx,
                calib_reader=None,
                calibrate_method=method,
                activation_type=act_type,
                weight_type="QInt8",
                per_channel=True,
                fp32_nodes=[node_name],
                tensors_range=t_range,
                op_types_to_quantize=list(COMPUTE_QDQ_OP_TYPES),
            )
            pm, _ = evaluate_variant(model_id, tmp_onnx, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det, fast_subset=True)
            delta = float(pm["primary_score"]) - r0_fast_score
            ablation_rows.append({"node_name": node_name, "fast_score": pm["primary_score"], "delta": round(delta, 6)})
    ablation_rows.sort(key=lambda r: (-r["delta"], cand_nodes.index(r["node_name"])))
    summary["sensitivity"] = {
        "base_variant": best_r0_key,
        "stage_a_top10": ranked_nodes[:10],
        "stage_b_top15": ablation_rows[:15],
    }

    max_cap = max(2, int(math.ceil(0.35 * total_q_nodes)))
    ordered_protect = [r["node_name"] for r in ablation_rows]
    for nm in [n["node_name"] for n in ranked_nodes]:
        if nm not in ordered_protect:
            ordered_protect.append(nm)

    k_schedule = sorted({k for k in (2, 4, 8, 14, max_cap) if k <= max_cap})
    mixed_rounds: list[dict[str, Any]] = []
    for r_idx, k in enumerate(k_schedule, 1):
        fp32_set = ordered_protect[:k]
        tag = f"mixed_r{r_idx}_fp32_{k}"
        dst = models_dir / f"{tag}.onnx"
        quantize_static_qdq(
            prep_onnx=prep_onnx,
            dst_onnx=dst,
            calib_reader=None,
            calibrate_method=method,
            activation_type=act_type,
            weight_type="QInt8",
            per_channel=True,
            fp32_nodes=fp32_set,
            tensors_range=t_range,
            op_types_to_quantize=list(COMPUTE_QDQ_OP_TYPES),
        )
        m_mix, _ = evaluate_variant(model_id, dst, manifest, bd_gt, neg_items, teacher_det_boxes=teacher_det)
        g_mix = check_accuracy_gates(model_id, fp32_metrics, m_mix)
        round_info = {
            "tag": tag,
            "onnx_path": str(dst),
            "fp32_node_count": k,
            "fp32_ratio": round(k / max(1, total_q_nodes), 4),
            "fp32_nodes": fp32_set,
            "metrics": m_mix,
            "gate": g_mix,
        }
        mixed_rounds.append(round_info)
        variants[tag] = {
            "onnx_path": str(dst),
            "fp32_node_count": k,
            "fp32_ratio": round(k / max(1, total_q_nodes), 4),
            "metrics": m_mix,
            "gate": g_mix,
        }
        logger.info("[%s] %s (%d/%d FP32) primary=%.4f size=%.2f MiB pass=%s %s", model_id, tag, k, total_q_nodes, m_mix["primary_score"], m_mix["size_mib"], g_mix["passed"], g_mix["failures"])
        if g_mix["passed"]:
            break

    summary["mixed_rounds"] = mixed_rounds
    summ_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
    gc.collect()
    return summary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--models",
        nargs="+",
        default=list(SCHEME_M_SPECS.keys()),
        choices=list(SCHEME_M_SPECS.keys()),
    )
    parser.add_argument("--out-root", type=Path, default=DEFAULT_OUT_ROOT)
    parser.add_argument("--skip-quant", action="store_true")
    parser.add_argument("--only-sensitivity", action="store_true")
    parser.add_argument("--skip-latency", action="store_true")
    args = parser.parse_args()

    args.out_root.mkdir(parents=True, exist_ok=True)
    if args.only_sensitivity:
        for mid in args.models:
            run_sensitivity_recovery_only(mid, args.out_root)
    elif not args.skip_quant:
        for mid in args.models:
            run_model_quant(mid, args.out_root)
    if not args.skip_latency:
        run_latency_and_ops_phase(args.out_root, args.models)
        aggregate_all(args.out_root, args.models)
    logger.info("Scheme M quantization benchmark complete -> %s", args.out_root)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
