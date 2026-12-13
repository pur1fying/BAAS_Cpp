"""Lossless offline CTC classification-head pruning tool for PaddleOCR ONNX models.

Auto-detects the final classification linear layer (MatMul/Gemm + optional Add bias
+ optional trailing Softmax, traversing weights stored either in graph initializers
or Constant nodes), slices the output vocabulary to blank (index 0) plus a target
character subset, emits a CrnnNet.cpp-compatible keys.txt, and validates both:
  1. Mathematical pre-Softmax logit equivalence & battle_digits decoding parity vs
     the full model using CrnnNet candidates filtering.
  2. False-positive rate on empty/non-digit Auto-Fight distractor crops under
     SkillCostUpdater's charScores >= 0.3 threshold (plus threshold sweep).
"""

from __future__ import annotations

import argparse
from collections import Counter
from dataclasses import asdict, dataclass
import json
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple, Union

import cv2
import numpy as np
import onnx
from onnx import numpy_helper
import onnxruntime as ort


DEFAULT_TARGET_CHARS = "0123456789:./, "
SKILL_COST_CANDIDATES = "0123456789"
SKILL_COST_SCORE_THRESHOLD = 0.3
BATTLE_DIGITS_CANDIDATES = "0123456789:./,"


@dataclass
class CtcHeadInfo:
    """Structural summary of a PaddleOCR Rec model's final classification head."""

    linear_op: str
    linear_node_name: str
    weight_source: str  # "initializer" or "constant"
    weight_name: str
    weight_shape: List[int]
    weight_class_axis: int
    bias_source: Optional[str]  # "initializer", "constant", or None
    bias_name: Optional[str]
    bias_shape: Optional[List[int]]
    bias_node_name: Optional[str]
    has_trailing_softmax: bool
    softmax_node_name: Optional[str]
    softmax_axis: Optional[int]
    pre_softmax_tensor: str
    output_tensor: str
    num_classes: int


def load_dict_lines(dict_path: Union[str, Path]) -> List[str]:
    """Read raw dictionary lines matching BAAS_Cpp CrnnNet::initModel std::getline."""
    path = Path(dict_path)
    if not path.is_file():
        raise FileNotFoundError(f"Dictionary file not found: {path}")
    raw = path.read_bytes()
    if raw.endswith(b"\n"):
        raw = raw[:-1]
    if not raw:
        return []
    return [
        chunk[:-1].decode("utf-8") if chunk.endswith(b"\r") else chunk.decode("utf-8")
        for chunk in raw.split(b"\n")
    ]


def build_crnn_keys(
    dict_path: Union[str, Path],
    dict_mode: str = "prepend_blank_append_space",
) -> List[str]:
    """Construct full class-index -> token table according to verified dict_mode."""
    lines = load_dict_lines(dict_path)
    if dict_mode == "prepend_blank_append_space":
        return ["#"] + lines + [" "]
    if dict_mode == "prepend_blank_only":
        return ["#"] + lines
    if dict_mode == "raw_with_blank":
        return list(lines)
    raise ValueError(f"Unsupported dict_mode: {dict_mode}")


def _build_graph_maps(
    graph: onnx.GraphProto,
) -> Tuple[
    Dict[str, onnx.NodeProto],
    Dict[str, onnx.TensorProto],
    Dict[str, onnx.NodeProto],
]:
    """Build output->producer, name->initializer, and output->Constant maps."""
    producers: Dict[str, onnx.NodeProto] = {}
    constants: Dict[str, onnx.NodeProto] = {}
    for node in graph.node:
        for out_name in node.output:
            producers[out_name] = node
        if node.op_type == "Constant" and len(node.output) == 1:
            constants[node.output[0]] = node
    initializers: Dict[str, onnx.TensorProto] = {
        init.name: init for init in graph.initializer
    }
    return producers, initializers, constants


def _get_tensor_array(
    name: str,
    initializers: Dict[str, onnx.TensorProto],
    constants: Dict[str, onnx.NodeProto],
) -> Tuple[Optional[str], Optional[np.ndarray]]:
    """Fetch a constant numpy array from either graph initializers or a Constant node."""
    if name in initializers:
        return "initializer", numpy_helper.to_array(initializers[name])
    if name in constants:
        node = constants[name]
        for attr in node.attribute:
            if attr.name == "value" and attr.type == onnx.AttributeProto.TENSOR:
                return "constant", numpy_helper.to_array(attr.t)
    return None, None


def _replace_tensor_array(
    graph: onnx.GraphProto,
    source: str,
    name: str,
    new_array: np.ndarray,
    constants: Dict[str, onnx.NodeProto],
) -> None:
    """Replace an initializer or Constant node tensor payload in place."""
    arr = np.ascontiguousarray(new_array)
    if source == "initializer":
        for idx, init in enumerate(graph.initializer):
            if init.name == name:
                graph.initializer[idx].CopyFrom(numpy_helper.from_array(arr, name=name))
                return
        raise KeyError(f"Initializer not found for replacement: {name}")
    if source == "constant":
        node = constants[name]
        for attr in node.attribute:
            if attr.name == "value" and attr.type == onnx.AttributeProto.TENSOR:
                attr.t.CopyFrom(numpy_helper.from_array(arr))
                return
        raise KeyError(f"Constant node has no tensor value attribute: {name}")
    raise ValueError(f"Unsupported tensor source: {source}")


