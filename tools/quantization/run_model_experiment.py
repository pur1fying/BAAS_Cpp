#!/usr/bin/env python3
"""Closed-loop single-model quantization, sensitivity, mixed-precision tuning & Slim ORT probe.

Workflow for one BAAS ONNX model:
  Step 1: Evaluate FP32 baseline (caches `teacher_outputs` for BAAS domain evaluation).
  Step 2: Build & evaluate reference baselines: FP16 and Dynamic INT8.
  Step 3: Grid-search Static QDQ INT8 (MinMax/Entropy/Percentile x QUInt8/QInt8, 6 configs)
          -> pick best full-INT8 config as Round 0.
  Step 4: If Round 0 fails accuracy OR latency gate:
          - Run Stage A (ORT qdq_loss_debug) + Stage B (single-node end-to-end attribution).
          - Iterative recovery loop (r = 1..max_rounds, capped at ceil(max_fallback_ratio * N)):
            * Sub-step 4a: Try upgrading new batch of sensitive nodes to W8A16 (QInt16xQInt8).
            * Sub-step 4b: If accuracy drops or CPU latency > FP32, promote to FP32 exclusion.
            * Record every round in `pareto_rounds.csv` and `summary.json`.
  Step 5: Probe Slim ORT operator & scalar-type delta on production onnxruntime 1.22.1
          via `deploy/conan/scripts/generate_ort_ops_config.py --probe-optimized`.
"""

from __future__ import annotations

import argparse
import csv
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

import onnx

# Ensure `tools.quantization` package imports work regardless of CWD or invocation style.
_THIS_FILE = Path(__file__).resolve()
_REPO_ROOT_DEFAULT = _THIS_FILE.parents[2]
if str(_REPO_ROOT_DEFAULT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT_DEFAULT))

from tools.quantization.evaluators import create_evaluator
from tools.quantization.model_registry import (
    DEFAULT_REPO_ROOT,
    DEFAULT_RESOURCES_ROOT,
    MODEL_IDS,
    load_model_registry,
)
from tools.quantization.quantizer import (
    calibrate_tensors_range,
    list_quantizable_nodes,
    prepare_model,
    quantize_dynamic_int8,
    quantize_fp16,
    quantize_static_qdq,
)
from tools.quantization.sensitivity import (
    run_end_to_end_attribution,
    run_qdq_loss_debug,
)

logger = logging.getLogger(__name__)

DEFAULT_MANIFEST_PATH = Path(r"D:\github\datasets\baas_quant_bench\dataset_manifest.json")
DEFAULT_ORT122_PYTHON = Path(r"D:\miniconda\python.exe")
DEFAULT_ORT122_PYDEPS = Path(
    r"C:\Users\Administrator\.gemini\antigravity\brain\2a018638-ae92-48a1-8057-51168f909ac4\scratch\pydeps"
)

STATIC_CALIB_METHODS = ("MinMax", "Entropy", "Percentile")
STATIC_ACT_TYPES = ("QUInt8", "QInt8")


def _compact_eval(eval_res: dict[str, Any]) -> dict[str, Any]:
    """Strip bulky raw teacher outputs before saving evaluation results to JSON."""
    size_bytes = int(eval_res.get("size_bytes", 0))
    return {
        "metrics_public": eval_res.get("metrics_public", {}),
        "metrics_baas": eval_res.get("metrics_baas", {}),
        "latency_ms": eval_res.get("latency_ms", {}),
        "size_bytes": size_bytes,
        "size_mib": round(size_bytes / (1024.0 * 1024.0), 4),
        "worst_sample_ids": eval_res.get("worst_sample_ids", []),
        "sample_diffs": eval_res.get("sample_diffs", []),
    }


def _candidate_rank_key(
    gate_res: dict[str, Any],
    eval_res: dict[str, Any],
    fallback_count: int = 0,
) -> tuple[int, int, int, float, int, float]:
    """Higher tuple is better: passed > accuracy_passed > fewer failures > primary_score > fewer fallbacks > lower latency."""
    passed = 1 if gate_res.get("passed", False) else 0
    acc_passed = 1 if gate_res.get("accuracy_passed", False) else 0
    neg_failures = -len(gate_res.get("failures", []))
    primary = float(gate_res.get("primary_score", 0.0))
    lat = float((eval_res.get("latency_ms") or {}).get("mean", 1e9))
    return (passed, acc_passed, neg_failures, round(primary, 6), -int(fallback_count), -lat)


def resolve_ort122_python(preferred: Optional[Path] = None) -> Path:
    """Resolve Python interpreter compatible with the production ORT 1.22.1 wheel in pydeps."""
    candidates: list[Path] = []
    if preferred is not None:
        candidates.append(Path(preferred))
    candidates.append(DEFAULT_ORT122_PYTHON)
    which_py = shutil.which("python")
    if which_py:
        candidates.append(Path(which_py))
    for cand in candidates:
        if cand.is_file():
            return cand
    raise FileNotFoundError("Could not locate system Python interpreter for ORT 1.22.1 probing.")


def parse_ort_ops_config(text: str) -> tuple[set[str], dict[str, set[str]]]:
    """Parse an ORT required_operators.config file into (allowed_types, {'domain;opset': {ops}})."""
    allowed_types: set[str] = set()
    ops_by_key: dict[str, set[str]] = {}
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("!globally_allowed_types;"):
            types_str = line.split(";", 1)[1]
            allowed_types |= {t.strip() for t in types_str.split(",") if t.strip()}
            continue
        parts = line.split(";")
        if len(parts) >= 3:
            key = f"{parts[0].strip()};{parts[1].strip()}"
            ops = {op.strip() for op in parts[2].split(",") if op.strip()}
            ops_by_key.setdefault(key, set()).update(ops)
    return allowed_types, ops_by_key


