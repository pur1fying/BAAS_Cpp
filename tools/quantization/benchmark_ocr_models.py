#!/usr/bin/env python3
"""Full-spectrum OCR model benchmark, Slim ORT op-compat probe, and scheme ranker.

Benchmarks baseline (PP-OCRv3/v4 without cls) and candidate (PP-OCRv4/v5/v6 +
single-language + lossless CTC-pruned) ONNX models across:
  1. Model metadata inspection (opset, shapes, softmax tail, params, exact GFLOPs).
  2. Single-CCD (cores 0-7, affinity mask 0x00FF) production ORT 1.22.1 multi-size
     latency at 1T and 4T (P50 / P95 / Mean ms), including SkillCost Batch=3 vs
     3x Batch=1 and Auto-Fight composite frame latency + arena ablation.
  3. 5-server public accuracy (zh-cn / zh-tw / en-us / ja-jp / ko-kr), 2 Det
     benchmarks (ReCTS & MLT2019), BAAS 200-crop battle_digits (exact C++
     per-category candidates, 0123456789:./ mask, and unconstrained), Bad-Case
     extraction, and Auto-Fight empty-slot negative false-positive rate.
  4. Slim ORT 1.22.1-slim1 operator & scalar-type compatibility via
     `generate_ort_ops_config.py` raw + ORT 1.22.1 `ORT_ENABLE_ALL` graph probe.
  5. Complete 5-server + Auto-Fight deployment scheme aggregation, hard-gate
     verdicts (PASS / WARN / FAIL), and tie-breaker ranking.
"""

from __future__ import annotations

import argparse
import collections
import copy
import datetime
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
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

import cv2
import numpy as np
import onnx
from onnx import numpy_helper, shape_inference
import onnxruntime as ort

_THIS_FILE = Path(__file__).resolve()
_REPO_ROOT_DEFAULT = _THIS_FILE.parents[2]
if str(_REPO_ROOT_DEFAULT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT_DEFAULT))

from tools.quantization.evaluators import (
    OcrDetEvaluator,
    _ensure_bgr,
    _subtract_mean_normalize,
    compute_det_metrics,
    compute_rec_metrics,
    levenshtein_alignment,
    load_image_bgr,
)
from tools.quantization.model_registry import (
    DEFAULT_REPO_ROOT,
    DEFAULT_RESOURCES_ROOT,
    ModelSpec,
)
from tools.quantization.run_model_experiment import (
    DEFAULT_MANIFEST_PATH,
    DEFAULT_ORT122_PYDEPS,
    DEFAULT_ORT122_PYTHON,
    parse_ort_ops_config,
    resolve_ort122_python,
)

logger = logging.getLogger("benchmark_ocr_models")

DEFAULT_MODELS_MANIFEST = Path(r"D:\github\datasets\baas_ocr_bench\models_manifest.json")
DEFAULT_NEGATIVES_MANIFEST = Path(
    r"D:\github\datasets\baas_ocr_bench\negatives\negatives_manifest.json"
)
DEFAULT_OUTPUT_DIR = Path(r"D:\github\datasets\baas_ocr_bench\results")
DEFAULT_AFFINITY_MASK = 0x00FF

FIVE_SERVERS: Tuple[str, ...] = ("zh-cn", "zh-tw", "en-us", "ja-jp", "ko-kr")
SERVER_TO_DATASET_KEY: Dict[str, str] = {
    "zh-cn": "ocr-rec-zh-cn",
    "zh-tw": "ocr-rec-zh-tw",
    "en-us": "ocr-rec-en-us",
    "ja-jp": "ocr-rec-ja-jp",
    "ko-kr": "ocr-rec-ko-kr",
}
DET_DATASET_KEYS: Tuple[Tuple[str, str], ...] = (
    ("rects", "ocr-det-v4"),
    ("mlt2019", "ocr-det-v3"),
)

# Exact Rec sizes matching BAAS_Cpp resource/static.json Auto-Fight crops (height=48).
REC_BENCH_SIZES: Tuple[Tuple[str, Tuple[int, int, int, int]], ...] = (
    ("55x48_b1", (1, 3, 48, 55)),
    ("55x48_b3", (3, 3, 48, 55)),
    ("152x48_b1", (1, 3, 48, 152)),
    ("302x48_b1", (1, 3, 48, 302)),
    ("480x48_b1", (1, 3, 48, 480)),
    ("638x48_b1", (1, 3, 48, 638)),
)

DET_BENCH_SIZES: Tuple[Tuple[str, Tuple[int, int, int, int]], ...] = (
    ("320x192", (1, 3, 192, 320)),
    ("640x384", (1, 3, 384, 640)),
    ("960x544", (1, 3, 544, 960)),
    ("1280x736", (1, 3, 736, 1280)),
)

# Exact C++ per-category candidates matching BossHealthUpdater / BattleTimeUpdater / SkillCostUpdater.
BATTLE_CATEGORY_CANDIDATES: Dict[str, str] = {
    "boss_cur": "0123456789",
    "boss_max": "0123456789",
    "boss_all": "0123456789/",
    "time_0": "0123456789:.",
    "time_1": "0123456789:.",
    "slot0_cost": "0123456789",
    "slot1_cost": "0123456789",
    "slot2_cost": "0123456789",
}
GENERIC_BATTLE_CANDIDATES = "0123456789:./"
SKILL_COST_SCORE_THRESH = 0.3
NEGATIVE_SCORE_THRESHOLDS: Tuple[float, ...] = (0.3, 0.5, 0.7, 0.8, 0.9, 0.95)

REC_MEAN_VALUES: Tuple[float, float, float] = (127.5, 127.5, 127.5)
REC_NORM_VALUES: Tuple[float, float, float] = (1.0 / 127.5, 1.0 / 127.5, 1.0 / 127.5)
REC_DST_HEIGHT = 48

# Subprocess worker executed under production ORT 1.22.1 (D:\miniconda\python.exe + pydeps).
_ORT122_LATENCY_WORKER_CODE = r"""
import ctypes
import json
import os
import sys
import time
import numpy as np
import onnxruntime as ort

payload = json.loads(sys.stdin.read())
onnx_path = payload["onnx_path"]
sizes = payload["sizes"]  # list of [key, [N, C, H, W]]
threads_list = payload["threads"]
warmup = int(payload["warmup"])
runs = int(payload["runs"])
affinity_mask = int(payload["affinity_mask"])
arena_modes = payload["arena_modes"]  # list of bool

affinity_ok = False
effective_mask = None
if sys.platform == "win32" and affinity_mask > 0:
    kernel32 = ctypes.windll.kernel32
    kernel32.GetCurrentProcess.restype = ctypes.c_void_p
    kernel32.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    kernel32.SetProcessAffinityMask.restype = ctypes.c_int
    kernel32.GetProcessAffinityMask.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_size_t),
        ctypes.POINTER(ctypes.c_size_t),
    ]
    kernel32.GetProcessAffinityMask.restype = ctypes.c_int
    hproc = kernel32.GetCurrentProcess()
    affinity_ok = bool(kernel32.SetProcessAffinityMask(hproc, affinity_mask))
    proc_mask = ctypes.c_size_t(0)
    sys_mask = ctypes.c_size_t(0)
    if kernel32.GetProcessAffinityMask(hproc, ctypes.byref(proc_mask), ctypes.byref(sys_mask)):
        effective_mask = int(proc_mask.value)

cpu_load_before = None
try:
    import psutil
    cpu_load_before = float(psutil.cpu_percent(interval=0.25))
except Exception:
    cpu_load_before = None

rng = np.random.default_rng(20261212)
inputs_by_key = {}
for key, shape in sizes:
    arr = rng.uniform(-1.0, 1.0, size=tuple(int(d) for d in shape)).astype(np.float32)
    inputs_by_key[key] = np.ascontiguousarray(arr)

results = {}
for arena_flag in arena_modes:
    arena_key = "arena_on" if arena_flag else "arena_off"
    results[arena_key] = {}
    for n_threads in threads_list:
        opts = ort.SessionOptions()
        opts.intra_op_num_threads = max(1, int(n_threads))
        opts.inter_op_num_threads = 1
        opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
        opts.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
        opts.enable_cpu_mem_arena = bool(arena_flag)
        opts.log_severity_level = 3

        sess = ort.InferenceSession(
            onnx_path,
            sess_options=opts,
            providers=["CPUExecutionProvider"],
        )
        in_name = sess.get_inputs()[0].name
        thread_res = {}

        for key, shape in sizes:
            inp = inputs_by_key[key]
            try:
                outputs_finite = True
                output_shape = []
                for w_i in range(max(1, warmup)):
                    outs = sess.run(None, {in_name: inp})
                    if w_i == 0:
                        out0 = np.asarray(outs[0])
                        output_shape = [int(d) for d in out0.shape]
                        if np.issubdtype(out0.dtype, np.floating) and not np.all(np.isfinite(out0)):
                            outputs_finite = False

                times_ms = []
                for _ in range(max(1, runs)):
                    t0 = time.perf_counter()
                    sess.run(None, {in_name: inp})
                    times_ms.append((time.perf_counter() - t0) * 1000.0)

                t_arr = np.asarray(times_ms, dtype=np.float64)
                p50 = float(np.percentile(t_arr, 50.0))
                p95 = float(np.percentile(t_arr, 95.0))
                mean = float(np.mean(t_arr))
                thread_res[key] = {
                    "ok": True,
                    "shape": list(shape),
                    "output_shape": output_shape,
                    "outputs_finite": outputs_finite,
                    "p50_ms": round(p50, 4),
                    "p95_ms": round(p95, 4),
                    "mean_ms": round(mean, 4),
                    "min_ms": round(float(np.min(t_arr)), 4),
                    "max_ms": round(float(np.max(t_arr)), 4),
                    "std_ms": round(float(np.std(t_arr)), 4),
                    "p95_over_p50": round(p95 / p50, 4) if p50 > 0.0 else 0.0,
                    "warmup": warmup,
                    "runs": runs,
                }
            except Exception as exc:
                thread_res[key] = {
                    "ok": False,
                    "shape": list(shape),
                    "error": str(exc)[:400],
                }
        results[arena_key][f"{int(n_threads)}T"] = thread_res

print(json.dumps({
    "ok": True,
    "ort_version": ort.__version__,
    "affinity_mask_requested": hex(affinity_mask),
    "affinity_mask_applied": affinity_ok,
    "affinity_mask_effective": hex(effective_mask) if effective_mask is not None else None,
    "cpu_load_before_pct": cpu_load_before,
    "results": results,
}))
"""

# Subprocess worker to probe raw + ORT 1.22.1 ORT_ENABLE_ALL ops for individual models.
_ORT122_SLIM_PROBE_WORKER_CODE = r"""
import collections
import importlib.util
import json
import sys
import tempfile
from pathlib import Path
import onnxruntime as ort

payload = json.loads(sys.stdin.read())
script_path = Path(payload["generate_script"])
model_entries = payload["models"]  # list of {"model_id": ..., "onnx_path": ...}

spec = importlib.util.spec_from_file_location("generate_ort_ops_config", str(script_path))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

out = {
    "ok": True,
    "ort_version": ort.__version__,
    "models": {},
}

with tempfile.TemporaryDirectory(prefix="baas_ort122_op_probe_") as tmp_dir:
    tmp_root = Path(tmp_dir)
    for idx, entry in enumerate(model_entries):
        mid = entry["model_id"]
        mp = Path(entry["onnx_path"])
        if not mp.is_file():
            out["models"][mid] = {"ok": False, "error": f"File not found: {mp}"}
            continue
        try:
            raw_ops, raw_dtypes = mod.scan_onnx_model(mp)
            opt_path = tmp_root / f"{idx:03d}_{mp.name}"
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = 1
            opts.inter_op_num_threads = 1
            opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
            opts.optimized_model_filepath = str(opt_path)
            opts.log_severity_level = 3
            _ = ort.InferenceSession(str(mp), sess_options=opts, providers=["CPUExecutionProvider"])
            if not opt_path.is_file():
                raise RuntimeError(f"ORT did not emit optimized graph for {mp.name}")
            opt_ops, opt_dtypes = mod.scan_onnx_model(opt_path)

            combined_ops = collections.defaultdict(set)
            for src in (raw_ops, opt_ops):
                for (dom, ver), ops in src.items():
                    combined_ops[f"{dom};{ver}"].update(ops)
            raw_map = {f"{dom};{ver}": sorted(ops) for (dom, ver), ops in sorted(raw_ops.items())}
            opt_map = {f"{dom};{ver}": sorted(ops) for (dom, ver), ops in sorted(opt_ops.items())}
            comb_map = {k: sorted(v) for k, v in sorted(combined_ops.items())}
            comb_dtypes = sorted(raw_dtypes | opt_dtypes)
            out["models"][mid] = {
                "ok": True,
                "onnx_path": str(mp),
                "raw_ops": raw_map,
                "optimized_ops": opt_map,
                "combined_ops": comb_map,
                "raw_dtypes": sorted(raw_dtypes),
                "optimized_dtypes": sorted(opt_dtypes),
                "combined_dtypes": comb_dtypes,
            }
        except Exception as exc:
            out["models"][mid] = {"ok": False, "onnx_path": str(mp), "error": str(exc)[:600]}

print(json.dumps(out))
"""

# Subprocess worker for ORT 1.22.1 inference fallback when a model requires opset > ORT 1.19.2.
_ORT122_BATCH_INFER_WORKER_CODE = r"""
import json
import sys
import numpy as np
import onnxruntime as ort

onnx_path = sys.argv[1]
inputs_npz = sys.argv[2]
outputs_npz = sys.argv[3]
intra_threads = int(sys.argv[4])

opts = ort.SessionOptions()
opts.intra_op_num_threads = max(1, intra_threads)
opts.inter_op_num_threads = 1
opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
opts.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
opts.log_severity_level = 3

sess = ort.InferenceSession(onnx_path, sess_options=opts, providers=["CPUExecutionProvider"])
in_name = sess.get_inputs()[0].name

npz = np.load(inputs_npz)
out_dict = {}
for k in npz.files:
    arr = np.ascontiguousarray(npz[k], dtype=np.float32)
    out_dict[k] = sess.run(None, {in_name: arr})[0]

np.savez(outputs_npz, **out_dict)
print(json.dumps({"ok": True, "count": len(out_dict), "ort_version": ort.__version__}))
"""


def _read_dict_raw_lines(dict_path: Path) -> List[str]:
    """Read dictionary lines splitting strictly on LF and stripping one trailing CR."""
    raw = dict_path.read_bytes()
    if raw.endswith(b"\n"):
        raw = raw[:-1]
    if not raw:
        return []
    return [
        chunk[:-1].decode("utf-8") if chunk.endswith(b"\r") else chunk.decode("utf-8")
        for chunk in raw.split(b"\n")
    ]