def _unwrap_identity(
    tensor_name: str,
    producers: Dict[str, onnx.NodeProto],
) -> Tuple[str, Optional[onnx.NodeProto]]:
    """Walk backward through zero or more Identity nodes."""
    cur = tensor_name
    visited = set()
    while cur not in visited:
        visited.add(cur)
        node = producers.get(cur)
        if node is None:
            return cur, None
        if node.op_type == "Identity" and len(node.input) == 1:
            cur = node.input[0]
            continue
        return cur, node
    return cur, producers.get(cur)


def _get_int_attr(node: onnx.NodeProto, attr_name: str, default: int) -> int:
    """Read an integer ONNX node attribute with fallback default."""
    for attr in node.attribute:
        if attr.name == attr_name:
            return int(attr.i)
    return int(default)


def detect_ctc_head(model: onnx.ModelProto) -> CtcHeadInfo:
    """Auto-detect the final classification linear layer and optional Softmax."""
    graph = model.graph
    if not graph.output:
        raise ValueError("ONNX model has no graph outputs.")

    output_tensor = graph.output[0].name
    producers, initializers, constants = _build_graph_maps(graph)

    cur_tensor, cur_node = _unwrap_identity(output_tensor, producers)
    if cur_node is None:
        raise ValueError(f"Cannot trace producer of graph output '{output_tensor}'.")

    has_softmax = False
    softmax_node_name: Optional[str] = None
    softmax_axis: Optional[int] = None
    pre_softmax_tensor = cur_tensor

    if cur_node.op_type == "Softmax":
        has_softmax = True
        softmax_node_name = cur_node.name or cur_node.output[0]
        softmax_axis = _get_int_attr(cur_node, "axis", -1)
        pre_softmax_tensor = cur_node.input[0]
        cur_tensor, cur_node = _unwrap_identity(pre_softmax_tensor, producers)
        if cur_node is None:
            raise ValueError(
                f"Cannot trace producer of Softmax input '{pre_softmax_tensor}'."
            )

    bias_source: Optional[str] = None
    bias_name: Optional[str] = None
    bias_shape: Optional[List[int]] = None
    bias_node_name: Optional[str] = None

    if cur_node.op_type == "Add" and len(cur_node.input) == 2:
        src0, arr0 = _get_tensor_array(cur_node.input[0], initializers, constants)
        src1, arr1 = _get_tensor_array(cur_node.input[1], initializers, constants)
        if src1 is not None and arr1 is not None and src0 is None:
            bias_source = src1
            bias_name = cur_node.input[1]
            bias_shape = list(arr1.shape)
            bias_node_name = cur_node.name or cur_node.output[0]
            cur_tensor, cur_node = _unwrap_identity(cur_node.input[0], producers)
        elif src0 is not None and arr0 is not None and src1 is None:
            bias_source = src0
            bias_name = cur_node.input[0]
            bias_shape = list(arr0.shape)
            bias_node_name = cur_node.name or cur_node.output[0]
            cur_tensor, cur_node = _unwrap_identity(cur_node.input[1], producers)
        else:
            raise ValueError(
                f"Trailing Add node '{cur_node.name}' does not have a single constant bias."
            )

    if cur_node is None or cur_node.op_type not in ("MatMul", "Gemm"):
        op_found = cur_node.op_type if cur_node is not None else "None"
        raise ValueError(
            f"Expected final classification MatMul or Gemm node, found '{op_found}'."
        )

    linear_op = cur_node.op_type
    linear_node_name = cur_node.name or cur_node.output[0]

    if linear_op == "MatMul":
        w_src, w_arr = _get_tensor_array(cur_node.input[1], initializers, constants)
        if w_src is None or w_arr is None or w_arr.ndim != 2:
            raise ValueError(
                f"MatMul node '{linear_node_name}' input[1] is not a 2D constant weight."
            )
        weight_name = cur_node.input[1]
        weight_source = w_src
        weight_shape = list(w_arr.shape)
        weight_class_axis = 1
        num_classes = int(w_arr.shape[1])
    else:  # Gemm
        trans_b = _get_int_attr(cur_node, "transB", 0)
        w_src, w_arr = _get_tensor_array(cur_node.input[1], initializers, constants)
        if w_src is None or w_arr is None or w_arr.ndim != 2:
            raise ValueError(
                f"Gemm node '{linear_node_name}' input[1] is not a 2D constant weight."
            )
        weight_name = cur_node.input[1]
        weight_source = w_src
        weight_shape = list(w_arr.shape)
        weight_class_axis = 0 if trans_b == 1 else 1
        num_classes = int(w_arr.shape[weight_class_axis])
        if len(cur_node.input) >= 3 and cur_node.input[2]:
            b_src, b_arr = _get_tensor_array(cur_node.input[2], initializers, constants)
            if b_src is None or b_arr is None:
                raise ValueError(
                    f"Gemm node '{linear_node_name}' input[2] bias is not constant."
                )
            bias_source = b_src
            bias_name = cur_node.input[2]
            bias_shape = list(b_arr.shape)
            bias_node_name = linear_node_name

    if bias_shape is not None and bias_shape[-1] != num_classes:
        raise ValueError(
            f"Bias last dimension {bias_shape[-1]} disagrees with weight classes {num_classes}."
        )

    out_dim = graph.output[0].type.tensor_type.shape.dim
    if out_dim and out_dim[-1].HasField("dim_value"):
        graph_out_classes = int(out_dim[-1].dim_value)
        if graph_out_classes != num_classes:
            raise ValueError(
                f"Graph output last dim {graph_out_classes} disagrees with "
                f"detected linear head num_classes {num_classes}."
            )

    return CtcHeadInfo(
        linear_op=linear_op,
        linear_node_name=linear_node_name,
        weight_source=weight_source,
        weight_name=weight_name,
        weight_shape=weight_shape,
        weight_class_axis=weight_class_axis,
        bias_source=bias_source,
        bias_name=bias_name,
        bias_shape=bias_shape,
        bias_node_name=bias_node_name,
        has_trailing_softmax=has_softmax,
        softmax_node_name=softmax_node_name,
        softmax_axis=softmax_axis,
        pre_softmax_tensor=pre_softmax_tensor,
        output_tensor=output_tensor,
        num_classes=num_classes,
    )


