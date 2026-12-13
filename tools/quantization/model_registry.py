"""Model registry for active FP32 ONNX models in BAAS_Cpp."""

from __future__ import annotations

from dataclasses import dataclass, field
import json
from pathlib import Path
from typing import Dict, Optional, Tuple


MODEL_IDS: Tuple[str, ...] = (
    "yolo-best",
    "ocr-det-v4",
    "ocr-det-v3",
    "ocr-cls",
    "ocr-rec-zh-cn",
    "ocr-rec-zh-tw",
    "ocr-rec-en-us",
    "ocr-rec-ja-jp",
    "ocr-rec-ko-kr",
    "ocr-rec-auto-fight-digits",
)

DEFAULT_REPO_ROOT = Path(r"D:\github\BAAS_Cpp")
DEFAULT_RESOURCES_ROOT = Path(
    r"D:\github\BAAS_Cpp\build\conan-windows-msvc-release-baas\baas-resources\resource"
)

YOLO_GATES: Dict[str, float] = {
    "precision_drop": 0.005,
    "recall_drop": 0.005,
    "map50_drop": 0.005,
    "worst_class_recall_drop": 0.015,
}

OCR_DET_GATES: Dict[str, float] = {
    "precision_drop": 0.005,
    "recall_drop": 0.005,
    "hmean_drop": 0.005,
}

OCR_CLS_GATES: Dict[str, float] = {
    "precision_drop": 0.002,
    "recall_drop": 0.002,
    "accuracy_drop": 0.002,
}

OCR_REC_GATES: Dict[str, float] = {
    "char_precision_drop": 0.005,
    "char_recall_drop": 0.005,
    "one_minus_cer_drop": 0.005,
    "exact_match_drop": 0.010,
}

OCR_REC_EN_US_GATES: Dict[str, float] = {
    "char_precision_drop": 0.005,
    "char_recall_drop": 0.005,
    "one_minus_cer_drop": 0.005,
    "exact_match_drop": 0.010,
    "battle_digits_exact_drop": 0.0,
}


@dataclass
class ModelSpec:
    """Specification and acceptance gates for a single BAAS_Cpp ONNX model."""

    model_id: str
    task: str
    onnx_path: Path
    dict_path: Optional[Path] = None
    yaml_path: Optional[Path] = None
    lang: Optional[str] = None
    gates: Dict[str, float] = field(default_factory=dict)


def load_model_registry(
    repo_root: Path = DEFAULT_REPO_ROOT,
    resources_root: Path = DEFAULT_RESOURCES_ROOT,
) -> Dict[str, ModelSpec]:
    """Load active FP32 ModelSpec entries from BAAS_Cpp resource/static.json.

    Args:
        repo_root: Root directory of the BAAS_Cpp repository containing resource/static.json.
        resources_root: Root directory containing yolo_models/ and ocr_models/.

    Returns:
        Ordered mapping from model_id (subset of MODEL_IDS) to ModelSpec.
        ``ocr-cls`` is registered only when ``cls`` is configured in static.json.
    """
    repo_root = Path(repo_root)
    resources_root = Path(resources_root)

    static_json_path = repo_root / "resource" / "static.json"
    if not static_json_path.is_file():
        raise FileNotFoundError(f"BAAS_Cpp static.json not found: {static_json_path}")

    with static_json_path.open("r", encoding="utf-8") as fh:
        static_cfg = json.load(fh)

    yolo_models_cfg = static_cfg["BAAS"]["auto_fight"]["yolo"]["models"]
    ocr_models_cfg = static_cfg["ocr_model_name"]

    yolo_best_cfg = yolo_models_cfg["best.onnx"]
    yolo_dir = resources_root / "yolo_models"
    ocr_dir = resources_root / "ocr_models"

    det_v4_name = str(ocr_models_cfg.get("zh-cn", {}).get("det") or "").strip()
    det_v3_name = str(ocr_models_cfg.get("en-us", {}).get("det") or "").strip()
    cls_name = str(ocr_models_cfg.get("zh-cn", {}).get("cls") or "").strip()

    specs: Dict[str, ModelSpec] = {
        "yolo-best": ModelSpec(
            model_id="yolo-best",
            task="yolo",
            onnx_path=yolo_dir / "best.onnx",
            dict_path=None,
            yaml_path=yolo_dir / yolo_best_cfg["yaml_path"],
            lang=None,
            gates=dict(YOLO_GATES),
        ),
    }

    if det_v4_name:
        specs["ocr-det-v4"] = ModelSpec(
            model_id="ocr-det-v4",
            task="ocr_det",
            onnx_path=ocr_dir / det_v4_name,
            dict_path=None,
            yaml_path=None,
            lang="zh-cn",
            gates=dict(OCR_DET_GATES),
        )
    if det_v3_name and det_v3_name != det_v4_name:
        specs["ocr-det-v3"] = ModelSpec(
            model_id="ocr-det-v3",
            task="ocr_det",
            onnx_path=ocr_dir / det_v3_name,
            dict_path=None,
            yaml_path=None,
            lang=None,
            gates=dict(OCR_DET_GATES),
        )
    if cls_name:
        specs["ocr-cls"] = ModelSpec(
            model_id="ocr-cls",
            task="ocr_cls",
            onnx_path=ocr_dir / cls_name,
            dict_path=None,
            yaml_path=None,
            lang=None,
            gates=dict(OCR_CLS_GATES),
        )

    rec_lang_pairs = (
        ("ocr-rec-zh-cn", "zh-cn"),
        ("ocr-rec-zh-tw", "zh-tw"),
        ("ocr-rec-en-us", "en-us"),
        ("ocr-rec-ja-jp", "ja-jp"),
        ("ocr-rec-ko-kr", "ko-kr"),
    )
    for model_id, lang in rec_lang_pairs:
        lang_cfg = ocr_models_cfg[lang]
        gates = dict(OCR_REC_EN_US_GATES if lang == "en-us" else OCR_REC_GATES)
        specs[model_id] = ModelSpec(
            model_id=model_id,
            task="ocr_rec",
            onnx_path=ocr_dir / lang_cfg["rec"],
            dict_path=ocr_dir / lang_cfg["dict"],
            yaml_path=None,
            lang=lang,
            gates=gates,
        )

    if "auto_fight_digits" in ocr_models_cfg:
        af_cfg = ocr_models_cfg["auto_fight_digits"]
        specs["ocr-rec-auto-fight-digits"] = ModelSpec(
            model_id="ocr-rec-auto-fight-digits",
            task="ocr_rec",
            onnx_path=ocr_dir / af_cfg["rec"],
            dict_path=ocr_dir / af_cfg["dict"],
            yaml_path=None,
            lang="auto_fight_digits",
            gates=dict(OCR_REC_EN_US_GATES),
        )

    return {model_id: specs[model_id] for model_id in MODEL_IDS if model_id in specs}
