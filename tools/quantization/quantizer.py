"""ONNX model preparation and quantization primitives for BAAS models.

Supports:
- Graph pre-processing (BN folding, constant folding, opset >= 13 upgrade for per-channel QDQ).
- FP16 conversion (keep_io_types=True).
- Dynamic INT8 quantization (CPU-safe ConvInteger fallback when needed).
- Static QDQ quantization with MinMax / Entropy / Percentile (99.99) calibration,
  QUInt8 / QInt8 activations, reusable calibration ranges, per-node FP32 exclusions,
  and per-node W8A16 (QInt16 activation + QInt8 weight) TensorQuantOverrides.
- Structural classification of quantizable nodes (stem, head, attention, layernorm_neighbor, body).
"""

from __future__ import annotations

import contextlib
import io
import logging
import shutil
import tempfile
import warnings
from collections import deque
from pathlib import Path
from typing import Any, Optional

import numpy as np
import onnx
from onnx import version_converter
import onnxruntime as ort
from onnxconverter_common import float16 as ort_float16
from onnxruntime.quantization import (
    CalibrationDataReader,
    CalibrationMethod,
    QuantFormat,
    QuantType,
    create_calibrator,
    quantize_dynamic,
)
from onnxruntime.quantization.calibrate import TensorData, TensorsData
from onnxruntime.quantization.qdq_quantizer import QDQQuantizer
from onnxruntime.quantization.quant_utils import (
    load_model_with_shape_infer,
    model_has_pre_process_metadata,
)
from onnxruntime.quantization.registry import QDQRegistry, QLinearOpsRegistry
from onnxruntime.quantization.shape_inference import quant_pre_process

logger = logging.getLogger(__name__)

QUANTIZABLE_OP_TYPES = frozenset({"Conv", "MatMul", "Gemm", "ConvTranspose"})
COMPUTE_QDQ_OP_TYPES: tuple[str, ...] = ("Conv", "MatMul", "Gemm", "ConvTranspose")

_QUANT_TYPE_MAP: dict[str, QuantType] = {
    "QInt8": QuantType.QInt8,
    "QUInt8": QuantType.QUInt8,
    "QInt16": QuantType.QInt16,
    "QUInt16": QuantType.QUInt16,
}

_CALIB_METHOD_MAP: dict[str, CalibrationMethod] = {
    "MinMax": CalibrationMethod.MinMax,
    "Entropy": CalibrationMethod.Entropy,
    "Percentile": CalibrationMethod.Percentile,
}


def _get_default_ai_onnx_opset(model: onnx.ModelProto) -> int:
    for opset in model.opset_import:
        if opset.domain in ("", "ai.onnx"):
            return int(opset.version)
    return 0


def _ensure_parent_dir(path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)


def _probe_cpu_session(onnx_path: Path) -> None:
    opts = ort.SessionOptions()
    opts.log_severity_level = 3
    ort.InferenceSession(str(onnx_path), sess_options=opts, providers=["CPUExecutionProvider"])


def _upgrade_opset_if_needed(model_path: Path, target_opset: int = 13) -> None:
    """Upgrade ai.onnx opset to at least target_opset so per-channel QDQ is supported."""
    model = onnx.load(str(model_path))
    current_opset = _get_default_ai_onnx_opset(model)
    if current_opset >= target_opset:
        return
    try:
        upgraded = version_converter.convert_version(model, target_opset)
        with tempfile.TemporaryDirectory(prefix="baas_opset_probe_") as tmp_dir:
            probe_path = Path(tmp_dir) / model_path.name
            onnx.save(upgraded, str(probe_path))
            _probe_cpu_session(probe_path)
            shutil.copy2(probe_path, model_path)
        logger.info(
            "Upgraded %s ONNX opset %d -> %d for per-channel QDQ compatibility.",
            model_path.name,
            current_opset,
            target_opset,
        )
    except Exception as exc:
        logger.warning(
            "Opset upgrade %d -> %d failed for %s (%s: %s); keeping opset %d.",
            current_opset,
            target_opset,
            model_path.name,
            type(exc).__name__,
            exc,
            current_opset,
        )