def resolve_pruned_vocabulary(
    src_keys: Sequence[str],
    target_chars: str = DEFAULT_TARGET_CHARS,
) -> Tuple[List[int], List[str], List[str], bool]:
    """Map target characters onto source class indices with blank at index 0.

    Places space (" ") at the final class index when included so the emitted keys.txt
    (non-space lines only) is 100% natively compatible with BAAS_Cpp CrnnNet::initModel,
    which always constructs keys = ["#"] + file_lines + [" "].

    Returns:
        (keep_indices, new_keys, dict_file_lines, crnn_compatible)
    """
    # Build character -> index matching CrnnNet.cpp (last occurrence wins for space).
    char_to_idx: Dict[str, int] = {}
    for idx, ch in enumerate(src_keys):
        if idx == 0:
            continue
        char_to_idx[ch] = idx

    dedup_non_space: List[str] = []
    include_space = False
    for ch in target_chars:
        if ch == " ":
            include_space = True
            continue
        if ch not in dedup_non_space:
            dedup_non_space.append(ch)

    missing = [ch for ch in dedup_non_space if ch not in char_to_idx]
    if include_space and " " not in char_to_idx:
        missing.append(" ")
    if missing:
        raise ValueError(
            f"Target characters not found in source dictionary: {missing!r}"
        )

    keep_indices: List[int] = [0]
    new_keys: List[str] = ["#"]
    for ch in dedup_non_space:
        keep_indices.append(char_to_idx[ch])
        new_keys.append(ch)

    crnn_compatible = False
    if include_space:
        keep_indices.append(char_to_idx[" "])
        new_keys.append(" ")
        crnn_compatible = True

    return keep_indices, new_keys, dedup_non_space, crnn_compatible


def _update_value_info_class_dim(
    graph: onnx.GraphProto,
    affected_tensors: Sequence[str],
    old_classes: int,
    new_classes: int,
) -> None:
    """Update static trailing class dimension on affected outputs and value_info."""
    affected = set(affected_tensors)
    for vi in list(graph.output) + list(graph.value_info):
        if vi.name not in affected:
            continue
        shape = vi.type.tensor_type.shape
        if shape.dim and shape.dim[-1].HasField("dim_value"):
            if int(shape.dim[-1].dim_value) == old_classes:
                shape.dim[-1].dim_value = int(new_classes)


def strip_trailing_softmax(model: onnx.ModelProto) -> onnx.ModelProto:
    """Return a cloned ONNX model whose trailing Softmax (if present) is removed."""
    cloned = onnx.ModelProto()
    cloned.CopyFrom(model)
    head = detect_ctc_head(cloned)
    if not head.has_trailing_softmax:
        return cloned

    graph = cloned.graph
    producers, _, _ = _build_graph_maps(graph)
    softmax_node = producers.get(head.output_tensor)
    if softmax_node is None or softmax_node.op_type != "Softmax":
        # Handle Identity wrapper after Softmax if any.
        _, softmax_node = _unwrap_identity(head.output_tensor, producers)
    if softmax_node is None or softmax_node.op_type != "Softmax":
        raise RuntimeError("Failed to locate trailing Softmax node for removal.")

    softmax_in = softmax_node.input[0]
    softmax_out = softmax_node.output[0]

    # Remove the Softmax node and rewire any consumer (or graph output) to softmax_in.
    for idx, node in enumerate(graph.node):
        if node is softmax_node:
            del graph.node[idx]
            break

    if graph.output[0].name == softmax_out:
        graph.output[0].name = softmax_in
    else:
        for node in graph.node:
            for i, inp in enumerate(node.input):
                if inp == softmax_out:
                    node.input[i] = softmax_in

    onnx.checker.check_model(cloned)
    return cloned


