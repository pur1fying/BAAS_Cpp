"""Two-stage layer-wise quantization sensitivity analyzer for BAAS ONNX models.

Stage A (`run_qdq_loss_debug`):
  Uses `onnxruntime.quantization.qdq_loss_debug` on 16-24 representative/worst eval
  samples to compute per-tensor and per-node SQNR (dB), Cosine similarity, MSE, and
  Max Abs Error for both activations and weights, then maps tensors back to producing
  quantizable nodes (Conv/MatMul/Gemm/ConvTranspose) and ranks worst-to-best.

Stage B (`run_end_to_end_attribution`):
  Takes Top-20 worst-SQNR nodes UNION structural boundary nodes (stem, head, attention,
  layernorm_neighbor), tests single-node FP32 protection on a fast representative subset
  (~120 eval images including worst INT8 failures), and ranks nodes by actual end-to-end
  Precision/Recall/mAP/1-CER/ExactMatch recovery delta.
"""

from __future__ import annotations

import csv
import gc
import json
import logging
import math
import tempfile
from collections import deque
from pathlib import Path
from typing import Any, Optional, Sequence, Union

import numpy as np
import onnx
import onnxruntime as ort
from onnxruntime.quantization import CalibrationDataReader, qdq_loss_debug

if __package__:
    from .quantizer import (
        QUANTIZABLE_OP_TYPES,
        calibrate_tensors_range,
        list_quantizable_nodes,
        quantize_static_qdq,
    )
else:
    from quantizer import (
        QUANTIZABLE_OP_TYPES,
        calibrate_tensors_range,
        list_quantizable_nodes,
        quantize_static_qdq,
    )

logger = logging.getLogger(__name__)

_MAX_SQNR_DB = 120.0
_MIN_SQNR_DB = -120.0
_PASSTHROUGH_OPS = frozenset(
    {
        "Relu",
        "Clip",
        "Sigmoid",
        "HardSigmoid",
        "HardSwish",
        "LeakyRelu",
        "Silu",
        "Mul",
        "Add",
        "Sub",
        "Div",
        "BatchNormalization",
        "Reshape",
        "Transpose",
        "Squeeze",
        "Unsqueeze",
        "Flatten",
        "Identity",
        "Cast",
        "Dropout",
    }
)


class _BoundedReplayReader(CalibrationDataReader):
    """Caches up to `max_samples` batches from an upstream reader for exact replay."""

    def __init__(self, source_reader: CalibrationDataReader, max_samples: int = 24) -> None:
        if hasattr(source_reader, "rewind"):
            source_reader.rewind()
        self._batches: list[dict[str, np.ndarray]] = []
        for _ in range(max(1, int(max_samples))):
            batch = source_reader.get_next()
            if batch is None:
                break
            self._batches.append(batch)
        if not self._batches:
            raise RuntimeError("No calibration/eval samples available for Stage A sensitivity.")
        self._idx = 0

    @property
    def num_samples(self) -> int:
        return len(self._batches)

    def get_next(self) -> Optional[dict[str, np.ndarray]]:
        if self._idx >= len(self._batches):
            return None
        item = self._batches[self._idx]
        self._idx += 1
        return item

    def rewind(self) -> None:
        self._idx = 0


def _flatten_pair(
    x: Union[Sequence[np.ndarray], np.ndarray, Any],
    y: Union[Sequence[np.ndarray], np.ndarray, Any],
) -> tuple[np.ndarray, np.ndarray]:
    x_list = list(x) if isinstance(x, (list, tuple)) else [x]
    y_list = list(y) if isinstance(y, (list, tuple)) else [y]
    if len(x_list) != len(y_list):
        n = min(len(x_list), len(y_list))
        x_list = x_list[:n]
        y_list = y_list[:n]
    left = np.concatenate([np.asarray(a, dtype=np.float64).ravel() for a in x_list])
    right = np.concatenate([np.asarray(b, dtype=np.float64).ravel() for b in y_list])
    if left.size != right.size:
        n = min(left.size, right.size)
        left = left[:n]
        right = right[:n]
    return left, right


def _safe_sqnr_db(
    x: Union[Sequence[np.ndarray], np.ndarray],
    y: Union[Sequence[np.ndarray], np.ndarray],
) -> float:
    left, right = _flatten_pair(x, y)
    if left.size == 0:
        return _MAX_SQNR_DB
    if not (np.all(np.isfinite(left)) and np.all(np.isfinite(right))):
        return _MIN_SQNR_DB
    signal_norm = float(np.linalg.norm(left))
    diff_norm = float(np.linalg.norm(left - right))
    if diff_norm <= 1e-12:
        return _MAX_SQNR_DB
    if signal_norm <= 1e-12:
        return _MIN_SQNR_DB
    val = 20.0 * math.log10(signal_norm / diff_norm)
    return float(max(_MIN_SQNR_DB, min(_MAX_SQNR_DB, val)))