def prepare_model(src_onnx: Path, dst_onnx: Path) -> Path:
    """Pre-process an FP32 ONNX model for static/dynamic quantization.

    Runs ORT `quant_pre_process` (folding BatchNormalization into Conv and optimizing
    float graph structure). Falls back cleanly to `skip_symbolic_shape=True` when dynamic
    dimensions prevent symbolic shape inference, and to a raw copy if optimization fails.
    Also upgrades opset < 13 models to opset 13 so per-channel QDQ quantization succeeds.
    """
    src_path = Path(src_onnx).resolve()
    dst_path = Path(dst_onnx).resolve()
    _ensure_parent_dir(dst_path)

    preprocessed = False
    try:
        quant_pre_process(str(src_path), str(dst_path), skip_symbolic_shape=False)
        preprocessed = True
        logger.info("quant_pre_process (full) succeeded for %s", src_path.name)
    except Exception as exc_full:
        logger.info(
            "quant_pre_process (full) failed for %s due to dynamic shapes (%s: %s); "
            "retrying with skip_symbolic_shape=True.",
            src_path.name,
            type(exc_full).__name__,
            exc_full,
        )
        try:
            quant_pre_process(str(src_path), str(dst_path), skip_symbolic_shape=True)
            preprocessed = True
            logger.info("quant_pre_process (skip_symbolic_shape=True) succeeded for %s", src_path.name)
        except Exception as exc_skip:
            logger.warning(
                "quant_pre_process fallback failed for %s (%s: %s); using raw FP32 model.",
                src_path.name,
                type(exc_skip).__name__,
                exc_skip,
            )
            shutil.copy2(src_path, dst_path)

    _upgrade_opset_if_needed(dst_path, target_opset=13)
    if preprocessed:
        try:
            _probe_cpu_session(dst_path)
        except Exception as exc:
            logger.warning(
                "Pre-processed model %s failed ORT CPU load (%s: %s); reverting to raw FP32 copy.",
                dst_path.name,
                type(exc).__name__,
                exc,
            )
            shutil.copy2(src_path, dst_path)
            _upgrade_opset_if_needed(dst_path, target_opset=13)
    return dst_path


def quantize_fp16(src_onnx: Path, dst_onnx: Path) -> Path:
    """Convert an FP32 ONNX model to FP16 while preserving FP32 graph I/O types."""
    src_path = Path(src_onnx).resolve()
    dst_path = Path(dst_onnx).resolve()
    _ensure_parent_dir(dst_path)

    model = onnx.load(str(src_path))
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", UserWarning)
        fp16_model = ort_float16.convert_float_to_float16(model, keep_io_types=True)
    onnx.save(fp16_model, str(dst_path))
    try:
        _probe_cpu_session(dst_path)
    except Exception as exc:
        logger.warning(
            "Default FP16 conversion failed CPU load for %s (%s: %s); retrying with Resize blocked.",
            src_path.name,
            type(exc).__name__,
            exc,
        )
        block_list = sorted(set(ort_float16.DEFAULT_OP_BLOCK_LIST) | {"Resize"})
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            fp16_model = ort_float16.convert_float_to_float16(
                onnx.load(str(src_path)),
                keep_io_types=True,
                op_block_list=block_list,
            )
        onnx.save(fp16_model, str(dst_path))
        _probe_cpu_session(dst_path)
    return dst_path