def prune_ctc_model(
    input_onnx: Union[str, Path],
    dict_path: Union[str, Path],
    output_onnx: Union[str, Path],
    output_dict: Union[str, Path],
    target_chars: str = DEFAULT_TARGET_CHARS,
    dict_mode: str = "prepend_blank_append_space",
    keep_softmax: bool = True,
    blank_bias_offset: float = 0.0,
) -> Dict[str, Any]:
    """Slice a PaddleOCR ONNX Rec model's CTC head losslessly and emit keys.txt."""
    input_onnx = Path(input_onnx)
    dict_path = Path(dict_path)
    output_onnx = Path(output_onnx)
    output_dict = Path(output_dict)

    model = onnx.load(str(input_onnx))
    head = detect_ctc_head(model)
    src_keys = build_crnn_keys(dict_path, dict_mode=dict_mode)
    if len(src_keys) != head.num_classes:
        raise ValueError(
            f"Dictionary length ({len(src_keys)} under mode='{dict_mode}') does not "
            f"match ONNX classification head classes ({head.num_classes}) for {input_onnx.name}."
        )

    keep_indices, new_keys, dict_file_lines, crnn_compatible = resolve_pruned_vocabulary(
        src_keys, target_chars=target_chars
    )
    index_arr = np.asarray(keep_indices, dtype=np.int64)
    new_classes = len(keep_indices)

    graph = model.graph
    producers, initializers, constants = _build_graph_maps(graph)

    # Slice linear projection weight along the class axis.
    w_src, w_arr = _get_tensor_array(head.weight_name, initializers, constants)
    assert w_src is not None and w_arr is not None
    sliced_w = np.take(w_arr, index_arr, axis=head.weight_class_axis)
    _replace_tensor_array(graph, w_src, head.weight_name, sliced_w, constants)

    # Slice optional bias tensor along its trailing class axis.
    if head.bias_source is not None and head.bias_name is not None:
        b_src, b_arr = _get_tensor_array(head.bias_name, initializers, constants)
        assert b_src is not None and b_arr is not None
        sliced_b = np.take(b_arr, index_arr, axis=-1).copy()
        if blank_bias_offset != 0.0:
            sliced_b[..., 0] = sliced_b[..., 0] + np.asarray(
                blank_bias_offset, dtype=sliced_b.dtype
            )
        _replace_tensor_array(graph, b_src, head.bias_name, sliced_b, constants)
    elif blank_bias_offset != 0.0:
        raise ValueError(
            "blank_bias_offset != 0.0 requested, but model has no classification bias tensor."
        )

    # Collect downstream tensors from the linear node through graph output for shape update.
    affected_tensors: List[str] = [head.output_tensor, head.pre_softmax_tensor]
    cur_t = head.output_tensor
    visited = set()
    while cur_t not in visited:
        visited.add(cur_t)
        affected_tensors.append(cur_t)
        node = producers.get(cur_t)
        if node is None:
            break
        if node.op_type in ("MatMul", "Gemm"):
            break
        for inp in node.input:
            if inp not in initializers and inp not in constants:
                cur_t = inp
                break
        else:
            break

    _update_value_info_class_dim(
        graph,
        affected_tensors=affected_tensors,
        old_classes=head.num_classes,
        new_classes=new_classes,
    )

    if not keep_softmax and head.has_trailing_softmax:
        model = strip_trailing_softmax(model)

    onnx.checker.check_model(model)

    output_onnx.parent.mkdir(parents=True, exist_ok=True)
    output_dict.parent.mkdir(parents=True, exist_ok=True)
    onnx.save(model, str(output_onnx))

    # Write CrnnNet.cpp-compatible keys.txt (LF newlines, non-space tokens only).
    dict_text = "\n".join(dict_file_lines) + "\n"
    output_dict.write_bytes(dict_text.encode("utf-8"))

    # Quick ORT load sanity check on the pruned model.
    sess = ort.InferenceSession(str(output_onnx), providers=["CPUExecutionProvider"])
    out_shape = list(sess.get_outputs()[0].shape)
    if out_shape[-1] != new_classes:
        raise RuntimeError(
            f"Pruned model ORT output dim {out_shape[-1]} != expected {new_classes}."
        )

    return {
        "input_onnx": str(input_onnx).replace("\\", "/"),
        "input_dict": str(dict_path).replace("\\", "/"),
        "output_onnx": str(output_onnx).replace("\\", "/"),
        "output_dict": str(output_dict).replace("\\", "/"),
        "input_bytes": int(input_onnx.stat().st_size),
        "output_bytes": int(output_onnx.stat().st_size),
        "input_mib": round(input_onnx.stat().st_size / 1048576.0, 4),
        "output_mib": round(output_onnx.stat().st_size / 1048576.0, 4),
        "size_reduction_bytes": int(input_onnx.stat().st_size - output_onnx.stat().st_size),
        "size_reduction_pct": round(
            100.0 * (1.0 - output_onnx.stat().st_size / max(1, input_onnx.stat().st_size)),
            2,
        ),
        "head_info": asdict(head),
        "source_classes": int(head.num_classes),
        "pruned_classes": int(new_classes),
        "keep_indices": [int(i) for i in keep_indices],
        "pruned_keys": list(new_keys),
        "dict_file_lines": len(dict_file_lines),
        "dict_mode": "prepend_blank_append_space" if crnn_compatible else "prepend_blank_only",
        "crnn_compatible": bool(crnn_compatible),
        "keep_softmax": bool(keep_softmax and head.has_trailing_softmax),
        "blank_bias_offset": float(blank_bias_offset),
    }


