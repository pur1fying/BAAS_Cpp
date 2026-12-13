#!/usr/bin/env python3
"""Generate ONNX Runtime reduced-operator build config from shipped BAAS .onnx models.

Features:
- Zero-dependency pure-Python ONNX Protobuf wire scanner (no `onnx` package required).
- Optional `--static-json` filtering so only active models referenced by `resource/static.json`
  are scanned (excluding unshipped languages/legacy models).
- Optional `--probe-optimized` mode using full `onnxruntime` (Python) to run `ORT_ENABLE_ALL`
  graph optimization on every model and scan BOTH raw and post-optimization graphs, automatically
  capturing fused, decomposed, layout, and quantized operators for any future model.
"""

from __future__ import annotations

import argparse
import collections
import json
from pathlib import Path
import sys
import tempfile
from typing import Iterator

# ONNX TensorProto.DataType enum -> C++ scalar type names used by ORT type reduction.
ONNX_DTYPE_TO_ORT_CPP: dict[int, str] = {
    1: "float",
    2: "uint8_t",
    3: "int8_t",
    4: "uint16_t",
    5: "int16_t",
    6: "int32_t",
    7: "int64_t",
    8: "std::string",
    9: "bool",
    10: "MLFloat16",
    11: "double",
    12: "uint32_t",
    13: "uint64_t",
    16: "BFloat16",
}

# Cross-platform EP essentials that a single-host x86_64 CPU probe cannot observe directly:
# - CUDA host/device tensor copies (`MemcpyFromHost`/`MemcpyToHost`)
# - ARM64 FP16 NHWC layout kernels (`com.ms.internal.nhwc`)
# - Baseline x86 NCHWc & common ORT_ENABLE_ALL fusions when running without `--probe-optimized`
MANDATORY_CROSS_PLATFORM_OPS: dict[tuple[str, int], set[str]] = {
    ("ai.onnx", 1): {"MemcpyFromHost", "MemcpyToHost"},
    ("ai.onnx", 17): {"LayerNormalization"},
    ("com.ms.internal.nhwc", 1): {"GlobalAveragePool"},
    ("com.ms.internal.nhwc", 11): {"AveragePool"},
    ("com.ms.internal.nhwc", 12): {"MaxPool"},
    # Include non-NCHWc ARM64 ConvActivationFusion (`FusedConv`) and `FusedMatMul`
    # alongside `NhwcFusedConv`, since x86_64 CPU probing uses NCHWc instead.
    ("com.microsoft", 1): {"FusedConv", "FusedMatMul", "NhwcFusedConv"},
}

FALLBACK_CPU_OPTIMIZER_OPS: dict[tuple[str, int], set[str]] = {
    ("ai.onnx", 11): {"Gemm"},
    ("ai.onnx", 12): {"Gather", "LayerNormalization"},
    ("ai.onnx", 19): {"Exp", "ReduceMax", "ReduceSum"},
    ("com.microsoft", 1): {"FusedConv", "FusedMatMul", "QuickGelu"},
    ("com.microsoft.nchwc", 1): {
        "AveragePool",
        "Conv",
        "GlobalAveragePool",
        "MaxPool",
        "ReorderInput",
        "ReorderOutput",
    },
}

# Small safety floor of scalar types always permitted alongside scanned model dtypes.
BASE_ALLOWED_TYPES: set[str] = {"MLFloat16", "bool", "float", "int32_t", "int64_t", "uint8_t"}


def _read_varint(buf: bytes, pos: int) -> tuple[int, int]:
    result = 0
    shift = 0
    while True:
        byte = buf[pos]
        pos += 1
        result |= (byte & 0x7F) << shift
        if not (byte & 0x80):
            return result, pos
        shift += 7