def quantize_dynamic_int8(src_onnx: Path, dst_onnx: Path, per_channel: bool = True) -> Path:
    """Apply ORT dynamic 8-bit quantization (weight-only / dynamic activation).

    Attempts `QuantType.QInt8` first. On x86_64 CPU EP, ORT's `ConvInteger(10)` kernel
    only implements `(uint8, uint8)` and raises `NotImplemented` for `(uint8, int8)` on
    CNN models; when detected, this function logs the limitation and automatically retries
    with `QuantType.QUInt8` so Conv + MatMul models execute cleanly on CPU EP.
    """
    src_path = Path(src_onnx).resolve()
    dst_path = Path(dst_onnx).resolve()
    _ensure_parent_dir(dst_path)

    quantize_dynamic(
        model_input=str(src_path),
        model_output=str(dst_path),
        weight_type=QuantType.QInt8,
        per_channel=per_channel,
    )
    try:
        _probe_cpu_session(dst_path)
        return dst_path
    except Exception as exc:
        logger.warning(
            "Dynamic QInt8 failed ORT CPU session load for %s (%s: %s); "
            "retrying with QuantType.QUInt8 (required by ORT CPU ConvInteger).",
            src_path.name,
            type(exc).__name__,
            exc,
        )
        quantize_dynamic(
            model_input=str(src_path),
            model_output=str(dst_path),
            weight_type=QuantType.QUInt8,
            per_channel=per_channel,
        )
        _probe_cpu_session(dst_path)
        return dst_path


def _default_qdq_op_types() -> list[str]:
    return sorted(set(QLinearOpsRegistry.keys()) | set(QDQRegistry.keys()))


class _SingleSampleReader(CalibrationDataReader):
    """Yields exactly one calibration batch so ORT calibrators stream in O(1) RAM."""

    def __init__(self, sample: dict[str, Any]) -> None:
        self._sample = sample
        self._done = False

    def get_next(self) -> Optional[dict[str, Any]]:
        if self._done:
            return None
        self._done = True
        return self._sample


def _cast_tensors_range_float32(tensors_range: TensorsData) -> TensorsData:
    """Cast all TensorData bounds to np.float32 so ORT never promotes QDQ scales to float64."""
    cast_data = {
        name: TensorData(
            lowest=np.float32(td.lowest),
            highest=np.float32(td.highest),
        )
        for name, td in tensors_range.data.items()
    }
    return TensorsData(tensors_range.calibration_method, cast_data)


def calibrate_tensors_range(
    prep_onnx: Path,
    calib_reader: CalibrationDataReader,
    calibrate_method: str,
    calib_percentile: float = 99.99,
    op_types_to_quantize: Optional[list[str]] = None,
) -> TensorsData:
    """Run ORT static calibration once and return reusable float32 `TensorsData`.

    Streams one sample at a time into `calibrator.collect_data(...)` so that:
    - Variable-resolution OCR Det / variable-width OCR Rec tensors never crash ORT's
      `HistogramCollector.collect_value` (`np.asarray` on inhomogeneous lists).
    - Peak RAM stays bounded to a single image's intermediate activations instead of
      caching all calibration images simultaneously.
    - Windows ORT 1.19.2 `np.asarray` access violations on multi-sample output lists
      are completely avoided.

    Calibrates across the full default ORT op set by default so ORT's
    `BaseQuantizer.adjust_tensor_ranges()` always finds Softmax/Sigmoid outputs even
    when `quantize_static_qdq` quantizes compute-only operators.

    Calling `create_calibrator` directly also ensures `percentile=99.99` is passed to
    `PercentileCalibrater` (working around ORT 1.19.2's `quantize_static`, which drops
    percentile options and silently reverts to 99.999).
    """
    if calibrate_method not in _CALIB_METHOD_MAP:
        raise ValueError(f"Unsupported calibrate_method: {calibrate_method!r}")

    prep_path = Path(prep_onnx).resolve()
    op_types = op_types_to_quantize or _default_qdq_op_types()
    calib_enum = _CALIB_METHOD_MAP[calibrate_method]
    calib_extra_options: dict[str, Any] = {}
    if calib_enum is CalibrationMethod.Percentile:
        calib_extra_options["percentile"] = float(calib_percentile)

    if hasattr(calib_reader, "rewind"):
        calib_reader.rewind()

    with tempfile.TemporaryDirectory(prefix="baas_ort_calib_") as tmp_dir:
        aug_path = (Path(tmp_dir) / "augmented_model.onnx").as_posix()
        calibrator = create_calibrator(
            prep_path,
            op_types,
            augmented_model_path=aug_path,
            calibrate_method=calib_enum,
            use_external_data_format=False,
            extra_options=calib_extra_options,
        )
        sample_count = 0
        # Suppress repetitive per-sample stdout spam from ORT HistogramCollector.
        sink = io.StringIO()
        while True:
            sample = calib_reader.get_next()
            if sample is None:
                break
            with contextlib.redirect_stdout(sink):
                calibrator.collect_data(_SingleSampleReader(sample))
            sample_count += 1
        if sample_count == 0:
            raise ValueError("Calibration reader produced zero samples.")
        logger.debug(
            "Collected %d calibration samples for %s using %s.",
            sample_count,
            prep_path.name,
            calibrate_method,
        )
        with contextlib.redirect_stdout(sink):
            tensors_range = calibrator.compute_data()
        if not isinstance(tensors_range, TensorsData):
            raise TypeError(f"Unexpected calibration result type: {type(tensors_range)}")
        return _cast_tensors_range_float32(tensors_range)