def _load_bgr(image_path: Union[str, Path]) -> np.ndarray:
    """Decode BGR uint8 image supporting Unicode Windows paths."""
    raw = np.fromfile(str(image_path), dtype=np.uint8)
    img = cv2.imdecode(raw, cv2.IMREAD_COLOR)
    if img is None:
        raise ValueError(f"Failed to decode image: {image_path}")
    return img


def _preprocess_crnn(image_bgr: np.ndarray) -> np.ndarray:
    """Exact BAAS_Cpp CrnnNet.cpp preprocessing (H=48, BGR (x - 127.5) / 127.5)."""
    h, w = image_bgr.shape[:2]
    scale = np.float32(48.0) / np.float32(h)
    dst_w = max(1, int(np.float32(w) * scale))
    resized = cv2.resize(image_bgr, (dst_w, 48), interpolation=cv2.INTER_LINEAR)
    norm = resized.astype(np.float32) * np.float32(1.0 / 127.5) - np.float32(1.0)
    chw = np.transpose(norm, (2, 0, 1))
    return np.ascontiguousarray(chw[np.newaxis, ...], dtype=np.float32)


def _crnn_enabled_indexes(keys: Sequence[str], candidates: str) -> List[int]:
    """Match CrnnNet.cpp::getTextIndexes (index 0 blank + candidate indices)."""
    char_to_idx: Dict[str, int] = {}
    for idx, ch in enumerate(keys):
        if idx == 0:
            continue
        char_to_idx[ch] = idx
    enabled: List[int] = [0]
    for ch in candidates:
        if ch in char_to_idx:
            enabled.append(char_to_idx[ch])
    return enabled


def decode_crnn_output(
    raw_output: np.ndarray,
    keys: Sequence[str],
    candidates: Optional[str] = None,
) -> Tuple[str, List[float]]:
    """Exact BAAS_Cpp CrnnNet.cpp::scoreToTextLine greedy CTC decoder."""
    logits = np.asarray(raw_output, dtype=np.float32)
    if logits.ndim == 3:
        logits = logits[0]
    h, w = logits.shape
    chars: List[str] = []
    scores: List[float] = []
    last_idx = 0

    if candidates is not None:
        enabled = _crnn_enabled_indexes(keys, candidates)
        if not enabled:
            return "", []
        sub = logits[:, enabled]
        sub_w = sub.shape[1]
        for i in range(h):
            # Match CrnnNet.cpp:168-170 boundary clamp on the final timestep.
            row = sub[i, : sub_w - 1] if (i == h - 1 and sub_w > 1) else sub[i]
            max_i = int(np.argmax(row))
            max_v = float(row[max_i])
            if (
                max_i > 0
                and max_i < len(enabled)
                and enabled[max_i] < len(keys)
                and not (i > 0 and max_i == last_idx)
            ):
                chars.append(keys[enabled[max_i]])
                scores.append(max_v)
            last_idx = max_i
        return "".join(chars), scores

    key_size = len(keys)
    for i in range(h):
        # Match CrnnNet.cpp:125-127 boundary clamp on the final timestep.
        row = logits[i, : w - 1] if (i == h - 1 and w > 1) else logits[i]
        max_i = int(np.argmax(row))
        max_v = float(row[max_i])
        if max_i > 0 and max_i < key_size and not (i > 0 and max_i == last_idx):
            chars.append(keys[max_i])
            scores.append(max_v)
        last_idx = max_i
    return "".join(chars), scores


def _apply_skill_cost_filter(
    text: str,
    char_scores: Sequence[float],
    threshold: float = SKILL_COST_SCORE_THRESHOLD,
) -> str:
    """Match BAAS_Cpp SkillCostUpdater.cpp:75-80 per-char confidence filter."""
    kept: List[str] = []
    for idx, ch in enumerate(text):
        if idx < len(char_scores) and char_scores[idx] < threshold:
            continue
        kept.append(ch)
    return "".join(kept)


def _create_cpu_session_from_model(model_or_path: Union[Path, onnx.ModelProto]) -> ort.InferenceSession:
    opts = ort.SessionOptions()
    opts.intra_op_num_threads = 4
    opts.inter_op_num_threads = 1
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
    opts.log_severity_level = 3
    if isinstance(model_or_path, onnx.ModelProto):
        payload = model_or_path.SerializeToString()
        return ort.InferenceSession(payload, sess_options=opts, providers=["CPUExecutionProvider"])
    return ort.InferenceSession(
        str(model_or_path), sess_options=opts, providers=["CPUExecutionProvider"]
    )