def _iter_fields(buf: bytes) -> Iterator[tuple[int, int, int | bytes]]:
    pos = 0
    length = len(buf)
    while pos < length:
        tag, pos = _read_varint(buf, pos)
        field_no = tag >> 3
        wire_type = tag & 7
        if wire_type == 0:
            val, pos = _read_varint(buf, pos)
            yield field_no, wire_type, val
        elif wire_type == 1:
            yield field_no, wire_type, buf[pos : pos + 8]
            pos += 8
        elif wire_type == 2:
            size, pos = _read_varint(buf, pos)
            yield field_no, wire_type, buf[pos : pos + size]
            pos += size
        elif wire_type == 5:
            yield field_no, wire_type, buf[pos : pos + 4]
            pos += 4
        else:
            raise ValueError(f"Unsupported protobuf wire type {wire_type} at offset {pos}")


def _record_dtype(enum_val: int, dtypes: set[str]) -> None:
    if enum_val in ONNX_DTYPE_TO_ORT_CPP:
        dtypes.add(ONNX_DTYPE_TO_ORT_CPP[enum_val])


def _parse_tensor_proto(buf: bytes, dtypes: set[str]) -> None:
    for field_no, wire_type, val in _iter_fields(buf):
        if field_no == 2 and wire_type == 0:
            assert isinstance(val, int)
            _record_dtype(val, dtypes)


def _parse_value_info(buf: bytes, dtypes: set[str]) -> None:
    for field_no, wire_type, val in _iter_fields(buf):
        if field_no == 2 and wire_type == 2:
            assert isinstance(val, bytes)
            for tf, tw, tv in _iter_fields(val):
                if tf == 1 and tw == 2:
                    assert isinstance(tv, bytes)
                    for ttf, ttw, ttv in _iter_fields(tv):
                        if ttf == 1 and ttw == 0:
                            assert isinstance(ttv, int)
                            _record_dtype(ttv, dtypes)


def _parse_attribute(
    buf: bytes,
    ops_by_domain: dict[tuple[str, int], set[str]],
    domain_opsets: dict[str, int],
    dtypes: set[str],
) -> tuple[str, int | None]:
    name = ""
    int_val: int | None = None
    for field_no, wire_type, val in _iter_fields(buf):
        if field_no == 1 and wire_type == 2:
            assert isinstance(val, bytes)
            name = val.decode("utf-8", errors="replace")
        elif field_no == 3 and wire_type == 0:
            assert isinstance(val, int)
            int_val = val
        elif field_no in (5, 10) and wire_type == 2:
            assert isinstance(val, bytes)
            _parse_tensor_proto(val, dtypes)
        elif field_no in (6, 11) and wire_type == 2:
            assert isinstance(val, bytes)
            _parse_graph(val, ops_by_domain, domain_opsets, dtypes)
    return name, int_val


def _parse_graph(
    buf: bytes,
    ops_by_domain: dict[tuple[str, int], set[str]],
    domain_opsets: dict[str, int],
    dtypes: set[str],
) -> None:
    for field_no, wire_type, val in _iter_fields(buf):
        if field_no == 1 and wire_type == 2:
            assert isinstance(val, bytes)
            op_type = ""
            domain = ""
            cast_to: int | None = None
            for nf, nw, nv in _iter_fields(val):
                if nf == 4 and nw == 2:
                    assert isinstance(nv, bytes)
                    op_type = nv.decode("utf-8")
                elif nf == 7 and nw == 2:
                    assert isinstance(nv, bytes)
                    domain = nv.decode("utf-8")
                elif nf == 5 and nw == 2:
                    assert isinstance(nv, bytes)
                    attr_name, attr_int = _parse_attribute(nv, ops_by_domain, domain_opsets, dtypes)
                    if attr_name == "to" and attr_int is not None:
                        cast_to = attr_int
            effective_domain = domain or "ai.onnx"
            if op_type == "Cast" and cast_to is not None:
                _record_dtype(cast_to, dtypes)
            if op_type:
                ops_by_domain[(effective_domain, domain_opsets.get(effective_domain, 1))].add(op_type)
        elif field_no == 5 and wire_type == 2:
            assert isinstance(val, bytes)
            _parse_tensor_proto(val, dtypes)
        elif field_no in (11, 12, 13) and wire_type == 2:
            assert isinstance(val, bytes)
            _parse_value_info(val, dtypes)