def load_keys_with_mode(
    dict_path: Path,
    dict_mode: str = "auto",
    output_classes: Optional[int] = None,
) -> Tuple[List[str], str, bool]:
    """Load CTC vocabulary matching the verified dict_mode without off-by-one shifts.

    Returns:
        Tuple of (keys_list, resolved_mode, crnn_cpp_compatible).
    """
    lines = _read_dict_raw_lines(dict_path)
    mode = (dict_mode or "auto").strip().lower()

    if mode in ("auto", ""):
        if output_classes is not None:
            if output_classes == len(lines) + 2:
                mode = "prepend_blank_append_space"
            elif output_classes == len(lines) + 1:
                mode = "prepend_blank_only"
            elif output_classes == len(lines):
                mode = "raw_with_blank"
            else:
                mode = "prepend_blank_append_space"
        else:
            mode = "prepend_blank_append_space"

    if mode in ("prepend_blank_append_space", "crnn_default", "paddle_default"):
        keys = ["#"] + lines + [" "]
        resolved = "prepend_blank_append_space"
    elif mode in ("prepend_blank_only", "prepend_blank", "no_append_space"):
        keys = ["#"] + lines
        resolved = "prepend_blank_only"
    elif mode in ("raw_with_blank", "raw", "exact", "as_is"):
        keys = list(lines)
        resolved = "raw_with_blank"
    else:
        raise ValueError(f"Unsupported dict_mode '{dict_mode}' for {dict_path}")

    # CrnnNet.cpp always builds keys = ["#"] + getline(dict) + [" "] and rejects duplicates.
    cpp_keys = ["#"] + lines + [" "]
    has_dup_in_file = len(set(lines)) != len(lines)
    cpp_size_ok = output_classes is None or len(cpp_keys) == output_classes
    crnn_cpp_compatible = (
        resolved == "prepend_blank_append_space" and cpp_size_ok and not has_dup_in_file
    )
    return keys, resolved, crnn_cpp_compatible


def _extract_attr_ints(node: onnx.NodeProto, name: str, default: Sequence[int]) -> List[int]:
    for attr in node.attribute:
        if attr.name == name:
            return list(attr.ints)
    return list(default)


def _extract_attr_int(node: onnx.NodeProto, name: str, default: int) -> int:
    for attr in node.attribute:
        if attr.name == name:
            return int(attr.i)
    return int(default)


def _shape_from_vi(vi: onnx.ValueInfoProto) -> Optional[List[int]]:
    tt = vi.type.tensor_type
    if not tt.HasField("shape"):
        return None
    dims: List[int] = []
    for d in tt.shape.dim:
        if d.HasField("dim_value") and int(d.dim_value) > 0:
            dims.append(int(d.dim_value))
        else:
            return None
    return dims


def inspect_onnx_metadata(
    onnx_path: Path,
    representative_shape: Tuple[int, int, int, int],
) -> Dict[str, Any]:
    """Inspect ONNX opset, I/O shapes, Softmax tail, parameter count, and GFLOPs."""
    model = onnx.load(str(onnx_path))
    graph = model.graph

    opsets = {
        (imp.domain or "ai.onnx"): int(imp.version)
        for imp in model.opset_import
    }

    init_names = {init.name for init in graph.initializer}
    params_initializer = 0
    init_shapes: Dict[str, List[int]] = {}
    for init in graph.initializer:
        dims = [int(d) for d in init.dims]
        init_shapes[init.name] = dims
        elem_cnt = int(math.prod(dims)) if dims else 1
        params_initializer += elem_cnt

    # Paddle2ONNX exports many models with weights stored inside Constant nodes.
    weight_dtypes = {
        onnx.TensorProto.FLOAT,
        onnx.TensorProto.FLOAT16,
        onnx.TensorProto.BFLOAT16,
        onnx.TensorProto.DOUBLE,
        onnx.TensorProto.INT8,
        onnx.TensorProto.UINT8,
    }
    params_constant = 0
    for node in graph.node:
        if node.op_type != "Constant":
            continue
        for attr in node.attribute:
            if attr.name == "value" and attr.HasField("t"):
                t = attr.t
                if t.data_type in weight_dtypes:
                    dims = [int(d) for d in t.dims]
                    params_constant += int(math.prod(dims)) if dims else 1
    param_count = params_initializer + params_constant

    inputs = [vi for vi in graph.input if vi.name not in init_names]
    in0 = inputs[0] if inputs else graph.input[0]
    out0 = graph.output[0]

    def _fmt_vi(vi: onnx.ValueInfoProto) -> Dict[str, Any]:
        tt = vi.type.tensor_type
        shape_repr: List[Any] = []
        if tt.HasField("shape"):
            for d in tt.shape.dim:
                if d.HasField("dim_value") and int(d.dim_value) > 0:
                    shape_repr.append(int(d.dim_value))
                elif d.dim_param:
                    shape_repr.append(str(d.dim_param))
                else:
                    shape_repr.append(-1)
        dtype_name = onnx.TensorProto.DataType.Name(tt.elem_type) if tt.elem_type else "UNKNOWN"
        return {"name": vi.name, "shape": shape_repr, "dtype": dtype_name}

    in_meta = _fmt_vi(in0)
    out_meta = _fmt_vi(out0)

    # Check whether final graph output is produced by Softmax.
    producer_by_out: Dict[str, onnx.NodeProto] = {}
    for node in graph.node:
        for o_name in node.output:
            producer_by_out[o_name] = node
    final_prod = producer_by_out.get(out0.name)
    ends_with_softmax = final_prod is not None and final_prod.op_type == "Softmax"

    # Compute theoretical FLOPs (2 * MACs) on concrete representative_shape.
    gflops_info = estimate_onnx_gflops(model, init_shapes, representative_shape)

    size_bytes = int(onnx_path.stat().st_size)
    return {
        "onnx_path": str(onnx_path.resolve()),
        "size_bytes": size_bytes,
        "size_mib": round(size_bytes / (1024.0 * 1024.0), 4),
        "opsets": opsets,
        "ai_onnx_opset": opsets.get("ai.onnx", 0),
        "input": in_meta,
        "output": out_meta,
        "ends_with_softmax": bool(ends_with_softmax),
        "final_op": final_prod.op_type if final_prod is not None else None,
        "params_initializer": int(params_initializer),
        "params_constant": int(params_constant),
        "param_count": int(param_count),
        "param_millions": round(param_count / 1e6, 4),
        "gflops_input_shape": list(representative_shape),
        "gflops": gflops_info["gflops"],
        "gflops_coverage_ratio": gflops_info["coverage_ratio"],
        "gflops_unknown_compute_nodes": gflops_info["unknown_compute_nodes"],
    }


def estimate_onnx_gflops(
    model: onnx.ModelProto,
    init_shapes: Dict[str, List[int]],
    input_shape: Tuple[int, int, int, int],
) -> Dict[str, Any]:
    """Estimate exact theoretical GFLOPs (2 * MACs) via concrete ONNX shape inference."""
    cloned = copy.deepcopy(model)
    init_names = set(init_shapes.keys())
    in_vi = None
    for vi in cloned.graph.input:
        if vi.name not in init_names:
            in_vi = vi
            break
    if in_vi is None and cloned.graph.input:
        in_vi = cloned.graph.input[0]

    if in_vi is not None:
        shape_proto = in_vi.type.tensor_type.shape
        del shape_proto.dim[:]
        for dim_val in input_shape:
            d = shape_proto.dim.add()
            d.dim_value = int(dim_val)

    # Clear stale symbolic shapes on value_info / outputs before inferring.
    del cloned.graph.value_info[:]
    for o_vi in cloned.graph.output:
        if o_vi.type.tensor_type.HasField("shape"):
            del o_vi.type.tensor_type.shape.dim[:]

    try:
        inferred = shape_inference.infer_shapes(cloned, check_type=False, strict_mode=False)
    except Exception as exc:
        logger.debug("ONNX shape inference failed: %s", exc)
        return {"gflops": None, "coverage_ratio": 0.0, "unknown_compute_nodes": -1}

    shapes: Dict[str, List[int]] = dict(init_shapes)
    if in_vi is not None:
        shapes[in_vi.name] = list(input_shape)
    for vi in list(inferred.graph.value_info) + list(inferred.graph.output):
        shp = _shape_from_vi(vi)
        if shp is not None:
            shapes[vi.name] = shp

    # Also capture Constant node output shapes.
    for node in inferred.graph.node:
        if node.op_type == "Constant" and node.output:
            for attr in node.attribute:
                if attr.name == "value" and attr.HasField("t"):
                    shapes[node.output[0]] = [int(d) for d in attr.t.dims]

    total_flops = 0
    compute_nodes = 0
    resolved_compute_nodes = 0
    unknown_nodes: List[str] = []

    for node in inferred.graph.node:
        op = node.op_type
        if op in ("Conv", "ConvTranspose"):
            compute_nodes += 1
            x_shp = shapes.get(node.input[0]) if len(node.input) > 0 else None
            w_shp = shapes.get(node.input[1]) if len(node.input) > 1 else None
            y_shp = shapes.get(node.output[0]) if len(node.output) > 0 else None
            if x_shp and w_shp and y_shp and len(w_shp) >= 4 and len(y_shp) >= 4:
                groups = max(1, _extract_attr_int(node, "group", 1))
                if op == "Conv":
                    # w_shp: [Cout, Cin/groups, kH, kW], y_shp: [N, Cout, Hout, Wout]
                    macs = int(math.prod(y_shp)) * int(w_shp[1]) * int(w_shp[2]) * int(w_shp[3])
                else:
                    # ConvTranspose w_shp: [Cin, Cout/groups, kH, kW], x_shp: [N, Cin, Hin, Win]
                    macs = int(math.prod(x_shp)) * int(w_shp[1]) * int(w_shp[2]) * int(w_shp[3])
                bias_flops = int(math.prod(y_shp)) if len(node.input) > 2 else 0
                total_flops += 2 * macs + bias_flops
                resolved_compute_nodes += 1
            else:
                unknown_nodes.append(f"{op}:{node.name}")
        elif op == "Gemm":
            compute_nodes += 1
            a_shp = shapes.get(node.input[0]) if len(node.input) > 0 else None
            b_shp = shapes.get(node.input[1]) if len(node.input) > 1 else None
            if a_shp and b_shp and len(a_shp) == 2 and len(b_shp) == 2:
                trans_a = _extract_attr_int(node, "transA", 0)
                trans_b = _extract_attr_int(node, "transB", 0)
                m = a_shp[1] if trans_a else a_shp[0]
                k = a_shp[0] if trans_a else a_shp[1]
                n = b_shp[0] if trans_b else b_shp[1]
                bias_flops = m * n if len(node.input) > 2 else 0
                total_flops += 2 * m * k * n + bias_flops
                resolved_compute_nodes += 1
            else:
                unknown_nodes.append(f"{op}:{node.name}")
        elif op == "MatMul":
            compute_nodes += 1
            a_shp = shapes.get(node.input[0]) if len(node.input) > 0 else None
            b_shp = shapes.get(node.input[1]) if len(node.input) > 1 else None
            y_shp = shapes.get(node.output[0]) if len(node.output) > 0 else None
            if a_shp and b_shp and y_shp and len(a_shp) >= 2 and len(b_shp) >= 2:
                k = int(a_shp[-1])
                total_flops += 2 * int(math.prod(y_shp)) * k
                resolved_compute_nodes += 1
            else:
                unknown_nodes.append(f"{op}:{node.name}")

    # If static ONNX shape inference left compute nodes unresolved (e.g. SVTR Transformer
    # Reshape/MatMul blocks), probe exact intermediate tensor shapes with one ORT forward pass.
    if unknown_nodes:
        unresolved_tensors: Set[str] = set()
        for node in inferred.graph.node:
            if node.op_type in ("Conv", "ConvTranspose", "Gemm", "MatMul"):
                for name in list(node.input[:2]) + list(node.output[:1]):
                    if name and name not in shapes:
                        unresolved_tensors.add(name)
        if unresolved_tensors:
            try:
                probe_model = copy.deepcopy(inferred)
                existing_outs = {vi.name for vi in probe_model.graph.output}
                for t_name in sorted(unresolved_tensors):
                    if t_name not in existing_outs:
                        vi = onnx.helper.make_tensor_value_info(
                            t_name, onnx.TensorProto.FLOAT, None
                        )
                        probe_model.graph.output.append(vi)
                p_opts = ort.SessionOptions()
                p_opts.intra_op_num_threads = 1
                p_opts.inter_op_num_threads = 1
                p_opts.graph_optimization_level = (
                    ort.GraphOptimizationLevel.ORT_DISABLE_ALL
                )
                p_opts.log_severity_level = 3
                p_sess = ort.InferenceSession(
                    probe_model.SerializeToString(),
                    sess_options=p_opts,
                    providers=["CPUExecutionProvider"],
                )
                p_in_name = p_sess.get_inputs()[0].name
                p_out_names = [o.name for o in p_sess.get_outputs()]
                dummy = np.zeros(tuple(int(d) for d in input_shape), dtype=np.float32)
                p_outs = p_sess.run(p_out_names, {p_in_name: dummy})
                for name, val in zip(p_out_names, p_outs):
                    shp = [int(d) for d in np.asarray(val).shape]
                    if shp:
                        shapes[name] = shp

                # Recompute FLOPs with complete shapes.
                total_flops = 0
                compute_nodes = 0
                resolved_compute_nodes = 0
                unknown_nodes = []
                for node in inferred.graph.node:
                    op = node.op_type
                    if op in ("Conv", "ConvTranspose"):
                        compute_nodes += 1
                        x_shp = shapes.get(node.input[0]) if len(node.input) > 0 else None
                        w_shp = shapes.get(node.input[1]) if len(node.input) > 1 else None
                        y_shp = shapes.get(node.output[0]) if len(node.output) > 0 else None
                        if x_shp and w_shp and y_shp and len(w_shp) >= 4 and len(y_shp) >= 4:
                            if op == "Conv":
                                macs = int(math.prod(y_shp)) * int(w_shp[1]) * int(w_shp[2]) * int(w_shp[3])
                            else:
                                macs = int(math.prod(x_shp)) * int(w_shp[1]) * int(w_shp[2]) * int(w_shp[3])
                            bias_flops = int(math.prod(y_shp)) if len(node.input) > 2 else 0
                            total_flops += 2 * macs + bias_flops
                            resolved_compute_nodes += 1
                        else:
                            unknown_nodes.append(f"{op}:{node.name}")
                    elif op == "Gemm":
                        compute_nodes += 1
                        a_shp = shapes.get(node.input[0]) if len(node.input) > 0 else None
                        b_shp = shapes.get(node.input[1]) if len(node.input) > 1 else None
                        if a_shp and b_shp and len(a_shp) == 2 and len(b_shp) == 2:
                            trans_a = _extract_attr_int(node, "transA", 0)
                            trans_b = _extract_attr_int(node, "transB", 0)
                            m = a_shp[1] if trans_a else a_shp[0]
                            k = a_shp[0] if trans_a else a_shp[1]
                            n = b_shp[0] if trans_b else b_shp[1]
                            bias_flops = m * n if len(node.input) > 2 else 0
                            total_flops += 2 * m * k * n + bias_flops
                            resolved_compute_nodes += 1
                        else:
                            unknown_nodes.append(f"{op}:{node.name}")
                    elif op == "MatMul":
                        compute_nodes += 1
                        a_shp = shapes.get(node.input[0]) if len(node.input) > 0 else None
                        b_shp = shapes.get(node.input[1]) if len(node.input) > 1 else None
                        y_shp = shapes.get(node.output[0]) if len(node.output) > 0 else None
                        if a_shp and b_shp and y_shp and len(a_shp) >= 2 and len(b_shp) >= 2:
                            k = int(a_shp[-1])
                            total_flops += 2 * int(math.prod(y_shp)) * k
                            resolved_compute_nodes += 1
                        else:
                            unknown_nodes.append(f"{op}:{node.name}")
            except Exception as exc:
                logger.debug("Runtime shape probe fallback failed: %s", exc)

    coverage = (
        float(resolved_compute_nodes) / float(compute_nodes) if compute_nodes > 0 else 1.0
    )
    gflops = round(total_flops / 1e9, 4) if resolved_compute_nodes > 0 else None
    return {
        "gflops": gflops,
        "coverage_ratio": round(coverage, 4),
        "unknown_compute_nodes": len(unknown_nodes),
    }