# Operators whose QDQ outputs share quantization parameters with their primary data input
# (ORT QDQDirect8BitOp / QDQRemovableActivation / Gather / MaxPool / Resize / Split and
# transparent shape/layout pass-through ops). Walking upstream through these ops ensures
# W8A16 activation overrides reach the shared root activation tensor.
_QDQ_PARAM_SHARING_OPS = frozenset(
    {
        "AveragePool",
        "Clip",
        "DepthToSpace",
        "Dropout",
        "Flatten",
        "Gather",
        "Identity",
        "MaxPool",
        "Pad",
        "Relu",
        "Reshape",
        "Resize",
        "Slice",
        "Split",
        "Squeeze",
        "Transpose",
        "Unsqueeze",
    }
)


def build_w8a16_tensor_overrides(
    onnx_path: Path,
    w8a16_nodes: list[str],
    fp32_nodes: Optional[list[str]] = None,
    activation_16bit_type: QuantType = QuantType.QInt16,
) -> dict[str, list[dict[str, Any]]]:
    """Collect activation tensor overrides (QInt16) for specified W8A16 nodes.

    Only activation tensors (inputs/outputs excluding initializers and Constant outputs)
    receive the 16-bit override so node weights remain quantized in QInt8. For inputs
    produced by QDQ parameter-sharing ops (e.g. Reshape/Transpose/Split/MaxPool/Relu),
    walks upstream along the primary data input (`input[0]`) to also override the shared
    root activation tensor so ORT `QDQQuantizer._quantize_sharing_param_tensors` propagates
    QInt16 instead of silently reverting to 8-bit.
    """
    if not w8a16_nodes:
        return {}

    fp32_set = set(fp32_nodes or [])
    target_set = {name for name in w8a16_nodes if name not in fp32_set}
    if not target_set:
        return {}

    model = onnx.load(str(onnx_path))
    initializer_names = {init.name for init in model.graph.initializer}
    constant_outputs = {
        out
        for node in model.graph.node
        if node.op_type == "Constant"
        for out in node.output
        if out
    }
    const_tensors = initializer_names | constant_outputs
    producer_of: dict[str, onnx.NodeProto] = {
        out: node
        for node in model.graph.node
        for out in node.output
        if out
    }

    overrides: dict[str, list[dict[str, Any]]] = {}

    def _mark_activation_with_upstream_root(start_tensor: str) -> None:
        cur = start_tensor
        visited: set[str] = set()
        while cur and cur not in visited and cur not in const_tensors:
            visited.add(cur)
            overrides[cur] = [{"quant_type": activation_16bit_type}]
            prod = producer_of.get(cur)
            if prod is None or prod.op_type not in _QDQ_PARAM_SHARING_OPS:
                break
            if not prod.input:
                break
            # Input 0 is always the activation data tensor for all param-sharing ops.
            cur = prod.input[0]

    matched_nodes = 0
    for node in model.graph.node:
        if node.name not in target_set:
            continue
        matched_nodes += 1

        # Select activation inputs (never weights/biases).
        if node.op_type in ("Conv", "ConvTranspose", "Gemm"):
            candidate_inputs = list(node.input[:1])
        else:
            # MatMul (e.g. attention Q@K^T) can have two dynamic activation inputs.
            candidate_inputs = list(node.input)

        for tensor_name in candidate_inputs:
            _mark_activation_with_upstream_root(tensor_name)

        for tensor_name in node.output:
            if tensor_name and tensor_name not in const_tensors:
                overrides[tensor_name] = [{"quant_type": activation_16bit_type}]

    if matched_nodes < len(target_set):
        logger.warning(
            "build_w8a16_tensor_overrides matched %d/%d requested nodes in %s.",
            matched_nodes,
            len(target_set),
            Path(onnx_path).name,
        )
    return overrides


