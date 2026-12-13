# BAAS_Cpp ONNX Quantization & Layer-Wise Sensitivity Toolchain

Offline post-training quantization (PTQ), two-stage layer sensitivity attribution, mixed-precision recovery (`W8A16` / `FP32`), and production `onnxruntime 1.22.1` Slim-ORT operator auditing for the 9 active FP32 models in `resource/static.json`.

## Module Overview

| File | Responsibility |
| --- | --- |
| `model_registry.py` | Loads all 9 active FP32 `ModelSpec` entries (`yolo-best`, `ocr-det-v4`, `ocr-det-v3`, `ocr-cls`, `ocr-rec-{zh-cn,zh-tw,en-us,ja-jp,ko-kr}`) and acceptance gates from `resource/static.json`. |
| `dataset_builder.py` | Materializes zero-overlap hybrid calibration & evaluation splits (`calib`, `eval_public`, `eval_baas`) into `dataset_manifest.json`. |
| `evaluators.py` | Pixel-exact `BAAS_Cpp`-parity preprocessing, postprocessing, metric computation (mAP/P/R, polygon Hmean, orientation Acc/F1, CTC char P/R, 1-CER, ExactMatch, `battle_digits`), and gate checks. |
| `quantizer.py` | Model pre-processing (BN folding + opset >= 13 upgrade for per-channel QDQ), FP16 (`keep_io_types=True`), Dynamic INT8 (CPU-safe `ConvInteger` fallback), Static QDQ (`MinMax`/`Entropy`/`Percentile(99.99)` x `QUInt8`/`QInt8`), per-node `W8A16` (`QInt16` activations via `TensorQuantOverrides`, weights kept `QInt8`), per-node `FP32` exclusions, and structural node classification (`stem`, `head`, `attention`, `layernorm_neighbor`, `body`). |
| `sensitivity.py` | **Stage A** (`run_qdq_loss_debug`): ORT `qdq_loss_debug` SQNR/Cosine/MSE/MaxAbs per-tensor & per-node ranking (`layer_sensitivity_stage_a.{json,csv}`). **Stage B** (`run_end_to_end_attribution`): Single-node FP32 protection delta on Top-20 worst-SQNR union structural boundary nodes (`layer_sensitivity_stage_b.json`). |
| `run_model_experiment.py` | Closed-loop single-model runner: FP32 -> FP16 & Dynamic INT8 -> 6-config Static QDQ grid (Round 0) -> Stage A/B + iterative `W8A16`/`FP32` Pareto recovery (`pareto_rounds.csv`) -> production ORT 1.22.1 Slim ORT delta probe (`summary.json`). |
| `benchmark_and_aggregate.py` | Phase-3 zero-contention sequential benchmarker on production `onnxruntime 1.22.1` (`intra_threads=1` and `4`, `warmup=15`, `runs=60`), `ORT_ENABLE_ALL` load/finite-output verification, combined `required_operators_quantized_preview.config` diff vs `1.22.1-slim1`, and `final_report.md` / `final_summary.json` generation. |

## Environment

- **Quantization & Evaluation (Python 3.9)**: `D:\miniconda\envs\baas_env\python.exe` (`onnx 1.17.0`, `onnxruntime 1.19.2`, `onnxconverter_common`, `opencv-python`, `shapely`).
- **Production Benchmark & Slim ORT Probe (Python 3.13 + ORT 1.22.1)**: Invoked automatically via subprocess using `--ort122-python` (`D:\miniconda\python.exe`) with `PYTHONPATH` pointing to `--ort122-pydeps` (containing `onnxruntime 1.22.1`).

## Quick Start

### 1. Build Calibration & Evaluation Manifest

```powershell
D:\miniconda\envs\baas_env\python.exe D:\github\BAAS_Cpp\tools\quantization\dataset_builder.py
```

### 2. Run a Single-Model Closed-Loop Experiment

```powershell
D:\miniconda\envs\baas_env\python.exe D:\github\BAAS_Cpp\tools\quantization\run_model_experiment.py `
  --model-id ocr-cls `
  --manifest D:\github\datasets\baas_quant_bench\dataset_manifest.json `
  --out-dir D:\github\datasets\baas_quant_bench\runs\ocr-cls `
  --intra-threads 4 `
  --max-rounds 8 `
  --max-fallback-ratio 0.35
```