def _safe_cosine(
    x: Union[Sequence[np.ndarray], np.ndarray],
    y: Union[Sequence[np.ndarray], np.ndarray],
) -> float:
    left, right = _flatten_pair(x, y)
    if left.size == 0:
        return 1.0
    if not (np.all(np.isfinite(left)) and np.all(np.isfinite(right))):
        return -1.0
    norm_l = float(np.linalg.norm(left))
    norm_r = float(np.linalg.norm(right))
    if norm_l <= 1e-12 and norm_r <= 1e-12:
        return 1.0
    if norm_l <= 1e-12 or norm_r <= 1e-12:
        return 0.0
    cos = float(np.dot(left, right) / (norm_l * norm_r))
    return float(max(-1.0, min(1.0, cos)))


def _safe_mse(
    x: Union[Sequence[np.ndarray], np.ndarray],
    y: Union[Sequence[np.ndarray], np.ndarray],
) -> float:
    left, right = _flatten_pair(x, y)
    if left.size == 0:
        return 0.0
    diff = left - right
    if not np.all(np.isfinite(diff)):
        return float("inf")
    return float(np.mean(diff * diff))


def _safe_max_abs(
    x: Union[Sequence[np.ndarray], np.ndarray],
    y: Union[Sequence[np.ndarray], np.ndarray],
) -> float:
    left, right = _flatten_pair(x, y)
    if left.size == 0:
        return 0.0
    diff = np.abs(left - right)
    if not np.all(np.isfinite(diff)):
        return float("inf")
    return float(np.max(diff))


def _sanitize_float(val: Optional[float]) -> Optional[float]:
    if val is None:
        return None
    if math.isnan(val) or math.isinf(val):
        return None
    return round(float(val), 6)


def _build_tensor_to_qnode_map(
    prep_fp32_onnx: Path,
    quantizable_nodes: list[dict[str, Any]],
) -> tuple[dict[str, str], dict[str, list[str]]]:
    """Map activation tensors and weight initializers back to quantizable node names."""
    model = onnx.load(str(prep_fp32_onnx))
    nodes = list(model.graph.node)
    initializers = {init.name for init in model.graph.initializer}

    qnode_by_graph_idx = {entry["graph_index"]: entry["name"] for entry in quantizable_nodes}
    producer_idx: dict[str, int] = {}
    weight_to_nodes: dict[str, list[str]] = {}

    for idx, node in enumerate(nodes):
        for out in node.output:
            if out:
                producer_idx[out] = idx
        if idx in qnode_by_graph_idx:
            qname = qnode_by_graph_idx[idx]
            for inp in node.input:
                if inp in initializers:
                    weight_to_nodes.setdefault(inp, []).append(qname)

    def _trace_upstream_qnode(tensor_name: str, max_hops: int = 4) -> Optional[str]:
        if tensor_name not in producer_idx:
            return None
        start = producer_idx[tensor_name]
        if start in qnode_by_graph_idx:
            return qnode_by_graph_idx[start]
        bfs: deque[tuple[int, int]] = deque([(start, 0)])
        seen: set[int] = set()
        while bfs:
            cur, depth = bfs.popleft()
            if cur in seen or depth > max_hops:
                continue
            seen.add(cur)
            node = nodes[cur]
            if cur in qnode_by_graph_idx:
                return qnode_by_graph_idx[cur]
            if node.op_type not in _PASSTHROUGH_OPS:
                continue
            for inp in node.input:
                if inp in producer_idx:
                    bfs.append((producer_idx[inp], depth + 1))
        return None

    act_tensor_to_node: dict[str, str] = {}
    for tensor_name in producer_idx:
        owner = _trace_upstream_qnode(tensor_name)
        if owner is not None:
            act_tensor_to_node[tensor_name] = owner

    return act_tensor_to_node, weight_to_nodes