def validate_pruned_model(
    full_onnx: Union[str, Path],
    full_dict: Union[str, Path],
    pruned_onnx: Union[str, Path],
    pruned_dict: Union[str, Path],
    keep_indices: Sequence[int],
    battle_digits_items: Sequence[Dict[str, Any]],
    negative_items: Sequence[Dict[str, Any]],
    full_dict_mode: str = "prepend_blank_append_space",
    pruned_dict_mode: str = "prepend_blank_append_space",
    thresholds: Sequence[float] = (0.3, 0.5, 0.7, 0.8, 0.9, 0.95),
) -> Dict[str, Any]:
    """Validate pre-Softmax logit equivalence, battle_digits parity, and negative FP rate."""
    full_onnx = Path(full_onnx)
    pruned_onnx = Path(pruned_onnx)
    full_keys = build_crnn_keys(full_dict, dict_mode=full_dict_mode)
    pruned_keys = build_crnn_keys(pruned_dict, dict_mode=pruned_dict_mode)

    sess_full = _create_cpu_session_from_model(full_onnx)
    sess_pruned = _create_cpu_session_from_model(pruned_onnx)
    in_full = sess_full.get_inputs()[0].name
    in_pruned = sess_pruned.get_inputs()[0].name

    # Build in-memory pre-Softmax sessions to verify exact linear logit equivalence.
    full_pre_model = strip_trailing_softmax(onnx.load(str(full_onnx)))
    pruned_pre_model = strip_trailing_softmax(onnx.load(str(pruned_onnx)))
    sess_full_pre = _create_cpu_session_from_model(full_pre_model)
    sess_pruned_pre = _create_cpu_session_from_model(pruned_pre_model)
    in_full_pre = sess_full_pre.get_inputs()[0].name
    in_pruned_pre = sess_pruned_pre.get_inputs()[0].name

    idx_arr = np.asarray(keep_indices, dtype=np.int64)

    # 1. Validate on all battle_digits items.
    max_abs_logit_diff = 0.0
    mean_abs_logit_diffs: List[float] = []
    exact_text_matches_masked = 0
    exact_text_matches_unconstrained = 0
    exact_text_matches_vs_full_unconstrained = 0
    masked_mismatches: List[Dict[str, Any]] = []
    full_score_means: List[float] = []
    pruned_score_means: List[float] = []
    slot_cost_threshold_recall: Dict[str, Dict[str, float]] = {}
    slot_cost_full_scores: List[float] = []
    slot_cost_pruned_scores: List[float] = []

    for item in battle_digits_items:
        img = _load_bgr(item["image_path"])
        tensor = _preprocess_crnn(img)

        out_full = sess_full.run(None, {in_full: tensor})[0]
        out_pruned = sess_pruned.run(None, {in_pruned: tensor})[0]

        pre_full = sess_full_pre.run(None, {in_full_pre: tensor})[0]
        pre_pruned = sess_pruned_pre.run(None, {in_pruned_pre: tensor})[0]
        diff = np.abs(pre_full[..., idx_arr] - pre_pruned)
        max_abs_logit_diff = max(max_abs_logit_diff, float(diff.max()))
        mean_abs_logit_diffs.append(float(diff.mean()))

        full_masked_txt, full_masked_sc = decode_crnn_output(
            out_full, full_keys, candidates=BATTLE_DIGITS_CANDIDATES
        )
        pruned_masked_txt, pruned_masked_sc = decode_crnn_output(
            out_pruned, pruned_keys, candidates=BATTLE_DIGITS_CANDIDATES
        )
        full_uncon_txt, _ = decode_crnn_output(out_full, full_keys, candidates=None)
        pruned_uncon_txt, _ = decode_crnn_output(out_pruned, pruned_keys, candidates=None)

        if full_masked_txt == pruned_masked_txt:
            exact_text_matches_masked += 1
        else:
            masked_mismatches.append(
                {
                    "id": item.get("id"),
                    "image_path": item["image_path"],
                    "full_masked": full_masked_txt,
                    "pruned_masked": pruned_masked_txt,
                }
            )

        if full_masked_txt == pruned_uncon_txt.strip():
            exact_text_matches_unconstrained += 1
        if full_uncon_txt == pruned_uncon_txt:
            exact_text_matches_vs_full_unconstrained += 1

        if full_masked_sc:
            full_score_means.append(float(np.mean(full_masked_sc)))
        if pruned_masked_sc:
            pruned_score_means.append(float(np.mean(pruned_masked_sc)))

        # Track SkillCost crops specifically so we can verify positive recall at each threshold.
        if "slot" in Path(item["image_path"]).name and "cost" in Path(item["image_path"]).name:
            _, f_sc = decode_crnn_output(out_full, full_keys, candidates=SKILL_COST_CANDIDATES)
            _, p_sc = decode_crnn_output(out_pruned, pruned_keys, candidates=SKILL_COST_CANDIDATES)
            slot_cost_full_scores.append(min(f_sc) if f_sc else 0.0)
            slot_cost_pruned_scores.append(min(p_sc) if p_sc else 0.0)

    for thr in thresholds:
        key = f"{thr:.2f}"
        n_sc = len(slot_cost_full_scores)
        slot_cost_threshold_recall[key] = {
            "n_slot_cost_positives": n_sc,
            "full_recall": round(
                sum(1 for s in slot_cost_full_scores if s >= thr) / max(1, n_sc), 4
            ),
            "pruned_recall": round(
                sum(1 for s in slot_cost_pruned_scores if s >= thr) / max(1, n_sc), 4
            ),
        }

    # 2. Evaluate Auto-Fight negative / non-digit distractor set under SkillCostUpdater rule.
    neg_records_full: List[Tuple[str, str, List[float], str]] = []
    neg_records_pruned: List[Tuple[str, str, List[float], str]] = []
    neg_pre_logit_diffs: List[float] = []
    neg_pruned_top_logit_margins: List[Tuple[str, float, float]] = []

    for item in negative_items:
        img = _load_bgr(item["image_path"])
        tensor = _preprocess_crnn(img)
        cat = str(item.get("category", "unknown"))

        out_full = sess_full.run(None, {in_full: tensor})[0]
        out_pruned = sess_pruned.run(None, {in_pruned: tensor})[0]
        pre_full = sess_full_pre.run(None, {in_full_pre: tensor})[0]
        pre_pruned = sess_pruned_pre.run(None, {in_pruned_pre: tensor})[0]
        neg_pre_logit_diffs.append(float(np.abs(pre_full[..., idx_arr] - pre_pruned).max()))

        f_txt, f_sc = decode_crnn_output(out_full, full_keys, candidates=SKILL_COST_CANDIDATES)
        p_txt, p_sc = decode_crnn_output(out_pruned, pruned_keys, candidates=SKILL_COST_CANDIDATES)
        neg_records_full.append((cat, f_txt, f_sc, str(item["id"])))
        neg_records_pruned.append((cat, p_txt, p_sc, str(item["id"])))

        # Compute max (digit_logit - blank_logit) across timesteps for pre-Softmax margin analysis.
        digit_sub = pre_pruned[0, :, 1:11]  # '0'..'9'
        blank_col = pre_pruned[0, :, 0:1]
        max_margin = float((digit_sub - blank_col).max())
        max_digit_logit = float(digit_sub.max())
        neg_pruned_top_logit_margins.append((cat, max_margin, max_digit_logit))

    n_neg = len(negative_items)
    threshold_sweep: Dict[str, Any] = {}
    for thr in thresholds:
        key = f"{thr:.2f}"
        full_fps = 0
        pruned_fps = 0
        by_cat_full: Counter = Counter()
        by_cat_pruned: Counter = Counter()
        by_cat_total: Counter = Counter()
        for (cat, f_txt, f_sc, _), (_, p_txt, p_sc, _) in zip(
            neg_records_full, neg_records_pruned
        ):
            by_cat_total[cat] += 1
            if _apply_skill_cost_filter(f_txt, f_sc, thr):
                full_fps += 1
                by_cat_full[cat] += 1
            if _apply_skill_cost_filter(p_txt, p_sc, thr):
                pruned_fps += 1
                by_cat_pruned[cat] += 1

        per_cat = {
            cat: {
                "total": int(by_cat_total[cat]),
                "full_fp": int(by_cat_full[cat]),
                "full_fp_rate": round(by_cat_full[cat] / max(1, by_cat_total[cat]), 4),
                "pruned_fp": int(by_cat_pruned[cat]),
                "pruned_fp_rate": round(by_cat_pruned[cat] / max(1, by_cat_total[cat]), 4),
            }
            for cat in sorted(by_cat_total.keys())
        }
        threshold_sweep[key] = {
            "threshold": float(thr),
            "full_fp_count": int(full_fps),
            "full_fp_rate": round(full_fps / max(1, n_neg), 4),
            "pruned_fp_count": int(pruned_fps),
            "pruned_fp_rate": round(pruned_fps / max(1, n_neg), 4),
            "delta_fp_rate": round((pruned_fps - full_fps) / max(1, n_neg), 4),
            "per_category": per_cat,
        }

    # Collect example new false positives at production threshold 0.30 (full=no FP, pruned=FP).
    new_fp_examples: List[Dict[str, Any]] = []
    for (cat, f_txt, f_sc, item_id), (_, p_txt, p_sc, _) in zip(
        neg_records_full, neg_records_pruned
    ):
        f_filt = _apply_skill_cost_filter(f_txt, f_sc, SKILL_COST_SCORE_THRESHOLD)
        p_filt = _apply_skill_cost_filter(p_txt, p_sc, SKILL_COST_SCORE_THRESHOLD)
        if not f_filt and p_filt and len(new_fp_examples) < 15:
            new_fp_examples.append(
                {
                    "id": item_id,
                    "category": cat,
                    "full_raw_text": f_txt,
                    "full_max_score": round(max(f_sc), 4) if f_sc else 0.0,
                    "pruned_filtered_text": p_filt,
                    "pruned_max_score": round(max(p_sc), 4) if p_sc else 0.0,
                }
            )

    n_bd = len(battle_digits_items)
    return {
        "battle_digits": {
            "total": int(n_bd),
            "max_abs_pre_softmax_logit_diff": float(max_abs_logit_diff),
            "mean_abs_pre_softmax_logit_diff": float(np.mean(mean_abs_logit_diffs))
            if mean_abs_logit_diffs
            else 0.0,
            "exact_match_full_masked_vs_pruned_masked": int(exact_text_matches_masked),
            "exact_match_rate_masked": round(exact_text_matches_masked / max(1, n_bd), 6),
            "exact_match_full_masked_vs_pruned_unconstrained_stripped": int(
                exact_text_matches_unconstrained
            ),
            "exact_match_full_unconstrained_vs_pruned_unconstrained": int(
                exact_text_matches_vs_full_unconstrained
            ),
            "mean_char_score_full_masked": round(float(np.mean(full_score_means)), 4)
            if full_score_means
            else 0.0,
            "mean_char_score_pruned_masked": round(float(np.mean(pruned_score_means)), 4)
            if pruned_score_means
            else 0.0,
            "masked_mismatches": masked_mismatches[:20],
            "slot_cost_positive_recall_by_threshold": slot_cost_threshold_recall,
        },
        "negatives_skill_cost_rule": {
            "total_negatives": int(n_neg),
            "max_abs_pre_softmax_logit_diff": float(max(neg_pre_logit_diffs))
            if neg_pre_logit_diffs
            else 0.0,
            "production_threshold": float(SKILL_COST_SCORE_THRESHOLD),
            "production_summary": threshold_sweep["0.30"],
            "threshold_sweep": threshold_sweep,
            "new_fp_examples_at_0_30": new_fp_examples,
        },
    }