def _build_ort122_env(ort122_pydeps: Path) -> Dict[str, str]:
    env = os.environ.copy()
    pydeps_str = str(Path(ort122_pydeps).resolve())
    existing = env.get("PYTHONPATH", "")
    env["PYTHONPATH"] = f"{pydeps_str}{os.pathsep}{existing}" if existing else pydeps_str
    return env


def run_ort122_latency_for_model(
    onnx_path: Path,
    task: str,
    threads_list: Sequence[int],
    warmup: int,
    runs: int,
    affinity_mask: int,
    ort122_python: Path,
    ort122_pydeps: Path,
    arena_modes: Sequence[bool] = (False,),
    sizes_override: Optional[Sequence[Tuple[str, Tuple[int, int, int, int]]]] = None,
) -> Dict[str, Any]:
    """Run CCD-pinned multi-size latency benchmark in an isolated ORT 1.22.1 subprocess."""
    sizes = list(
        sizes_override
        if sizes_override is not None
        else (REC_BENCH_SIZES if task == "ocr_rec" else DET_BENCH_SIZES)
    )
    payload = {
        "onnx_path": str(onnx_path.resolve()),
        "sizes": [[k, list(shp)] for k, shp in sizes],
        "threads": [int(t) for t in threads_list],
        "warmup": int(warmup),
        "runs": int(runs),
        "affinity_mask": int(affinity_mask),
        "arena_modes": [bool(a) for a in arena_modes],
    }
    proc = subprocess.run(
        [str(ort122_python), "-c", _ORT122_LATENCY_WORKER_CODE],
        input=json.dumps(payload),
        env=_build_ort122_env(ort122_pydeps),
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        return {
            "ok": False,
            "error": (proc.stderr or proc.stdout).strip()[-800:],
        }
    lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    if not lines:
        return {"ok": False, "error": "Empty stdout from ORT 1.22.1 latency worker."}
    data = json.loads(lines[-1])
    if task == "ocr_rec" and data.get("ok"):
        data["autofight_composite"] = compute_autofight_composite_latency(
            data["results"].get("arena_off", {})
        )
        if "arena_on" in data["results"]:
            data["autofight_composite_arena_on"] = compute_autofight_composite_latency(
                data["results"]["arena_on"]
            )
    return data


def compute_autofight_composite_latency(
    thread_results: Dict[str, Dict[str, Any]],
) -> Dict[str, Any]:
    """Compute exact Auto-Fight single-frame latency (BossHealth + BattleTime + 3x SkillCost)."""
    composite: Dict[str, Any] = {}
    for t_key, size_map in thread_results.items():
        b_hp = size_map.get("302x48_b1") or {}
        b_tm = size_map.get("152x48_b1") or {}
        b_sc1 = size_map.get("55x48_b1") or {}
        b_sc3 = size_map.get("55x48_b3") or {}
        if not (b_hp.get("ok") and b_tm.get("ok") and b_sc1.get("ok")):
            composite[t_key] = {"ok": False}
            continue
        entry: Dict[str, Any] = {"ok": True}
        for stat in ("p50_ms", "p95_ms", "mean_ms"):
            seq_val = float(b_hp[stat]) + float(b_tm[stat]) + 3.0 * float(b_sc1[stat])
            entry[f"sequential_{stat}"] = round(seq_val, 4)
            entry[f"skillcost_3x_b1_{stat}"] = round(3.0 * float(b_sc1[stat]), 4)
            if b_sc3.get("ok"):
                bat_val = float(b_hp[stat]) + float(b_tm[stat]) + float(b_sc3[stat])
                entry[f"batched_{stat}"] = round(bat_val, 4)
                entry[f"skillcost_b3_{stat}"] = round(float(b_sc3[stat]), 4)
                entry[f"batch3_saving_{stat}"] = round(seq_val - bat_val, 4)
                if float(b_sc3[stat]) > 0.0:
                    entry[f"skillcost_b3_speedup_{stat}"] = round(
                        (3.0 * float(b_sc1[stat])) / float(b_sc3[stat]), 4
                    )
        entry["batch3_supported"] = bool(b_sc3.get("ok"))
        composite[t_key] = entry
    return composite


def probe_slim_ort_models(
    model_catalog: Dict[str, Dict[str, Any]],
    repo_root: Path,
    ort122_python: Path,
    ort122_pydeps: Path,
) -> Dict[str, Any]:
    """Probe raw + ORT 1.22.1 ORT_ENABLE_ALL ops for every model and diff vs required_operators.config."""
    gen_script = repo_root / "deploy" / "conan" / "scripts" / "generate_ort_ops_config.py"
    base_cfg_path = (
        repo_root / "deploy" / "conan" / "recipes" / "baas-onnxruntime" / "required_operators.config"
    )
    base_types, base_ops = parse_ort_ops_config(base_cfg_path.read_text(encoding="utf-8"))

    payload = {
        "generate_script": str(gen_script.resolve()),
        "models": [
            {"model_id": mid, "onnx_path": str(Path(info["onnx_path"]).resolve())}
            for mid, info in model_catalog.items()
        ],
    }
    proc = subprocess.run(
        [str(ort122_python), "-c", _ORT122_SLIM_PROBE_WORKER_CODE],
        input=json.dumps(payload),
        env=_build_ort122_env(ort122_pydeps),
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"Slim ORT 1.22.1 probe failed (rc={proc.returncode}): "
            f"{(proc.stderr or proc.stdout).strip()[-800:]}"
        )
    lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    raw_probe = json.loads(lines[-1])

    per_model: Dict[str, Any] = {}
    for mid, mdata in raw_probe.get("models", {}).items():
        if not mdata.get("ok"):
            per_model[mid] = mdata
            continue
        comb_ops: Dict[str, List[str]] = mdata["combined_ops"]
        comb_dtypes: Set[str] = set(mdata["combined_dtypes"])
        new_dtypes = sorted(comb_dtypes - base_types)
        new_ops_by_key: Dict[str, List[str]] = {}
        new_ops_flat: List[str] = []
        for dom_ver, ops in sorted(comb_ops.items()):
            diff = sorted(set(ops) - base_ops.get(dom_ver, set()))
            if diff:
                new_ops_by_key[dom_ver] = diff
                for op in diff:
                    new_ops_flat.append(f"{dom_ver};{op}")
        per_model[mid] = {
            "ok": True,
            "raw_ops": mdata["raw_ops"],
            "optimized_ops": mdata["optimized_ops"],
            "combined_ops": comb_ops,
            "combined_dtypes": sorted(comb_dtypes),
            "new_ops_by_domain_opset": new_ops_by_key,
            "new_ops_flat": new_ops_flat,
            "new_scalar_types": new_dtypes,
            "num_new_ops": len(new_ops_flat),
            "num_new_scalar_types": len(new_dtypes),
            "requires_slim_ort_rebuild": bool(new_ops_flat or new_dtypes),
        }

    return {
        "ort_version": raw_probe.get("ort_version"),
        "baseline_config": str(base_cfg_path.resolve()),
        "baseline_types": sorted(base_types),
        "baseline_ops": {k: sorted(v) for k, v in sorted(base_ops.items())},
        "per_model": per_model,
    }


def preprocess_rec_image(image_bgr: np.ndarray) -> np.ndarray:
    """Resize BGR crop to H=48 preserving aspect ratio and normalize matching CrnnNet.cpp."""
    src = _ensure_bgr(image_bgr)
    orig_h, orig_w = src.shape[:2]
    scale = np.float32(REC_DST_HEIGHT) / np.float32(orig_h)
    dst_width = max(1, int(np.float32(orig_w) * scale))
    resized = cv2.resize(
        src,
        (dst_width, REC_DST_HEIGHT),
        interpolation=cv2.INTER_LINEAR,
    )
    return _subtract_mean_normalize(resized, REC_MEAN_VALUES, REC_NORM_VALUES)


def _softmax_rows(logits: np.ndarray) -> np.ndarray:
    shifted = logits - np.max(logits, axis=-1, keepdims=True)
    exp = np.exp(shifted)
    return exp / np.maximum(np.sum(exp, axis=-1, keepdims=True), 1e-12)


def decode_ctc_crnn(
    raw_output: np.ndarray,
    keys: Sequence[str],
    char_to_index: Dict[str, int],
    candidates: Optional[str] = None,
    min_char_score: Optional[float] = None,
    apply_softmax: bool = False,
) -> Tuple[str, List[float], float, float]:
    """Greedy CTC decode matching BAAS_Cpp CrnnNet::scoreToTextLine.

    Supports both unconstrained decoding and exact C++ `enabledIndexes` filtering
    (`CrnnNet.cpp:140-182` and `getTextIndexes:299-312`).
    """
    arr = np.asarray(raw_output, dtype=np.float32)
    if arr.ndim == 3:
        logits = arr[0]
    elif arr.ndim == 2:
        logits = arr
    else:
        raise ValueError(f"Unexpected Rec output shape: {arr.shape}")

    if apply_softmax:
        logits = _softmax_rows(logits)

    h, w = logits.shape
    key_size = len(keys)

    if candidates is not None:
        enabled: List[int] = [0]
        seen: Set[str] = set()
        for ch in candidates:
            if ch in seen:
                continue
            seen.add(ch)
            idx = char_to_index.get(ch)
            if idx is not None and idx < w:
                enabled.append(idx)
        if not enabled:
            return "", [], 0.0, 0.0
        sub = logits[:, enabled]
        sw = sub.shape[1]
        chars: List[str] = []
        scores: List[float] = []
        last_index = 0
        for i in range(h):
            # Exact CrnnNet.cpp:168-170 boundary clamp on the final timestep.
            row = sub[i, : sw - 1] if (i == h - 1 and sw > 1) else sub[i]
            max_index = int(np.argmax(row))
            max_value = float(row[max_index])
            if (
                max_index > 0
                and max_index < sw
                and enabled[max_index] < key_size
                and not (i > 0 and max_index == last_index)
            ):
                if min_char_score is None or max_value >= min_char_score:
                    chars.append(keys[enabled[max_index]])
                    scores.append(max_value)
            last_index = max_index
    else:
        chars = []
        scores = []
        last_index = 0
        for i in range(h):
            row = logits[i, : w - 1] if (i == h - 1 and w > 1) else logits[i]
            max_index = int(np.argmax(row))
            max_value = float(row[max_index])
            if (
                max_index > 0
                and max_index < key_size
                and not (i > 0 and max_index == last_index)
            ):
                if min_char_score is None or max_value >= min_char_score:
                    chars.append(keys[max_index])
                    scores.append(max_value)
            last_index = max_index

    min_score = float(min(scores)) if scores else 0.0
    mean_score = float(np.mean(scores)) if scores else 0.0
    return "".join(chars), scores, min_score, mean_score


class ModelInferenceRunner:
    """Runs ONNX inference in-process on local ORT, falling back to ORT 1.22.1 subprocess if needed."""

    def __init__(
        self,
        onnx_path: Path,
        intra_threads: int,
        ort122_python: Path,
        ort122_pydeps: Path,
    ) -> None:
        self.onnx_path = Path(onnx_path).resolve()
        self.intra_threads = max(1, int(intra_threads))
        self.ort122_python = ort122_python
        self.ort122_pydeps = ort122_pydeps
        self._session: Optional[ort.InferenceSession] = None
        self._input_name: str = ""
        self._use_subprocess = False

        try:
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = self.intra_threads
            opts.inter_op_num_threads = 1
            opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
            opts.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
            opts.enable_cpu_mem_arena = False
            opts.log_severity_level = 3
            self._session = ort.InferenceSession(
                str(self.onnx_path),
                sess_options=opts,
                providers=["CPUExecutionProvider"],
            )
            self._input_name = self._session.get_inputs()[0].name
        except Exception as exc:
            logger.warning(
                "Local ORT %s failed to load %s (%s); using ORT 1.22.1 subprocess fallback.",
                ort.__version__,
                self.onnx_path.name,
                str(exc)[:160],
            )
            self._use_subprocess = True

    def run_many(self, tensors: Sequence[np.ndarray]) -> List[np.ndarray]:
        """Run inference over a sequence of preprocessed NCHW float32 tensors."""
        if not tensors:
            return []
        if not self._use_subprocess and self._session is not None:
            return [
                self._session.run(None, {self._input_name: t})[0]
                for t in tensors
            ]
        with tempfile.TemporaryDirectory(prefix="baas_ort122_infer_") as tmp_dir:
            tmp_root = Path(tmp_dir)
            in_npz = tmp_root / "inputs.npz"
            out_npz = tmp_root / "outputs.npz"
            keys = [f"k_{i:05d}" for i in range(len(tensors))]
            np.savez(in_npz, **{k: t for k, t in zip(keys, tensors)})
            proc = subprocess.run(
                [
                    str(self.ort122_python),
                    "-c",
                    _ORT122_BATCH_INFER_WORKER_CODE,
                    str(self.onnx_path),
                    str(in_npz),
                    str(out_npz),
                    str(self.intra_threads),
                ],
                env=_build_ort122_env(self.ort122_pydeps),
                capture_output=True,
                text=True,
            )
            if proc.returncode != 0 or not out_npz.is_file():
                raise RuntimeError(
                    f"ORT 1.22.1 batch inference failed for {self.onnx_path.name}: "
                    f"{(proc.stderr or proc.stdout).strip()[-500:]}"
                )
            loaded = np.load(out_npz)
            return [np.asarray(loaded[k]) for k in keys]


def _battle_crop_category(image_path: str) -> str:
    stem = Path(image_path).stem
    parts = stem.split("_")
    return "_".join(parts[-2:]) if len(parts) >= 2 else "unknown"


def evaluate_rec_on_language(
    runner: ModelInferenceRunner,
    keys: Sequence[str],
    char_to_index: Dict[str, int],
    items: Sequence[Dict[str, Any]],
    apply_softmax: bool = False,
) -> Dict[str, Any]:
    """Evaluate one Rec model on a language's human-GT public eval split."""
    tensors: List[np.ndarray] = []
    gt_texts: List[str] = []
    meta: List[Tuple[str, str]] = []
    key_set = set(keys[1:])  # exclude blank '#'

    oov_samples = 0
    oov_chars = 0
    total_gt_chars = 0

    for item in items:
        img = load_image_bgr(item["image_path"])
        tensors.append(preprocess_rec_image(img))
        gt = str(item.get("text", ""))
        gt_texts.append(gt)
        meta.append((str(item["id"]), str(item["image_path"])))
        total_gt_chars += len(gt)
        missing = sum(1 for ch in gt if ch not in key_set)
        if missing > 0:
            oov_samples += 1
            oov_chars += missing

    raw_outputs = runner.run_many(tensors)

    pred_texts: List[str] = []
    min_scores: List[float] = []
    mean_scores: List[float] = []
    for raw_out in raw_outputs:
        text, _, min_sc, mean_sc = decode_ctc_crnn(
            raw_out,
            keys=keys,
            char_to_index=char_to_index,
            candidates=None,
            apply_softmax=apply_softmax,
        )
        pred_texts.append(text)
        min_scores.append(min_sc)
        mean_scores.append(mean_sc)

    metrics, per_sample_errors = compute_rec_metrics(gt_texts=gt_texts, pred_texts=pred_texts)
    metrics["oov_gt_samples"] = int(oov_samples)
    metrics["oov_gt_chars"] = int(oov_chars)
    metrics["oov_gt_char_rate"] = round(
        float(oov_chars) / float(max(1, total_gt_chars)), 6
    )

    # Extract top-5 concrete Bad-Cases ordered by severity.
    bad_cases: List[Dict[str, Any]] = []
    for idx, (item_id, img_path) in enumerate(meta):
        edit_dist, ned = per_sample_errors[idx]
        if edit_dist <= 0:
            continue
        severity = ned + 0.01 * edit_dist
        bad_cases.append(
            {
                "_severity": severity,
                "image_id": item_id,
                "image_path": img_path,
                "gt": gt_texts[idx],
                "pred": pred_texts[idx],
                "min_score": round(min_scores[idx], 4),
                "mean_score": round(mean_scores[idx], 4),
                "edit_dist": int(edit_dist),
                "ned": round(float(ned), 4),
            }
        )
    bad_cases.sort(key=lambda d: (-d["_severity"], d["image_id"]))
    top5_bad_cases = [
        {k: v for k, v in d.items() if k != "_severity"}
        for d in bad_cases[:5]
    ]

    return {
        "metrics": metrics,
        "num_errors": len(bad_cases),
        "top5_bad_cases": top5_bad_cases,
    }


def evaluate_rec_on_battle_digits(
    runner: ModelInferenceRunner,
    keys: Sequence[str],
    char_to_index: Dict[str, int],
    items: Sequence[Dict[str, Any]],
    apply_softmax: bool = False,
) -> Dict[str, Any]:
    """Run one Rec model on all 200 BAAS battle_digits crops across 3 decoding modes.

    Modes:
      - `cpp_production`: exact per-category C++ candidates + SkillCost charScores>=0.3
      - `candidates_mask`: unified candidates='0123456789:./'
      - `unconstrained`: raw argmax decoding without candidates mask
    """
    tensors: List[np.ndarray] = []
    item_meta: List[Dict[str, str]] = []
    for item in items:
        img = load_image_bgr(item["image_path"])
        tensors.append(preprocess_rec_image(img))
        item_meta.append(
            {
                "image_id": str(item["id"]),
                "image_path": str(item["image_path"]),
                "category": _battle_crop_category(str(item["image_path"])),
            }
        )

    raw_outputs = runner.run_many(tensors)

    preds_cpp: Dict[str, Dict[str, Any]] = {}
    preds_mask: Dict[str, Dict[str, Any]] = {}
    preds_raw: Dict[str, Dict[str, Any]] = {}

    for meta, raw_out in zip(item_meta, raw_outputs):
        iid = meta["image_id"]
        cat = meta["category"]
        cat_cands = BATTLE_CATEGORY_CANDIDATES.get(cat, GENERIC_BATTLE_CANDIDATES)
        min_sc_thr = SKILL_COST_SCORE_THRESH if cat.startswith("slot") else None

        t_cpp, _, min_cpp, mean_cpp = decode_ctc_crnn(
            raw_out,
            keys=keys,
            char_to_index=char_to_index,
            candidates=cat_cands,
            min_char_score=min_sc_thr,
            apply_softmax=apply_softmax,
        )
        t_mask, _, min_mask, mean_mask = decode_ctc_crnn(
            raw_out,
            keys=keys,
            char_to_index=char_to_index,
            candidates=GENERIC_BATTLE_CANDIDATES,
            apply_softmax=apply_softmax,
        )
        t_raw, _, min_raw, mean_raw = decode_ctc_crnn(
            raw_out,
            keys=keys,
            char_to_index=char_to_index,
            candidates=None,
            apply_softmax=apply_softmax,
        )

        preds_cpp[iid] = {
            "category": cat,
            "image_path": meta["image_path"],
            "pred": t_cpp,
            "min_score": round(min_cpp, 4),
            "mean_score": round(mean_cpp, 4),
        }
        preds_mask[iid] = {
            "category": cat,
            "image_path": meta["image_path"],
            "pred": t_mask,
            "min_score": round(min_mask, 4),
            "mean_score": round(mean_mask, 4),
        }
        preds_raw[iid] = {
            "category": cat,
            "image_path": meta["image_path"],
            "pred": t_raw,
            "min_score": round(min_raw, 4),
            "mean_score": round(mean_raw, 4),
        }

    return {
        "num_samples": len(item_meta),
        "cpp_production": preds_cpp,
        "candidates_mask": preds_mask,
        "unconstrained": preds_raw,
    }


def score_battle_digits_predictions(
    preds_by_id: Dict[str, Dict[str, Any]],
    gt_by_id: Dict[str, str],
    allowed_ids: Optional[Set[str]] = None,
) -> Dict[str, Any]:
    """Compute exact-match, 1-CER, per-category accuracy, and full error list."""
    ids = [iid for iid in sorted(gt_by_id.keys()) if allowed_ids is None or iid in allowed_ids]
    gt_texts: List[str] = []
    pred_texts: List[str] = []
    by_cat_total: Dict[str, int] = collections.defaultdict(int)
    by_cat_exact: Dict[str, int] = collections.defaultdict(int)
    errors: List[Dict[str, Any]] = []

    for iid in ids:
        gt = str(gt_by_id[iid])
        rec = preds_by_id.get(iid) or {}
        pred = str(rec.get("pred", ""))
        cat = str(rec.get("category", "unknown"))
        gt_texts.append(gt)
        pred_texts.append(pred)
        by_cat_total[cat] += 1
        if pred == gt:
            by_cat_exact[cat] += 1
        else:
            edit_dist, _, _, _ = levenshtein_alignment(gt, pred)
            errors.append(
                {
                    "image_id": iid,
                    "category": cat,
                    "image_path": rec.get("image_path", ""),
                    "gt": gt,
                    "pred": pred,
                    "min_score": rec.get("min_score", 0.0),
                    "mean_score": rec.get("mean_score", 0.0),
                    "edit_dist": int(edit_dist),
                }
            )

    metrics, _ = compute_rec_metrics(gt_texts=gt_texts, pred_texts=pred_texts)
    per_category = {
        cat: {
            "exact_hits": int(by_cat_exact[cat]),
            "total": int(by_cat_total[cat]),
            "exact_match": round(
                float(by_cat_exact[cat]) / float(max(1, by_cat_total[cat])), 6
            ),
        }
        for cat in sorted(by_cat_total.keys())
    }
    return {
        "exact_match": round(float(metrics["exact_match"]), 6),
        "one_minus_cer": round(float(metrics["one_minus_cer"]), 6),
        "num_samples": len(ids),
        "exact_hits": len(ids) - len(errors),
        "num_errors": len(errors),
        "per_category": per_category,
        "errors": errors,
    }


def _load_negatives_manifest(manifest_path: Path) -> List[Dict[str, Any]]:
    """Load negatives_manifest.json supporting flexible list/dict layouts."""
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    if isinstance(data, list):
        items = data
    elif isinstance(data, dict):
        for key in ("samples", "items", "negatives", "images"):
            if isinstance(data.get(key), list):
                items = data[key]
                break
        else:
            raise ValueError(f"Unrecognized negatives_manifest.json structure: {list(data.keys())}")
    else:
        raise ValueError("Invalid negatives_manifest.json root type.")

    normalized: List[Dict[str, Any]] = []
    base_dir = manifest_path.parent
    for idx, entry in enumerate(items):
        if isinstance(entry, str):
            p = Path(entry)
            if not p.is_absolute():
                p = base_dir / p
            normalized.append(
                {"id": f"neg_{idx:04d}", "image_path": str(p), "category": "unknown"}
            )
            continue
        raw_p = entry.get("image_path") or entry.get("path") or entry.get("file")
        if not raw_p:
            continue
        p = Path(str(raw_p))
        if not p.is_absolute():
            p = base_dir / p
        normalized.append(
            {
                "id": str(entry.get("id", f"neg_{idx:04d}")),
                "image_path": str(p),
                "category": str(entry.get("category") or entry.get("subset") or "unknown"),
            }
        )
    return normalized


def evaluate_rec_on_negatives(
    runner: ModelInferenceRunner,
    keys: Sequence[str],
    char_to_index: Dict[str, int],
    neg_items: Sequence[Dict[str, Any]],
    apply_softmax: bool = False,
) -> Dict[str, Any]:
    """Evaluate Auto-Fight empty-slot / distractor false-positive rate (SkillCostUpdater rule)."""
    tensors: List[np.ndarray] = []
    valid_items: List[Dict[str, Any]] = []
    for item in neg_items:
        p = Path(item["image_path"])
        if not p.is_file():
            continue
        tensors.append(preprocess_rec_image(load_image_bgr(p)))
        valid_items.append(item)

    raw_outputs = runner.run_many(tensors)
    n_total = len(valid_items)
    if n_total == 0:
        return {"num_samples": 0, "fp_rate_at_0_3": 0.0, "threshold_sweep": {}}

    # Decode with SkillCostUpdater candidates='0123456789' and inspect charScores across thresholds.
    decoded_rows: List[Dict[str, Any]] = []
    for item, raw_out in zip(valid_items, raw_outputs):
        text, scores, min_sc, mean_sc = decode_ctc_crnn(
            raw_out,
            keys=keys,
            char_to_index=char_to_index,
            candidates="0123456789",
            min_char_score=None,
            apply_softmax=apply_softmax,
        )
        max_sc = float(max(scores)) if scores else 0.0
        kept_03 = "".join(ch for ch, sc in zip(text, scores) if sc >= SKILL_COST_SCORE_THRESH)
        kept_03_scores = [sc for sc in scores if sc >= SKILL_COST_SCORE_THRESH]
        decoded_rows.append(
            {
                "image_id": item["id"],
                "category": item["category"],
                "image_path": item["image_path"],
                "raw_digits": text,
                "raw_max_score": round(max_sc, 4),
                "pred_at_0_3": kept_03,
                "max_score_at_0_3": round(max(kept_03_scores) if kept_03_scores else 0.0, 4),
                "scores": scores,
            }
        )

    sweep: Dict[str, Dict[str, Any]] = {}
    for thr in NEGATIVE_SCORE_THRESHOLDS:
        fp_cnt = sum(
            1 for r in decoded_rows if any(sc >= thr for sc in r["scores"])
        )
        sweep[f"{thr:.2f}"] = {
            "fp_count": int(fp_cnt),
            "fp_rate": round(float(fp_cnt) / float(n_total), 6),
        }

    # Per-category FP rate at SkillCostUpdater production threshold 0.3.
    by_cat_total: Dict[str, int] = collections.defaultdict(int)
    by_cat_fp: Dict[str, int] = collections.defaultdict(int)
    fps_at_03: List[Dict[str, Any]] = []
    for r in decoded_rows:
        cat = r["category"]
        by_cat_total[cat] += 1
        if r["pred_at_0_3"]:
            by_cat_fp[cat] += 1
            fps_at_03.append(
                {
                    "image_id": r["image_id"],
                    "category": cat,
                    "pred": r["pred_at_0_3"],
                    "max_score": r["max_score_at_0_3"],
                }
            )
    fps_at_03.sort(key=lambda d: (-d["max_score"], d["image_id"]))

    per_category = {
        cat: {
            "fp_count": int(by_cat_fp[cat]),
            "total": int(by_cat_total[cat]),
            "fp_rate": round(float(by_cat_fp[cat]) / float(max(1, by_cat_total[cat])), 6),
        }
        for cat in sorted(by_cat_total.keys())
    }

    fp_count_03 = len(fps_at_03)
    return {
        "num_samples": n_total,
        "fp_count_at_0_3": fp_count_03,
        "fp_rate_at_0_3": round(float(fp_count_03) / float(n_total), 6),
        "mean_raw_max_score": round(
            float(np.mean([r["raw_max_score"] for r in decoded_rows])), 4
        ),
        "threshold_sweep": sweep,
        "per_category_at_0_3": per_category,
        "top5_false_positives": fps_at_03[:5],
    }


def evaluate_det_on_dataset(
    runner: ModelInferenceRunner,
    items: Sequence[Dict[str, Any]],
) -> Dict[str, Any]:
    """Evaluate one Det model on a human-GT polygon dataset matching DbNet.cpp."""
    dummy_spec = ModelSpec(model_id="det", task="ocr_det", onnx_path=runner.onnx_path)
    det_eval = OcrDetEvaluator(dummy_spec)

    tensors: List[np.ndarray] = []
    scales: List[Dict[str, Any]] = []
    gt_polys_all: List[Any] = []
    meta: List[Tuple[str, str]] = []

    for item in items:
        img = load_image_bgr(item["image_path"])
        tensor, scale = det_eval._preprocess_with_meta(img)
        tensors.append(tensor)
        scales.append(scale)
        gt_polys_all.append(item.get("polygons", []))
        meta.append((str(item["id"]), str(item["image_path"])))

    raw_outputs = runner.run_many(tensors)
    pred_boxes_all = [
        det_eval.postprocess(raw_out, scale)
        for raw_out, scale in zip(raw_outputs, scales)
    ]

    metrics, per_image_stats = compute_det_metrics(
        gt_polygons_per_image=gt_polys_all,
        pred_boxes_per_image=pred_boxes_all,
        iou_threshold=0.5,
    )

    bad_cases: List[Dict[str, Any]] = []
    for idx, (item_id, img_path) in enumerate(meta):
        hmean_i, tp_i, fp_i, fn_i = per_image_stats[idx]
        if hmean_i < 0.999999:
            bad_cases.append(
                {
                    "image_id": item_id,
                    "image_path": img_path,
                    "hmean": round(float(hmean_i), 4),
                    "tp": int(tp_i),
                    "fp": int(fp_i),
                    "fn": int(fn_i),
                    "gt_count": len(gt_polys_all[idx]),
                    "pred_count": len(pred_boxes_all[idx]),
                }
            )
    bad_cases.sort(key=lambda d: (d["hmean"], -(d["fp"] + d["fn"]), d["image_id"]))

    return {
        "metrics": metrics,
        "top5_bad_cases": bad_cases[:5],
    }


def build_baseline_catalog(resources_root: Path) -> Dict[str, Dict[str, Any]]:
    """Build catalog of local baseline OCR models (without cls) from baas-resources."""
    ocr_dir = Path(resources_root) / "ocr_models"
    entries: Dict[str, Dict[str, Any]] = {
        "baseline_det_v4": {
            "model_id": "baseline_det_v4",
            "task": "ocr_det",
            "family": "baseline",
            "onnx_path": str((ocr_dir / "ch_PP-OCRv4_det_infer.onnx").resolve()),
            "dict_path": None,
            "dict_mode": None,
            "languages": ["zh-cn"],
            "eval_battle_digits": False,
        },
        "baseline_det_v3": {
            "model_id": "baseline_det_v3",
            "task": "ocr_det",
            "family": "baseline",
            "onnx_path": str((ocr_dir / "ch_PP-OCRv3_det_infer.onnx").resolve()),
            "dict_path": None,
            "dict_mode": None,
            "languages": ["zh-tw", "en-us", "ja-jp", "ko-kr"],
            "eval_battle_digits": False,
        },
        "baseline_rec_zh_cn": {
            "model_id": "baseline_rec_zh_cn",
            "task": "ocr_rec",
            "family": "baseline",
            "onnx_path": str((ocr_dir / "rec_ch_PP-OCRv4_infer.onnx").resolve()),
            "dict_path": str((ocr_dir / "dict_chinese.txt").resolve()),
            "dict_mode": "prepend_blank_append_space",
            "languages": ["zh-cn"],
            "eval_battle_digits": False,
        },
        "baseline_rec_zh_tw": {
            "model_id": "baseline_rec_zh_tw",
            "task": "ocr_rec",
            "family": "baseline",
            "onnx_path": str((ocr_dir / "rec_chinese_cht_PP-OCRv3_infer.onnx").resolve()),
            "dict_path": str((ocr_dir / "dict_chinese_cht.txt").resolve()),
            "dict_mode": "prepend_blank_append_space",
            "languages": ["zh-tw"],
            "eval_battle_digits": False,
        },
        "baseline_rec_en_us": {
            "model_id": "baseline_rec_en_us",
            "task": "ocr_rec",
            "family": "baseline",
            "onnx_path": str((ocr_dir / "rec_en_PP-OCRv3_infer.onnx").resolve()),
            "dict_path": str((ocr_dir / "dict_en.txt").resolve()),
            "dict_mode": "prepend_blank_append_space",
            "languages": ["en-us"],
            "eval_battle_digits": True,
        },
        "baseline_rec_ja_jp": {
            "model_id": "baseline_rec_ja_jp",
            "task": "ocr_rec",
            "family": "baseline",
            "onnx_path": str((ocr_dir / "rec_japan_PP-OCRv3_infer.onnx").resolve()),
            "dict_path": str((ocr_dir / "dict_japan.txt").resolve()),
            "dict_mode": "prepend_blank_append_space",
            "languages": ["ja-jp"],
            "eval_battle_digits": False,
        },
        "baseline_rec_ko_kr": {
            "model_id": "baseline_rec_ko_kr",
            "task": "ocr_rec",
            "family": "baseline",
            "onnx_path": str((ocr_dir / "rec_korean_PP-OCRv3_infer.onnx").resolve()),
            "dict_path": str((ocr_dir / "dict_korean.txt").resolve()),
            "dict_mode": "prepend_blank_append_space",
            "languages": ["ko-kr"],
            "eval_battle_digits": False,
        },
    }
    return entries


# Default language coverage & Auto-Fight eligibility for external candidate IDs.
CANDIDATE_DEFAULTS: Dict[str, Dict[str, Any]] = {
    "v5_mobile_det": {"task": "ocr_det", "languages": list(FIVE_SERVERS), "eval_battle_digits": False},
    "v5_mobile_rec": {
        "task": "ocr_rec",
        "languages": ["zh-cn", "zh-tw", "en-us", "ja-jp"],
        "eval_battle_digits": True,
    },
    "v6_tiny_det": {"task": "ocr_det", "languages": list(FIVE_SERVERS), "eval_battle_digits": False},
    "v6_tiny_rec": {
        "task": "ocr_rec",
        "languages": ["zh-cn", "zh-tw", "en-us"],
        "eval_battle_digits": True,
    },
    "v6_small_det": {"task": "ocr_det", "languages": list(FIVE_SERVERS), "eval_battle_digits": False},
    "v6_small_rec": {
        "task": "ocr_rec",
        "languages": ["zh-cn", "zh-tw", "en-us", "ja-jp"],
        "eval_battle_digits": True,
    },
    "en_v5_rec": {"task": "ocr_rec", "languages": ["en-us"], "eval_battle_digits": True},
    "ko_v5_rec": {"task": "ocr_rec", "languages": ["ko-kr"], "eval_battle_digits": False},
    "en_v4_rec": {"task": "ocr_rec", "languages": ["en-us"], "eval_battle_digits": True},
    "v6_tiny_rec_digits": {"task": "ocr_rec", "languages": [], "eval_battle_digits": True},
    "v6_small_rec_digits": {"task": "ocr_rec", "languages": [], "eval_battle_digits": True},
    "en_v5_rec_digits": {"task": "ocr_rec", "languages": [], "eval_battle_digits": True},
}

# Canonical ID aliases in case models_manifest.json uses slightly different naming.
MODEL_ID_ALIASES: Dict[str, str] = {
    "ocr-det-v4": "baseline_det_v4",
    "ocr-det-v3": "baseline_det_v3",
    "ocr-rec-zh-cn": "baseline_rec_zh_cn",
    "ocr-rec-zh-tw": "baseline_rec_zh_tw",
    "ocr-rec-en-us": "baseline_rec_en_us",
    "ocr-rec-ja-jp": "baseline_rec_ja_jp",
    "ocr-rec-ko-kr": "baseline_rec_ko_kr",
    "baseline_zh_cn_det": "baseline_det_v4",
    "baseline_v4_det": "baseline_det_v4",
    "baseline_v3_det": "baseline_det_v3",
    "baseline_zh_cn_rec": "baseline_rec_zh_cn",
    "baseline_zh_tw_rec": "baseline_rec_zh_tw",
    "baseline_en_us_rec": "baseline_rec_en_us",
    "baseline_ja_jp_rec": "baseline_rec_ja_jp",
    "baseline_ko_kr_rec": "baseline_rec_ko_kr",
}


def load_model_catalog(
    models_manifest_path: Optional[Path],
    resources_root: Path,
    dry_run_baseline: bool = False,
) -> Dict[str, Dict[str, Any]]:
    """Build unified model catalog combining baseline local models and models_manifest.json."""
    catalog = build_baseline_catalog(resources_root)
    if dry_run_baseline or models_manifest_path is None or not models_manifest_path.is_file():
        return catalog

    raw = json.loads(models_manifest_path.read_text(encoding="utf-8"))
    raw_models = raw.get("models", raw) if isinstance(raw, dict) else raw

    items_iter: List[Tuple[str, Dict[str, Any]]] = []
    if isinstance(raw_models, dict):
        for k, v in raw_models.items():
            if isinstance(v, dict) and ("onnx_path" in v or "model_path" in v or "path" in v):
                items_iter.append((str(k), v))
    elif isinstance(raw_models, list):
        for entry in raw_models:
            if isinstance(entry, dict):
                mid = str(entry.get("model_id") or entry.get("id") or entry.get("name") or "")
                if mid:
                    items_iter.append((mid, entry))

    for raw_id, entry in items_iter:
        mid = MODEL_ID_ALIASES.get(raw_id, raw_id)
        onnx_str = entry.get("onnx_path") or entry.get("model_path") or entry.get("path")
        if not onnx_str:
            continue
        onnx_path = Path(str(onnx_str))
        if not onnx_path.is_file():
            logger.warning("Skipping missing model %s: %s", mid, onnx_path)
            continue

        # Skip cls if manifest included it.
        raw_task = str(entry.get("task") or entry.get("type") or "").lower()
        if "cls" in mid or raw_task in ("cls", "ocr_cls"):
            continue

        defaults = CANDIDATE_DEFAULTS.get(mid, {})
        if mid in catalog:
            # Update baseline entry with manifest-verified dict_mode if provided.
            if entry.get("dict_mode"):
                catalog[mid]["dict_mode"] = str(entry["dict_mode"])
            if entry.get("normalized_dict_path") or entry.get("dict_path"):
                dp = entry.get("normalized_dict_path") or entry.get("dict_path")
                if dp and Path(str(dp)).is_file():
                    catalog[mid]["dict_path"] = str(Path(str(dp)).resolve())
            continue

        if raw_task in ("det", "ocr_det"):
            task = "ocr_det"
        elif raw_task in ("rec", "ocr_rec"):
            task = "ocr_rec"
        else:
            task = defaults.get("task") or ("ocr_det" if "_det" in mid else "ocr_rec")

        dict_path_raw = (
            entry.get("normalized_dict_path")
            or entry.get("dict_path")
            or entry.get("keys_path")
        )
        dict_path = str(Path(str(dict_path_raw)).resolve()) if dict_path_raw else None
        dict_mode = entry.get("dict_mode") or ("auto" if task == "ocr_rec" else None)

        langs = defaults.get("languages")
        if langs is None:
            manifest_langs = entry.get("languages") or entry.get("eval_languages") or []
            langs = [str(x) for x in manifest_langs if str(x) in FIVE_SERVERS]

        eval_bd = bool(
            defaults.get(
                "eval_battle_digits",
                entry.get("eval_battle_digits", task == "ocr_rec" and ("en-us" in langs or "digits" in mid)),
            )
        )
        catalog[mid] = {
            "model_id": mid,
            "task": task,
            "family": str(entry.get("family") or ("ctc_pruned" if mid.endswith("_digits") else "candidate")),
            "onnx_path": str(onnx_path.resolve()),
            "dict_path": dict_path,
            "dict_mode": dict_mode,
            "languages": list(langs),
            "eval_battle_digits": eval_bd,
        }
    return catalog


def define_deployment_schemes() -> List[Dict[str, Any]]:
    """Define complete 5-server + Auto-Fight OCR deployment schemes to aggregate & rank."""
    return [
        {
            "scheme_id": "scheme_0_baseline",
            "label": "Scheme 0 (Baseline v3/v4 no-cls)",
            "description": "Current BAAS v3/v4 without cls (7 ONNX models)",
            "det_by_server": {
                "zh-cn": "baseline_det_v4",
                "zh-tw": "baseline_det_v3",
                "en-us": "baseline_det_v3",
                "ja-jp": "baseline_det_v3",
                "ko-kr": "baseline_det_v3",
            },
            "rec_by_server": {
                "zh-cn": "baseline_rec_zh_cn",
                "zh-tw": "baseline_rec_zh_tw",
                "en-us": "baseline_rec_en_us",
                "ja-jp": "baseline_rec_ja_jp",
                "ko-kr": "baseline_rec_ko_kr",
            },
            "autofight_rec": "baseline_rec_en_us",
        },
        {
            "scheme_id": "scheme_A_v6_tiny_det_v6_tiny_digits",
            "label": "Scheme A (v6_tiny_det + v6_small_rec + ko_v5 + v6_tiny_digits)",
            "description": "PP-OCRv6 ultra-fast det/rec + ko_v5 + CTC-pruned v6_tiny_rec_digits only_rec",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_tiny_rec_digits",
        },
        {
            "scheme_id": "scheme_B_v6_tiny_det_v6_tiny_af",
            "label": "Scheme B (v6_tiny_det + v6_small_rec + ko_v5 + v6_tiny_rec)",
            "description": "PP-OCRv6 ultra-fast det/rec + ko_v5 + unpruned v6_tiny_rec only_rec",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_tiny_rec",
        },
        {
            "scheme_id": "scheme_C_v6_tiny_det_en_v5_af",
            "label": "Scheme C (v6_tiny_det + v6_small_rec + ko_v5 + en_v5_rec)",
            "description": "PP-OCRv6 ultra-fast det/rec + ko_v5 + en_v5_rec only_rec",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "en_v5_rec",
        },
        {
            "scheme_id": "scheme_D_v6_tiny_det_unified3",
            "label": "Scheme D (v6_tiny_det + v6_small_rec + ko_v5, 3-model unified)",
            "description": "Minimal 3-model PP-OCRv6 bundle reusing v6_small_rec for Auto-Fight",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_small_rec",
        },
        {
            "scheme_id": "scheme_E_v5_mobile_en_v5_af",
            "label": "Scheme E (v5_mobile_det + v5_mobile_rec + ko_v5 + en_v5_rec)",
            "description": "Mature PP-OCRv5 mobile det/rec + ko_v5 + en_v5_rec only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v5_mobile_rec",
                "zh-tw": "v5_mobile_rec",
                "en-us": "v5_mobile_rec",
                "ja-jp": "v5_mobile_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "en_v5_rec",
        },
        {
            "scheme_id": "scheme_A2_v6_small_det_v6_tiny_digits",
            "label": "Scheme A2 (v6_small_det + v6_small_rec + ko_v5 + v6_tiny_digits)",
            "description": "Higher-accuracy v6_small_det variant of Scheme A",
            "det_by_server": {s: "v6_small_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_tiny_rec_digits",
        },
        {
            "scheme_id": "scheme_B2_v6_small_det_v6_tiny_af",
            "label": "Scheme B2 (v6_small_det + v6_small_rec + ko_v5 + v6_tiny_rec)",
            "description": "Higher-accuracy v6_small_det variant of Scheme B",
            "det_by_server": {s: "v6_small_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_tiny_rec",
        },
        {
            "scheme_id": "scheme_F_v6_tiny_det_en_v5_digits",
            "label": "Scheme F (v6_tiny_det + v6_small_rec + ko_v5 + en_v5_digits)",
            "description": "PP-OCRv6 det/rec + ko_v5 + CTC-pruned en_v5_rec_digits only_rec",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "en_v5_rec_digits",
        },
        {
            "scheme_id": "scheme_G_v6_tiny_det_en_v4_af",
            "label": "Scheme G (v6_tiny_det + v6_small_rec + ko_v5 + en_v4_rec)",
            "description": "PP-OCRv6 det/rec + ko_v5 + en_v4_rec only_rec",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "en_v4_rec",
        },
        {
            "scheme_id": "scheme_H_v5_mobile_v6_tiny_af",
            "label": "Scheme H (v5_mobile_det + v5_mobile_rec + ko_v5 + v6_tiny_rec)",
            "description": "PP-OCRv5 det/rec + ko_v5 + ultra-fast v6_tiny_rec only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v5_mobile_rec",
                "zh-tw": "v5_mobile_rec",
                "en-us": "v5_mobile_rec",
                "ja-jp": "v5_mobile_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_tiny_rec",
        },
        {
            "scheme_id": "scheme_I_v5_mobile_v6_tiny_digits",
            "label": "Scheme I (v5_mobile_det + v5_mobile_rec + ko_v5 + v6_tiny_digits)",
            "description": "PP-OCRv5 det/rec + ko_v5 + CTC-pruned v6_tiny_rec_digits only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v5_mobile_rec",
                "zh-tw": "v5_mobile_rec",
                "en-us": "v5_mobile_rec",
                "ja-jp": "v5_mobile_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_tiny_rec_digits",
        },
        {
            "scheme_id": "scheme_J_v5_det_v6_small_rec_v6_tiny_af",
            "label": "Scheme J (v5_mobile_det + v6_small_rec + ko_v5 + v6_tiny_rec)",
            "description": "Hybrid v5_mobile_det (high Hmean) + v6_small_rec + ko_v5 + v6_tiny_rec only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_tiny_rec",
        },
        {
            "scheme_id": "scheme_K_v5_det_v6_small_rec_v6_tiny_digits",
            "label": "Scheme K (v5_mobile_det + v6_small_rec + ko_v5 + v6_tiny_digits)",
            "description": "Hybrid v5_mobile_det + v6_small_rec + ko_v5 + v6_tiny_rec_digits only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_tiny_rec_digits",
        },
        {
            "scheme_id": "scheme_E2_v5_mobile_unified3",
            "label": "Scheme E2 (v5_mobile_det + v5_mobile_rec + ko_v5, 3-model unified)",
            "description": "Mature 3-model PP-OCRv5 bundle reusing v5_mobile_rec for Auto-Fight",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v5_mobile_rec",
                "zh-tw": "v5_mobile_rec",
                "en-us": "v5_mobile_rec",
                "ja-jp": "v5_mobile_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v5_mobile_rec",
        },
        {
            "scheme_id": "scheme_E3_v5_mobile_en_v4_af",
            "label": "Scheme E3 (v5_mobile_det + v5_mobile_rec + ko_v5 + en_v4_rec)",
            "description": "PP-OCRv5 det/rec + ko_v5 + en_v4_rec only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v5_mobile_rec",
                "zh-tw": "v5_mobile_rec",
                "en-us": "v5_mobile_rec",
                "ja-jp": "v5_mobile_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "en_v4_rec",
        },
        {
            "scheme_id": "scheme_L_v6_tiny_det_v5_mobile_unified3",
            "label": "Scheme L (v6_tiny_det + v5_mobile_rec + ko_v5, 3-model unified)",
            "description": "Ultra-light 3-model hybrid v6_tiny_det + v5_mobile_rec + ko_v5",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v5_mobile_rec",
                "zh-tw": "v5_mobile_rec",
                "en-us": "v5_mobile_rec",
                "ja-jp": "v5_mobile_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v5_mobile_rec",
        },
        {
            "scheme_id": "scheme_M_v6_tiny_det_v6_small_digits_af",
            "label": "Scheme M (v6_tiny_det + v6_small_rec + ko_v5 + v6_small_digits)",
            "description": "PP-OCRv6 det/rec + ko_v5 + CTC-pruned v6_small_rec_digits only_rec",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_small_rec_digits",
        },
        {
            "scheme_id": "scheme_C2_v6_small_det_en_v5_af",
            "label": "Scheme C2 (v6_small_det + v6_small_rec + ko_v5 + en_v5_rec)",
            "description": "Higher-accuracy v6_small_det variant of Scheme C",
            "det_by_server": {s: "v6_small_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "en_v5_rec",
        },
        {
            "scheme_id": "scheme_D2_v6_small_det_unified3",
            "label": "Scheme D2 (v6_small_det + v6_small_rec + ko_v5, 3-model unified)",
            "description": "Higher-accuracy v6_small_det variant of Scheme D",
            "det_by_server": {s: "v6_small_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_small_rec",
        },
        {
            "scheme_id": "scheme_J2_v5_det_v6_small_rec_en_v5_af",
            "label": "Scheme J2 (v5_mobile_det + v6_small_rec + ko_v5 + en_v5_rec)",
            "description": "Hybrid v5_mobile_det + v6_small_rec + ko_v5 + en_v5_rec only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "en_v5_rec",
        },
        {
            "scheme_id": "scheme_J3_v5_det_v6_small_rec_unified3",
            "label": "Scheme J3 (v5_mobile_det + v6_small_rec + ko_v5, 3-model unified)",
            "description": "Hybrid 3-model v5_mobile_det + v6_small_rec + ko_v5",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_small_rec",
        },
        {
            "scheme_id": "scheme_M2_v5_det_v6_small_digits_af",
            "label": "Scheme M2 (v5_mobile_det + v6_small_rec + ko_v5 + v6_small_digits)",
            "description": "Hybrid v5_mobile_det + v6_small_rec + ko_v5 + CTC-pruned v6_small_rec_digits only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_small_rec_digits",
        },
        {
            "scheme_id": "scheme_N_v6_tiny_det_v6_small_rec_en_v3_af",
            "label": "Scheme N (v6_tiny_det + v6_small_rec + ko_v5 + baseline_en_v3)",
            "description": "PP-OCRv6 det/rec + ko_v5 + proven baseline en_v3 only_rec (zero AF risk)",
            "det_by_server": {s: "v6_tiny_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "baseline_rec_en_us",
        },
        {
            "scheme_id": "scheme_N2_v5_det_v6_small_rec_en_v3_af",
            "label": "Scheme N2 (v5_mobile_det + v6_small_rec + ko_v5 + baseline_en_v3)",
            "description": "Hybrid v5_mobile_det + v6_small_rec + ko_v5 + proven baseline en_v3 only_rec",
            "det_by_server": {s: "v5_mobile_det" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "baseline_rec_en_us",
        },
        {
            "scheme_id": "scheme_P_v4_det_v6_small_rec_unified3",
            "label": "Scheme P (baseline_det_v4 + v6_small_rec + ko_v5, 3-model unified)",
            "description": "Zero-Det-regression 3-model hybrid keeping proven det_v4 + v6_small_rec + ko_v5",
            "det_by_server": {s: "baseline_det_v4" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_small_rec",
        },
        {
            "scheme_id": "scheme_P2_v4_det_v6_small_digits_af",
            "label": "Scheme P2 (baseline_det_v4 + v6_small_rec + ko_v5 + v6_small_digits)",
            "description": "Zero-Det-regression hybrid with det_v4 + CTC-pruned v6_small_rec_digits only_rec",
            "det_by_server": {s: "baseline_det_v4" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "v6_small_rec_digits",
        },
        {
            "scheme_id": "scheme_P3_v4_det_v6_small_rec_en_v3_af",
            "label": "Scheme P3 (baseline_det_v4 + v6_small_rec + ko_v5 + baseline_en_v3)",
            "description": "Zero-Det-regression hybrid with det_v4 + proven baseline en_v3 only_rec",
            "det_by_server": {s: "baseline_det_v4" for s in FIVE_SERVERS},
            "rec_by_server": {
                "zh-cn": "v6_small_rec",
                "zh-tw": "v6_small_rec",
                "en-us": "v6_small_rec",
                "ja-jp": "v6_small_rec",
                "ko-kr": "ko_v5_rec",
            },
            "autofight_rec": "baseline_rec_en_us",
        },
    ]


def aggregate_schemes(
    catalog: Dict[str, Dict[str, Any]],
    metadata_map: Dict[str, Any],
    latency_map: Dict[str, Any],
    rec_accuracy_map: Dict[str, Any],
    det_accuracy_map: Dict[str, Any],
    battle_digits_scores: Dict[str, Any],
    negatives_map: Dict[str, Any],
    slim_ort_map: Dict[str, Any],
    primary_bd_key: str,
) -> Dict[str, Any]:
    """Aggregate complete deployment schemes, evaluate hard gates, and rank."""
    raw_schemes = define_deployment_schemes()
    slim_per_model = slim_ort_map.get("per_model", {}) if slim_ort_map else {}
    base_types = set(slim_ort_map.get("baseline_types", [])) if slim_ort_map else set()
    base_ops = {
        k: set(v) for k, v in (slim_ort_map.get("baseline_ops", {}) if slim_ort_map else {}).items()
    }

    evaluated: List[Dict[str, Any]] = []
    baseline_row: Optional[Dict[str, Any]] = None

    for sch in raw_schemes:
        req_models = sorted(
            set(sch["det_by_server"].values())
            | set(sch["rec_by_server"].values())
            | {sch["autofight_rec"]}
        )
        if not all(m in catalog for m in req_models):
            continue

        # Deduplicated bundle size (ONNX-only and ONNX + dicts).
        onnx_bytes = 0
        dict_paths_seen: Set[str] = set()
        dict_bytes = 0
        for mid in req_models:
            onnx_bytes += int(metadata_map[mid]["size_bytes"])
            dp = catalog[mid].get("dict_path")
            if dp and dp not in dict_paths_seen and Path(dp).is_file():
                dict_paths_seen.add(dp)
                dict_bytes += int(Path(dp).stat().st_size)

        onnx_mib = round(onnx_bytes / (1024.0 * 1024.0), 4)
        total_mib = round((onnx_bytes + dict_bytes) / (1024.0 * 1024.0), 4)

        # 5-server Rec accuracy.
        per_server_rec: Dict[str, Any] = {}
        cer_vals: List[float] = []
        em_vals: List[float] = []
        for srv in FIVE_SERVERS:
            rmid = sch["rec_by_server"][srv]
            m_entry = (rec_accuracy_map.get(rmid) or {}).get(srv)
            if m_entry and "metrics" in m_entry:
                m = m_entry["metrics"]
                one_minus_cer = float(m["one_minus_cer"])
                em = float(m["exact_match"])
                cer_vals.append(one_minus_cer)
                em_vals.append(em)
                per_server_rec[srv] = {
                    "model_id": rmid,
                    "one_minus_cer": round(one_minus_cer, 6),
                    "exact_match": round(em, 6),
                }
        macro_1_minus_cer = round(float(np.mean(cer_vals)), 6) if len(cer_vals) == 5 else None
        macro_exact_match = round(float(np.mean(em_vals)), 6) if len(em_vals) == 5 else None

        # Det accuracy (ReCTS for zh-cn det, MLT2019 for other-server det, plus macro average).
        det_cn = sch["det_by_server"]["zh-cn"]
        det_intl = sch["det_by_server"]["en-us"]
        rects_hmean = (
            float(det_accuracy_map[det_cn]["rects"]["metrics"]["hmean"])
            if det_cn in det_accuracy_map and "rects" in det_accuracy_map[det_cn]
            else None
        )
        mlt_hmean = (
            float(det_accuracy_map[det_intl]["mlt2019"]["metrics"]["hmean"])
            if det_intl in det_accuracy_map and "mlt2019" in det_accuracy_map[det_intl]
            else None
        )
        det_macro_hmean = (
            round(0.5 * (rects_hmean + mlt_hmean), 6)
            if rects_hmean is not None and mlt_hmean is not None
            else None
        )

        # Auto-Fight latency, battle_digits accuracy, and negatives FP rate.
        af_id = sch["autofight_rec"]
        af_lat = (latency_map.get(af_id) or {}).get("autofight_composite", {})
        lat_4t = af_lat.get("4T", {})
        lat_1t = af_lat.get("1T", {})

        bd_entry = (battle_digits_scores.get(af_id) or {}).get(primary_bd_key, {})
        bd_exact = bd_entry.get("exact_match")
        bd_1m_cer = bd_entry.get("one_minus_cer")

        neg_entry = negatives_map.get(af_id) or {}
        neg_fp_03 = neg_entry.get("fp_rate_at_0_3")

        # Slim ORT combined delta for all models in this scheme.
        scheme_new_ops: Dict[str, Set[str]] = collections.defaultdict(set)
        scheme_new_types: Set[str] = set()
        for mid in req_models:
            sm = slim_per_model.get(mid) or {}
            if sm.get("ok"):
                for dom_ver, ops in sm.get("new_ops_by_domain_opset", {}).items():
                    scheme_new_ops[dom_ver].update(ops)
                scheme_new_types.update(sm.get("new_scalar_types", []))
        scheme_new_ops_flat = sorted(
            f"{dom_ver};{op}"
            for dom_ver, ops in sorted(scheme_new_ops.items())
            for op in sorted(ops)
        )

        row: Dict[str, Any] = {
            "scheme_id": sch["scheme_id"],
            "label": sch["label"],
            "description": sch["description"],
            "models": req_models,
            "num_onnx_models": len(req_models),
            "det_by_server": sch["det_by_server"],
            "rec_by_server": sch["rec_by_server"],
            "autofight_rec": af_id,
            "onnx_size_bytes": onnx_bytes,
            "onnx_size_mib": onnx_mib,
            "total_with_dicts_bytes": onnx_bytes + dict_bytes,
            "total_with_dicts_mib": total_mib,
            "per_server_rec": per_server_rec,
            "five_server_macro_one_minus_cer": macro_1_minus_cer,
            "five_server_macro_exact_match": macro_exact_match,
            "det_rects_hmean": round(rects_hmean, 6) if rects_hmean is not None else None,
            "det_mlt2019_hmean": round(mlt_hmean, 6) if mlt_hmean is not None else None,
            "det_macro_hmean": det_macro_hmean,
            "autofight_latency_4t_seq_p50_ms": lat_4t.get("sequential_p50_ms"),
            "autofight_latency_4t_batched_p50_ms": lat_4t.get("batched_p50_ms"),
            "autofight_latency_1t_seq_p50_ms": lat_1t.get("sequential_p50_ms"),
            "autofight_latency_1t_batched_p50_ms": lat_1t.get("batched_p50_ms"),
            "autofight_latency_4t_seq_mean_ms": lat_4t.get("sequential_mean_ms"),
            "autofight_latency_1t_seq_mean_ms": lat_1t.get("sequential_mean_ms"),
            "battle_digits_metric_key": primary_bd_key,
            "battle_digits_exact_match": bd_exact,
            "battle_digits_one_minus_cer": bd_1m_cer,
            "negatives_fp_rate_at_0_3": neg_fp_03,
            "slim_ort_new_ops": scheme_new_ops_flat,
            "slim_ort_new_scalar_types": sorted(scheme_new_types),
            "requires_slim_ort_rebuild": bool(scheme_new_ops_flat or scheme_new_types),
        }
        evaluated.append(row)
        if sch["scheme_id"] == "scheme_0_baseline":
            baseline_row = row

    # Compute deltas vs baseline and hard-gate verdicts.
    if baseline_row is not None:
        base_bd = baseline_row.get("battle_digits_exact_match")
        base_macro_cer = baseline_row.get("five_server_macro_one_minus_cer")
        base_det_hmean = baseline_row.get("det_macro_hmean")
        base_neg_fp = baseline_row.get("negatives_fp_rate_at_0_3")
        base_4t_seq = baseline_row.get("autofight_latency_4t_seq_p50_ms")
        base_1t_seq = baseline_row.get("autofight_latency_1t_seq_p50_ms")

        for row in evaluated:
            per_srv_delta: Dict[str, Any] = {}
            min_srv_cer_delta: Optional[float] = None
            for srv in FIVE_SERVERS:
                b_srv = baseline_row["per_server_rec"].get(srv)
                c_srv = row["per_server_rec"].get(srv)
                if b_srv and c_srv:
                    d_cer = round(c_srv["one_minus_cer"] - b_srv["one_minus_cer"], 6)
                    d_em = round(c_srv["exact_match"] - b_srv["exact_match"], 6)
                    per_srv_delta[srv] = {
                        "delta_one_minus_cer": d_cer,
                        "delta_exact_match": d_em,
                    }
                    if min_srv_cer_delta is None or d_cer < min_srv_cer_delta:
                        min_srv_cer_delta = d_cer
            row["per_server_delta_vs_baseline"] = per_srv_delta

            macro_cer_delta = (
                round(row["five_server_macro_one_minus_cer"] - base_macro_cer, 6)
                if row["five_server_macro_one_minus_cer"] is not None and base_macro_cer is not None
                else None
            )
            det_hmean_delta = (
                round(row["det_macro_hmean"] - base_det_hmean, 6)
                if row["det_macro_hmean"] is not None and base_det_hmean is not None
                else None
            )
            row["delta_five_server_macro_one_minus_cer"] = macro_cer_delta
            row["delta_det_macro_hmean"] = det_hmean_delta

            if base_4t_seq and row.get("autofight_latency_4t_seq_p50_ms"):
                row["speedup_4t_seq_vs_baseline"] = round(
                    base_4t_seq / row["autofight_latency_4t_seq_p50_ms"], 3
                )
            if base_4t_seq and row.get("autofight_latency_4t_batched_p50_ms"):
                row["speedup_4t_batched_vs_baseline_seq"] = round(
                    base_4t_seq / row["autofight_latency_4t_batched_p50_ms"], 3
                )
            if base_1t_seq and row.get("autofight_latency_1t_seq_p50_ms"):
                row["speedup_1t_seq_vs_baseline"] = round(
                    base_1t_seq / row["autofight_latency_1t_seq_p50_ms"], 3
                )
            if base_1t_seq and row.get("autofight_latency_1t_batched_p50_ms"):
                row["speedup_1t_batched_vs_baseline_seq"] = round(
                    base_1t_seq / row["autofight_latency_1t_batched_p50_ms"], 3
                )

            # Evaluate user-locked hard gates.
            failures: List[str] = []
            warnings: List[str] = []

            # Gate 1: battle_digits >= baseline AND >= 99.0%.
            bd_val = row.get("battle_digits_exact_match")
            if bd_val is not None and base_bd is not None:
                req_bd = max(float(base_bd), 0.99)
                gate_bd = bd_val + 1e-9 >= req_bd
                if not gate_bd:
                    failures.append(
                        f"battle_digits={bd_val:.4f} < max(baseline={base_bd:.4f}, 0.9900)"
                    )
            else:
                gate_bd = None

            # Gate 2: 5-server public accuracy no regression vs baseline.
            if macro_cer_delta is not None:
                if macro_cer_delta < -0.002:
                    gate_5srv = False
                    failures.append(
                        f"5-server macro 1-CER regressed ({macro_cer_delta:+.4f})"
                    )
                elif min_srv_cer_delta is not None and min_srv_cer_delta < -0.015:
                    gate_5srv = False
                    failures.append(
                        f"worst single-server 1-CER regressed ({min_srv_cer_delta:+.4f})"
                    )
                else:
                    gate_5srv = True
                    if min_srv_cer_delta is not None and min_srv_cer_delta < -0.005:
                        warnings.append(
                            f"minor single-server 1-CER dip ({min_srv_cer_delta:+.4f}) while macro {macro_cer_delta:+.4f}"
                        )
            else:
                gate_5srv = None

            # Det Hmean advisory check.
            if det_hmean_delta is not None and det_hmean_delta < -0.03:
                warnings.append(
                    f"Det macro Hmean dropped {det_hmean_delta:+.4f} vs baseline"
                )

            # Gate 3: Total OCR bundle disk size <= 50.0 MiB.
            gate_size = row["onnx_size_mib"] <= 50.0
            if not gate_size:
                failures.append(f"onnx_size={row['onnx_size_mib']:.2f} MiB > 50.00 MiB")
            elif row["total_with_dicts_mib"] > 50.0:
                warnings.append(
                    f"onnx_size={row['onnx_size_mib']:.2f} MiB <= 50 MiB, "
                    f"with dicts={row['total_with_dicts_mib']:.2f} MiB > 50 MiB"
                )

            # Gate 4: Negative/empty-slot false-positive rate acceptable.
            neg_val = row.get("negatives_fp_rate_at_0_3")
            if neg_val is not None and base_neg_fp is not None:
                fp_delta = neg_val - base_neg_fp
                if neg_val > max(base_neg_fp + 0.15, 0.20):
                    gate_neg = False
                    failures.append(
                        f"negatives FP@0.3={neg_val:.4f} (baseline={base_neg_fp:.4f}, delta={fp_delta:+.4f})"
                    )
                elif neg_val > max(base_neg_fp + 0.05, 0.10):
                    gate_neg = True
                    warnings.append(
                        f"elevated negatives FP@0.3={neg_val:.4f} vs baseline={base_neg_fp:.4f}"
                    )
                else:
                    gate_neg = True
            else:
                gate_neg = None

            verdict = "FAIL" if failures else ("WARN" if warnings else "PASS")
            row["gates"] = {
                "battle_digits_pass": gate_bd,
                "five_server_accuracy_pass": gate_5srv,
                "bundle_size_le_50mib_pass": gate_size,
                "negatives_fp_pass": gate_neg,
            }
            row["verdict"] = verdict
            row["gate_failures"] = failures
            row["gate_warnings"] = warnings

    # Rank schemes: PASS > WARN > FAIL, then AF 4T P50 latency asc, 1T P50 asc, 5-server macro 1-CER desc, size asc.
    verdict_rank = {"PASS": 0, "WARN": 1, "FAIL": 2}

    def _rank_key(r: Dict[str, Any]) -> Tuple[int, float, float, float, float]:
        vr = verdict_rank.get(r.get("verdict", "FAIL"), 2)
        lat4 = float(
            r.get("autofight_latency_4t_seq_p50_ms")
            if r.get("autofight_latency_4t_seq_p50_ms") is not None
            else 1e9
        )
        lat1 = float(
            r.get("autofight_latency_1t_seq_p50_ms")
            if r.get("autofight_latency_1t_seq_p50_ms") is not None
            else 1e9
        )
        acc = -(
            float(r["five_server_macro_one_minus_cer"])
            if r.get("five_server_macro_one_minus_cer") is not None
            else -1.0
        )
        sz = float(r.get("onnx_size_mib", 1e9))
        return (vr, lat4, lat1, acc, sz)

    ranked = sorted(evaluated, key=_rank_key)
    for idx, r in enumerate(ranked, 1):
        r["rank"] = idx

    return {
        "hard_gates": {
            "battle_digits_min_exact_match": "max(baseline, 0.99)",
            "five_server_max_macro_1m_cer_drop": 0.002,
            "five_server_max_single_server_1m_cer_drop": 0.015,
            "max_bundle_onnx_mib": 50.0,
            "negatives_fp_max_at_0_3": "max(baseline + 0.15, 0.20) [WARN above max(baseline + 0.05, 0.10)]",
            "ranking_priority": [
                "verdict (PASS > WARN > FAIL)",
                "Auto-Fight composite 4T P50 latency (ms, asc)",
                "Auto-Fight composite 1T P50 latency (ms, asc)",
                "5-Server macro 1-CER (desc)",
                "Total OCR ONNX size (MiB, asc)",
            ],
        },
        "schemes": ranked,
    }


def _print_console_summary(summary: Dict[str, Any]) -> None:
    """Print concise human-readable benchmark highlights to stdout."""
    print("\n================ OCR BENCHMARK SUMMARY ================")
    print(f"Models benchmarked : {len(summary.get('models', {}))}")
    env_info = summary.get("environment", {})
    print(
        f"ORT latency runtime: {env_info.get('ort122_version')} "
        f"(affinity={env_info.get('affinity_mask_hex')})"
    )

    lat_map = summary.get("latency", {})
    if lat_map:
        print("\n--- Auto-Fight Composite Frame Latency (4T / 1T P50 ms, arena_off) ---")
        for mid, ldata in lat_map.items():
            comp = ldata.get("autofight_composite")
            if not comp:
                continue
            c4 = comp.get("4T", {})
            c1 = comp.get("1T", {})
            if not c4.get("ok"):
                continue
            print(
                f"  {mid:24s} | 4T seq={c4.get('sequential_p50_ms', 0):6.2f} ms "
                f"bat3={c4.get('batched_p50_ms', 0):6.2f} ms | "
                f"1T seq={c1.get('sequential_p50_ms', 0):6.2f} ms "
                f"bat3={c1.get('batched_p50_ms', 0):6.2f} ms"
            )

    schemes = (summary.get("schemes") or {}).get("schemes", [])
    if schemes:
        print("\n--- Deployment Scheme Ranking ---")
        for row in schemes:
            print(
                f"  #{row['rank']:02d} [{row.get('verdict', '?'):4s}] {row['scheme_id']:38s} "
                f"size={row['onnx_size_mib']:5.2f}MiB "
                f"4T_seq={str(row.get('autofight_latency_4t_seq_p50_ms')):>7s}ms "
                f"5srv={str(row.get('five_server_macro_one_minus_cer')):>8s} "
                f"bd={str(row.get('battle_digits_exact_match')):>8s} "
                f"negFP={str(row.get('negatives_fp_rate_at_0_3')):>6s} "
                f"slimRebuild={row.get('requires_slim_ort_rebuild')}"
            )


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--models-manifest",
        type=Path,
        default=DEFAULT_MODELS_MANIFEST,
        help="Path to model-prep models_manifest.json.",
    )
    parser.add_argument(
        "--dataset-manifest",
        type=Path,
        default=DEFAULT_MANIFEST_PATH,
        help="Path to frozen dataset_manifest.json.",
    )
    parser.add_argument(
        "--negatives-manifest",
        type=Path,
        default=DEFAULT_NEGATIVES_MANIFEST,
        help="Path to model-prep negatives_manifest.json.",
    )
    parser.add_argument(
        "--battle-digits-gt",
        type=Path,
        default=None,
        help="Optional verified human GT JSON for battle_digits crops.",
    )
    parser.add_argument(
        "--resources-root",
        type=Path,
        default=DEFAULT_RESOURCES_ROOT,
        help="Root directory containing baseline ocr_models/.",
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=DEFAULT_REPO_ROOT,
        help="Root directory of BAAS_Cpp repository.",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=DEFAULT_OUTPUT_DIR,
        help="Directory to write ocr_benchmark_summary.json.",
    )
    parser.add_argument(
        "--output-name",
        type=str,
        default="ocr_benchmark_summary.json",
        help="Output JSON filename inside --output-dir.",
    )
    parser.add_argument(
        "--ort122-python",
        type=Path,
        default=DEFAULT_ORT122_PYTHON,
        help="Python executable paired with production ORT 1.22.1 pydeps.",
    )
    parser.add_argument(
        "--ort122-pydeps",
        type=Path,
        default=DEFAULT_ORT122_PYDEPS,
        help="Directory containing staged ORT 1.22.1 wheel.",
    )
    parser.add_argument("--warmup", type=int, default=15, help="Warmup iterations per size.")
    parser.add_argument("--rec-runs", type=int, default=100, help="Timed iterations per Rec size.")
    parser.add_argument("--det-runs", type=int, default=80, help="Timed iterations per Det size.")
    parser.add_argument(
        "--affinity-mask",
        type=lambda x: int(x, 0),
        default=DEFAULT_AFFINITY_MASK,
        help="Windows CPU affinity mask (default 0x00FF for CCD0 cores 0-7).",
    )
    parser.add_argument(
        "--arena-ablation",
        action="store_true",
        help="Also measure enable_cpu_mem_arena=True on representative sizes.",
    )
    parser.add_argument(
        "--eval-threads",
        type=int,
        default=4,
        help="ORT intra-op threads during accuracy evaluation.",
    )
    parser.add_argument(
        "--models",
        type=str,
        default="",
        help="Optional comma-separated subset of model_ids to run.",
    )
    parser.add_argument(
        "--dry-run-baseline",
        action="store_true",
        help="Run only on local baseline models (ignoring external models_manifest.json).",
    )
    parser.add_argument("--skip-latency", action="store_true")
    parser.add_argument(
        "--load-latency",
        type=Path,
        default=None,
        help="Load pre-recorded latency/arena_ablation JSON instead of re-running latency.",
    )
    parser.add_argument("--skip-accuracy", action="store_true")
    parser.add_argument("--skip-slim-ort", action="store_true")
    parser.add_argument(
        "--dump-battle-digits-preds",
        type=Path,
        default=None,
        help="Optional path to dump raw per-crop battle_digits predictions for all models.",
    )
    return parser.parse_args()


def main() -> int:
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s [%(levelname)s] %(message)s",
    )
    args = parse_args()
    t_start = time.perf_counter()

    ort122_python = resolve_ort122_python(args.ort122_python)
    ort122_pydeps = Path(args.ort122_pydeps).resolve()

    catalog = load_model_catalog(
        models_manifest_path=args.models_manifest,
        resources_root=args.resources_root,
        dry_run_baseline=args.dry_run_baseline,
    )
    if args.models.strip():
        wanted = {m.strip() for m in args.models.split(",") if m.strip()}
        catalog = {k: v for k, v in catalog.items() if k in wanted}
    if not catalog:
        raise RuntimeError("No OCR models found to benchmark.")

    logger.info("Loaded %d models: %s", len(catalog), ", ".join(catalog.keys()))

    # Step 1: ONNX metadata, dict alignment, parameter counts, and GFLOPs.
    metadata_map: Dict[str, Any] = {}
    keys_cache: Dict[str, Tuple[List[str], Dict[str, int]]] = {}
    for mid, info in catalog.items():
        rep_shape = (1, 3, 48, 302) if info["task"] == "ocr_rec" else (1, 3, 384, 640)
        meta = inspect_onnx_metadata(Path(info["onnx_path"]), rep_shape)
        meta["model_id"] = mid
        meta["task"] = info["task"]
        meta["family"] = info["family"]
        meta["languages"] = info["languages"]
        meta["eval_battle_digits"] = info["eval_battle_digits"]

        if info["task"] == "ocr_rec":
            dp_str = info.get("dict_path")
            if not dp_str or not Path(dp_str).is_file():
                raise FileNotFoundError(f"Missing dictionary for Rec model {mid}: {dp_str}")
            out_shape = meta["output"]["shape"]
            out_classes = int(out_shape[-1]) if out_shape and isinstance(out_shape[-1], int) and out_shape[-1] > 0 else None
            keys, resolved_mode, cpp_compat = load_keys_with_mode(
                Path(dp_str),
                dict_mode=str(info.get("dict_mode") or "auto"),
                output_classes=out_classes,
            )
            c2i: Dict[str, int] = {}
            for idx, ch in enumerate(keys):
                if idx == 0:
                    continue
                if ch not in c2i:
                    c2i[ch] = idx
            keys_cache[mid] = (keys, c2i)
            meta["dict_path"] = str(Path(dp_str).resolve())
            meta["dict_size_bytes"] = int(Path(dp_str).stat().st_size)
            meta["dict_mode_resolved"] = resolved_mode
            meta["vocab_size"] = len(keys)
            meta["output_classes"] = out_classes
            meta["vocab_matches_output"] = (out_classes is None or len(keys) == out_classes)
            meta["crnn_cpp_dict_compatible"] = cpp_compat
            if not meta["vocab_matches_output"]:
                logger.warning(
                    "Vocab mismatch on %s: len(keys)=%d vs output_classes=%s (mode=%s)",
                    mid,
                    len(keys),
                    out_classes,
                    resolved_mode,
                )
        metadata_map[mid] = meta
        logger.info(
            "Inspected %-22s | %6.2f MiB | opset=%2d | params=%5.2fM | GFLOPs=%s | softmax=%s",
            mid,
            meta["size_mib"],
            meta["ai_onnx_opset"],
            meta["param_millions"],
            meta["gflops"],
            meta["ends_with_softmax"],
        )

    # Step 2: Single-CCD production ORT 1.22.1 multi-size latency.
    latency_map: Dict[str, Any] = {}
    arena_ablation_map: Dict[str, Any] = {}
    ort122_version_seen: Optional[str] = None
    if args.load_latency is not None and args.load_latency.is_file():
        loaded_lat = json.loads(args.load_latency.read_text(encoding="utf-8"))
        latency_map = {
            k: v for k, v in (loaded_lat.get("latency") or {}).items() if k in catalog
        }
        arena_ablation_map = {
            k: v for k, v in (loaded_lat.get("arena_ablation") or {}).items() if k in catalog
        }
        ort122_version_seen = (loaded_lat.get("environment") or {}).get("ort122_version")
        logger.info(
            "Loaded pre-recorded ORT %s latency for %d models from %s",
            ort122_version_seen,
            len(latency_map),
            args.load_latency,
        )
    elif not args.skip_latency:
        logger.info(
            "Starting CCD-pinned ORT 1.22.1 latency sweep (mask=%s, warmup=%d, rec_runs=%d, det_runs=%d)...",
            hex(args.affinity_mask),
            args.warmup,
            args.rec_runs,
            args.det_runs,
        )
        for mid, info in catalog.items():
            runs = args.rec_runs if info["task"] == "ocr_rec" else args.det_runs
            lat_res = run_ort122_latency_for_model(
                onnx_path=Path(info["onnx_path"]),
                task=info["task"],
                threads_list=(1, 4),
                warmup=args.warmup,
                runs=runs,
                affinity_mask=args.affinity_mask,
                ort122_python=ort122_python,
                ort122_pydeps=ort122_pydeps,
                arena_modes=(False,),
            )
            latency_map[mid] = lat_res
            if lat_res.get("ok") and ort122_version_seen is None:
                ort122_version_seen = lat_res.get("ort_version")
            if info["task"] == "ocr_rec":
                c4 = (lat_res.get("autofight_composite") or {}).get("4T", {})
                logger.info(
                    "Latency %-22s | 4T AF seq=%.2fms bat3=%sms (load=%.1f%%)",
                    mid,
                    c4.get("sequential_p50_ms", -1.0),
                    c4.get("batched_p50_ms", "N/A"),
                    lat_res.get("cpu_load_before_pct") or 0.0,
                )
            else:
                d4 = ((lat_res.get("results") or {}).get("arena_off") or {}).get("4T", {})
                logger.info(
                    "Latency %-22s | 4T 640x384=%.2fms 1280x736=%.2fms (load=%.1f%%)",
                    mid,
                    (d4.get("640x384") or {}).get("p50_ms", -1.0),
                    (d4.get("1280x736") or {}).get("p50_ms", -1.0),
                    lat_res.get("cpu_load_before_pct") or 0.0,
                )

        if args.arena_ablation:
            ablation_models = [
                m
                for m in (
                    "baseline_rec_en_us",
                    "v6_tiny_rec",
                    "v6_tiny_rec_digits",
                    "v6_small_rec",
                    "baseline_det_v4",
                    "v6_tiny_det",
                )
                if m in catalog
            ]
            for mid in ablation_models:
                info = catalog[mid]
                ab_sizes = (
                    (("55x48_b1", (1, 3, 48, 55)), ("55x48_b3", (3, 3, 48, 55)), ("302x48_b1", (1, 3, 48, 302)))
                    if info["task"] == "ocr_rec"
                    else (("640x384", (1, 3, 384, 640)), ("1280x736", (1, 3, 736, 1280)))
                )
                ab_res = run_ort122_latency_for_model(
                    onnx_path=Path(info["onnx_path"]),
                    task=info["task"],
                    threads_list=(1, 4),
                    warmup=args.warmup,
                    runs=min(60, args.rec_runs),
                    affinity_mask=args.affinity_mask,
                    ort122_python=ort122_python,
                    ort122_pydeps=ort122_pydeps,
                    arena_modes=(False, True),
                    sizes_override=ab_sizes,
                )
                arena_ablation_map[mid] = ab_res

    # Step 3: Accuracy evaluation (5-server Rec, 2 Det sets, battle_digits, negatives).
    rec_accuracy_map: Dict[str, Any] = {}
    det_accuracy_map: Dict[str, Any] = {}
    battle_digits_raw_preds: Dict[str, Any] = {}
    battle_digits_scores: Dict[str, Any] = {}
    negatives_map: Dict[str, Any] = {}
    primary_bd_key = "cpp_production_vs_baseline_en_us"

    if not args.skip_accuracy:
        dataset_manifest = json.loads(args.dataset_manifest.read_text(encoding="utf-8"))
        ds_models = dataset_manifest["models"]
        battle_digits_items = [
            it
            for it in ds_models["ocr-rec-en-us"]["eval_baas"]
            if it.get("subset") == "battle_digits"
        ]
        neg_items: List[Dict[str, Any]] = []
        if args.negatives_manifest and args.negatives_manifest.is_file():
            neg_items = _load_negatives_manifest(args.negatives_manifest)
            logger.info("Loaded %d negative samples from %s", len(neg_items), args.negatives_manifest)

        for mid, info in catalog.items():
            runner = ModelInferenceRunner(
                onnx_path=Path(info["onnx_path"]),
                intra_threads=args.eval_threads,
                ort122_python=ort122_python,
                ort122_pydeps=ort122_pydeps,
            )
            if info["task"] == "ocr_det":
                det_accuracy_map[mid] = {}
                for det_tag, ds_key in DET_DATASET_KEYS:
                    items = ds_models[ds_key]["eval_public"]
                    res = evaluate_det_on_dataset(runner, items)
                    det_accuracy_map[mid][det_tag] = res
                    m = res["metrics"]
                    logger.info(
                        "Det %-20s on %-7s | Hmean=%.4f P=%.4f R=%.4f",
                        mid,
                        det_tag,
                        m["hmean"],
                        m["precision"],
                        m["recall"],
                    )
            else:
                keys, c2i = keys_cache[mid]
                apply_sm = not bool(metadata_map[mid]["ends_with_softmax"])
                rec_accuracy_map[mid] = {}
                for srv in info["languages"]:
                    ds_key = SERVER_TO_DATASET_KEY[srv]
                    items = ds_models[ds_key]["eval_public"]
                    res = evaluate_rec_on_language(
                        runner,
                        keys=keys,
                        char_to_index=c2i,
                        items=items,
                        apply_softmax=apply_sm,
                    )
                    rec_accuracy_map[mid][srv] = res
                    m = res["metrics"]
                    logger.info(
                        "Rec %-20s on %-5s | 1-CER=%.4f EM=%.4f OOV=%d",
                        mid,
                        srv,
                        m["one_minus_cer"],
                        m["exact_match"],
                        m["oov_gt_chars"],
                    )

                if info["eval_battle_digits"]:
                    bd_raw = evaluate_rec_on_battle_digits(
                        runner,
                        keys=keys,
                        char_to_index=c2i,
                        items=battle_digits_items,
                        apply_softmax=apply_sm,
                    )
                    battle_digits_raw_preds[mid] = bd_raw
                    if neg_items:
                        neg_res = evaluate_rec_on_negatives(
                            runner,
                            keys=keys,
                            char_to_index=c2i,
                            neg_items=neg_items,
                            apply_softmax=apply_sm,
                        )
                        negatives_map[mid] = neg_res
                        logger.info(
                            "Neg %-20s | FP@0.3=%d/%d (%.2f%%)",
                            mid,
                            neg_res["fp_count_at_0_3"],
                            neg_res["num_samples"],
                            neg_res["fp_rate_at_0_3"] * 100.0,
                        )

        if args.dump_battle_digits_preds is not None and battle_digits_raw_preds:
            args.dump_battle_digits_preds.parent.mkdir(parents=True, exist_ok=True)
            args.dump_battle_digits_preds.write_text(
                json.dumps(battle_digits_raw_preds, indent=2, ensure_ascii=False),
                encoding="utf-8",
            )
            logger.info("Dumped raw battle_digits predictions to %s", args.dump_battle_digits_preds)

        # Score battle_digits against verified human GT (if provided) AND baseline teacher agreement.
        verified_gt_all: Optional[Dict[str, str]] = None
        verified_gt_clean_ids: Optional[Set[str]] = None
        verified_gt_meta: Dict[str, Any] = {}
        if args.battle_digits_gt and args.battle_digits_gt.is_file():
            vgt = json.loads(args.battle_digits_gt.read_text(encoding="utf-8"))
            verified_gt_all = {str(k): str(v) for k, v in vgt["gt_all_200"].items()}
            if "clean_ids" in vgt:
                verified_gt_clean_ids = {str(x) for x in vgt["clean_ids"]}
            verified_gt_meta = vgt.get("meta", {})
            primary_bd_key = (
                "cpp_production_vs_verified_gt_clean"
                if verified_gt_clean_ids
                else "cpp_production_vs_verified_gt_all200"
            )

        base_bd_raw = battle_digits_raw_preds.get("baseline_rec_en_us")
        base_cpp_gt = (
            {iid: rec["pred"] for iid, rec in base_bd_raw["cpp_production"].items()}
            if base_bd_raw
            else None
        )
        base_mask_gt = (
            {iid: rec["pred"] for iid, rec in base_bd_raw["candidates_mask"].items()}
            if base_bd_raw
            else None
        )
        base_uncon_gt = (
            {iid: rec["pred"] for iid, rec in base_bd_raw["unconstrained"].items()}
            if base_bd_raw
            else None
        )

        for mid, bd_raw in battle_digits_raw_preds.items():
            scores_entry: Dict[str, Any] = {}
            if verified_gt_all is not None:
                scores_entry["cpp_production_vs_verified_gt_all200"] = (
                    score_battle_digits_predictions(bd_raw["cpp_production"], verified_gt_all)
                )
                scores_entry["candidates_mask_vs_verified_gt_all200"] = (
                    score_battle_digits_predictions(bd_raw["candidates_mask"], verified_gt_all)
                )
                scores_entry["unconstrained_vs_verified_gt_all200"] = (
                    score_battle_digits_predictions(bd_raw["unconstrained"], verified_gt_all)
                )
                if verified_gt_clean_ids:
                    scores_entry["cpp_production_vs_verified_gt_clean"] = (
                        score_battle_digits_predictions(
                            bd_raw["cpp_production"],
                            verified_gt_all,
                            allowed_ids=verified_gt_clean_ids,
                        )
                    )
                    scores_entry["candidates_mask_vs_verified_gt_clean"] = (
                        score_battle_digits_predictions(
                            bd_raw["candidates_mask"],
                            verified_gt_all,
                            allowed_ids=verified_gt_clean_ids,
                        )
                    )
                    scores_entry["unconstrained_vs_verified_gt_clean"] = (
                        score_battle_digits_predictions(
                            bd_raw["unconstrained"],
                            verified_gt_all,
                            allowed_ids=verified_gt_clean_ids,
                        )
                    )
            if base_cpp_gt is not None:
                scores_entry["cpp_production_vs_baseline_en_us"] = (
                    score_battle_digits_predictions(bd_raw["cpp_production"], base_cpp_gt)
                )
                scores_entry["candidates_mask_vs_baseline_en_us"] = (
                    score_battle_digits_predictions(bd_raw["candidates_mask"], base_mask_gt or {})
                )
                scores_entry["unconstrained_vs_baseline_en_us"] = (
                    score_battle_digits_predictions(bd_raw["unconstrained"], base_uncon_gt or {})
                )
            battle_digits_scores[mid] = scores_entry
            primary_sc = scores_entry.get(primary_bd_key) or {}
            logger.info(
                "BattleDigits %-20s [%s] | EM=%.4f (%d/%d) errs=%d",
                mid,
                primary_bd_key,
                primary_sc.get("exact_match", -1.0),
                primary_sc.get("exact_hits", 0),
                primary_sc.get("num_samples", 0),
                primary_sc.get("num_errors", 0),
            )
    else:
        verified_gt_meta = {}

    # Step 4: Slim ORT 1.22.1-slim1 operator compatibility probe.
    slim_ort_map: Dict[str, Any] = {}
    if not args.skip_slim_ort:
        logger.info("Running Slim ORT 1.22.1 operator compatibility probe...")
        slim_ort_map = probe_slim_ort_models(
            model_catalog=catalog,
            repo_root=args.repo_root,
            ort122_python=ort122_python,
            ort122_pydeps=ort122_pydeps,
        )
        if ort122_version_seen is None:
            ort122_version_seen = slim_ort_map.get("ort_version")
        for mid, sm in slim_ort_map.get("per_model", {}).items():
            if sm.get("ok"):
                logger.info(
                    "SlimORT %-22s | new_ops=%2d new_types=%d rebuild=%s %s",
                    mid,
                    sm["num_new_ops"],
                    sm["num_new_scalar_types"],
                    sm["requires_slim_ort_rebuild"],
                    sm["new_ops_flat"][:5],
                )

    # Step 5: Scheme aggregation & hard-gate ranking.
    schemes_summary = aggregate_schemes(
        catalog=catalog,
        metadata_map=metadata_map,
        latency_map=latency_map,
        rec_accuracy_map=rec_accuracy_map,
        det_accuracy_map=det_accuracy_map,
        battle_digits_scores=battle_digits_scores,
        negatives_map=negatives_map,
        slim_ort_map=slim_ort_map,
        primary_bd_key=primary_bd_key,
    )

    elapsed_s = round(time.perf_counter() - t_start, 2)
    summary: Dict[str, Any] = {
        "schema_version": 1,
        "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime(
            "%Y-%m-%dT%H:%M:%SZ"
        ),
        "elapsed_seconds": elapsed_s,
        "environment": {
            "eval_python": sys.executable,
            "eval_ort_version": ort.__version__,
            "ort122_python": str(ort122_python),
            "ort122_pydeps": str(ort122_pydeps),
            "ort122_version": ort122_version_seen,
            "affinity_mask_hex": hex(args.affinity_mask),
            "warmup": int(args.warmup),
            "rec_runs": int(args.rec_runs),
            "det_runs": int(args.det_runs),
            "enable_cpu_mem_arena_primary": False,
            "dry_run_baseline": bool(args.dry_run_baseline),
            "battle_digits_gt_path": str(args.battle_digits_gt) if args.battle_digits_gt else None,
            "battle_digits_gt_meta": verified_gt_meta,
            "primary_battle_digits_metric_key": primary_bd_key,
        },
        "models": metadata_map,
        "latency": latency_map,
        "arena_ablation": arena_ablation_map,
        "rec_accuracy_public": rec_accuracy_map,
        "det_accuracy_public": det_accuracy_map,
        "battle_digits": battle_digits_scores,
        "negatives": negatives_map,
        "slim_ort_compatibility": slim_ort_map,
        "schemes": schemes_summary,
    }

    args.output_dir.mkdir(parents=True, exist_ok=True)
    out_path = args.output_dir / args.output_name
    out_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
    logger.info("Wrote benchmark summary to %s (%.1fs)", out_path, elapsed_s)
    _print_console_summary(summary)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