def quantize_static_qdq(
    prep_onnx: Path,
    dst_onnx: Path,
    calib_reader: Optional[CalibrationDataReader],
    calibrate_method: str,
    activation_type: str,
    weight_type: str = "QInt8",
    per_channel: bool = True,
    w8a16_nodes: Optional[list[str]] = None,
    fp32_nodes: Optional[list[str]] = None,
    tensors_range: Optional[TensorsData] = None,
    calib_percentile: float = 99.99,
    op_types_to_quantize: Optional[list[str]] = None,
) -> Path:
    """Quantize a prepared ONNX model using static compute-only QDQ format.

    Defaults to quantizing compute operators (`Conv`, `MatMul`, `Gemm`, `ConvTranspose`)
    so sensitive non-compute ops (e.g. YOLO `Concat`/head `Sigmoid`, `Softmax`,
    `LayerNormalization` decomposed `Add`/`Mul`, `Resize`) remain FP32 while calibration
    still spans the full default op set for ORT `adjust_tensor_ranges()` compatibility.

    Supports:
    - `calibrate_method`: "MinMax", "Entropy", or "Percentile" (99.99).
    - `activation_type`: "QUInt8" or "QInt8".
    - `weight_type`: "QInt8" (default) or "QUInt8".
    - `w8a16_nodes`: node names upgraded to QInt16 activations + QInt8 weights via
      `extra_options["TensorQuantOverrides"]`.
    - `fp32_nodes`: node names kept in FP32 via `nodes_to_exclude`.
    - Optional pre-computed `tensors_range` to avoid redundant calibration passes during
      Stage-B attribution and iterative mixed-precision rounds.
    """
    if calibrate_method not in _CALIB_METHOD_MAP:
        raise ValueError(f"Unsupported calibrate_method: {calibrate_method!r}")
    if activation_type not in ("QUInt8", "QInt8"):
        raise ValueError(f"Unsupported activation_type: {activation_type!r}")
    if weight_type not in _QUANT_TYPE_MAP:
        raise ValueError(f"Unsupported weight_type: {weight_type!r}")

    prep_path = Path(prep_onnx).resolve()
    dst_path = Path(dst_onnx).resolve()
    _ensure_parent_dir(dst_path)

    calib_op_types = _default_qdq_op_types()
    qdq_op_types = (
        list(op_types_to_quantize)
        if op_types_to_quantize is not None
        else list(COMPUTE_QDQ_OP_TYPES)
    )
    if tensors_range is None:
        if calib_reader is None:
            raise ValueError("Either calib_reader or precomputed tensors_range must be provided.")
        tensors_range = calibrate_tensors_range(
            prep_onnx=prep_path,
            calib_reader=calib_reader,
            calibrate_method=calibrate_method,
            calib_percentile=calib_percentile,
            op_types_to_quantize=calib_op_types,
        )
    else:
        tensors_range = _cast_tensors_range_float32(tensors_range)

    model = load_model_with_shape_infer(prep_path)
    if not model_has_pre_process_metadata(model):
        logger.debug("Model %s has no quant_pre_process metadata.", prep_path.name)

    ai_opset = _get_default_ai_onnx_opset(model)
    effective_per_channel = per_channel
    if per_channel and ai_opset < 13:
        logger.warning(
            "Model %s is opset %d (< 13); disabling per_channel for QDQ.",
            prep_path.name,
            ai_opset,
        )
        effective_per_channel = False

    exclude_list = list(dict.fromkeys(fp32_nodes or []))
    extra_options: dict[str, Any] = {
        # Use np.float32 (not Python float64) so ORT quant_utils.compute_scale_zp
        # never promotes rmax/scale to float64 on narrow-range tensors.
        "MinimumRealRange": np.float32(1e-4),
    }
    if calibrate_method == "Percentile":
        extra_options["CalibPercentile"] = float(calib_percentile)

    if w8a16_nodes:
        overrides = build_w8a16_tensor_overrides(
            onnx_path=prep_path,
            w8a16_nodes=list(w8a16_nodes),
            fp32_nodes=exclude_list,
            activation_16bit_type=QuantType.QInt16,
        )
        if overrides:
            extra_options["TensorQuantOverrides"] = overrides

    quantizer = QDQQuantizer(
        model=model,
        per_channel=effective_per_channel,
        reduce_range=False,
        weight_qType=_QUANT_TYPE_MAP[weight_type],
        activation_qType=_QUANT_TYPE_MAP[activation_type],
        tensors_range=tensors_range,
        nodes_to_quantize=[],
        nodes_to_exclude=exclude_list,
        op_types_to_quantize=qdq_op_types,
        extra_options=extra_options,
    )
    quantizer.quantize_model()
    quantizer.model.save_model_to_file(str(dst_path), False)
    return dst_path