def _parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Lossless offline CTC classification-head pruning for PaddleOCR ONNX Rec models."
    )
    parser.add_argument("--input", type=Path, required=True, help="Source Rec ONNX path.")
    parser.add_argument("--dict", type=Path, required=True, help="Source keys.txt/dict.txt path.")
    parser.add_argument("--output", type=Path, required=True, help="Output pruned ONNX path.")
    parser.add_argument(
        "--output-dict", type=Path, required=True, help="Output pruned keys.txt path."
    )
    parser.add_argument(
        "--chars",
        type=str,
        default=DEFAULT_TARGET_CHARS,
        help="Target character subset to retain alongside CTC blank index 0.",
    )
    parser.add_argument(
        "--dict-mode",
        type=str,
        default="prepend_blank_append_space",
        choices=("prepend_blank_append_space", "prepend_blank_only", "raw_with_blank"),
        help="Dictionary-to-class mapping convention of the source model.",
    )
    parser.add_argument(
        "--drop-softmax",
        action="store_true",
        help="Remove trailing Softmax node and output raw pre-Softmax logits.",
    )
    parser.add_argument(
        "--blank-bias-offset",
        type=float,
        default=0.0,
        help="Optional additive bias shift applied to blank class 0 (default: 0.0 = exact).",
    )
    parser.add_argument(
        "--dataset-manifest",
        type=Path,
        default=None,
        help="Optional baas_quant_bench dataset_manifest.json for battle_digits parity validation.",
    )
    parser.add_argument(
        "--negatives-manifest",
        type=Path,
        default=None,
        help="Optional negatives_manifest.json for SkillCostUpdater FP rate validation.",
    )
    parser.add_argument(
        "--report-json",
        type=Path,
        default=None,
        help="Optional path to write JSON prune + validation report.",
    )
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = _parse_args(argv)
    prune_info = prune_ctc_model(
        input_onnx=args.input,
        dict_path=args.dict,
        output_onnx=args.output,
        output_dict=args.output_dict,
        target_chars=args.chars,
        dict_mode=args.dict_mode,
        keep_softmax=not args.drop_softmax,
        blank_bias_offset=args.blank_bias_offset,
    )

    result: Dict[str, Any] = {"prune": prune_info}

    if args.dataset_manifest is not None or args.negatives_manifest is not None:
        battle_digits_items: List[Dict[str, Any]] = []
        if args.dataset_manifest is not None:
            qdata = json.loads(args.dataset_manifest.read_text(encoding="utf-8"))
            battle_digits_items = [
                item
                for item in qdata["models"]["ocr-rec-en-us"]["eval_baas"]
                if item.get("subset") == "battle_digits"
            ]
        negative_items: List[Dict[str, Any]] = []
        if args.negatives_manifest is not None:
            ndata = json.loads(args.negatives_manifest.read_text(encoding="utf-8"))
            negative_items = list(ndata.get("items", []))

        result["validation"] = validate_pruned_model(
            full_onnx=args.input,
            full_dict=args.dict,
            pruned_onnx=args.output,
            pruned_dict=args.output_dict,
            keep_indices=prune_info["keep_indices"],
            battle_digits_items=battle_digits_items,
            negative_items=negative_items,
            full_dict_mode=args.dict_mode,
            pruned_dict_mode=prune_info["dict_mode"],
        )

    if args.report_json is not None:
        args.report_json.parent.mkdir(parents=True, exist_ok=True)
        args.report_json.write_bytes(
            (json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
        )

    print(
        f"[ctc_prune] {args.input.name} ({prune_info['source_classes']} cls, "
        f"{prune_info['input_mib']:.2f} MiB) -> {args.output.name} "
        f"({prune_info['pruned_classes']} cls, {prune_info['output_mib']:.2f} MiB, "
        f"-{prune_info['size_reduction_pct']:.1f}%)"
    )
    if "validation" in result:
        bd = result["validation"]["battle_digits"]
        neg = result["validation"]["negatives_skill_cost_rule"]["production_summary"]
        print(
            f"  battle_digits: max_logit_diff={bd['max_abs_pre_softmax_logit_diff']:.2e}, "
            f"masked_exact={bd['exact_match_full_masked_vs_pruned_masked']}/{bd['total']} "
            f"({bd['exact_match_rate_masked'] * 100:.2f}%)"
        )
        print(
            f"  negatives@0.30: full_FP={neg['full_fp_count']}/{result['validation']['negatives_skill_cost_rule']['total_negatives']} "
            f"({neg['full_fp_rate'] * 100:.2f}%) -> pruned_FP={neg['pruned_fp_count']}/{result['validation']['negatives_skill_cost_rule']['total_negatives']} "
            f"({neg['pruned_fp_rate'] * 100:.2f}%)"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