def probe_slim_ort_delta(
    model_paths: list[Path],
    repo_root: Path = DEFAULT_REPO_ROOT,
    ort122_python: Optional[Path] = None,
    ort122_pydeps: Path = DEFAULT_ORT122_PYDEPS,
) -> dict[str, Any]:
    """Run generate_ort_ops_config.py --probe-optimized under ORT 1.22.1 and diff vs baseline."""
    valid_paths = [Path(p).resolve() for p in model_paths if Path(p).is_file()]
    if not valid_paths:
        return {"error": "No valid ONNX model files supplied for Slim ORT probe."}

    script_path = Path(repo_root) / "deploy" / "conan" / "scripts" / "generate_ort_ops_config.py"
    baseline_cfg_path = (
        Path(repo_root) / "deploy" / "conan" / "recipes" / "baas-onnxruntime" / "required_operators.config"
    )
    if not script_path.is_file():
        return {"error": f"generate_ort_ops_config.py not found: {script_path}"}
    if not baseline_cfg_path.is_file():
        return {"error": f"Baseline required_operators.config not found: {baseline_cfg_path}"}

    py_exe = resolve_ort122_python(ort122_python)
    env = os.environ.copy()
    existing_pp = env.get("PYTHONPATH", "")
    pydeps_str = str(Path(ort122_pydeps).resolve())
    env["PYTHONPATH"] = f"{pydeps_str}{os.pathsep}{existing_pp}" if existing_pp else pydeps_str

    with tempfile.TemporaryDirectory(prefix="baas_slim_ort_probe_") as tmp_dir:
        tmp_root = Path(tmp_dir)
        staged_dir = tmp_root / "models"
        staged_dir.mkdir(parents=True, exist_ok=True)
        for idx, mp in enumerate(valid_paths):
            # Prefix index so identically named candidates never collide.
            dst = staged_dir / f"{idx:02d}_{mp.name}"
            try:
                os.link(mp, dst)
            except OSError:
                shutil.copy2(mp, dst)

        out_cfg = tmp_root / "probed_required_operators.config"
        cmd = [
            str(py_exe),
            str(script_path),
            "--models-dir",
            str(staged_dir),
            "--probe-optimized",
            "--output",
            str(out_cfg),
        ]
        proc = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if proc.returncode != 0 or not out_cfg.is_file():
            return {
                "error": (
                    f"Slim ORT probe failed (rc={proc.returncode}): "
                    f"{(proc.stderr or proc.stdout).strip()[-600:]}"
                ),
                "models_probed": [str(p) for p in valid_paths],
            }

        generated_text = out_cfg.read_text(encoding="utf-8")

    baseline_text = baseline_cfg_path.read_text(encoding="utf-8")
    base_types, base_ops = parse_ort_ops_config(baseline_text)
    cand_types, cand_ops = parse_ort_ops_config(generated_text)

    new_types = sorted(cand_types - base_types)
    new_ops_by_key: dict[str, list[str]] = {}
    new_ops_flat: list[str] = []
    for key, ops in sorted(cand_ops.items()):
        diff = sorted(ops - base_ops.get(key, set()))
        if diff:
            new_ops_by_key[key] = diff
            for op in diff:
                new_ops_flat.append(f"{key};{op}")

    return {
        "models_probed": [str(p) for p in valid_paths],
        "ort_probe_python": str(py_exe),
        "baseline_config": str(baseline_cfg_path),
        "baseline_types": sorted(base_types),
        "candidate_types": sorted(cand_types),
        "new_scalar_types": new_types,
        "new_ops_by_domain_opset": new_ops_by_key,
        "new_ops_flat": new_ops_flat,
        "num_new_scalar_types": len(new_types),
        "num_new_ops": len(new_ops_flat),
        "generated_config_text": generated_text,
        "error": None,
    }