Outputs under `--out-dir`:
- `models/`: `prepared_fp32.onnx`, `fp16.onnx`, `dynamic_int8.onnx`, `round0_static_int8.onnx`, and (when Step 4 runs) `best_mixed_precision.onnx`.
- `layer_sensitivity_stage_a.{json,csv}` and `layer_sensitivity_stage_b.json` (when Round 0 misses accuracy or latency gates).
- `pareto_rounds.csv`: Full Round-0 through Round-N accuracy/latency/size Pareto trajectory.
- `summary.json`: Structured metrics, gate verdicts, upgraded node sets, and Slim ORT delta.

### 3. Phase-3 Sequential Production Benchmark & Report Aggregation

Run **sequentially** after all 9 single-model runs complete (no concurrent CPU workloads):

```powershell
D:\miniconda\envs\baas_env\python.exe D:\github\BAAS_Cpp\tools\quantization\benchmark_and_aggregate.py `
  --runs-dir D:\github\datasets\baas_quant_bench\runs `
  --manifest D:\github\datasets\baas_quant_bench\dataset_manifest.json `
  --out-dir D:\github\datasets\baas_quant_bench\report `
  --warmup 15 `
  --runs 60 `
  --threads 1 4
```

Outputs under `--out-dir`:
- `required_operators_quantized_preview.config`: Combined Slim ORT operator/type config probed under ORT 1.22.1 `ORT_ENABLE_ALL`.
- `final_summary.json` and `final_report.md`: Complete 9-model comparison, sequential 1T/4T latencies, Slim ORT delta vs `1.22.1-slim1`, and deployment verdicts.

## Implementation Notes

- **Compute-Only QDQ & Float32 Scale Guard**: `quantize_static_qdq()` quantizes compute operators (`Conv`, `MatMul`, `Gemm`, `ConvTranspose`) by default so sensitive non-compute ops (YOLO `Concat`/head `Sigmoid`, `Softmax`, decomposed `LayerNormalization` `Add`/`Mul`, `Resize`) stay FP32, while `calibrate_tensors_range()` calibrates over the full default op set and casts all `TensorsData` bounds + `MinimumRealRange` (`np.float32(1e-4)`) to `float32` so ORT never promotes scales to `float64`. When W8A8/mixed-precision rounds miss accuracy gates, `run_model_experiment.py` also evaluates a separate 1-shot `all_compute_w8a16` diagnostic reference under `baselines` to separate weight vs activation bottlenecks.
- **Opset >= 13 for Per-Channel QDQ**: All 8 PaddleOCR models ship at ONNX opset 11/12, whereas per-channel `QuantizeLinear`/`DequantizeLinear` (`axis` attribute) requires opset >= 13. `prepare_model()` folds `BatchNormalization` via `quant_pre_process` and upgrades opset < 13 models to opset 13 via `onnx.version_converter.convert_version` (verified bit-exact against raw FP32).
- **W8A16 (`QInt16` Activations + `QInt8` Weights)**: Implemented through `extra_options["TensorQuantOverrides"]` on non-initializer activation inputs/outputs of target nodes. Because 16-bit Q/DQ enters standard ONNX at opset 21, ORT automatically emits `com.microsoft::QuantizeLinear` / `DequantizeLinear` with `int16_t`, which is verified for execution on ORT 1.22.1 and explicitly tracked in the Slim ORT diff.
- **Percentile 99.99 Calibration**: `calibrate_tensors_range()` invokes `create_calibrator(..., extra_options={"percentile": 99.99})` directly so `99.99` is honored (ORT 1.19.2's `quantize_static` wrapper ignores percentile extra options) and caches `TensorsData` across Stage B and iterative recovery rounds.
- **Dynamic INT8 on CPU**: ORT's x86_64 CPU `ConvInteger(10)` kernel does not implement `(uint8, int8)` weights; `quantize_dynamic_int8()` probes CPU session loading and falls back to `QuantType.QUInt8` when `ConvInteger` is unsupported.