def scan_onnx_model(path: Path) -> tuple[dict[tuple[str, int], set[str]], set[str]]:
    buf = path.read_bytes()
    domain_opsets: dict[str, int] = {}
    graphs: list[bytes] = []
    for field_no, wire_type, val in _iter_fields(buf):
        if field_no == 8 and wire_type == 2:
            assert isinstance(val, bytes)
            domain = ""
            version = 0
            for of, ow, ov in _iter_fields(val):
                if of == 1 and ow == 2:
                    assert isinstance(ov, bytes)
                    domain = ov.decode("utf-8")
                elif of == 2 and ow == 0:
                    assert isinstance(ov, int)
                    version = ov
            domain_opsets[domain or "ai.onnx"] = version
        elif field_no == 7 and wire_type == 2:
            assert isinstance(val, bytes)
            graphs.append(val)

    ops_by_domain: dict[tuple[str, int], set[str]] = collections.defaultdict(set)
    dtypes: set[str] = set()
    for graph_buf in graphs:
        _parse_graph(graph_buf, ops_by_domain, domain_opsets, dtypes)
    return ops_by_domain, dtypes


def load_active_model_names(static_json: Path) -> set[str]:
    data = json.loads(static_json.read_text(encoding="utf-8"))
    active: set[str] = set()
    for entry in data.get("ocr_model_name", {}).values():
        if isinstance(entry, dict):
            for key in ("det", "rec"):
                name = str(entry.get(key) or "").strip()
                if name.endswith(".onnx"):
                    active.add(name)
    yolo_models = data.get("BAAS", {}).get("auto_fight", {}).get("yolo", {}).get("models", {})
    if isinstance(yolo_models, dict):
        for name in yolo_models.keys():
            if str(name).endswith(".onnx"):
                active.add(str(name))
    return active


def probe_optimized_graphs(
    model_files: list[Path],
    combined_ops: dict[tuple[str, int], set[str]],
    discovered_dtypes: set[str],
) -> int:
    try:
        import onnxruntime as ort
    except ImportError as exc:
        raise RuntimeError(
            "--probe-optimized requires the `onnxruntime` Python package "
            "(install via `pip install onnxruntime`)."
        ) from exc

    probed = 0
    with tempfile.TemporaryDirectory(prefix="baas_ort_probe_") as tmp_dir:
        tmp_root = Path(tmp_dir)
        for idx, model_path in enumerate(model_files):
            opt_path = tmp_root / f"{idx:03d}_{model_path.name}"
            opts = ort.SessionOptions()
            opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
            opts.optimized_model_filepath = str(opt_path)
            opts.log_severity_level = 3
            _ = ort.InferenceSession(str(model_path), sess_options=opts, providers=["CPUExecutionProvider"])
            if not opt_path.is_file():
                raise RuntimeError(f"ORT_ENABLE_ALL probe did not write optimized model for {model_path.name}")
            opt_ops, opt_dtypes = scan_onnx_model(opt_path)
            discovered_dtypes |= opt_dtypes
            for key, ops in opt_ops.items():
                combined_ops[key] |= ops
            probed += 1
    return probed