def _select_stage_a_items(
    eval_public: list[dict[str, Any]],
    eval_baas: list[dict[str, Any]],
    calib_items: list[dict[str, Any]],
    worst_ids: list[str],
    target_count: int = 24,
) -> list[dict[str, Any]]:
    """Build a 16-24 sample list prioritizing worst INT8 failures plus balanced eval coverage."""
    combined = list(eval_public) + list(eval_baas)
    by_id: dict[str, dict[str, Any]] = {}
    for idx, item in enumerate(combined):
        key = str(item.get("id", item.get("image_path", idx)))
        by_id.setdefault(key, item)

    selected: list[dict[str, Any]] = []
    seen: set[str] = set()

    # Take up to half from worst Round-0 failure samples.
    for wid in worst_ids:
        key = str(wid)
        if key in by_id and key not in seen:
            selected.append(by_id[key])
            seen.add(key)
            if len(selected) >= target_count // 2:
                break

    # Fill remaining slots uniformly from eval_public + eval_baas, then calib if needed.
    for pool in (combined, calib_items):
        if len(selected) >= target_count:
            break
        remaining = [
            it
            for idx, it in enumerate(pool)
            if str(it.get("id", it.get("image_path", idx))) not in seen
        ]
        if not remaining:
            continue
        need = target_count - len(selected)
        step = max(1, len(remaining) // max(1, need))
        for it in remaining[::step]:
            key = str(it.get("id", it.get("image_path", "")))
            if key not in seen:
                selected.append(it)
                seen.add(key)
                if len(selected) >= target_count:
                    break

    return selected


def _compute_batch_schedule(max_upgrade_nodes: int, max_rounds: int) -> list[int]:
    """Compute incremental node-addition batch sizes summing up to `max_upgrade_nodes`."""
    if max_upgrade_nodes <= 0 or max_rounds <= 0:
        return []
    base_steps = [2, 2, 4, 4, 4, 6, 6, 8, 8, 12]
    schedule: list[int] = []
    allocated = 0
    for r_idx in range(max_rounds):
        remaining = max_upgrade_nodes - allocated
        if remaining <= 0:
            break
        if r_idx == max_rounds - 1:
            step = remaining
        else:
            planned = base_steps[r_idx] if r_idx < len(base_steps) else base_steps[-1]
            step = min(remaining, planned)
        schedule.append(step)
        allocated += step
    return schedule


def _write_pareto_csv(csv_path: Path, rounds: list[dict[str, Any]]) -> None:
    fieldnames = [
        "round",
        "step_type",
        "num_w8a16_nodes",
        "num_fp32_nodes",
        "total_upgraded_nodes",
        "fallback_pct",
        "size_mib",
        "latency_mean_ms",
        "latency_p50_ms",
        "latency_p90_ms",
        "primary_score",
        "accuracy_passed",
        "latency_passed",
        "passed",
        "num_failures",
        "failures",
        "metrics_public_json",
        "metrics_baas_json",
        "nodes_w8a16_json",
        "nodes_fp32_json",
    ]
    with csv_path.open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=fieldnames, lineterminator="\r\n")
        writer.writeheader()
        for row in rounds:
            gate = row.get("gate_result", {})
            lat = row.get("latency_ms", {})
            writer.writerow(
                {
                    "round": row.get("round"),
                    "step_type": row.get("step_type"),
                    "num_w8a16_nodes": len(row.get("nodes_w8a16", [])),
                    "num_fp32_nodes": len(row.get("nodes_fp32", [])),
                    "total_upgraded_nodes": len(row.get("nodes_w8a16", [])) + len(row.get("nodes_fp32", [])),
                    "fallback_pct": row.get("fallback_pct"),
                    "size_mib": row.get("size_mib"),
                    "latency_mean_ms": round(float(lat.get("mean", 0.0)), 4),
                    "latency_p50_ms": round(float(lat.get("p50", 0.0)), 4),
                    "latency_p90_ms": round(float(lat.get("p90", 0.0)), 4),
                    "primary_score": round(float(gate.get("primary_score", 0.0)), 6),
                    "accuracy_passed": bool(gate.get("accuracy_passed", False)),
                    "latency_passed": bool(gate.get("latency_passed", False)),
                    "passed": bool(gate.get("passed", False)),
                    "num_failures": len(gate.get("failures", [])),
                    "failures": " | ".join(gate.get("failures", [])),
                    "metrics_public_json": json.dumps(row.get("metrics_public", {}), ensure_ascii=False),
                    "metrics_baas_json": json.dumps(row.get("metrics_baas", {}), ensure_ascii=False),
                    "nodes_w8a16_json": json.dumps(row.get("nodes_w8a16", []), ensure_ascii=False),
                    "nodes_fp32_json": json.dumps(row.get("nodes_fp32", []), ensure_ascii=False),
                }
            )