class _RunningPairStats:
    """Exact streaming accumulator for SQNR (dB), Cosine similarity, MSE, and MaxAbs."""

    __slots__ = ("sum_x2", "sum_y2", "sum_xy", "sum_diff2", "count", "max_abs", "non_finite")

    def __init__(self) -> None:
        self.sum_x2 = 0.0
        self.sum_y2 = 0.0
        self.sum_xy = 0.0
        self.sum_diff2 = 0.0
        self.count = 0
        self.max_abs = 0.0
        self.non_finite = False

    def update(self, x_seq: Any, y_seq: Any) -> None:
        left, right = _flatten_pair(x_seq, y_seq)
        if left.size == 0:
            return
        if not (np.all(np.isfinite(left)) and np.all(np.isfinite(right))):
            self.non_finite = True
            return
        diff = left - right
        self.sum_x2 += float(np.dot(left, left))
        self.sum_y2 += float(np.dot(right, right))
        self.sum_xy += float(np.dot(left, right))
        self.sum_diff2 += float(np.dot(diff, diff))
        self.count += int(left.size)
        cur_max = float(np.max(np.abs(diff)))
        if cur_max > self.max_abs:
            self.max_abs = cur_max

    def sqnr_db(self) -> float:
        if self.count == 0:
            return _MAX_SQNR_DB
        if self.non_finite:
            return _MIN_SQNR_DB
        signal_norm = math.sqrt(self.sum_x2)
        diff_norm = math.sqrt(self.sum_diff2)
        if diff_norm <= 1e-12:
            return _MAX_SQNR_DB
        if signal_norm <= 1e-12:
            return _MIN_SQNR_DB
        val = 20.0 * math.log10(signal_norm / diff_norm)
        return float(max(_MIN_SQNR_DB, min(_MAX_SQNR_DB, val)))

    def cosine_sim(self) -> float:
        if self.count == 0:
            return 1.0
        if self.non_finite:
            return -1.0
        norm_l = math.sqrt(self.sum_x2)
        norm_r = math.sqrt(self.sum_y2)
        if norm_l <= 1e-12 and norm_r <= 1e-12:
            return 1.0
        if norm_l <= 1e-12 or norm_r <= 1e-12:
            return 0.0
        cos = self.sum_xy / (norm_l * norm_r)
        return float(max(-1.0, min(1.0, cos)))

    def mse(self) -> float:
        if self.count == 0:
            return 0.0
        if self.non_finite:
            return float("inf")
        return float(self.sum_diff2 / self.count)

    def max_abs_err(self) -> float:
        if self.count == 0:
            return 0.0
        if self.non_finite:
            return float("inf")
        return float(self.max_abs)


def _create_debug_session(augmented_onnx: Path) -> ort.InferenceSession:
    """Create an ORT session for Stage A activation capture with bounded memory."""
    opts = ort.SessionOptions()
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    opts.enable_cpu_mem_arena = False
    opts.enable_mem_pattern = False
    opts.intra_op_num_threads = 2
    opts.inter_op_num_threads = 1
    opts.log_severity_level = 3
    return ort.InferenceSession(str(augmented_onnx), sess_options=opts, providers=["CPUExecutionProvider"])


def _run_single_augmented(
    session: ort.InferenceSession,
    output_names: list[str],
    input_feed: dict[str, np.ndarray],
) -> dict[str, list[np.ndarray]]:
    """Run one sample through an augmented debug model and extract saved tensors."""
    postfix = getattr(qdq_loss_debug, "_TENSOR_SAVE_POSTFIX", "_ReshapedSavedOutput")
    postfix_len = len(postfix)
    outputs = session.run(None, input_feed)
    result: dict[str, list[np.ndarray]] = {}
    for name, arr in zip(output_names, outputs):
        if name.endswith(postfix):
            result[name[:-postfix_len]] = [arr]
    return result