def _tensor_num_elements(init: onnx.TensorProto) -> int:
    count = 1
    for dim in init.dims:
        count *= int(dim)
    return int(count) if init.dims else 1


def list_quantizable_nodes(onnx_path: Path) -> list[dict[str, Any]]:
    """List quantizable compute nodes with structural role tags and parameter counts.

    Returns one dict per Conv/MatMul/Gemm/ConvTranspose node in graph order:
    `name`, `op_type`, `index`, `structural_role`, `is_boundary`, `param_count`,
    `inputs`, `outputs`.
    """
    model = onnx.load(str(onnx_path))
    nodes = list(model.graph.node)
    initializers = {init.name: init for init in model.graph.initializer}
    constant_outputs = {
        out
        for node in nodes
        if node.op_type == "Constant"
        for out in node.output
        if out
    }
    const_tensors = set(initializers.keys()) | constant_outputs

    graph_inputs = {inp.name for inp in model.graph.input if inp.name not in initializers}
    graph_outputs = {out.name for out in model.graph.output}

    producer_of: dict[str, int] = {}
    consumers_of: dict[str, list[int]] = {}
    for idx, node in enumerate(nodes):
        for out in node.output:
            if out:
                producer_of[out] = idx
        for inp in node.input:
            if inp:
                consumers_of.setdefault(inp, []).append(idx)

    # Identify nodes reachable from graph inputs without crossing another quantizable op (stem).
    stem_node_indices: set[int] = set()
    queue: deque[tuple[int, int]] = deque()
    visited_fwd: set[int] = set()
    for gi in graph_inputs:
        for cidx in consumers_of.get(gi, []):
            queue.append((cidx, 0))
    while queue:
        nidx, q_depth = queue.popleft()
        if nidx in visited_fwd:
            continue
        visited_fwd.add(nidx)
        node = nodes[nidx]
        if node.op_type in QUANTIZABLE_OP_TYPES:
            if q_depth == 0:
                stem_node_indices.add(nidx)
            continue
        for out in node.output:
            for cidx in consumers_of.get(out, []):
                queue.append((cidx, q_depth))

    # Identify nodes feeding graph outputs without crossing another quantizable op (head).
    head_node_indices: set[int] = set()
    rqueue: deque[int] = deque()
    visited_bwd: set[int] = set()
    for go in graph_outputs:
        if go in producer_of:
            rqueue.append(producer_of[go])
    while rqueue:
        nidx = rqueue.popleft()
        if nidx in visited_bwd:
            continue
        visited_bwd.add(nidx)
        node = nodes[nidx]
        if node.op_type in QUANTIZABLE_OP_TYPES:
            head_node_indices.add(nidx)
            continue
        for inp in node.input:
            if inp in producer_of:
                rqueue.append(producer_of[inp])

    # Identify Softmax / LayerNormalization / ReduceMean neighborhoods for attention & LN.
    final_output_producers: set[int] = set(visited_bwd)
    internal_softmax_indices = {
        idx
        for idx, node in enumerate(nodes)
        if node.op_type == "Softmax" and idx not in final_output_producers
    }
    ln_indices = {
        idx
        for idx, node in enumerate(nodes)
        if node.op_type in ("LayerNormalization", "ReduceMean")
    }

    def _within_hops(start_indices: set[int], max_hops: int) -> set[int]:
        reached: set[int] = set()
        bfs: deque[tuple[int, int]] = deque((i, 0) for i in start_indices)
        while bfs:
            cur, dist = bfs.popleft()
            if cur in reached:
                continue
            reached.add(cur)
            if dist >= max_hops:
                continue
            node = nodes[cur]
            for inp in node.input:
                if inp in producer_of:
                    bfs.append((producer_of[inp], dist + 1))
            for out in node.output:
                for cidx in consumers_of.get(out, []):
                    bfs.append((cidx, dist + 1))
        return reached

    attention_zone = _within_hops(internal_softmax_indices, max_hops=2)
    ln_zone = _within_hops(ln_indices, max_hops=3)

    # Include direct quantizable producers of ConvTranspose (DBNet FPN/binarization head).
    db_head_indices: set[int] = set()
    for idx, node in enumerate(nodes):
        if node.op_type == "ConvTranspose":
            db_head_indices.add(idx)
            # Walk upstream through non-quantizable ops to find the Conv feeding ConvTranspose.
            bfs_up: deque[int] = deque()
            seen_up: set[int] = set()
            for inp in node.input:
                if inp in producer_of:
                    bfs_up.append(producer_of[inp])
            while bfs_up:
                u = bfs_up.popleft()
                if u in seen_up:
                    continue
                seen_up.add(u)
                if nodes[u].op_type in QUANTIZABLE_OP_TYPES:
                    db_head_indices.add(u)
                    continue
                for inp in nodes[u].input:
                    if inp in producer_of:
                        bfs_up.append(producer_of[inp])

    quantizable_indices = [
        idx for idx, node in enumerate(nodes) if node.op_type in QUANTIZABLE_OP_TYPES
    ]
    total_q = len(quantizable_indices)

    results: list[dict[str, Any]] = []
    for q_pos, nidx in enumerate(quantizable_indices):
        node = nodes[nidx]
        name = node.name or f"{node.op_type}_{nidx}"
        lower_name = name.lower()

        act_inputs = [t for t in node.input if t and t not in const_tensors]
        param_count = sum(
            _tensor_num_elements(initializers[t])
            for t in node.input
            if t in initializers
        )

        # Determine structural role with clear priority: stem > head > attention > layernorm > body.
        is_yolo_head = (
            "/model.22/" in lower_name
            or "dfl" in lower_name
            or ("/cv2." in lower_name and q_pos >= max(0, total_q - 18))
            or ("/cv3." in lower_name and q_pos >= max(0, total_q - 18))
        )
        is_db_head = nidx in db_head_indices or (
            total_q >= 8 and q_pos >= total_q - 3 and nidx in head_node_indices
        )
        is_dynamic_matmul = node.op_type == "MatMul" and len(act_inputs) >= 2

        if nidx in stem_node_indices or q_pos == 0:
            role = "stem"
        elif nidx in head_node_indices or is_yolo_head or is_db_head or q_pos == total_q - 1:
            role = "head"
        elif is_dynamic_matmul or (node.op_type in ("MatMul", "Gemm") and nidx in attention_zone):
            role = "attention"
        elif nidx in ln_zone:
            role = "layernorm_neighbor"
        else:
            role = "body"

        results.append(
            {
                "name": name,
                "op_type": node.op_type,
                "index": q_pos,
                "graph_index": nidx,
                "structural_role": role,
                "is_boundary": role != "body",
                "param_count": param_count,
                "inputs": act_inputs,
                "outputs": [t for t in node.output if t],
            }
        )

    return results
