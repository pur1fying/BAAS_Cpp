#!/usr/bin/env python3
"""Phase-3 sequential production ORT 1.22.1 benchmarker and 9-model report aggregator.

Reads all `runs/<model_id>/summary.json` outputs, sequentially benchmarks FP32, FP16,
Dynamic INT8, Round-0 Static INT8, and Best Mixed-Precision models on production
`onnxruntime 1.22.1` (zero parallel contention) at both `intra_threads=1` and
`intra_threads=4` (warmup=15, runs=60, reporting mean/p50/p90 ms), verifies every
winning `.onnx` loads & executes cleanly under `ORT_ENABLE_ALL`, generates the combined
Slim ORT `required_operators_quantized_preview.config` + diff vs `1.22.1-slim1`, and
writes `final_summary.json` and `final_report.md`.
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Optional

import numpy as np

_THIS_FILE = Path(__file__).resolve()
_REPO_ROOT_DEFAULT = _THIS_FILE.parents[2]
if str(_REPO_ROOT_DEFAULT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT_DEFAULT))

from tools.quantization.evaluators import create_evaluator, load_image_bgr
from tools.quantization.model_registry import (
    DEFAULT_REPO_ROOT,
    DEFAULT_RESOURCES_ROOT,
    MODEL_IDS,
    load_model_registry,
)
from tools.quantization.run_model_experiment import (
    DEFAULT_MANIFEST_PATH,
    DEFAULT_ORT122_PYDEPS,
    DEFAULT_ORT122_PYTHON,
    probe_slim_ort_delta,
    resolve_ort122_python,
)

logger = logging.getLogger(__name__)

DEFAULT_RUNS_DIR = Path(r"D:\github\datasets\baas_quant_bench\runs")
DEFAULT_REPORT_DIR = Path(r"D:\github\datasets\baas_quant_bench\report")

_ORT122_BENCH_SUBPROCESS_CODE = r"""
import json
import sys
import time
import numpy as np
import onnxruntime as ort

onnx_path = sys.argv[1]
inputs_npz = sys.argv[2]
threads_list = [int(t) for t in sys.argv[3].split(",") if t.strip()]
warmup = int(sys.argv[4])
runs = int(sys.argv[5])

npz = np.load(inputs_npz)
sample_arrays = [np.ascontiguousarray(npz[k], dtype=np.float32) for k in sorted(npz.files)]
if not sample_arrays:
    raise RuntimeError("No benchmark input arrays found in npz.")

results = {}
outputs_finite = True
output_shapes = []

for n_threads in threads_list:
    opts = ort.SessionOptions()
    opts.intra_op_num_threads = max(1, n_threads)
    opts.inter_op_num_threads = 1
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
    opts.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
    opts.log_severity_level = 3

    sess = ort.InferenceSession(onnx_path, sess_options=opts, providers=["CPUExecutionProvider"])
    input_name = sess.get_inputs()[0].name
    n_samples = len(sample_arrays)

    for i in range(max(1, warmup)):
        outs = sess.run(None, {input_name: sample_arrays[i % n_samples]})
        if i == 0:
            output_shapes = [list(np.asarray(o).shape) for o in outs]
            for o in outs:
                arr = np.asarray(o)
                if np.issubdtype(arr.dtype, np.floating) and not np.all(np.isfinite(arr)):
                    outputs_finite = False

    times_ms = []
    for i in range(max(1, runs)):
        inp = sample_arrays[i % n_samples]
        t0 = time.perf_counter()
        sess.run(None, {input_name: inp})
        times_ms.append((time.perf_counter() - t0) * 1000.0)

    t_arr = np.asarray(times_ms, dtype=np.float64)
    results[str(n_threads)] = {
        "mean": round(float(np.mean(t_arr)), 4),
        "p50": round(float(np.percentile(t_arr, 50.0)), 4),
        "p90": round(float(np.percentile(t_arr, 90.0)), 4),
        "min": round(float(np.min(t_arr)), 4),
        "max": round(float(np.max(t_arr)), 4),
    }

