"""Pluggable Trained YOLO `.onnx` Model Manager & Dual-Tier Pre-Labeler.

Features:
- Zero PyTorch dependency: runs directly on `onnxruntime` (CPU / CUDA / DirectML)
  and extracts embedded Ultralytics class names & `imgsz` via
  `InferenceSession.get_modelmeta().custom_metadata_map` or companion `data.yaml`.
- Auto-discovers `best.onnx` in `BAAS_Cpp/build/*/baas-resources/resource/yolo_models/`,
  `BAAS_Cpp/build/*/resource/yolo_models/`, `<battle_root>/models/`, and
  `%LOCALAPPDATA%/baas-battle-annotator/yolo_models/`, plus user-registered paths.
- Supports both `BAAS_Cpp` `baas_topleft_640` (`BAAS_yolo.cpp:63-79` top-left `(0,0)`
  zero-pad) and standard Ultralytics `ultralytics_letterbox_640` (`(0, 140)` center
  letterbox), as well as YOLOv8/v11 `[1, 4+nc, N]` and end-to-end `[1, max_det, 6]`
  output heads.
- Maps model class names **by canonical string** into dataset `yolo_classes.yaml` IDs,
  separating Tier-A locked in-formation boxes from Tier-B class-agnostic chibi proposals
  for the 57 unregistered students.
"""

from __future__ import annotations

import ast
import hashlib
import json
import os
import threading
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np
import yaml

try:
    import onnxruntime as ort
except ImportError:  # pragma: no cover
    ort = None  # type: ignore[assignment]


def default_appdata_dir(explicit_dir: Path | str | None = None) -> Path:
    if explicit_dir is not None:
        return Path(explicit_dir)
    env_dir = os.environ.get("BAAS_ANNOTATOR_APPDATA")
    if env_dir:
        return Path(env_dir)
    base = os.environ.get("LOCALAPPDATA") or os.environ.get("APPDATA") or os.path.expanduser("~/.config")
    return Path(base) / "baas-battle-annotator"


def _parse_class_names_any(raw: Any) -> Dict[int, str]:
    if isinstance(raw, Mapping):
        return {int(k): str(v) for k, v in raw.items()}
    if isinstance(raw, (list, tuple)):
        return {idx: str(v) for idx, v in enumerate(raw)}
    if isinstance(raw, str) and raw.strip():
        parsed = ast.literal_eval(raw)
        return _parse_class_names_any(parsed)
    return {}


def _load_yaml_names(yaml_path: Optional[Path]) -> Dict[int, str]:
    if yaml_path is None or not yaml_path.is_file():
        return {}
    doc = yaml.safe_load(yaml_path.read_text(encoding="utf-8")) or {}
    return _parse_class_names_any(doc.get("names", {}))


def _vectorized_nms_xyxy(
    boxes_xyxy: np.ndarray,
    scores: np.ndarray,
    iou_threshold: float,
) -> np.ndarray:
    """Fast NumPy greedy NMS returning kept indices in descending score order."""
    if len(boxes_xyxy) == 0:
        return np.empty((0,), dtype=np.int64)
    x1 = boxes_xyxy[:, 0]
    y1 = boxes_xyxy[:, 1]
    x2 = boxes_xyxy[:, 2]
    y2 = boxes_xyxy[:, 3]
    areas = np.maximum(0.0, x2 - x1) * np.maximum(0.0, y2 - y1)
    order = scores.argsort()[::-1]
    keep: List[int] = []

    while order.size > 0:
        i = int(order[0])
        keep.append(i)
        if order.size == 1:
            break
        rest = order[1:]
        xx1 = np.maximum(x1[i], x1[rest])
        yy1 = np.maximum(y1[i], y1[rest])
        xx2 = np.minimum(x2[i], x2[rest])
        yy2 = np.minimum(y2[i], y2[rest])
        w = np.maximum(0.0, xx2 - xx1)
        h = np.maximum(0.0, yy2 - yy1)
        inter = w * h
        union = areas[i] + areas[rest] - inter
        iou = np.where(union > 1e-9, inter / union, 0.0)
        order = rest[iou <= iou_threshold]

    return np.asarray(keep, dtype=np.int64)