def parse_args() -> argparse.Namespace:
    repo_root = Path(__file__).resolve().parents[3]
    default_out = repo_root / "deploy" / "conan" / "recipes" / "baas-onnxruntime" / "required_operators.config"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--models-dir",
        type=Path,
        action="append",
        required=True,
        help="Directory to scan recursively for .onnx models (repeatable).",
    )
    parser.add_argument(
        "--static-json",
        type=Path,
        default=None,
        help="Optional resource/static.json to filter scanned models to active shipped entries.",
    )
    parser.add_argument(
        "--probe-optimized",
        action="store_true",
        help="Run full Python onnxruntime ORT_ENABLE_ALL optimization on each model and scan optimized graphs too.",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=default_out,
        help="Destination path for required_operators.config.",
    )
    parser.add_argument(
        "--no-type-reduction",
        action="store_true",
        help="Omit !globally_allowed_types line.",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Exit non-zero if the generated config differs from --output instead of overwriting.",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    active_names: set[str] | None = None
    if args.static_json is not None:
        active_names = load_active_model_names(args.static_json.resolve())
        if not active_names:
            raise RuntimeError(f"No .onnx model names discovered in {args.static_json}")

    model_files: list[Path] = []
    for directory in args.models_dir:
        resolved = directory.resolve()
        if not resolved.is_dir():
            raise FileNotFoundError(f"models directory does not exist: {directory}")
        for candidate in sorted(resolved.rglob("*.onnx")):
            if active_names is not None and candidate.name not in active_names:
                continue
            model_files.append(candidate)

    if not model_files:
        raise RuntimeError("No matching .onnx model files found under provided --models-dir paths.")

    if active_names is not None:
        found_names = {p.name for p in model_files}
        missing = sorted(active_names - found_names)
        if missing:
            raise FileNotFoundError(
                "Active models referenced by static.json were not found under --models-dir: "
                + ", ".join(missing)
            )

    combined_ops: dict[tuple[str, int], set[str]] = collections.defaultdict(set)
    discovered_dtypes: set[str] = set()
    for model_path in model_files:
        ops_by_domain, dtypes = scan_onnx_model(model_path)
        discovered_dtypes |= dtypes
        for key, ops in ops_by_domain.items():
            combined_ops[key] |= ops

    probed_count = 0
    if args.probe_optimized:
        probed_count = probe_optimized_graphs(model_files, combined_ops, discovered_dtypes)
    else:
        for key, ops in FALLBACK_CPU_OPTIMIZER_OPS.items():
            combined_ops[key] |= ops

    for key, ops in MANDATORY_CROSS_PLATFORM_OPS.items():
        combined_ops[key] |= ops

    allowed_types = sorted(BASE_ALLOWED_TYPES | discovered_dtypes)

    lines: list[str] = [
        "# Auto-generated by deploy/conan/scripts/generate_ort_ops_config.py",
        "# Regenerate whenever OCR or YOLO .onnx models are added or upgraded,",
        "# or run `.github/workflows/build_slim_onnxruntime.yaml` with rescan_models=true.",
        "#",
        f"# Scanned ONNX models ({len(model_files)}):",
    ]
    for model_path in model_files:
        lines.append(f"# - {model_path.name}")
    lines.append("")

    if not args.no_type_reduction:
        lines.append("!globally_allowed_types;" + ",".join(allowed_types))
        lines.append("")

    for (domain, opset), ops in sorted(combined_ops.items()):
        if ops:
            lines.append(f"{domain};{opset};{','.join(sorted(ops))}")

    rendered = "\n".join(lines) + "\n"

    if args.check:
        if not args.output.is_file():
            print(f"error: expected config does not exist: {args.output}", file=sys.stderr)
            return 1
        existing = args.output.read_text(encoding="utf-8").replace("\r\n", "\n")
        if existing != rendered:
            print(
                f"error: {args.output} is out of date with current models; "
                "re-run generate_ort_ops_config.py or trigger build_slim_onnxruntime.yaml.",
                file=sys.stderr,
            )
            return 1
        print(f"OK: {args.output} matches all {len(model_files)} scanned models.")
        return 0

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(rendered, encoding="utf-8", newline="\r\n" if sys.platform == "win32" else "\n")

    unique_ops = sorted({op for ops in combined_ops.values() for op in ops})
    print(f"Wrote {args.output}")
    print(f"  models scanned : {len(model_files)} (probe_optimized={probed_count})")
    print(f"  unique ops     : {len(unique_ops)}")
    print(f"  allowed types  : {', '.join(allowed_types)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
