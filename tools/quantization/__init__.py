"""BAAS_Cpp ONNX quantization evaluation, registry, and tooling package."""

from __future__ import annotations

from .evaluators import (
    BaseEvaluator,
    ImageCalibrationDataReader,
    OcrClsEvaluator,
    OcrDetEvaluator,
    OcrRecEvaluator,
    YoloEvaluator,
    create_evaluator,
)
from .model_registry import (
    DEFAULT_REPO_ROOT,
    DEFAULT_RESOURCES_ROOT,
    MODEL_IDS,
    ModelSpec,
    load_model_registry,
)

__all__ = [
    "BaseEvaluator",
    "DEFAULT_REPO_ROOT",
    "DEFAULT_RESOURCES_ROOT",
    "ImageCalibrationDataReader",
    "MODEL_IDS",
    "ModelSpec",
    "OcrClsEvaluator",
    "OcrDetEvaluator",
    "OcrRecEvaluator",
    "YoloEvaluator",
    "create_evaluator",
    "load_model_registry",
]