def run_qdq_loss_debug(
    prep_fp32_onnx: Path,
    qdq_int8_onnx: Path,
    calib_reader: CalibrationDataReader,
    out_dir: Path,
    max_samples: int = 24,
) -> dict[str, Any]:
    """Stage A: Per-tensor and per-node SQNR / Cosine / MSE / MaxAbs analysis via ORT qdq_loss_debug.

    Streams intermediate activations one sample at a time and accumulates exact sufficient
    statistics so high-resolution models (e.g. OCR Det) stay within O(1)-sample RAM while
    producing mathematically identical SQNR/Cosine/MSE/MaxAbs metrics.

    Saves `layer_sensitivity_stage_a.json` and `layer_sensitivity_stage_a.csv` under `out_dir`.
    """
    prep_path = Path(prep_fp32_onnx).resolve()
    qdq_path = Path(qdq_int8_onnx).resolve()
    out_path = Path(out_dir).resolve()
    out_path.mkdir(parents=True, exist_ok=True)

    replay_reader = _BoundedReplayReader(calib_reader, max_samples=max_samples)
    logger.info(
        "Stage A (qdq_loss_debug): streaming intermediate activations on %d samples...",
        replay_reader.num_samples,
    )

    qdq_stats: dict[str, _RunningPairStats] = {}
    xmodel_stats: dict[str, _RunningPairStats] = {}
    samples_processed = 0

    with tempfile.TemporaryDirectory(prefix="baas_qdq_dbg_") as tmp_dir:
        tmp_root = Path(tmp_dir)
        aug_fp32 = tmp_root / "aug_fp32.onnx"
        aug_qdq = tmp_root / "aug_qdq.onnx"

        qdq_loss_debug.modify_model_output_intermediate_tensors(str(prep_path), str(aug_fp32))
        qdq_loss_debug.modify_model_output_intermediate_tensors(str(qdq_path), str(aug_qdq))

        sess_fp32 = _create_debug_session(aug_fp32)
        sess_qdq = _create_debug_session(aug_qdq)
        fp32_out_names = [o.name for o in sess_fp32.get_outputs()]
        qdq_out_names = [o.name for o in sess_qdq.get_outputs()]

        replay_reader.rewind()
        for sample_idx in range(replay_reader.num_samples):
            input_feed = replay_reader.get_next()
            if input_feed is None:
                break
            try:
                float_acts_one = _run_single_augmented(sess_fp32, fp32_out_names, input_feed)
                qdq_acts_one = _run_single_augmented(sess_qdq, qdq_out_names, input_feed)
                act_match_one = qdq_loss_debug.create_activation_matching(qdq_acts_one, float_acts_one)
                for t_name, match_dict in act_match_one.items():
                    qdq_stats.setdefault(t_name, _RunningPairStats()).update(
                        match_dict["pre_qdq"], match_dict["post_qdq"]
                    )
                    float_vals = match_dict.get("float")
                    if float_vals:
                        xmodel_stats.setdefault(t_name, _RunningPairStats()).update(
                            float_vals, match_dict["post_qdq"]
                        )
                samples_processed += 1
            except Exception as exc:
                logger.warning(
                    "Stage A skipping sample %d/%d due to runtime error (%s: %s).",
                    sample_idx + 1,
                    replay_reader.num_samples,
                    type(exc).__name__,
                    exc,
                )
            finally:
                float_acts_one = None  # type: ignore[assignment]
                qdq_acts_one = None  # type: ignore[assignment]
                act_match_one = None  # type: ignore[assignment]
                gc.collect()

        del sess_fp32
        del sess_qdq
        gc.collect()

    if samples_processed == 0:
        raise RuntimeError("Stage A qdq_loss_debug failed on all samples.")

    weight_match = qdq_loss_debug.create_weight_matching(str(prep_path), str(qdq_path))
    w_sqnr = qdq_loss_debug.compute_weight_error(weight_match, err_func=_safe_sqnr_db)
    w_cos = qdq_loss_debug.compute_weight_error(weight_match, err_func=_safe_cosine)
    w_mse = qdq_loss_debug.compute_weight_error(weight_match, err_func=_safe_mse)
    w_max_abs = qdq_loss_debug.compute_weight_error(weight_match, err_func=_safe_max_abs)

    quantizable_nodes = list_quantizable_nodes(prep_path)
    act_tensor_to_node, weight_to_nodes = _build_tensor_to_qnode_map(prep_path, quantizable_nodes)

    tensor_records: list[dict[str, Any]] = []
    node_act_buckets: dict[str, list[dict[str, Any]]] = {}
    for t_name in sorted(qdq_stats.keys()):
        qs = qdq_stats[t_name]
        xs = xmodel_stats.get(t_name)
        owner_node = act_tensor_to_node.get(t_name)
        rec = {
            "tensor_name": t_name,
            "producer_node": owner_node,
            "qdq_sqnr_db": _sanitize_float(qs.sqnr_db()),
            "xmodel_sqnr_db": _sanitize_float(xs.sqnr_db()) if xs is not None else None,
            "qdq_cosine_sim": _sanitize_float(qs.cosine_sim()),
            "xmodel_cosine_sim": _sanitize_float(xs.cosine_sim()) if xs is not None else None,
            "qdq_mse": _sanitize_float(qs.mse()),
            "xmodel_mse": _sanitize_float(xs.mse()) if xs is not None else None,
            "qdq_max_abs_err": _sanitize_float(qs.max_abs_err()),
            "xmodel_max_abs_err": _sanitize_float(xs.max_abs_err()) if xs is not None else None,
        }
        tensor_records.append(rec)
        if owner_node is not None:
            node_act_buckets.setdefault(owner_node, []).append(rec)

    node_weight_buckets: dict[str, list[dict[str, Any]]] = {}
    weight_records: list[dict[str, Any]] = []
    for w_name in sorted(w_sqnr.keys()):
        owners = weight_to_nodes.get(w_name, [])
        wrec = {
            "weight_name": w_name,
            "consumer_nodes": owners,
            "weight_sqnr_db": _sanitize_float(w_sqnr.get(w_name)),
            "weight_cosine_sim": _sanitize_float(w_cos.get(w_name)),
            "weight_mse": _sanitize_float(w_mse.get(w_name)),
            "weight_max_abs_err": _sanitize_float(w_max_abs.get(w_name)),
        }
        weight_records.append(wrec)
        for owner in owners:
            node_weight_buckets.setdefault(owner, []).append(wrec)

    def _min_non_none(values: list[Optional[float]]) -> Optional[float]:
        valid = [v for v in values if v is not None]
        return min(valid) if valid else None

    def _max_non_none(values: list[Optional[float]]) -> Optional[float]:
        valid = [v for v in values if v is not None]
        return max(valid) if valid else None

    ranked_nodes: list[dict[str, Any]] = []
    for node_info in quantizable_nodes:
        name = node_info["name"]
        acts = node_act_buckets.get(name, [])
        weights = node_weight_buckets.get(name, [])

        qdq_sqnr_db = _min_non_none([a["qdq_sqnr_db"] for a in acts])
        xmodel_sqnr_db = _min_non_none([a["xmodel_sqnr_db"] for a in acts])
        cosine_sim = _min_non_none(
            [a["xmodel_cosine_sim"] if a["xmodel_cosine_sim"] is not None else a["qdq_cosine_sim"] for a in acts]
        )
        mse = _max_non_none(
            [a["xmodel_mse"] if a["xmodel_mse"] is not None else a["qdq_mse"] for a in acts]
        )
        max_abs_err = _max_non_none(
            [a["xmodel_max_abs_err"] if a["xmodel_max_abs_err"] is not None else a["qdq_max_abs_err"] for a in acts]
        )

        weight_sqnr_db = _min_non_none([w["weight_sqnr_db"] for w in weights])
        weight_cosine_sim = _min_non_none([w["weight_cosine_sim"] for w in weights])
        weight_mse = _max_non_none([w["weight_mse"] for w in weights])
        weight_max_abs_err = _max_non_none([w["weight_max_abs_err"] for w in weights])

        # Blend local quantization shock (activation QDQ + weight SQNR) with cumulative error
        # so early bottleneck culprits surface alongside severe downstream error blowups.
        local_candidates = [v for v in (qdq_sqnr_db, weight_sqnr_db) if v is not None]
        local_sqnr = min(local_candidates) if local_candidates else None
        if local_sqnr is not None and xmodel_sqnr_db is not None:
            distortion_sqnr_db = 0.7 * local_sqnr + 0.3 * xmodel_sqnr_db
        elif local_sqnr is not None:
            distortion_sqnr_db = local_sqnr
        elif xmodel_sqnr_db is not None:
            distortion_sqnr_db = xmodel_sqnr_db
        else:
            distortion_sqnr_db = _MAX_SQNR_DB

        ranked_nodes.append(
            {
                "node_name": name,
                "op_type": node_info["op_type"],
                "index": node_info["index"],
                "structural_role": node_info["structural_role"],
                "is_boundary": node_info["is_boundary"],
                "param_count": node_info["param_count"],
                "distortion_sqnr_db": round(float(distortion_sqnr_db), 4),
                "qdq_sqnr_db": qdq_sqnr_db,
                "xmodel_sqnr_db": xmodel_sqnr_db,
                "cosine_sim": cosine_sim,
                "mse": mse,
                "max_abs_err": max_abs_err,
                "weight_sqnr_db": weight_sqnr_db,
                "weight_cosine_sim": weight_cosine_sim,
                "weight_mse": weight_mse,
                "weight_max_abs_err": weight_max_abs_err,
                "matched_activation_tensors": [a["tensor_name"] for a in acts],
            }
        )

    # Sort worst distortion first (lowest SQNR dB -> highest MSE -> earliest node).
    ranked_nodes.sort(
        key=lambda r: (
            r["distortion_sqnr_db"],
            -(r["mse"] if r["mse"] is not None else 0.0),
            r["index"],
        )
    )
    for rank, row in enumerate(ranked_nodes, start=1):
        row["stage_a_rank"] = rank

    json_path = out_path / "layer_sensitivity_stage_a.json"
    csv_path = out_path / "layer_sensitivity_stage_a.csv"

    payload = {
        "prep_fp32_onnx": str(prep_path),
        "qdq_int8_onnx": str(qdq_path),
        "num_samples": samples_processed,
        "num_quantizable_nodes": len(ranked_nodes),
        "num_matched_activation_tensors": len(tensor_records),
        "num_matched_weight_tensors": len(weight_records),
        "nodes_ranked": ranked_nodes,
        "activation_tensors": tensor_records,
        "weight_tensors": weight_records,
    }
    with json_path.open("w", encoding="utf-8", newline="\r\n") as fh:
        fh.write(json.dumps(payload, indent=2, ensure_ascii=False))

    csv_fields = [
        "stage_a_rank",
        "node_name",
        "op_type",
        "index",
        "structural_role",
        "is_boundary",
        "param_count",
        "distortion_sqnr_db",
        "qdq_sqnr_db",
        "xmodel_sqnr_db",
        "cosine_sim",
        "mse",
        "max_abs_err",
        "weight_sqnr_db",
        "weight_cosine_sim",
        "weight_mse",
        "weight_max_abs_err",
    ]
    with csv_path.open("w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=csv_fields, lineterminator="\r\n")
        writer.writeheader()
        for row in ranked_nodes:
            writer.writerow({k: row.get(k) for k in csv_fields})

    logger.info(
        "Stage A complete: ranked %d quantizable nodes (worst: %s @ %.2f dB).",
        len(ranked_nodes),
        ranked_nodes[0]["node_name"] if ranked_nodes else "none",
        ranked_nodes[0]["distortion_sqnr_db"] if ranked_nodes else 0.0,
    )
    return {
        **payload,
        "json_path": str(json_path),
        "csv_path": str(csv_path),
    }


def _select_representative_subset(
    items: list[dict[str, Any]],
    worst_ids: set[str],
    target_count: int,
    priority_subset_tag: Optional[str] = None,
) -> list[dict[str, Any]]:
    """Select up to `target_count` samples prioritizing worst INT8 failures + uniform coverage."""
    if not items or len(items) <= target_count:
        return list(items)

    selected: list[dict[str, Any]] = []
    seen_ids: set[str] = set()

    def _item_key(item: dict[str, Any], idx: int) -> str:
        return str(item.get("id", item.get("image_path", idx)))

    # 1. Include worst INT8 failure samples first (up to half the budget or all if few).
    worst_cap = max(1, int(target_count * 0.6))
    for idx, item in enumerate(items):
        key = _item_key(item, idx)
        if key in worst_ids and key not in seen_ids:
            selected.append(item)
            seen_ids.add(key)
            if len(selected) >= worst_cap:
                break

    # 2. Prioritize critical domain subset (e.g. battle_digits for ocr-rec-en-us).
    if priority_subset_tag:
        prio_cap = max(len(selected), int(target_count * 0.8))
        prio_pool = [
            (idx, it)
            for idx, it in enumerate(items)
            if it.get("subset") == priority_subset_tag and _item_key(it, idx) not in seen_ids
        ]
        if prio_pool and len(selected) < prio_cap:
            need = min(len(prio_pool), prio_cap - len(selected))
            step = max(1, len(prio_pool) // need)
            for idx, it in prio_pool[::step][:need]:
                key = _item_key(it, idx)
                if key not in seen_ids:
                    selected.append(it)
                    seen_ids.add(key)

    # 3. Fill remaining budget uniformly across remaining items.
    remaining = [(idx, it) for idx, it in enumerate(items) if _item_key(it, idx) not in seen_ids]
    need = target_count - len(selected)
    if need > 0 and remaining:
        indices = np.linspace(0, len(remaining) - 1, num=min(need, len(remaining)), dtype=int)
        for pos in indices:
            idx, it = remaining[int(pos)]
            key = _item_key(it, idx)
            if key not in seen_ids:
                selected.append(it)
                seen_ids.add(key)

    return selected


def _extract_numeric_deltas(base_metrics: dict[str, Any], cand_metrics: dict[str, Any]) -> dict[str, float]:
    deltas: dict[str, float] = {}
    for key, base_val in base_metrics.items():
        cand_val = cand_metrics.get(key)
        if isinstance(base_val, (int, float)) and isinstance(cand_val, (int, float)):
            if not (math.isnan(base_val) or math.isnan(cand_val)):
                deltas[key] = round(float(cand_val) - float(base_val), 6)
    return deltas


def _gate_deficit(gate_res: dict[str, Any]) -> float:
    """Sum of positive accuracy drops across top-level gate keys in `check_gates`."""
    total = 0.0
    for key, val in gate_res.get("deltas", {}).items():
        if "." not in key and key.endswith("_drop") and isinstance(val, (int, float)) and val > 0:
            total += float(val)
    return total


def run_end_to_end_attribution(
    prep_fp32_onnx: Path,
    round0_config: dict[str, Any],
    stage_a_result: dict[str, Any],
    evaluator: Any,
    spec: Any,
    eval_public: list[dict[str, Any]],
    eval_baas: list[dict[str, Any]],
    fp32_result: dict[str, Any],
    round0_result: dict[str, Any],
    out_dir: Path,
    tensors_range: Any = None,
    calib_reader: Optional[CalibrationDataReader] = None,
    intra_threads: int = 4,
    top_k_stage_a: int = 20,
    subset_public_size: int = 90,
    subset_baas_size: int = 30,
) -> dict[str, Any]:
    """Stage B: Single-node FP32 protection attribution on a fast representative subset.

    Tests Top-K worst-SQNR nodes UNION structural boundary nodes (`stem`, `head`,
    `attention`, `layernorm_neighbor`), measures exact end-to-end recovery delta vs
    Round-0 INT8, and saves `layer_sensitivity_stage_b.json`.
    """
    prep_path = Path(prep_fp32_onnx).resolve()
    out_path = Path(out_dir).resolve()
    out_path.mkdir(parents=True, exist_ok=True)

    calibrate_method = str(round0_config["calibrate_method"])
    activation_type = str(round0_config["activation_type"])
    weight_type = str(round0_config.get("weight_type", "QInt8"))
    per_channel = bool(round0_config.get("per_channel", True))

    if tensors_range is None:
        if calib_reader is None:
            raise ValueError("Stage B requires either cached tensors_range or calib_reader.")
        tensors_range = calibrate_tensors_range(
            prep_onnx=prep_path,
            calib_reader=calib_reader,
            calibrate_method=calibrate_method,
        )

    all_qnodes = list_quantizable_nodes(prep_path)
    stage_a_ranked = stage_a_result.get("nodes_ranked", [])
    stage_a_lookup = {row["node_name"]: row for row in stage_a_ranked}

    top_stage_a_names = [row["node_name"] for row in stage_a_ranked[:top_k_stage_a]]
    boundary_names = [node["name"] for node in all_qnodes if node["is_boundary"]]

    candidate_names: list[str] = []
    seen_candidates: set[str] = set()
    for name in top_stage_a_names + boundary_names:
        if name not in seen_candidates:
            candidate_names.append(name)
            seen_candidates.add(name)

    worst_ids = set(str(x) for x in round0_result.get("worst_sample_ids", []))
    prio_tag = "battle_digits" if getattr(spec, "model_id", "") == "ocr-rec-en-us" else None
    sub_public = _select_representative_subset(eval_public, worst_ids, subset_public_size)
    sub_baas = _select_representative_subset(eval_baas, worst_ids, subset_baas_size, priority_subset_tag=prio_tag)

    teacher_cache = fp32_result.get("teacher_outputs")
    logger.info(
        "Stage B (end-to-end attribution): %d candidate nodes on subset (%d public + %d baas)...",
        len(candidate_names),
        len(sub_public),
        len(sub_baas),
    )

    # Evaluate FP32 and Round-0 INT8 on the exact same subset for apples-to-apples deltas.
    sub_fp32 = evaluator.evaluate(
        onnx_path=spec.onnx_path,
        eval_public=sub_public,
        eval_baas=sub_baas,
        fp32_teacher_cache=teacher_cache,
        intra_threads=intra_threads,
        latency_runs=0,
    )

    with tempfile.TemporaryDirectory(prefix="baas_stage_b_") as tmp_dir:
        tmp_root = Path(tmp_dir)
        r0_sub_path = tmp_root / "round0_ref.onnx"
        quantize_static_qdq(
            prep_onnx=prep_path,
            dst_onnx=r0_sub_path,
            calib_reader=None,
            calibrate_method=calibrate_method,
            activation_type=activation_type,
            weight_type=weight_type,
            per_channel=per_channel,
            tensors_range=tensors_range,
        )
        sub_r0 = evaluator.evaluate(
            onnx_path=r0_sub_path,
            eval_public=sub_public,
            eval_baas=sub_baas,
            fp32_teacher_cache=teacher_cache,
            intra_threads=intra_threads,
            latency_runs=0,
        )
        r0_gate = evaluator.check_gates(sub_fp32, sub_r0, spec, check_latency=False)
        r0_primary = float(r0_gate.get("primary_score", 0.0))
        r0_deficit = _gate_deficit(r0_gate)
        r0_failures = len(r0_gate.get("failures", []))

        attributions: list[dict[str, Any]] = []
        for idx, node_name in enumerate(candidate_names, start=1):
            cand_onnx = tmp_root / f"cand_{idx:03d}.onnx"
            try:
                quantize_static_qdq(
                    prep_onnx=prep_path,
                    dst_onnx=cand_onnx,
                    calib_reader=None,
                    calibrate_method=calibrate_method,
                    activation_type=activation_type,
                    weight_type=weight_type,
                    per_channel=per_channel,
                    fp32_nodes=[node_name],
                    tensors_range=tensors_range,
                )
                cand_eval = evaluator.evaluate(
                    onnx_path=cand_onnx,
                    eval_public=sub_public,
                    eval_baas=sub_baas,
                    fp32_teacher_cache=teacher_cache,
                    intra_threads=intra_threads,
                    latency_runs=0,
                )
                cand_gate = evaluator.check_gates(sub_fp32, cand_eval, spec, check_latency=False)
                cand_primary = float(cand_gate.get("primary_score", 0.0))
                cand_deficit = _gate_deficit(cand_gate)
                cand_failures = len(cand_gate.get("failures", []))

                primary_delta = cand_primary - r0_primary
                deficit_reduction = r0_deficit - cand_deficit
                public_deltas = _extract_numeric_deltas(
                    sub_r0.get("metrics_public", {}),
                    cand_eval.get("metrics_public", {}),
                )
                baas_deltas = _extract_numeric_deltas(
                    sub_r0.get("metrics_baas", {}),
                    cand_eval.get("metrics_baas", {}),
                )
                # Combined attribution score rewards both primary metric gain and total gate-deficit closure.
                recovery_score = primary_delta + 0.5 * deficit_reduction
                sa = stage_a_lookup.get(node_name, {})
                attributions.append(
                    {
                        "node_name": node_name,
                        "op_type": sa.get("op_type", ""),
                        "structural_role": sa.get("structural_role", "body"),
                        "is_boundary": bool(sa.get("is_boundary", False)),
                        "param_count": int(sa.get("param_count", 0)),
                        "stage_a_rank": sa.get("stage_a_rank"),
                        "stage_a_sqnr_db": sa.get("distortion_sqnr_db"),
                        "tested_in_stage_b": True,
                        "recovery_score": round(float(recovery_score), 6),
                        "primary_score_delta": round(float(primary_delta), 6),
                        "gate_deficit_reduction": round(float(deficit_reduction), 6),
                        "failures_resolved": int(r0_failures - cand_failures),
                        "subset_accuracy_passed": bool(cand_gate.get("accuracy_passed", False)),
                        "public_metric_deltas": public_deltas,
                        "baas_metric_deltas": baas_deltas,
                        "error": None,
                    }
                )
            except Exception as exc:
                logger.warning("Stage B attribution failed for node %s: %s", node_name, exc)
                sa = stage_a_lookup.get(node_name, {})
                attributions.append(
                    {
                        "node_name": node_name,
                        "op_type": sa.get("op_type", ""),
                        "structural_role": sa.get("structural_role", "body"),
                        "is_boundary": bool(sa.get("is_boundary", False)),
                        "param_count": int(sa.get("param_count", 0)),
                        "stage_a_rank": sa.get("stage_a_rank"),
                        "stage_a_sqnr_db": sa.get("distortion_sqnr_db"),
                        "tested_in_stage_b": True,
                        "recovery_score": -1e9,
                        "primary_score_delta": 0.0,
                        "gate_deficit_reduction": 0.0,
                        "failures_resolved": 0,
                        "subset_accuracy_passed": False,
                        "public_metric_deltas": {},
                        "baas_metric_deltas": {},
                        "error": f"{type(exc).__name__}: {exc}",
                    }
                )
            finally:
                if cand_onnx.exists():
                    cand_onnx.unlink()

    # Rank tested candidates by recovery contribution descending (tie-break: boundary, worst Stage A SQNR).
    attributions.sort(
        key=lambda r: (
            -float(r["recovery_score"]),
            -float(r["primary_score_delta"]),
            0 if r["is_boundary"] else 1,
            float(r["stage_a_sqnr_db"]) if r["stage_a_sqnr_db"] is not None else _MAX_SQNR_DB,
        )
    )

    # Append remaining untested nodes in Stage A order so iterative fallback can extend if needed.
    untested: list[dict[str, Any]] = []
    for row in stage_a_ranked:
        if row["node_name"] not in seen_candidates:
            untested.append(
                {
                    "node_name": row["node_name"],
                    "op_type": row["op_type"],
                    "structural_role": row["structural_role"],
                    "is_boundary": row["is_boundary"],
                    "param_count": row["param_count"],
                    "stage_a_rank": row["stage_a_rank"],
                    "stage_a_sqnr_db": row["distortion_sqnr_db"],
                    "tested_in_stage_b": False,
                    "recovery_score": 0.0,
                    "primary_score_delta": 0.0,
                    "gate_deficit_reduction": 0.0,
                    "failures_resolved": 0,
                    "subset_accuracy_passed": False,
                    "public_metric_deltas": {},
                    "baas_metric_deltas": {},
                    "error": None,
                }
            )

    full_ranked = attributions + untested
    for rank, row in enumerate(full_ranked, start=1):
        row["stage_b_rank"] = rank

    payload = {
        "model_id": getattr(spec, "model_id", "unknown"),
        "round0_config": round0_config,
        "subset_counts": {"public": len(sub_public), "baas": len(sub_baas)},
        "subset_fp32_metrics": {
            "public": sub_fp32.get("metrics_public", {}),
            "baas": sub_fp32.get("metrics_baas", {}),
        },
        "subset_round0_metrics": {
            "public": sub_r0.get("metrics_public", {}),
            "baas": sub_r0.get("metrics_baas", {}),
            "primary_score": r0_primary,
            "gate_failures": r0_gate.get("failures", []),
        },
        "num_candidates_tested": len(attributions),
        "nodes_ranked": full_ranked,
    }

    json_path = out_path / "layer_sensitivity_stage_b.json"
    with json_path.open("w", encoding="utf-8", newline="\r\n") as fh:
        fh.write(json.dumps(payload, indent=2, ensure_ascii=False))

    if attributions:
        logger.info(
            "Stage B complete: top contributor = %s (recovery=%.5f, primary_delta=%.5f).",
            attributions[0]["node_name"],
            attributions[0]["recovery_score"],
            attributions[0]["primary_score_delta"],
        )
    return {
        **payload,
        "json_path": str(json_path),
    }