@dataclass
class YoloCheckpointInfo:
    model_id: str
    name: str
    onnx_path: Path
    yaml_path: Optional[Path] = None
    preprocess_mode: str = "baas_topleft_640"  # "baas_topleft_640" | "ultralytics_letterbox_640"
    input_size: Tuple[int, int] = (640, 640)  # (height, width)
    class_names: Dict[int, str] = field(default_factory=dict)
    is_fp16: bool = False
    is_default: bool = False

    def to_dict(self) -> Dict[str, Any]:
        ordered_names = [v for _, v in sorted(self.class_names.items())]
        return {
            "model_id": self.model_id,
            "name": self.name,
            "onnx_path": str(self.onnx_path),
            "yaml_path": str(self.yaml_path) if self.yaml_path else None,
            "preprocess_mode": self.preprocess_mode,
            "input_size": [int(self.input_size[0]), int(self.input_size[1])],
            "num_classes": len(self.class_names),
            "class_names": ordered_names,
            "class_map": {int(k): v for k, v in sorted(self.class_names.items())},
            "file_size_bytes": self.onnx_path.stat().st_size if self.onnx_path.is_file() else 0,
            "is_fp16": self.is_fp16,
            "is_default": self.is_default,
        }


class YoloModelManager:
    """Manages discovery, registration, caching, and inference of trained YOLO `.onnx` models."""

    def __init__(
        self,
        battle_root: Path | str | None = None,
        appdata_dir: Path | str | None = None,
    ) -> None:
        self.battle_root = Path(battle_root) if battle_root else None
        self.appdata_dir = default_appdata_dir(appdata_dir)
        self._registry_path = self.appdata_dir / "yolo_models.json"
        self._models: Dict[str, YoloCheckpointInfo] = {}
        self._sessions: Dict[str, Any] = {}
        self._lock = threading.Lock()
        self._refresh_discovery()

    def set_battle_root(self, battle_root: Path | str | None) -> None:
        self.battle_root = Path(battle_root) if battle_root else None
        self._refresh_discovery()

    def _candidate_onnx_files(self) -> List[Tuple[Path, str]]:
        """Return `(onnx_path, preferred_preprocess)` candidates."""
        found: List[Tuple[Path, str]] = []
        # 1. BAAS_Cpp build trees (`apps/tools/battle_recorder/python` -> parents[3] == BAAS_Cpp root)
        here = Path(__file__).resolve()
        for anc in here.parents:
            build_dir = anc / "build"
            if build_dir.is_dir():
                for pat in (
                    "*/baas-resources/resource/yolo_models/*.onnx",
                    "*/resource/yolo_models/*.onnx",
                    "*/bin/resource/yolo_models/*.onnx",
                    "resource/yolo_models/*.onnx",
                ):
                    for p in sorted(build_dir.glob(pat)):
                        if p.is_file():
                            found.append((p, "baas_topleft_640"))
                break

        # 2. `<battle_root>/models/*.onnx` (optional local drop-in checkpoints)
        if self.battle_root is not None and (self.battle_root / "models").is_dir():
            for p in sorted((self.battle_root / "models").glob("*.onnx")):
                if p.is_file():
                    found.append((p, "ultralytics_letterbox_640"))

        # 3. `%LOCALAPPDATA%/baas-battle-annotator/yolo_models/*.onnx`
        user_models_dir = self.appdata_dir / "yolo_models"
        if user_models_dir.is_dir():
            for p in sorted(user_models_dir.glob("*.onnx")):
                if p.is_file():
                    found.append((p, "ultralytics_letterbox_640"))

        return found

    @staticmethod
    def _file_fingerprint(path: Path) -> str:
        st = path.stat()
        h = hashlib.sha256()
        h.update(str(st.st_size).encode("utf-8"))
        with path.open("rb") as f:
            h.update(f.read(65536))
        return h.hexdigest()[:12]

    def _inspect_onnx(
        self,
        onnx_path: Path,
        yaml_path: Optional[Path] = None,
        preprocess_mode: str = "auto",
    ) -> Tuple[Tuple[int, int], Dict[int, str], bool, str, Any]:
        if not onnx_path.is_file():
            raise FileNotFoundError(f"ONNX checkpoint not found: {onnx_path}")

        sibling_yaml = yaml_path
        if sibling_yaml is None:
            for cand_name in ("data.yaml", "yolo_classes.yaml", f"{onnx_path.stem}.yaml"):
                cand = onnx_path.parent / cand_name
                if cand.is_file():
                    sibling_yaml = cand
                    break

        names = _load_yaml_names(sibling_yaml)
        input_hw = (640, 640)
        is_fp16 = "fp16" in onnx_path.stem.lower() or "half" in onnx_path.stem.lower()
        sess = None

        if ort is not None and not is_fp16:
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = min(4, os.cpu_count() or 2)
            sess = ort.InferenceSession(str(onnx_path), sess_options=opts, providers=["CPUExecutionProvider"])
            inp = sess.get_inputs()[0]
            is_fp16 = "float16" in str(inp.type).lower()
            shp = inp.shape
            if len(shp) == 4 and isinstance(shp[2], int) and isinstance(shp[3], int) and shp[2] > 0 and shp[3] > 0:
                input_hw = (int(shp[2]), int(shp[3]))

            meta = sess.get_modelmeta().custom_metadata_map or {}
            if not names and "names" in meta:
                names = _parse_class_names_any(meta["names"])
            if "imgsz" in meta:
                try:
                    imsz = ast.literal_eval(meta["imgsz"])
                    if isinstance(imsz, (list, tuple)) and len(imsz) >= 2:
                        input_hw = (int(imsz[0]), int(imsz[1]))
                except Exception:
                    pass

        resolved_pre = preprocess_mode
        if resolved_pre not in ("baas_topleft_640", "ultralytics_letterbox_640"):
            resolved_pre = (
                "baas_topleft_640"
                if "resource" in str(onnx_path).replace("\\", "/") and "yolo_models" in str(onnx_path)
                else "ultralytics_letterbox_640"
            )
        return input_hw, names, is_fp16, resolved_pre, sess

    def _refresh_discovery(self) -> None:
        seen_fps: set[str] = set()
        discovered: Dict[str, YoloCheckpointInfo] = {}

        # Load persisted user registrations first
        if self._registry_path.is_file():
            try:
                saved = json.loads(self._registry_path.read_text(encoding="utf-8"))
                for entry in saved.get("models", []):
                    op = Path(entry["onnx_path"])
                    if not op.is_file():
                        continue
                    yp = Path(entry["yaml_path"]) if entry.get("yaml_path") else None
                    fp = self._file_fingerprint(op)
                    seen_fps.add(fp)
                    ihw, names, is_fp16, pre, _ = self._inspect_onnx(
                        op, yp, entry.get("preprocess_mode", "auto")
                    )
                    mid = str(entry.get("model_id") or f"{op.stem}_{fp[:8]}")
                    discovered[mid] = YoloCheckpointInfo(
                        model_id=mid,
                        name=str(entry.get("name") or op.name),
                        onnx_path=op,
                        yaml_path=yp,
                        preprocess_mode=pre,
                        input_size=ihw,
                        class_names=names,
                        is_fp16=is_fp16,
                    )
            except Exception:
                pass

        for op, pref_pre in self._candidate_onnx_files():
            if "fp16" in op.stem.lower():
                continue  # Prefer universal FP32 checkpoints on CPU/cross-platform ORT
            try:
                fp = self._file_fingerprint(op)
                if fp in seen_fps:
                    continue
                seen_fps.add(fp)
                ihw, names, is_fp16, pre, _ = self._inspect_onnx(op, None, pref_pre)
                mid = "baas_best_v1" if (op.name == "best.onnx" and "baas_best_v1" not in discovered) else f"{op.stem}_{fp[:8]}"
                discovered[mid] = YoloCheckpointInfo(
                    model_id=mid,
                    name=f"{op.name} ({len(names)} cls)" if names else op.name,
                    onnx_path=op,
                    yaml_path=(op.parent / "data.yaml") if (op.parent / "data.yaml").is_file() else None,
                    preprocess_mode=pre,
                    input_size=ihw,
                    class_names=names,
                    is_fp16=is_fp16,
                )
            except Exception:
                continue

        # Mark default checkpoint (prefer `baas_best_v1` or the model with highest class count)
        if discovered:
            default_id = (
                "baas_best_v1"
                if "baas_best_v1" in discovered
                else max(discovered.values(), key=lambda m: len(m.class_names)).model_id
            )
            for mid, info in discovered.items():
                info.is_default = mid == default_id

        with self._lock:
            self._models = discovered

    def list_models(self) -> List[Dict[str, Any]]:
        with self._lock:
            items = list(self._models.values())
        items.sort(key=lambda m: (0 if m.is_default else 1, -len(m.class_names), m.model_id))
        return [m.to_dict() for m in items]

    def get_model_info(self, model_id: Optional[str] = None, onnx_path: Path | str | None = None) -> YoloCheckpointInfo:
        if onnx_path is not None:
            p = Path(onnx_path).resolve()
            with self._lock:
                for m in self._models.values():
                    if m.onnx_path.resolve() == p:
                        return m
            reg = self.register_model(p)
            with self._lock:
                return self._models[reg["model_id"]]

        with self._lock:
            if not self._models:
                raise RuntimeError("No YOLO .onnx checkpoints discovered or registered.")
            if model_id and model_id in self._models:
                return self._models[model_id]
            for m in self._models.values():
                if m.is_default:
                    return m
            return next(iter(self._models.values()))

    def register_model(
        self,
        onnx_path: Path | str,
        yaml_path: Path | str | None = None,
        name: Optional[str] = None,
        preprocess_mode: str = "auto",
        model_id: Optional[str] = None,
    ) -> Dict[str, Any]:
        op = Path(onnx_path).resolve()
        yp = Path(yaml_path).resolve() if yaml_path else None
        ihw, names, is_fp16, pre, sess = self._inspect_onnx(op, yp, preprocess_mode)
        fp = self._file_fingerprint(op)
        mid = model_id or f"{op.stem}_{fp[:8]}"
        info = YoloCheckpointInfo(
            model_id=mid,
            name=name or (f"{op.name} ({len(names)} cls)" if names else op.name),
            onnx_path=op,
            yaml_path=yp,
            preprocess_mode=pre,
            input_size=ihw,
            class_names=names,
            is_fp16=is_fp16,
            is_default=not bool(self._models),
        )
        with self._lock:
            self._models[mid] = info
            if sess is not None:
                self._sessions[mid] = sess
            self._persist_registry_locked()
        return info.to_dict()

    def _persist_registry_locked(self) -> None:
        self.appdata_dir.mkdir(parents=True, exist_ok=True)
        payload = {"models": [m.to_dict() for m in self._models.values()]}
        tmp = self._registry_path.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp, self._registry_path)

    def _get_session(self, info: YoloCheckpointInfo) -> Any:
        if ort is None:
            raise RuntimeError("onnxruntime is not installed in this Python environment.")
        with self._lock:
            sess = self._sessions.get(info.model_id)
        if sess is not None:
            return sess
        opts = ort.SessionOptions()
        opts.intra_op_num_threads = min(4, os.cpu_count() or 2)
        sess = ort.InferenceSession(str(info.onnx_path), sess_options=opts, providers=["CPUExecutionProvider"])
        with self._lock:
            self._sessions[info.model_id] = sess
        return sess

    @staticmethod
    def preprocess_bgr(
        frame_bgr: np.ndarray,
        input_hw: Tuple[int, int] = (640, 640),
        preprocess_mode: str = "baas_topleft_640",
        fp16: bool = False,
    ) -> Tuple[np.ndarray, float, float, float]:
        """Preprocess BGR frame to `[1, 3, H_in, W_in]` tensor and return `(blob, scale, pad_x, pad_y)`."""
        in_h, in_w = frame_bgr.shape[:2]
        dst_h, dst_w = int(input_hw[0]), int(input_hw[1])
        rgb = cv2.cvtColor(frame_bgr, cv2.COLOR_BGR2RGB)

        if preprocess_mode == "baas_topleft_640":
            # Exact port of BAAS_Yolo_v8::preprocess_input_image (BAAS_yolo.cpp:62-80)
            if in_w >= in_h:
                resize_scale = float(in_w) / float(dst_w)
                new_w = dst_w
                new_h = max(1, int(float(in_h) / resize_scale))
            else:
                resize_scale = float(in_h) / float(dst_h)
                new_w = max(1, int(float(in_w) / resize_scale))
                new_h = dst_h
            resized = cv2.resize(rgb, (new_w, new_h), interpolation=cv2.INTER_LINEAR)
            canvas = np.zeros((dst_h, dst_w, 3), dtype=np.uint8)
            canvas[:new_h, :new_w] = resized
            pad_x, pad_y = 0.0, 0.0
        else:
            # Standard Ultralytics center LetterBox (114 grey fill)
            r = min(float(dst_w) / float(in_w), float(dst_h) / float(in_h))
            resize_scale = 1.0 / r
            new_w = max(1, int(round(in_w * r)))
            new_h = max(1, int(round(in_h * r)))
            resized = cv2.resize(rgb, (new_w, new_h), interpolation=cv2.INTER_LINEAR)
            canvas = np.full((dst_h, dst_w, 3), 114, dtype=np.uint8)
            px = (dst_w - new_w) // 2
            py = (dst_h - new_h) // 2
            canvas[py : py + new_h, px : px + new_w] = resized
            pad_x, pad_y = float(px), float(py)

        dtype = np.float16 if fp16 else np.float32
        chw = np.transpose(canvas, (2, 0, 1)).astype(dtype) / dtype(255.0)
        return np.expand_dims(chw, axis=0), resize_scale, pad_x, pad_y

    def infer_frame(
        self,
        frame_bgr: np.ndarray,
        *,
        model_id: Optional[str] = None,
        onnx_path: Path | str | None = None,
        dataset_classes: Sequence[str] = (),
        formation: Sequence[str] = (),
        enemy_formation: Sequence[str] = (),
        allow_all_students: bool = False,
        known_students: Optional[set[str]] = None,
        conf_threshold: float = 0.55,
        agnostic_fallback_conf: float = 0.0,
        iou_threshold: float = 0.45,
        nms_mode: str = "group",
    ) -> Dict[str, List[Dict[str, Any]]]:
        """Run YOLO inference on 1 frame, returning Tier-A locked boxes & Tier-B agnostic proposals."""
        info = self.get_model_info(model_id=model_id, onnx_path=onnx_path)
        sess = self._get_session(info)
        inp_name = sess.get_inputs()[0].name
        img_h, img_w = frame_bgr.shape[:2]

        blob, resize_scale, pad_x, pad_y = self.preprocess_bgr(
            frame_bgr,
            input_hw=info.input_size,
            preprocess_mode=info.preprocess_mode,
            fp16=info.is_fp16,
        )
        raw_out = sess.run(None, {inp_name: blob})[0]
        arr = np.asarray(raw_out, dtype=np.float32)
        if arr.ndim == 3:
            arr = arr[0]

        min_floor = (
            min(conf_threshold, agnostic_fallback_conf)
            if agnostic_fallback_conf > 0.0
            else conf_threshold
        )

        # Parse either end-to-end `[max_det, 6]` (`x1,y1,x2,y2,conf,cls`) or anchor-free `[4+nc, N]`
        if arr.ndim == 2 and arr.shape[1] == 6 and arr.shape[0] <= 1000:
            keep_mask = arr[:, 4] >= min_floor
            sub = arr[keep_mask]
            x1 = np.clip((sub[:, 0] - pad_x) * resize_scale, 0.0, float(img_w))
            y1 = np.clip((sub[:, 1] - pad_y) * resize_scale, 0.0, float(img_h))
            x2 = np.clip((sub[:, 2] - pad_x) * resize_scale, 0.0, float(img_w))
            y2 = np.clip((sub[:, 3] - pad_y) * resize_scale, 0.0, float(img_h))
            scores = sub[:, 4]
            cls_ids = sub[:, 5].astype(np.int32)
        else:
            # `[4+nc, 8400]` -> transpose to `[8400, 4+nc]`
            if arr.shape[0] < arr.shape[1] and arr.shape[0] <= 512:
                arr = arr.T
            cls_scores = arr[:, 4:]
            if cls_scores.shape[1] == 0:
                return {"tier_a": [], "tier_b": []}
            best_cls = np.argmax(cls_scores, axis=1).astype(np.int32)
            best_scores = cls_scores[np.arange(len(arr)), best_cls]
            mask = best_scores >= min_floor
            if not np.any(mask):
                return {"tier_a": [], "tier_b": []}
            sub = arr[mask]
            scores = best_scores[mask]
            cls_ids = best_cls[mask]

            cx_m, cy_m, w_m, h_m = sub[:, 0], sub[:, 1], sub[:, 2], sub[:, 3]
            x1 = np.clip(((cx_m - 0.5 * w_m) - pad_x) * resize_scale, 0.0, float(img_w))
            y1 = np.clip(((cy_m - 0.5 * h_m) - pad_y) * resize_scale, 0.0, float(img_h))
            x2 = np.clip(((cx_m + 0.5 * w_m) - pad_x) * resize_scale, 0.0, float(img_w))
            y2 = np.clip(((cy_m + 0.5 * h_m) - pad_y) * resize_scale, 0.0, float(img_h))

        # Resolution-scaled min-box filter (`stu_h_bar` UI bars are ~4-12 px tall at 1280x720)
        hbar_mcids = [cid for cid, cname in info.class_names.items() if cname == "stu_h_bar"]
        sx = max(float(img_w) / 1280.0, 0.25)
        sy = max(float(img_h) / 720.0, 0.25)
        bw_px = x2 - x1
        bh_px = y2 - y1
        if hbar_mcids:
            is_hbar_pred = np.isin(cls_ids, hbar_mcids)
            min_w = np.where(is_hbar_pred, 16.0 * sx, 8.0 * sx)
            min_h = np.where(is_hbar_pred, 2.5 * sy, 8.0 * sy)
        else:
            min_w = 8.0 * sx
            min_h = 8.0 * sy
        valid_sz = (bw_px >= min_w) & (bh_px >= min_h)
        boxes_xyxy = np.stack([x1, y1, x2, y2], axis=1)[valid_sz]
        scores = scores[valid_sz]
        cls_ids = cls_ids[valid_sz]

        if len(boxes_xyxy) == 0:
            return {"tier_a": [], "tier_b": []}

        # Apply NMS (`group` per-class vs `whole` class-agnostic)
        if nms_mode == "whole":
            kept = _vectorized_nms_xyxy(boxes_xyxy, scores, iou_threshold)
        else:
            kept_list: List[int] = []
            for u_cid in np.unique(cls_ids):
                idx = np.flatnonzero(cls_ids == u_cid)
                sub_keep = _vectorized_nms_xyxy(boxes_xyxy[idx], scores[idx], iou_threshold)
                kept_list.extend(int(idx[k]) for k in sub_keep)
            kept = np.asarray(sorted(kept_list, key=lambda k: float(-scores[k])), dtype=np.int64)

        ds_id_by_name = {str(name): idx for idx, name in enumerate(dataset_classes)}
        formation_set = set(formation) | set(enemy_formation)

        tier_a: List[Dict[str, Any]] = []
        tier_b_raw: List[Tuple[np.ndarray, float, str]] = []

        for k in kept:
            mcid = int(cls_ids[k])
            sc = float(scores[k])
            mname = info.class_names.get(mcid, f"class_{mcid}")
            bx1, by1, bx2, by2 = boxes_xyxy[k]
            cx_n = float(np.clip(((bx1 + bx2) * 0.5) / img_w, 0.0, 1.0))
            cy_n = float(np.clip(((by1 + by2) * 0.5) / img_h, 0.0, 1.0))
            w_n = float(np.clip((bx2 - bx1) / img_w, 0.0, 1.0))
            h_n = float(np.clip((by2 - by1) / img_h, 0.0, 1.0))

            is_hbar = mname == "stu_h_bar"
            is_allowed_student = bool(allow_all_students and known_students and mname in known_students)
            in_form = (
                is_hbar
                or (not formation_set and not allow_all_students)
                or (mname in formation_set)
                or is_allowed_student
            )
            ds_cid = ds_id_by_name.get(mname)
            if in_form and sc >= conf_threshold and (is_hbar or ds_cid is not None or mname in formation_set or is_allowed_student):
                box_entry: Dict[str, Any] = {
                    "cx": round(cx_n, 6),
                    "cy": round(cy_n, 6),
                    "w": round(w_n, 6),
                    "h": round(h_n, 6),
                    "conf": round(sc, 4),
                    "cls_name": mname,
                }
                if ds_cid is not None:
                    box_entry["cls_id"] = int(ds_cid)
                tier_a.append(box_entry)
            elif agnostic_fallback_conf > 0.0 and sc >= agnostic_fallback_conf and not is_hbar:
                tier_b_raw.append((boxes_xyxy[k], sc, mname))

        # Deduplicate Tier-B class-agnostic proposals against each other AND against Tier-A boxes
        tier_b: List[Dict[str, Any]] = []
        if tier_b_raw:
            tb_xyxy = np.stack([r[0] for r in tier_b_raw], axis=0)
            tb_sc = np.asarray([r[1] for r in tier_b_raw], dtype=np.float32)
            tb_keep = _vectorized_nms_xyxy(tb_xyxy, tb_sc, 0.45)

            ta_xyxy = (
                np.asarray(
                    [
                        [
                            (b["cx"] - 0.5 * b["w"]) * img_w,
                            (b["cy"] - 0.5 * b["h"]) * img_h,
                            (b["cx"] + 0.5 * b["w"]) * img_w,
                            (b["cy"] + 0.5 * b["h"]) * img_h,
                        ]
                        for b in tier_a
                    ],
                    dtype=np.float32,
                )
                if tier_a
                else np.empty((0, 4), dtype=np.float32)
            )

            for k in tb_keep:
                bx1, by1, bx2, by2 = tb_xyxy[k]
                if len(ta_xyxy) > 0:
                    xx1 = np.maximum(bx1, ta_xyxy[:, 0])
                    yy1 = np.maximum(by1, ta_xyxy[:, 1])
                    xx2 = np.minimum(bx2, ta_xyxy[:, 2])
                    yy2 = np.minimum(by2, ta_xyxy[:, 3])
                    inter = np.maximum(0.0, xx2 - xx1) * np.maximum(0.0, yy2 - yy1)
                    area_b = max(1.0, (bx2 - bx1) * (by2 - by1))
                    area_a = np.maximum(1.0, (ta_xyxy[:, 2] - ta_xyxy[:, 0]) * (ta_xyxy[:, 3] - ta_xyxy[:, 1]))
                    ious = inter / (area_b + area_a - inter)
                    if float(ious.max()) >= 0.40:
                        continue
                tier_b.append(
                    {
                        "cx": round(float(((bx1 + bx2) * 0.5) / img_w), 6),
                        "cy": round(float(((by1 + by2) * 0.5) / img_h), 6),
                        "w": round(float((bx2 - bx1) / img_w), 6),
                        "h": round(float((by2 - by1) / img_h), 6),
                        "conf": round(float(tb_sc[k]), 4),
                        "raw_model_cls_name": tier_b_raw[k][2],
                        "is_unassigned_proposal": True,
                    }
                )

        return {"tier_a": tier_a, "tier_b": tier_b}