def run_experiment(args: argparse.Namespace) -> dict[str, Any]:
    t_start = time.perf_counter()
    out_dir = Path(args.out_dir).resolve()
    models_dir = out_dir / "models"
    out_dir.mkdir(parents=True, exist_ok=True)
    models_dir.mkdir(parents=True, exist_ok=True)

    manifest_path = Path(args.manifest).resolve()
    if not manifest_path.is_file():
        raise FileNotFoundError(f"Dataset manifest not found: {manifest_path}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if args.model_id not in manifest.get("models", {}):
        raise KeyError(f"Model {args.model_id!r} not found in manifest {manifest_path}")

    model_data = manifest["models"][args.model_id]
    calib_items: list[dict[str, Any]] = list(model_data.get("calib", []))
    eval_public: list[dict[str, Any]] = list(model_data.get("eval_public", []))
    eval_baas: list[dict[str, Any]] = list(model_data.get("eval_baas", []))

    registry = load_model_registry(repo_root=args.repo_root, resources_root=args.resources_root)
    spec = registry[args.model_id]
    evaluator = create_evaluator(spec)

    logger.info(
        "=== [%s] Starting quantization experiment (task=%s, calib=%d, eval_pub=%d, eval_baas=%d) ===",
        spec.model_id,
        spec.task,
        len(calib_items),
        len(eval_public),
        len(eval_baas),
    )

    # -------------------------------------------------------------------------
    # Step 1: FP32 Baseline
    # -------------------------------------------------------------------------
    logger.info("[%s] Step 1: Evaluating FP32 baseline (%s)...", spec.model_id, spec.onnx_path.name)
    fp32_eval = evaluator.evaluate(
        onnx_path=spec.onnx_path,
        eval_public=eval_public,
        eval_baas=eval_baas,
        fp32_teacher_cache=None,
        intra_threads=args.intra_threads,
        latency_runs=args.latency_runs,
    )
    fp32_teacher_cache = fp32_eval.get("teacher_outputs", {})
    fp32_record = {
        "name": "fp32",
        "onnx_path": str(spec.onnx_path.resolve()),
        **_compact_eval(fp32_eval),
        "gate_result": evaluator.check_gates(fp32_eval, fp32_eval, spec, check_latency=False),
    }

    # Prepare model for static & dynamic quantization (BN folding + opset >= 13).
    prep_onnx = prepare_model(spec.onnx_path, models_dir / "prepared_fp32.onnx")
    qnodes_info = list_quantizable_nodes(prep_onnx)
    num_qnodes = len(qnodes_info)
    prep_model_proto = onnx.load(str(prep_onnx))
    input_name = prep_model_proto.graph.input[0].name
    logger.info(
        "[%s] Prepared model ready (%d quantizable nodes, input=%s).",
        spec.model_id,
        num_qnodes,
        input_name,
    )

    # -------------------------------------------------------------------------
    # Step 2: Reference Baselines (FP16 & Dynamic INT8)
    # -------------------------------------------------------------------------
    logger.info("[%s] Step 2: Building & evaluating FP16 and Dynamic INT8 baselines...", spec.model_id)
    fp16_onnx = models_dir / "fp16.onnx"
    fp16_record: dict[str, Any]
    try:
        quantize_fp16(spec.onnx_path, fp16_onnx)
        fp16_eval = evaluator.evaluate(
            onnx_path=fp16_onnx,
            eval_public=eval_public,
            eval_baas=eval_baas,
            fp32_teacher_cache=fp32_teacher_cache,
            intra_threads=args.intra_threads,
            latency_runs=args.latency_runs,
        )
        fp16_gate = evaluator.check_gates(fp32_eval, fp16_eval, spec, check_latency=True)
        fp16_record = {
            "name": "fp16",
            "onnx_path": str(fp16_onnx),
            **_compact_eval(fp16_eval),
            "gate_result": fp16_gate,
            "error": None,
        }
    except Exception as exc:
        logger.warning("[%s] FP16 baseline failed: %s", spec.model_id, exc)
        fp16_record = {"name": "fp16", "onnx_path": None, "error": f"{type(exc).__name__}: {exc}"}

    dyn_onnx = models_dir / "dynamic_int8.onnx"
    dyn_record: dict[str, Any]
    try:
        quantize_dynamic_int8(prep_onnx, dyn_onnx, per_channel=True)
        dyn_eval = evaluator.evaluate(
            onnx_path=dyn_onnx,
            eval_public=eval_public,
            eval_baas=eval_baas,
            fp32_teacher_cache=fp32_teacher_cache,
            intra_threads=args.intra_threads,
            latency_runs=args.latency_runs,
        )
        dyn_gate = evaluator.check_gates(fp32_eval, dyn_eval, spec, check_latency=True)
        dyn_record = {
            "name": "dynamic_int8",
            "onnx_path": str(dyn_onnx),
            **_compact_eval(dyn_eval),
            "gate_result": dyn_gate,
            "error": None,
        }
    except Exception as exc:
        logger.warning("[%s] Dynamic INT8 baseline failed: %s", spec.model_id, exc)
        dyn_record = {"name": "dynamic_int8", "onnx_path": None, "error": f"{type(exc).__name__}: {exc}"}

    # -------------------------------------------------------------------------
    # Step 3: Static QDQ INT8 Grid Search (3 calibration methods x 2 activation types)
    # -------------------------------------------------------------------------
    logger.info("[%s] Step 3: Grid-searching 6 Static QDQ INT8 configs...", spec.model_id)
    calib_reader = evaluator.make_calibration_reader(input_name, calib_items)
    grid_records: list[dict[str, Any]] = []
    cached_ranges: dict[str, Any] = {}

    best_grid_key: Optional[tuple] = None
    best_grid_entry: Optional[dict[str, Any]] = None
    best_grid_eval: Optional[dict[str, Any]] = None
    best_grid_onnx_tmp: Optional[Path] = None

    with tempfile.TemporaryDirectory(prefix=f"baas_grid_{spec.model_id}_") as grid_tmp_str:
        grid_tmp = Path(grid_tmp_str)
        for calib_method in STATIC_CALIB_METHODS:
            try:
                calib_reader.rewind()
                tensors_range = calibrate_tensors_range(
                    prep_onnx=prep_onnx,
                    calib_reader=calib_reader,
                    calibrate_method=calib_method,
                    calib_percentile=99.99,
                )
                cached_ranges[calib_method] = tensors_range
            except Exception as exc:
                logger.warning("[%s] Calibration failed for %s: %s", spec.model_id, calib_method, exc)
                for act_type in STATIC_ACT_TYPES:
                    grid_records.append(
                        {
                            "config_name": f"{calib_method}_{act_type}",
                            "calibrate_method": calib_method,
                            "activation_type": act_type,
                            "weight_type": "QInt8",
                            "per_channel": True,
                            "error": f"Calibration failed: {type(exc).__name__}: {exc}",
                        }
                    )
                continue

            for act_type in STATIC_ACT_TYPES:
                cfg_name = f"{calib_method}_{act_type}"
                cand_path = grid_tmp / f"static_{cfg_name}.onnx"
                try:
                    quantize_static_qdq(
                        prep_onnx=prep_onnx,
                        dst_onnx=cand_path,
                        calib_reader=None,
                        calibrate_method=calib_method,
                        activation_type=act_type,
                        weight_type="QInt8",
                        per_channel=True,
                        tensors_range=tensors_range,
                    )
                    cand_eval = evaluator.evaluate(
                        onnx_path=cand_path,
                        eval_public=eval_public,
                        eval_baas=eval_baas,
                        fp32_teacher_cache=fp32_teacher_cache,
                        intra_threads=args.intra_threads,
                        latency_runs=args.latency_runs,
                    )
                    cand_gate = evaluator.check_gates(fp32_eval, cand_eval, spec, check_latency=True)
                    rec = {
                        "config_name": cfg_name,
                        "calibrate_method": calib_method,
                        "activation_type": act_type,
                        "weight_type": "QInt8",
                        "per_channel": True,
                        **_compact_eval(cand_eval),
                        "gate_result": cand_gate,
                        "error": None,
                    }
                    grid_records.append(rec)
                    rkey = _candidate_rank_key(cand_gate, cand_eval, fallback_count=0)
                    logger.info(
                        "  [grid %s] primary=%.4f lat=%.2fms size=%.2fMiB acc_pass=%s lat_pass=%s",
                        cfg_name,
                        cand_gate.get("primary_score", 0.0),
                        (cand_eval.get("latency_ms") or {}).get("mean", 0.0),
                        rec["size_mib"],
                        cand_gate.get("accuracy_passed"),
                        cand_gate.get("latency_passed"),
                    )
                    if best_grid_key is None or rkey > best_grid_key:
                        best_grid_key = rkey
                        best_grid_entry = rec
                        best_grid_eval = cand_eval
                        best_grid_onnx_tmp = cand_path
                except Exception as exc:
                    logger.warning("[%s] Static QDQ %s failed: %s", spec.model_id, cfg_name, exc)
                    grid_records.append(
                        {
                            "config_name": cfg_name,
                            "calibrate_method": calib_method,
                            "activation_type": act_type,
                            "weight_type": "QInt8",
                            "per_channel": True,
                            "error": f"{type(exc).__name__}: {exc}",
                        }
                    )

        if best_grid_entry is None or best_grid_eval is None or best_grid_onnx_tmp is None:
            raise RuntimeError(f"All 6 Static QDQ grid configurations failed for {spec.model_id}!")

        round0_onnx = models_dir / "round0_static_int8.onnx"
        shutil.copy2(best_grid_onnx_tmp, round0_onnx)

    round0_config = {
        "config_name": best_grid_entry["config_name"],
        "calibrate_method": best_grid_entry["calibrate_method"],
        "activation_type": best_grid_entry["activation_type"],
        "weight_type": best_grid_entry["weight_type"],
        "per_channel": best_grid_entry["per_channel"],
    }
    round0_gate = best_grid_entry["gate_result"]
    round0_record = {
        "name": "round0_static_int8",
        "onnx_path": str(round0_onnx),
        "config": round0_config,
        **_compact_eval(best_grid_eval),
        "gate_result": round0_gate,
    }

    pareto_rounds: list[dict[str, Any]] = [
        {
            "round": 0,
            "step_type": "static_int8_round0",
            "nodes_w8a16": [],
            "nodes_fp32": [],
            "fallback_pct": 0.0,
            "onnx_path": str(round0_onnx),
            **_compact_eval(best_grid_eval),
            "gate_result": round0_gate,
        }
    ]

    # -------------------------------------------------------------------------
    # Step 4: Two-Stage Sensitivity & Iterative Mixed-Precision Recovery
    # -------------------------------------------------------------------------
    stage_a_summary: Optional[dict[str, Any]] = None
    stage_b_summary: Optional[dict[str, Any]] = None
    best_mixed_record: Optional[dict[str, Any]] = None
    best_mixed_onnx = models_dir / "best_mixed_precision.onnx"

    if not round0_gate.get("passed", False) and args.max_rounds > 0 and num_qnodes > 0:
        logger.info(
            "[%s] Step 4: Round 0 failed gates (%d failures); launching Stage A + Stage B + recovery...",
            spec.model_id,
            len(round0_gate.get("failures", [])),
        )
        r0_tensors_range = cached_ranges[round0_config["calibrate_method"]]

        # Stage A: qdq_loss_debug on 16-24 representative/worst eval samples.
        stage_a_items = _select_stage_a_items(
            eval_public=eval_public,
            eval_baas=eval_baas,
            calib_items=calib_items,
            worst_ids=best_grid_eval.get("worst_sample_ids", []),
            target_count=24,
        )
        stage_a_reader = evaluator.make_calibration_reader(input_name, stage_a_items, max_samples=24)
        stage_a_res = run_qdq_loss_debug(
            prep_fp32_onnx=prep_onnx,
            qdq_int8_onnx=round0_onnx,
            calib_reader=stage_a_reader,
            out_dir=out_dir,
            max_samples=24,
        )
        stage_a_summary = {
            "num_samples": stage_a_res["num_samples"],
            "num_quantizable_nodes": stage_a_res["num_quantizable_nodes"],
            "json_path": stage_a_res["json_path"],
            "csv_path": stage_a_res["csv_path"],
            "top10_worst_nodes": [
                {
                    "node_name": r["node_name"],
                    "structural_role": r["structural_role"],
                    "distortion_sqnr_db": r["distortion_sqnr_db"],
                    "qdq_sqnr_db": r["qdq_sqnr_db"],
                    "xmodel_sqnr_db": r["xmodel_sqnr_db"],
                }
                for r in stage_a_res["nodes_ranked"][:10]
            ],
        }

        # Stage B: End-to-end single-node FP32 attribution on representative subset.
        stage_b_res = run_end_to_end_attribution(
            prep_fp32_onnx=prep_onnx,
            round0_config=round0_config,
            stage_a_result=stage_a_res,
            evaluator=evaluator,
            spec=spec,
            eval_public=eval_public,
            eval_baas=eval_baas,
            fp32_result=fp32_eval,
            round0_result=best_grid_eval,
            out_dir=out_dir,
            tensors_range=r0_tensors_range,
            intra_threads=args.intra_threads,
            top_k_stage_a=20,
            subset_public_size=90,
            subset_baas_size=30,
        )
        stage_b_summary = {
            "num_candidates_tested": stage_b_res["num_candidates_tested"],
            "subset_counts": stage_b_res["subset_counts"],
            "json_path": stage_b_res["json_path"],
            "top10_contributors": [
                {
                    "node_name": r["node_name"],
                    "structural_role": r["structural_role"],
                    "recovery_score": r["recovery_score"],
                    "primary_score_delta": r["primary_score_delta"],
                    "failures_resolved": r["failures_resolved"],
                }
                for r in stage_b_res["nodes_ranked"][:10]
            ],
        }

        ranked_node_names = [row["node_name"] for row in stage_b_res["nodes_ranked"]]
        max_upgrade_nodes = max(1, math.ceil(float(args.max_fallback_ratio) * num_qnodes))
        batch_schedule = _compute_batch_schedule(max_upgrade_nodes, int(args.max_rounds))
        logger.info(
            "[%s] Recovery budget: max_upgrade_nodes=%d/%d (%.1f%%), batch_schedule=%s",
            spec.model_id,
            max_upgrade_nodes,
            num_qnodes,
            100.0 * max_upgrade_nodes / max(1, num_qnodes),
            batch_schedule,
        )

        current_w8a16: list[str] = []
        current_fp32: list[str] = []
        cursor = 0

        best_mixed_key: Optional[tuple] = None
        won = False

        with tempfile.TemporaryDirectory(prefix=f"baas_recover_{spec.model_id}_") as rec_tmp_str:
            rec_tmp = Path(rec_tmp_str)

            def _eval_mixed_trial(
                round_idx: int,
                step_type: str,
                w8a16_list: list[str],
                fp32_list: list[str],
            ) -> tuple[dict[str, Any], dict[str, Any], Path]:
                nonlocal best_mixed_key, best_mixed_record
                trial_path = rec_tmp / f"r{round_idx}_{step_type}.onnx"
                quantize_static_qdq(
                    prep_onnx=prep_onnx,
                    dst_onnx=trial_path,
                    calib_reader=None,
                    calibrate_method=round0_config["calibrate_method"],
                    activation_type=round0_config["activation_type"],
                    weight_type=round0_config["weight_type"],
                    per_channel=round0_config["per_channel"],
                    w8a16_nodes=w8a16_list,
                    fp32_nodes=fp32_list,
                    tensors_range=r0_tensors_range,
                )
                trial_eval = evaluator.evaluate(
                    onnx_path=trial_path,
                    eval_public=eval_public,
                    eval_baas=eval_baas,
                    fp32_teacher_cache=fp32_teacher_cache,
                    intra_threads=args.intra_threads,
                    latency_runs=args.latency_runs,
                )
                trial_gate = evaluator.check_gates(fp32_eval, trial_eval, spec, check_latency=True)
                total_up = len(w8a16_list) + len(fp32_list)
                fb_pct = round(100.0 * total_up / max(1, num_qnodes), 2)
                entry = {
                    "round": round_idx,
                    "step_type": step_type,
                    "nodes_w8a16": list(w8a16_list),
                    "nodes_fp32": list(fp32_list),
                    "fallback_pct": fb_pct,
                    **_compact_eval(trial_eval),
                    "gate_result": trial_gate,
                }
                pareto_rounds.append(entry)

                tkey = _candidate_rank_key(trial_gate, trial_eval, fallback_count=total_up)
                if best_mixed_key is None or tkey > best_mixed_key:
                    best_mixed_key = tkey
                    shutil.copy2(trial_path, best_mixed_onnx)
                    best_mixed_record = {
                        "name": "best_mixed_precision",
                        "onnx_path": str(best_mixed_onnx),
                        "config": round0_config,
                        **entry,
                    }
                logger.info(
                    "  [R%d %s] w8a16=%d fp32=%d (%.1f%%) primary=%.4f lat=%.2fms size=%.2fMiB acc=%s lat=%s pass=%s",
                    round_idx,
                    step_type,
                    len(w8a16_list),
                    len(fp32_list),
                    fb_pct,
                    trial_gate.get("primary_score", 0.0),
                    (trial_eval.get("latency_ms") or {}).get("mean", 0.0),
                    entry["size_mib"],
                    trial_gate.get("accuracy_passed"),
                    trial_gate.get("latency_passed"),
                    trial_gate.get("passed"),
                )
                return entry, trial_gate, trial_path

            for r_idx, batch_size in enumerate(batch_schedule, start=1):
                new_batch = ranked_node_names[cursor : cursor + batch_size]
                cursor += len(new_batch)
                if not new_batch:
                    break

                # Sub-step 4a: Try upgrading new_batch to W8A16 (QInt16xQInt8, keeping weights INT8).
                trial_w8a16 = current_w8a16 + new_batch
                trial_fp32 = list(current_fp32)
                entry_4a: Optional[dict[str, Any]] = None
                gate_4a: Optional[dict[str, Any]] = None
                try:
                    entry_4a, gate_4a, _ = _eval_mixed_trial(r_idx, "w8a16", trial_w8a16, trial_fp32)
                    if gate_4a.get("passed", False):
                        current_w8a16 = trial_w8a16
                        won = True
                        logger.info("[%s] Round %d W8A16 PASSED all gates (STOP/WIN)!", spec.model_id, r_idx)
                        break
                except Exception as exc:
                    logger.warning("[%s] Round %d W8A16 failed: %s", spec.model_id, r_idx, exc)

                # Sub-step 4b: Promote new_batch to FP32 if W8A16 failed accuracy OR regressed latency.
                trial_fp32_b = current_fp32 + new_batch
                entry_4b: Optional[dict[str, Any]] = None
                gate_4b: Optional[dict[str, Any]] = None
                try:
                    entry_4b, gate_4b, _ = _eval_mixed_trial(r_idx, "fp32", current_w8a16, trial_fp32_b)
                    if gate_4b.get("passed", False):
                        current_fp32 = trial_fp32_b
                        won = True
                        logger.info("[%s] Round %d FP32 PASSED all gates (STOP/WIN)!", spec.model_id, r_idx)
                        break
                except Exception as exc:
                    logger.warning("[%s] Round %d FP32 failed: %s", spec.model_id, r_idx, exc)

                # If accuracy passed under 4b but accumulated earlier W8A16 nodes hurt CPU latency,
                # test promoting all accumulated W8A16 nodes to FP32 so com.microsoft 16-bit QDQ is removed.
                if (
                    gate_4b is not None
                    and gate_4b.get("accuracy_passed", False)
                    and not gate_4b.get("latency_passed", False)
                    and current_w8a16
                ):
                    all_fp32 = current_fp32 + current_w8a16 + new_batch
                    try:
                        _, gate_4c, _ = _eval_mixed_trial(r_idx, "fp32_promote_all", [], all_fp32)
                        if gate_4c.get("passed", False):
                            current_w8a16 = []
                            current_fp32 = all_fp32
                            won = True
                            logger.info(
                                "[%s] Round %d FP32 (promote all) PASSED all gates (STOP/WIN)!",
                                spec.model_id,
                                r_idx,
                            )
                            break
                    except Exception as exc:
                        logger.warning("[%s] Round %d fp32_promote_all failed: %s", spec.model_id, r_idx, exc)

                # Decide carry-forward state for next round: keep W8A16 only if latency passed and
                # accuracy was not worse than FP32 promotion; otherwise promote new_batch to FP32.
                keep_w8a16 = (
                    gate_4a is not None
                    and gate_4a.get("latency_passed", False)
                    and (
                        gate_4b is None
                        or float(gate_4a.get("primary_score", -1e9))
                        >= float(gate_4b.get("primary_score", -1e9)) - 1e-4
                    )
                )
                if keep_w8a16:
                    current_w8a16 = trial_w8a16
                else:
                    current_fp32 = trial_fp32_b

        if not won:
            logger.info("[%s] Recovery loop exhausted budget without full gate pass.", spec.model_id)
    else:
        logger.info("[%s] Step 4 skipped: Round 0 Static INT8 already passed all gates!", spec.model_id)

    pareto_csv_path = out_dir / "pareto_rounds.csv"
    _write_pareto_csv(pareto_csv_path, pareto_rounds)

    # -------------------------------------------------------------------------
    # Step 4c (Diagnostic Reference): All-Compute W8A16 when W8A8/mixed missed accuracy gates
    # -------------------------------------------------------------------------
    all_compute_w8a16_record: Optional[dict[str, Any]] = None
    any_static_acc_passed = any(
        bool((r.get("gate_result") or {}).get("accuracy_passed", False)) for r in pareto_rounds
    )
    if not any_static_acc_passed and num_qnodes > 0:
        logger.info(
            "[%s] Step 4c: No W8A8/mixed round passed accuracy gates; running 1-shot all_compute_w8a16 diagnostic...",
            spec.model_id,
        )
        all_w8a16_onnx = models_dir / "all_compute_w8a16.onnx"
        all_qnode_names = [n["name"] for n in qnodes_info]
        r0_tr = cached_ranges.get(round0_config["calibrate_method"])
        try:
            quantize_static_qdq(
                prep_onnx=prep_onnx,
                dst_onnx=all_w8a16_onnx,
                calib_reader=None if r0_tr is not None else calib_reader,
                calibrate_method=round0_config["calibrate_method"],
                activation_type=round0_config["activation_type"],
                weight_type=round0_config["weight_type"],
                per_channel=round0_config["per_channel"],
                w8a16_nodes=all_qnode_names,
                fp32_nodes=[],
                tensors_range=r0_tr,
            )
            w8a16_eval = evaluator.evaluate(
                onnx_path=all_w8a16_onnx,
                eval_public=eval_public,
                eval_baas=eval_baas,
                fp32_teacher_cache=fp32_teacher_cache,
                intra_threads=args.intra_threads,
                latency_runs=args.latency_runs,
            )
            w8a16_gate = evaluator.check_gates(fp32_eval, w8a16_eval, spec, check_latency=True)
            all_compute_w8a16_record = {
                "name": "all_compute_w8a16",
                "onnx_path": str(all_w8a16_onnx),
                "config": round0_config,
                "nodes_w8a16": all_qnode_names,
                "nodes_fp32": [],
                "fallback_pct": 100.0,
                **_compact_eval(w8a16_eval),
                "gate_result": w8a16_gate,
                "error": None,
            }
            logger.info(
                "  [all_compute_w8a16] primary=%.4f lat=%.2fms size=%.2fMiB acc=%s lat=%s pass=%s",
                w8a16_gate.get("primary_score", 0.0),
                (w8a16_eval.get("latency_ms") or {}).get("mean", 0.0),
                all_compute_w8a16_record["size_mib"],
                w8a16_gate.get("accuracy_passed"),
                w8a16_gate.get("latency_passed"),
                w8a16_gate.get("passed"),
            )
        except Exception as exc:
            logger.warning("[%s] all_compute_w8a16 diagnostic failed: %s", spec.model_id, exc)
            all_compute_w8a16_record = {
                "name": "all_compute_w8a16",
                "onnx_path": None,
                "error": f"{type(exc).__name__}: {exc}",
            }

    # -------------------------------------------------------------------------
    # Select Overall Winner among Quantized Candidates
    # -------------------------------------------------------------------------
    quant_candidates: list[dict[str, Any]] = [round0_record]
    if best_mixed_record is not None:
        quant_candidates.append(best_mixed_record)

    # Prefer passing Static INT8 / Mixed-Precision first; then check Dynamic INT8 / FP16.
    passing_int8 = [c for c in quant_candidates if (c.get("gate_result") or {}).get("passed", False)]
    if passing_int8:
        passing_int8.sort(
            key=lambda c: _candidate_rank_key(
                c["gate_result"],
                c,
                fallback_count=len(c.get("nodes_w8a16", [])) + len(c.get("nodes_fp32", [])),
            ),
            reverse=True,
        )
        winner = passing_int8[0]
        winner_status = "PASS_INT8_OR_MIXED"
    else:
        ref_passing = [
            c
            for c in (dyn_record, fp16_record)
            if c.get("onnx_path") and (c.get("gate_result") or {}).get("passed", False)
        ]
        if ref_passing:
            winner = ref_passing[0]
            winner_status = f"PASS_FALLBACK_{winner['name'].upper()}"
        else:
            # No quantized candidate passed all gates; record best INT8/mixed as best attempt.
            quant_candidates.sort(
                key=lambda c: _candidate_rank_key(
                    c["gate_result"],
                    c,
                    fallback_count=len(c.get("nodes_w8a16", [])) + len(c.get("nodes_fp32", [])),
                ),
                reverse=True,
            )
            winner = quant_candidates[0]
            winner_status = "NO_CANDIDATE_PASSED_ALL_GATES"

    # -------------------------------------------------------------------------
    # Step 5: Production ORT 1.22.1 Slim ORT Operator & Dtype Delta Probe
    # -------------------------------------------------------------------------
    logger.info("[%s] Step 5: Probing Slim ORT 1.22.1 ops/dtypes delta...", spec.model_id)
    slim_ort_probes: dict[str, Any] = {}
    probe_targets: dict[str, Optional[str]] = {
        "winner": winner.get("onnx_path"),
        "round0_static_int8": round0_record.get("onnx_path"),
        "best_mixed_precision": best_mixed_record.get("onnx_path") if best_mixed_record else None,
        "all_compute_w8a16": all_compute_w8a16_record.get("onnx_path") if all_compute_w8a16_record else None,
    }
    probe_cache: dict[str, dict[str, Any]] = {}
    for label, path_str in probe_targets.items():
        if not path_str:
            continue
        if path_str not in probe_cache:
            probe_cache[path_str] = probe_slim_ort_delta(
                model_paths=[Path(path_str)],
                repo_root=args.repo_root,
                ort122_python=args.ort122_python,
                ort122_pydeps=args.ort122_pydeps,
            )
        # Exclude full generated config text from per-model summary to keep JSON concise.
        slim_ort_probes[label] = {
            k: v for k, v in probe_cache[path_str].items() if k != "generated_config_text"
        }

    elapsed_sec = round(time.perf_counter() - t_start, 2)
    summary = {
        "model_id": spec.model_id,
        "task": spec.task,
        "source_onnx": str(spec.onnx_path.resolve()),
        "prepared_onnx": str(prep_onnx),
        "manifest_path": str(manifest_path),
        "dataset_counts": {
            "calib": len(calib_items),
            "eval_public": len(eval_public),
            "eval_baas": len(eval_baas),
        },
        "num_quantizable_nodes": num_qnodes,
        "gates": spec.gates,
        "run_config": {
            "intra_threads": args.intra_threads,
            "max_rounds": args.max_rounds,
            "max_fallback_ratio": args.max_fallback_ratio,
            "latency_runs": args.latency_runs,
        },
        "baselines": {
            "fp32": fp32_record,
            "fp16": fp16_record,
            "dynamic_int8": dyn_record,
            "all_compute_w8a16": all_compute_w8a16_record,
        },
        "static_grid_search": grid_records,
        "round0_static_int8": round0_record,
        "sensitivity_stage_a": stage_a_summary,
        "sensitivity_stage_b": stage_b_summary,
        "pareto_rounds": pareto_rounds,
        "pareto_csv_path": str(pareto_csv_path),
        "best_mixed_precision": best_mixed_record,
        "winner": {
            "status": winner_status,
            "name": winner.get("name"),
            "onnx_path": winner.get("onnx_path"),
            "size_mib": winner.get("size_mib"),
            "size_ratio_vs_fp32": round(
                float(winner.get("size_bytes", 0)) / max(1.0, float(fp32_record.get("size_bytes", 1))),
                4,
            ),
            "latency_ms": winner.get("latency_ms"),
            "fallback_pct": winner.get("fallback_pct", 0.0),
            "nodes_w8a16": winner.get("nodes_w8a16", []),
            "nodes_fp32": winner.get("nodes_fp32", []),
            "gate_result": winner.get("gate_result"),
        },
        "slim_ort_delta": slim_ort_probes,
        "elapsed_sec": elapsed_sec,
    }

    summary_path = out_dir / "summary.json"
    with summary_path.open("w", encoding="utf-8", newline="\r\n") as fh:
        fh.write(json.dumps(summary, indent=2, ensure_ascii=False))

    # Print concise human-readable summary to stdout.
    fp32_lat = float((fp32_record.get("latency_ms") or {}).get("mean", 0.0))
    win_lat = float((winner.get("latency_ms") or {}).get("mean", 0.0))
    win_probe = slim_ort_probes.get("winner", {})
    print(
        f"[{spec.model_id}] DONE in {elapsed_sec:.1f}s | status={winner_status} | "
        f"winner={winner.get('name')} | size={fp32_record['size_mib']:.2f}->{winner.get('size_mib', 0):.2f} MiB | "
        f"lat={fp32_lat:.2f}->{win_lat:.2f} ms | fallback={winner.get('fallback_pct', 0.0):.1f}% | "
        f"new_ort_types={win_probe.get('new_scalar_types', [])} new_ort_ops={win_probe.get('num_new_ops', 0)}"
    )
    print(f"  summary: {summary_path}")
    return summary


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model-id", required=True, choices=MODEL_IDS, help="Target BAAS model ID.")
    parser.add_argument(
        "--manifest",
        type=Path,
        default=DEFAULT_MANIFEST_PATH,
        help="Path to dataset_manifest.json.",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        required=True,
        help="Output directory for models, sensitivity reports, pareto_rounds.csv, and summary.json.",
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=DEFAULT_REPO_ROOT,
        help="BAAS_Cpp repository root.",
    )
    parser.add_argument(
        "--resources-root",
        type=Path,
        default=DEFAULT_RESOURCES_ROOT,
        help="Directory containing yolo_models/ and ocr_models/.",
    )
    parser.add_argument("--intra-threads", type=int, default=4, help="ORT intra-op thread count.")
    parser.add_argument("--max-rounds", type=int, default=8, help="Max iterative recovery rounds.")
    parser.add_argument(
        "--max-fallback-ratio",
        type=float,
        default=0.35,
        help="Max fraction of quantizable nodes upgraded to W8A16/FP32.",
    )
    parser.add_argument(
        "--latency-runs",
        type=int,
        default=30,
        help="Timed inference runs per candidate evaluation during search.",
    )
    parser.add_argument(
        "--ort122-python",
        type=Path,
        default=DEFAULT_ORT122_PYTHON,
        help="Python interpreter used with --ort122-pydeps for ORT 1.22.1 probing.",
    )
    parser.add_argument(
        "--ort122-pydeps",
        type=Path,
        default=DEFAULT_ORT122_PYDEPS,
        help="Directory containing production onnxruntime 1.22.1 wheel.",
    )
    parser.add_argument("--log-level", default="INFO", choices=("DEBUG", "INFO", "WARNING", "ERROR"))
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
    )
    run_experiment(args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