print(json.dumps({
    "ok": True,
    "ort_version": ort.__version__,
    "outputs_finite": outputs_finite,
    "output_shapes": output_shapes,
    "threads": results,
}))
"""


def _prepare_sample_inputs_npz(
    spec: Any,
    model_manifest: Optional[dict[str, Any]],
    dst_npz: Path,
    max_inputs: int = 8,
) -> int:
    """Preprocess up to `max_inputs` real eval images via BAAS_Cpp-parity evaluator into an .npz."""
    evaluator = create_evaluator(spec)
    arrays: list[np.ndarray] = []

    if model_manifest:
        pool = list(model_manifest.get("eval_baas", [])) + list(model_manifest.get("eval_public", []))
        if pool:
            step = max(1, len(pool) // max_inputs)
            for item in pool[::step]:
                if len(arrays) >= max_inputs:
                    break
                try:
                    img = load_image_bgr(item["image_path"])
                    arrays.append(evaluator.preprocess(img))
                except Exception as exc:
                    logger.warning("Skipping unreadable benchmark image %s: %s", item.get("image_path"), exc)

    if not arrays:
        arrays.append(evaluator._default_dummy_input())

    np.savez(dst_npz, **{f"arr_{i:02d}": arr for i, arr in enumerate(arrays)})
    return len(arrays)


def benchmark_model_on_ort122(
    onnx_path: Path,
    inputs_npz: Path,
    threads_list: list[int],
    warmup: int,
    runs: int,
    ort122_python: Path,
    ort122_pydeps: Path,
) -> dict[str, Any]:
    """Benchmark a single ONNX model sequentially in a clean ORT 1.22.1 subprocess."""
    model_path = Path(onnx_path).resolve()
    if not model_path.is_file():
        return {"ok": False, "error": f"Model file not found: {model_path}"}

    env = os.environ.copy()
    existing_pp = env.get("PYTHONPATH", "")
    pydeps_str = str(Path(ort122_pydeps).resolve())
    env["PYTHONPATH"] = f"{pydeps_str}{os.pathsep}{existing_pp}" if existing_pp else pydeps_str

    cmd = [
        str(ort122_python),
        "-c",
        _ORT122_BENCH_SUBPROCESS_CODE,
        str(model_path),
        str(inputs_npz),
        ",".join(str(t) for t in threads_list),
        str(int(warmup)),
        str(int(runs)),
    ]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if proc.returncode != 0:
        return {
            "ok": False,
            "error": (proc.stderr or proc.stdout).strip()[-600:],
            "onnx_path": str(model_path),
        }

    # Parse last non-empty JSON line from stdout.
    lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    if not lines:
        return {"ok": False, "error": "Empty output from ORT 1.22.1 benchmark subprocess."}
    try:
        data = json.loads(lines[-1])
        data["onnx_path"] = str(model_path)
        data["size_bytes"] = int(model_path.stat().st_size)
        data["size_mib"] = round(data["size_bytes"] / (1024.0 * 1024.0), 4)
        return data
    except json.JSONDecodeError as exc:
        return {"ok": False, "error": f"Failed to parse subprocess JSON: {exc}; stdout={lines[-1][:200]}"}


def _load_optional_quint8_mixed(run_dir: Path) -> Optional[dict[str, Any]]:
    """Load optional targeted QUInt8 mixed-precision recovery summary if present in `run_dir`."""
    meta_path = run_dir / "quint8_mixed_summary.json"
    if not meta_path.is_file():
        return None
    try:
        payload = json.loads(meta_path.read_text(encoding="utf-8"))
    except Exception as exc:
        logger.warning("Failed to parse %s: %s", meta_path, exc)
        return None

    selected = payload.get("selected_candidate")
    if not isinstance(selected, dict):
        return None

    onnx_str = payload.get("saved_onnx_path") or selected.get("onnx_path")
    onnx_path = Path(onnx_str) if onnx_str else (run_dir / "models" / "quint8_mixed_candidate.onnx")
    if not onnx_path.is_file():
        fallback_onnx = run_dir / "models" / "quint8_mixed_candidate.onnx"
        if fallback_onnx.is_file():
            onnx_path = fallback_onnx
        else:
            logger.warning("Targeted QUInt8 model missing for %s: %s", run_dir.name, onnx_path)
            return None

    size_bytes = int(selected.get("size_bytes") or onnx_path.stat().st_size)
    size_mib = float(selected.get("size_mib") or round(size_bytes / (1024.0 * 1024.0), 4))
    gate_res = selected.get("gate_result") or selected.get("gate_result_vs_paired_fp32") or {}

    return {
        "name": "quint8_mixed_candidate",
        "candidate_label": selected.get("name", "quint8_mixed_candidate"),
        "onnx_path": str(onnx_path.resolve()),
        "summary_path": str(meta_path.resolve()),
        "config": {
            "calibrate_method": selected.get("calibrate_method", "MinMax"),
            "activation_type": selected.get("activation_type", "QUInt8"),
            "weight_type": selected.get("weight_type", "QInt8"),
            "per_channel": True,
        },
        "nodes_w8a16": list(selected.get("nodes_w8a16", [])),
        "nodes_fp32": list(selected.get("nodes_fp32", [])),
        "fallback_pct": float(selected.get("fallback_pct", 0.0)),
        "size_bytes": size_bytes,
        "size_mib": size_mib,
        "latency_ms": selected.get("latency_ms", {}),
        "metrics_public": selected.get("metrics_public", {}),
        "metrics_baas": selected.get("metrics_baas", {}),
        "gate_result": gate_res,
        "slim_ort_delta": payload.get("slim_ort_delta"),
        "error": None,
    }


def _collect_model_variants(summary: dict[str, Any]) -> dict[str, Optional[Path]]:
    """Extract standard benchmark variants (plus optional targeted QUInt8 / all_compute_w8a16)."""
    baselines = summary.get("baselines", {})
    variants: dict[str, Optional[Path]] = {
        "fp32": None,
        "fp16": None,
        "dynamic_int8": None,
        "round0_static_int8": None,
        "quint8_mixed_candidate": None,
        "best_mixed_precision": None,
        "all_compute_w8a16": None,
    }
    for key in ("fp32", "fp16", "dynamic_int8", "all_compute_w8a16"):
        p = (baselines.get(key) or {}).get("onnx_path")
        if p and Path(p).is_file():
            variants[key] = Path(p)
    for key in ("round0_static_int8", "quint8_mixed_candidate", "best_mixed_precision"):
        p = (summary.get(key) or {}).get("onnx_path")
        if p and Path(p).is_file():
            variants[key] = Path(p)
    return variants


def _format_primary_metrics(task: str, metrics: dict[str, Any]) -> str:
    if not metrics:
        return "-"
    if task == "yolo":
        parts = []
        for k, label in (("map50", "mAP50"), ("map50_95", "mAP50-95"), ("precision", "P"), ("recall", "R"), ("worst_class_recall", "WCR")):
            if k in metrics:
                parts.append(f"{label}={metrics[k]:.4f}")
        return ", ".join(parts) if parts else "-"
    if task == "ocr_det":
        parts = []
        for k, label in (("hmean", "Hmean"), ("precision", "P"), ("recall", "R")):
            if k in metrics:
                parts.append(f"{label}={metrics[k]:.4f}")
        return ", ".join(parts) if parts else "-"
    if task == "ocr_cls":
        parts = []
        for k, label in (("accuracy", "Acc"), ("precision", "P"), ("recall", "R"), ("f1", "F1")):
            if k in metrics:
                parts.append(f"{label}={metrics[k]:.4f}")
        return ", ".join(parts) if parts else "-"
    if task == "ocr_rec":
        parts = []
        for k, label in (
            ("one_minus_cer", "1-CER"),
            ("exact_match", "EM"),
            ("char_precision", "cP"),
            ("char_recall", "cR"),
            ("battle_digits_exact_match", "BattleDigitsEM"),
        ):
            if k in metrics:
                parts.append(f"{label}={metrics[k]:.4f}")
        return ", ".join(parts) if parts else "-"
    return json.dumps(metrics, ensure_ascii=False)


def _get_variant_record(summary: dict[str, Any], variant_name: str) -> Optional[dict[str, Any]]:
    if variant_name in ("fp32", "fp16", "dynamic_int8", "all_compute_w8a16"):
        return (summary.get("baselines") or {}).get(variant_name)
    if variant_name in ("round0_static_int8", "quint8_mixed_candidate", "best_mixed_precision"):
        return summary.get(variant_name)
    return None


def _pick_final_recommendation(
    summary: dict[str, Any],
    ort122_bench: dict[str, Any],
) -> dict[str, Any]:
    """Reconcile accuracy gates with clean sequential ORT 1.22.1 latency measurements."""
    fp32_bench = ort122_bench.get("fp32", {})
    fp32_4t = float(((fp32_bench.get("threads") or {}).get("4") or {}).get("mean", 0.0))
    fp32_1t = float(((fp32_bench.get("threads") or {}).get("1") or {}).get("mean", 0.0))
    fp32_size = float((summary.get("baselines", {}).get("fp32") or {}).get("size_mib", 0.0))

    # Evaluate candidates in preference order: Round-0 Static INT8, Targeted QUInt8 Mixed, Best Mixed, Dynamic INT8, FP16.
    ordered_names = (
        "round0_static_int8",
        "quint8_mixed_candidate",
        "best_mixed_precision",
        "dynamic_int8",
        "fp16",
    )
    evaluated: list[dict[str, Any]] = []
    for vname in ordered_names:
        rec = _get_variant_record(summary, vname)
        b = ort122_bench.get(vname)
        if not rec or not b or not b.get("ok"):
            continue
        gate = rec.get("gate_result") or {}
        acc_pass = bool(gate.get("accuracy_passed", False))
        v_4t = float(((b.get("threads") or {}).get("4") or {}).get("mean", 0.0))
        v_1t = float(((b.get("threads") or {}).get("1") or {}).get("mean", 0.0))
        lat_pass_4t = (v_4t <= fp32_4t + 1e-9) if (fp32_4t > 0 and v_4t > 0) else True
        finite_ok = bool(b.get("outputs_finite", False))
        speedup_4t = round(fp32_4t / v_4t, 3) if (fp32_4t > 0 and v_4t > 0) else 0.0
        speedup_1t = round(fp32_1t / v_1t, 3) if (fp32_1t > 0 and v_1t > 0) else 0.0
        size_mib = float(b.get("size_mib", rec.get("size_mib", 0.0)))
        evaluated.append(
            {
                "variant": vname,
                "onnx_path": b.get("onnx_path"),
                "size_mib": size_mib,
                "size_reduction_pct": round((1.0 - size_mib / fp32_size) * 100.0, 2) if fp32_size > 0 else 0.0,
                "accuracy_passed": acc_pass,
                "ort122_latency_passed_4t": lat_pass_4t,
                "ort122_verified": bool(b.get("ok")) and finite_ok,
                "all_gates_passed_ort122": acc_pass and lat_pass_4t and finite_ok,
                "speedup_1t": speedup_1t,
                "speedup_4t": speedup_4t,
                "mean_ms_1t": v_1t,
                "mean_ms_4t": v_4t,
                "fallback_pct": float(rec.get("fallback_pct", 0.0)),
                "primary_score": float(gate.get("primary_score", 0.0)),
                "failures": list(gate.get("failures", [])),
            }
        )

    fp32_path = (summary.get("baselines", {}).get("fp32") or {}).get("onnx_path")

    # Prefer INT8 / mixed-precision that passes BOTH accuracy and ORT 1.22.1 4T latency.
    int8_passing = [
        e
        for e in evaluated
        if e["variant"] in ("round0_static_int8", "quint8_mixed_candidate", "best_mixed_precision")
        and e["all_gates_passed_ort122"]
    ]
    if int8_passing:
        # Prefer full static INT8 (0% fallback) if it passes, else lowest fallback / fastest.
        int8_passing.sort(key=lambda e: (e["fallback_pct"], -e["speedup_4t"], e["size_mib"]))
        chosen = int8_passing[0]
        return {
            **chosen,
            "candidate_size_mib": chosen["size_mib"],
            "candidate_size_reduction_pct": chosen["size_reduction_pct"],
            "deploy_size_mib": chosen["size_mib"],
            "deploy_size_reduction_pct": chosen["size_reduction_pct"],
            "decision": "DEPLOY_QUANTIZED",
            "deploy_onnx_path": chosen["onnx_path"],
        }

    # Next check Dynamic INT8 / FP16 passing all gates on ORT 1.22.1.
    other_passing = [e for e in evaluated if e["all_gates_passed_ort122"]]
    if other_passing:
        other_passing.sort(key=lambda e: (-e["speedup_4t"], e["size_mib"]))
        chosen = other_passing[0]
        return {
            **chosen,
            "candidate_size_mib": chosen["size_mib"],
            "candidate_size_reduction_pct": chosen["size_reduction_pct"],
            "deploy_size_mib": chosen["size_mib"],
            "deploy_size_reduction_pct": chosen["size_reduction_pct"],
            "decision": f"DEPLOY_{chosen['variant'].upper()}",
            "deploy_onnx_path": chosen["onnx_path"],
        }

    # Check if an INT8/mixed candidate passed accuracy & shrunk size, even if CPU latency regressed slightly.
    acc_only = [e for e in evaluated if e["accuracy_passed"] and e["ort122_verified"]]
    if acc_only:
        acc_only.sort(key=lambda e: (-e["speedup_4t"], e["size_mib"]))
        chosen = acc_only[0]
        return {
            **chosen,
            "candidate_size_mib": chosen["size_mib"],
            "candidate_size_reduction_pct": chosen["size_reduction_pct"],
            "deploy_size_mib": fp32_size,
            "deploy_size_reduction_pct": 0.0,
            "size_mib": fp32_size,
            "size_reduction_pct": 0.0,
            "decision": "HOLD_LATENCY_REGRESSION_KEEP_FP32",
            "deploy_onnx_path": fp32_path,
        }

    # Fallback: keep FP32.
    best_attempt = evaluated[0] if evaluated else None
    return {
        "variant": best_attempt["variant"] if best_attempt else "fp32",
        "onnx_path": best_attempt["onnx_path"] if best_attempt else fp32_path,
        "candidate_size_mib": best_attempt["size_mib"] if best_attempt else fp32_size,
        "candidate_size_reduction_pct": best_attempt["size_reduction_pct"] if best_attempt else 0.0,
        "deploy_size_mib": fp32_size,
        "deploy_size_reduction_pct": 0.0,
        "size_mib": fp32_size,
        "size_reduction_pct": 0.0,
        "accuracy_passed": False,
        "ort122_latency_passed_4t": True,
        "ort122_verified": bool(fp32_bench.get("ok", False)),
        "all_gates_passed_ort122": False,
        "speedup_1t": 1.0,
        "speedup_4t": 1.0,
        "mean_ms_1t": fp32_1t,
        "mean_ms_4t": fp32_4t,
        "fallback_pct": best_attempt["fallback_pct"] if best_attempt else 0.0,
        "primary_score": best_attempt["primary_score"] if best_attempt else 0.0,
        "failures": best_attempt["failures"] if best_attempt else [],
        "decision": "KEEP_FP32",
        "deploy_onnx_path": fp32_path,
    }


def _render_markdown_report(final_summary: dict[str, Any]) -> str:
    lines: list[str] = []
    lines.append("# BAAS_Cpp 9-Model ONNX Quantization & Layer-Wise Tuning Report")
    lines.append("")
    lines.append(f"- **Production Benchmark Runtime**: `onnxruntime {final_summary.get('ort122_version', '1.22.1')}` (`ORT_ENABLE_ALL`, sequential zero-contention)")
    lines.append(f"- **Latency Protocol**: `warmup={final_summary['benchmark_config']['warmup']}`, `runs={final_summary['benchmark_config']['runs']}`, `intra_threads={final_summary['benchmark_config']['threads']}`")
    lines.append(f"- **Models Aggregated**: `{len(final_summary['models'])}`")
    lines.append("")

    # 1. Executive Summary Table
    lines.append("## 1. Executive Summary & Deployment Verdict")
    lines.append("")
    totals = final_summary["aggregate_size"]
    lines.append(
        f"- **Total FP32 Model Footprint**: `{totals['fp32_total_mib']:.2f} MiB`"
    )
    lines.append(
        f"- **Total Recommended Footprint**: `{totals['recommended_total_mib']:.2f} MiB` "
        f"(saves `{totals['recommended_saved_mib']:.2f} MiB`, **`-{totals['recommended_saved_pct']:.1f}%`**)"
    )
    lines.append(
        f"- **Total Best-Quantized Footprint (all 9 quantized winners)**: `{totals['best_quantized_total_mib']:.2f} MiB` "
        f"(saves `{totals['best_quantized_saved_mib']:.2f} MiB`, **`-{totals['best_quantized_saved_pct']:.1f}%`**)"
    )
    lines.append(
        f"- **ORT 1.22.1 Verification**: `{final_summary['ort122_all_winners_verified_count']}/{len(final_summary['models'])}` winning models loaded & executed cleanly with finite outputs under `ORT_ENABLE_ALL`."
    )
    lines.append("")
    lines.append(
        "| Model ID | Task | FP32 (MiB) | Best Cand. | Cand. (MiB) | Deploy (MiB) | Deploy Delta | ORT 1.22 1T Speedup | ORT 1.22 4T Speedup | Fallback % | Acc Gate | 4T Lat Gate | ORT 1.22 OK | Decision |"
    )
    lines.append(
        "| --- | --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | :---: | :---: | :---: | --- |"
    )
    for model_id, entry in final_summary["models"].items():
        fp32_sz = float((entry["summary"]["baselines"]["fp32"]).get("size_mib", 0.0))
        rec = entry["recommendation"]
        cand_sz = float(rec.get("candidate_size_mib", rec.get("size_mib", fp32_sz)))
        dep_sz = float(rec.get("deploy_size_mib", rec.get("size_mib", fp32_sz)))
        dep_red = float(rec.get("deploy_size_reduction_pct", rec.get("size_reduction_pct", 0.0)))
        lines.append(
            f"| `{model_id}` | `{entry['task']}` | {fp32_sz:.2f} | `{rec['variant']}` | "
            f"{cand_sz:.2f} | {dep_sz:.2f} | -{dep_red:.1f}% | "
            f"{rec['speedup_1t']:.2f}x | {rec['speedup_4t']:.2f}x | "
            f"{rec['fallback_pct']:.1f}% | "
            f"{'PASS' if rec['accuracy_passed'] else 'FAIL'} | "
            f"{'PASS' if rec['ort122_latency_passed_4t'] else 'FAIL'} | "
            f"{'PASS' if rec['ort122_verified'] else 'FAIL'} | `{rec['decision']}` |"
        )
    lines.append("")

    # 2. Sequential Production ORT 1.22.1 Latency Matrix
    lines.append("## 2. Sequential Production ORT 1.22.1 Latency Matrix (ms)")
    lines.append("")
    lines.append(
        "| Model ID | Variant | Size (MiB) | 1T Mean | 1T P50 | 1T P90 | 4T Mean | 4T P50 | 4T P90 | 4T Speedup |"
    )
    lines.append("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
    for model_id, entry in final_summary["models"].items():
        bench = entry["ort122_benchmark"]
        fp32_4t = float(((bench.get("fp32", {}).get("threads") or {}).get("4") or {}).get("mean", 0.0))
        for vname in (
            "fp32",
            "fp16",
            "dynamic_int8",
            "round0_static_int8",
            "quint8_mixed_candidate",
            "best_mixed_precision",
            "all_compute_w8a16",
        ):
            vb = bench.get(vname)
            if not vb or not vb.get("ok"):
                continue
            t1 = (vb.get("threads") or {}).get("1") or {}
            t4 = (vb.get("threads") or {}).get("4") or {}
            m4 = float(t4.get("mean", 0.0))
            spd = f"{fp32_4t / m4:.2f}x" if (fp32_4t > 0 and m4 > 0) else "-"
            lines.append(
                f"| `{model_id}` | `{vname}` | {vb.get('size_mib', 0.0):.2f} | "
                f"{t1.get('mean', 0.0):.3f} | {t1.get('p50', 0.0):.3f} | {t1.get('p90', 0.0):.3f} | "
                f"{m4:.3f} | {t4.get('p50', 0.0):.3f} | {t4.get('p90', 0.0):.3f} | {spd} |"
            )
    lines.append("")

    # 3. Slim ORT 1.22.1-slim1 Operator & Dtype Delta
    lines.append("## 3. Slim ORT (`1.22.1-slim1`) Operator & Scalar-Type Delta")
    lines.append("")
    for label, key in (
        ("Recommended Deployment Set (deploying gate-passing models, FP32 otherwise)", "recommended_set"),
        ("All-Quantized Preview Set (all 9 winning quantized/mixed models)", "all_quantized_set"),
    ):
        probe = final_summary.get("slim_ort_combined", {}).get(key, {})
        lines.append(f"### {label}")
        if probe.get("error"):
            lines.append(f"- **Error**: `{probe['error']}`")
        else:
            new_types = probe.get("new_scalar_types", [])
            new_ops = probe.get("new_ops_flat", [])
            lines.append(f"- **New Scalar Types vs `1.22.1-slim1`**: `{new_types if new_types else 'NONE'}`")
            lines.append(f"- **New Operators Count**: `{len(new_ops)}`")
            if new_ops:
                for op_line in new_ops:
                    lines.append(f"  - `{op_line}`")
            else:
                lines.append("  - None (100% compatible with existing `1.22.1-slim1` prebuilt package!)")
        lines.append("")
    lines.append(f"- Combined preview config saved to: `{final_summary.get('slim_ort_preview_config_path')}`")
    lines.append("")

    # 4. Per-Model Detailed Breakdown
    lines.append("## 4. Per-Model Accuracy, Sensitivity & Mixed-Precision Breakdown")
    lines.append("")
    for model_id, entry in final_summary["models"].items():
        summary = entry["summary"]
        task = entry["task"]
        rec = entry["recommendation"]
        lines.append(f"### `{model_id}` (`{task}`)")
        lines.append("")
        lines.append(
            f"- **Source FP32**: `{summary.get('source_onnx')}` | "
            f"**Quantizable Nodes**: `{summary.get('num_quantizable_nodes')}` | "
            f"**Dataset**: calib={summary['dataset_counts']['calib']}, "
            f"public={summary['dataset_counts']['eval_public']}, "
            f"baas={summary['dataset_counts']['eval_baas']}"
        )
        dep_sz = float(rec.get("deploy_size_mib", rec.get("size_mib", 0.0)))
        cand_sz = float(rec.get("candidate_size_mib", dep_sz))
        lines.append(
            f"- **Decision**: `{rec['decision']}` (best candidate=`{rec['variant']}`, "
            f"candidate={cand_sz:.2f} MiB, deployed={dep_sz:.2f} MiB, "
            f"4T speedup={rec['speedup_4t']:.2f}x, fallback={rec['fallback_pct']:.1f}%)"
        )
        lines.append("")
        lines.append("| Variant | Size (MiB) | Public Metrics | BAAS Metrics | Acc Gate | Failures |")
        lines.append("| --- | ---: | --- | --- | :---: | --- |")
        for vname in (
            "fp32",
            "fp16",
            "dynamic_int8",
            "round0_static_int8",
            "quint8_mixed_candidate",
            "best_mixed_precision",
            "all_compute_w8a16",
        ):
            vrec = _get_variant_record(summary, vname)
            if not vrec or vrec.get("error"):
                continue
            gate = vrec.get("gate_result") or {}
            pub_s = _format_primary_metrics(task, vrec.get("metrics_public") or {})
            baas_s = _format_primary_metrics(task, vrec.get("metrics_baas") or {})
            fails = "; ".join(gate.get("failures", [])[:3]) or "-"
            lines.append(
                f"| `{vname}` | {float(vrec.get('size_mib', 0.0)):.2f} | {pub_s} | {baas_s} | "
                f"{'PASS' if gate.get('accuracy_passed', False) else 'FAIL'} | {fails} |"
            )
        lines.append("")

        # Sensitivity highlights if Step 4 ran
        sa = summary.get("sensitivity_stage_a")
        sb = summary.get("sensitivity_stage_b")
        if sa and sa.get("top10_worst_nodes"):
            top3_a = ", ".join(
                f"`{n['node_name']}` ({n['structural_role']}, {n['distortion_sqnr_db']:.1f} dB)"
                for n in sa["top10_worst_nodes"][:5]
            )
            lines.append(f"- **Stage A Worst SQNR Nodes**: {top3_a}")
        if sb and sb.get("top10_contributors"):
            top3_b = ", ".join(
                f"`{n['node_name']}` ({n['structural_role']}, delta={n['primary_score_delta']:+.4f})"
                for n in sb["top10_contributors"][:5]
            )
            lines.append(f"- **Stage B Top Recovery Contributors**: {top3_b}")
        qm = summary.get("quint8_mixed_candidate")
        if qm:
            lines.append(
                f"- **Targeted QUInt8 Mixed Candidate** (`{qm.get('candidate_label', 'quint8_mixed_candidate')}`): "
                f"W8A16=`{qm.get('nodes_w8a16', [])}`, FP32=`{qm.get('nodes_fp32', [])}` ({qm.get('fallback_pct', 0.0):.2f}%)"
            )
        mx = summary.get("best_mixed_precision")
        if mx:
            lines.append(
                f"- **Best Mixed-Precision Layers**: W8A16=`{mx.get('nodes_w8a16', [])}`, "
                f"FP32=`{mx.get('nodes_fp32', [])}` ({mx.get('fallback_pct', 0.0):.1f}%)"
            )
        lines.append("")

    return "\n".join(lines) + "\n"


def aggregate_and_benchmark(args: argparse.Namespace) -> dict[str, Any]:
    runs_dir = Path(args.runs_dir).resolve()
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    manifest_path = Path(args.manifest).resolve()
    manifest = json.loads(manifest_path.read_text(encoding="utf-8")) if manifest_path.is_file() else {}
    registry = load_model_registry(repo_root=args.repo_root, resources_root=args.resources_root)
    ort122_python = resolve_ort122_python(args.ort122_python)

    target_models = list(args.models) if args.models else list(MODEL_IDS)
    aggregated_models: dict[str, Any] = {}
    ort122_version_seen = "unknown"

    total_fp32_mib = 0.0
    total_rec_mib = 0.0
    total_best_quant_mib = 0.0
    winners_verified_count = 0

    recommended_probe_paths: list[Path] = []
    all_quantized_probe_paths: list[Path] = []

    with tempfile.TemporaryDirectory(prefix="baas_ort122_inputs_") as tmp_dir:
        tmp_root = Path(tmp_dir)
        for model_id in target_models:
            summary_path = runs_dir / model_id / "summary.json"
            if not summary_path.is_file():
                logger.warning("Missing summary.json for %s at %s; skipping.", model_id, summary_path)
                continue

            summary = json.loads(summary_path.read_text(encoding="utf-8"))
            q8_mixed = _load_optional_quint8_mixed(runs_dir / model_id)
            if q8_mixed is not None:
                summary["quint8_mixed_candidate"] = q8_mixed
                logger.info(
                    "[%s] Loaded optional targeted QUInt8 candidate: %s (%.2f MiB, fb=%.2f%%)",
                    model_id,
                    q8_mixed.get("candidate_label"),
                    q8_mixed.get("size_mib", 0.0),
                    q8_mixed.get("fallback_pct", 0.0),
                )
            spec = registry[model_id]
            model_manifest = (manifest.get("models") or {}).get(model_id)

            inputs_npz = tmp_root / f"{model_id}_inputs.npz"
            n_inputs = _prepare_sample_inputs_npz(spec, model_manifest, inputs_npz, max_inputs=8)
            logger.info(
                "=== [%s] Sequential ORT 1.22.1 benchmark (%d sample inputs, threads=%s, warmup=%d, runs=%d) ===",
                model_id,
                n_inputs,
                args.threads,
                args.warmup,
                args.runs,
            )

            variants = _collect_model_variants(summary)
            ort122_results: dict[str, Any] = {}
            for vname, vpath in variants.items():
                if vpath is None:
                    continue
                res = benchmark_model_on_ort122(
                    onnx_path=vpath,
                    inputs_npz=inputs_npz,
                    threads_list=args.threads,
                    warmup=args.warmup,
                    runs=args.runs,
                    ort122_python=ort122_python,
                    ort122_pydeps=args.ort122_pydeps,
                )
                ort122_results[vname] = res
                if res.get("ok"):
                    ort122_version_seen = res.get("ort_version", ort122_version_seen)
                    t1 = (res.get("threads") or {}).get("1") or {}
                    t4 = (res.get("threads") or {}).get("4") or {}
                    logger.info(
                        "  [%s | %-20s] %.2f MiB | 1T=%.3fms (p50=%.3f) | 4T=%.3fms (p50=%.3f) | finite=%s",
                        model_id,
                        vname,
                        res.get("size_mib", 0.0),
                        t1.get("mean", 0.0),
                        t1.get("p50", 0.0),
                        t4.get("mean", 0.0),
                        t4.get("p50", 0.0),
                        res.get("outputs_finite"),
                    )
                else:
                    logger.error("  [%s | %-20s] ORT 1.22.1 FAILED: %s", model_id, vname, res.get("error"))

            recommendation = _pick_final_recommendation(summary, ort122_results)

            # Verify winning quantized model executes cleanly on ORT 1.22.1 under ORT_ENABLE_ALL.
            # When Phase-3 recommendation deploys a quantized variant (e.g. quint8_mixed_candidate),
            # treat that deployed quantized model as the active quantized winner.
            rec_decision = str(recommendation.get("decision", ""))
            if rec_decision.startswith("DEPLOY_") and recommendation.get("deploy_onnx_path"):
                winner_vname = recommendation.get("variant")
                winner_path_str = recommendation.get("deploy_onnx_path")
            else:
                winner_vname = (summary.get("winner") or {}).get("name")
                winner_path_str = (summary.get("winner") or {}).get("onnx_path")
            winner_bench = ort122_results.get(winner_vname) if winner_vname else None
            if winner_bench is None and winner_path_str and Path(winner_path_str).is_file():
                winner_bench = benchmark_model_on_ort122(
                    onnx_path=Path(winner_path_str),
                    inputs_npz=inputs_npz,
                    threads_list=[4],
                    warmup=5,
                    runs=10,
                    ort122_python=ort122_python,
                    ort122_pydeps=args.ort122_pydeps,
                )
            winner_verified = bool(winner_bench and winner_bench.get("ok") and winner_bench.get("outputs_finite"))
            if winner_verified:
                winners_verified_count += 1

            fp32_mib = float((summary.get("baselines", {}).get("fp32") or {}).get("size_mib", 0.0))
            total_fp32_mib += fp32_mib

            if winner_path_str and Path(winner_path_str).is_file():
                all_quantized_probe_paths.append(Path(winner_path_str))
                total_best_quant_mib += Path(winner_path_str).stat().st_size / (1024.0 * 1024.0)
            else:
                total_best_quant_mib += fp32_mib

            deploy_p = recommendation.get("deploy_onnx_path")
            if deploy_p and Path(deploy_p).is_file():
                recommended_probe_paths.append(Path(deploy_p))
                deploy_mib = Path(deploy_p).stat().st_size / (1024.0 * 1024.0)
            else:
                deploy_mib = float(recommendation.get("deploy_size_mib", fp32_mib))
            total_rec_mib += deploy_mib

            aggregated_models[model_id] = {
                "model_id": model_id,
                "task": spec.task,
                "summary_path": str(summary_path),
                "summary": summary,
                "ort122_benchmark": ort122_results,
                "ort122_winner_verified": winner_verified,
                "recommendation": recommendation,
            }

    # Combined Slim ORT 1.22.1 operator & scalar-type probe.
    logger.info("Running combined Slim ORT 1.22.1 operator & dtype probe...")
    slim_recommended = probe_slim_ort_delta(
        model_paths=recommended_probe_paths,
        repo_root=args.repo_root,
        ort122_python=ort122_python,
        ort122_pydeps=args.ort122_pydeps,
    )
    slim_all_quant = probe_slim_ort_delta(
        model_paths=all_quantized_probe_paths,
        repo_root=args.repo_root,
        ort122_python=ort122_python,
        ort122_pydeps=args.ort122_pydeps,
    )

    preview_cfg_path = out_dir / "required_operators_quantized_preview.config"
    preview_text = slim_all_quant.get("generated_config_text") or slim_recommended.get("generated_config_text") or ""
    if preview_text:
        with preview_cfg_path.open("w", encoding="utf-8", newline="\r\n") as fh:
            fh.write(preview_text.replace("\r\n", "\n"))

    aggregate_size = {
        "fp32_total_mib": round(total_fp32_mib, 3),
        "recommended_total_mib": round(total_rec_mib, 3),
        "recommended_saved_mib": round(total_fp32_mib - total_rec_mib, 3),
        "recommended_saved_pct": round((1.0 - total_rec_mib / total_fp32_mib) * 100.0, 2) if total_fp32_mib > 0 else 0.0,
        "best_quantized_total_mib": round(total_best_quant_mib, 3),
        "best_quantized_saved_mib": round(total_fp32_mib - total_best_quant_mib, 3),
        "best_quantized_saved_pct": round((1.0 - total_best_quant_mib / total_fp32_mib) * 100.0, 2) if total_fp32_mib > 0 else 0.0,
    }

    final_summary = {
        "ort122_version": ort122_version_seen,
        "benchmark_config": {
            "warmup": args.warmup,
            "runs": args.runs,
            "threads": args.threads,
        },
        "models_count": len(aggregated_models),
        "ort122_all_winners_verified_count": winners_verified_count,
        "aggregate_size": aggregate_size,
        "slim_ort_preview_config_path": str(preview_cfg_path),
        "slim_ort_combined": {
            "recommended_set": {k: v for k, v in slim_recommended.items() if k != "generated_config_text"},
            "all_quantized_set": {k: v for k, v in slim_all_quant.items() if k != "generated_config_text"},
        },
        "models": aggregated_models,
    }

    final_json_path = out_dir / "final_summary.json"
    with final_json_path.open("w", encoding="utf-8", newline="\r\n") as fh:
        fh.write(json.dumps(final_summary, indent=2, ensure_ascii=False))

    report_md = _render_markdown_report(final_summary)
    final_md_path = out_dir / "final_report.md"
    with final_md_path.open("w", encoding="utf-8", newline="\r\n") as fh:
        fh.write(report_md)

    print(f"Aggregated {len(aggregated_models)} models on ORT {ort122_version_seen}:")
    print(f"  FP32 total        : {aggregate_size['fp32_total_mib']:.2f} MiB")
    print(f"  Recommended total : {aggregate_size['recommended_total_mib']:.2f} MiB (-{aggregate_size['recommended_saved_pct']:.1f}%)")
    print(f"  ORT 1.22 verified : {winners_verified_count}/{len(aggregated_models)}")
    print(f"  Slim ORT preview  : {preview_cfg_path}")
    print(f"  Final JSON        : {final_json_path}")
    print(f"  Final Markdown    : {final_md_path}")
    return final_summary


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs-dir", type=Path, default=DEFAULT_RUNS_DIR, help="Directory containing runs/<model_id>/summary.json.")
    parser.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST_PATH, help="Path to dataset_manifest.json.")
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_REPORT_DIR, help="Destination directory for final reports.")
    parser.add_argument("--repo-root", type=Path, default=DEFAULT_REPO_ROOT, help="BAAS_Cpp repository root.")
    parser.add_argument("--resources-root", type=Path, default=DEFAULT_RESOURCES_ROOT, help="BAAS resources root.")
    parser.add_argument("--warmup", type=int, default=15, help="Warmup iterations per benchmark.")
    parser.add_argument("--runs", type=int, default=60, help="Timed iterations per benchmark.")
    parser.add_argument("--threads", type=int, nargs="+", default=[1, 4], help="ORT intra-op thread counts.")
    parser.add_argument("--models", nargs="+", choices=MODEL_IDS, default=None, help="Optional subset of model IDs to aggregate.")
    parser.add_argument("--ort122-python", type=Path, default=DEFAULT_ORT122_PYTHON, help="Python interpreter for ORT 1.22.1.")
    parser.add_argument("--ort122-pydeps", type=Path, default=DEFAULT_ORT122_PYDEPS, help="Path to ORT 1.22.1 pydeps.")
    parser.add_argument("--log-level", default="INFO", choices=("DEBUG", "INFO", "WARNING", "ERROR"))
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
    )
    aggregate_and_benchmark(args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
