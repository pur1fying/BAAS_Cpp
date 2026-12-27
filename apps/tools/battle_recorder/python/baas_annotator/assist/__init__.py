"""Unified AI-Assisted Labeling & Automated QA Facade (`baas_annotator.assist`).

Consumed by `baas_annotator/server.py` and `baas_annotator/mcp_cli.py`:
- `AssistService`:
  - `resolve_formation_roles(formation, yolo_classes)`
  - `list_yolo_models()` / `register_yolo_model(...)`
  - `get_vlm_config()` / `update_vlm_config(...)`
  - `render_inspection_view(...)` (V1–V4 cached WebPs, `< 2 KB` metadata return)
  - `run_assist_task(...)` (`onnx_prelabel`, `vlm_ground_boxes`, `track_boxes_4dof`,
    `detect_noncombat_spans`, `qa_deterministic_scan`)
"""

from __future__ import annotations

import hashlib
import sys
from pathlib import Path
from typing import Any, Callable, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np
import yaml

from ..models import (
    RevisionConflictError,
    ValidationFailureError,
    detect_has_enemy_students,
    parse_formation_field,
    read_sample_metadata_custom_data,
    sha256_file,
)
from .inspection import audit_frames, check_revision, inspect_edges, inspect_high_risk_frames
from .hp_bar_grounder import ground_hp_bars_on_frame, snap_hp_bar_in_roi
from .pixel_review import (
    detect_high_risk_review_targets,
    detect_ui_distractions,
    enhance_crop_clahe,
    inspect_box,
    render_edge_audit_triplet,
)
from .qa_and_views import (
    LABEL_SOURCE_AUTO_PRELABEL,
    LABEL_SOURCE_HUMAN_SKIP,
    LABEL_SOURCE_HUMAN_VERIFIED,
    VALID_MASK_YOLO_BOXES,
    VisualPromptRenderer,
    classify_combat_frame_bgr,
    compute_csr_slice_digest,
    detect_noncombat_spans,
    run_qa_scan,
    save_ai_review_sidecar,
)
from .schaledb import (
    TS_SUMMON_ALLOWLIST,
    SchaleDbCatalog,
    SchaleStudentEntry,
    extract_character_stem,
    get_default_schaledb,
    resolve_formation_roles,
)
from .tracker_4dof import BoxTracker4DoF, SeedBox, TrackedBox, box_iou_norm, filter_boxes_by_class_filter
from .vlm_grounder import (
    EXTERIOR_RULER_PAD_PX,
    VlmConfigManager,
    VlmGrounder,
    VlmProfile,
    add_exterior_ruler_14px,
    backproject_stage2_box_to_yolo,
    compute_stage2_roi_window,
    mask_combat_hud_for_vlm,
    parse_vlm_box_to_px,
    tighten_box_grabcut,
)
from .yolo_manager import YoloCheckpointInfo, YoloModelManager, default_appdata_dir

__all__ = [
    "AssistService",
    "BoxTracker4DoF",
    "EXTERIOR_RULER_PAD_PX",
    "SchaleDbCatalog",
    "SchaleStudentEntry",
    "SeedBox",
    "TS_SUMMON_ALLOWLIST",
    "TrackedBox",
    "VisualPromptRenderer",
    "VlmConfigManager",
    "VlmGrounder",
    "VlmProfile",
    "YoloCheckpointInfo",
    "YoloModelManager",
    "add_exterior_ruler_14px",
    "backproject_stage2_box_to_yolo",
    "box_iou_norm",
    "classify_combat_frame_bgr",
    "compute_csr_slice_digest",
    "compute_stage2_roi_window",
    "default_appdata_dir",
    "detect_high_risk_review_targets",
    "detect_noncombat_spans",
    "detect_ui_distractions",
    "enhance_crop_clahe",
    "extract_character_stem",
    "filter_boxes_by_class_filter",
    "get_default_schaledb",
    "ground_hp_bars_on_frame",
    "inspect_box",
    "mask_combat_hud_for_vlm",
    "parse_vlm_box_to_px",
    "render_edge_audit_triplet",
    "resolve_formation_roles",
    "run_qa_scan",
    "save_ai_review_sidecar",
    "snap_hp_bar_in_roi",
    "tighten_box_grabcut",
]


class _SampleAdapter:
    """Normalizes access across either a passed `ColumnarStore` object or disk `McapBattleSample`."""

    def __init__(
        self,
        sample_id: str,
        battle_root: Optional[Path],
        sample_dir: Optional[Path],
        store: Any = None,
    ) -> None:
        self.sample_id = sample_id
        self.battle_root = battle_root
        self.sample_dir = sample_dir or (battle_root / "samples" / sample_id if battle_root else None)
        self._store = store
        self._mcap_sample: Any = None

        self.frame_count: int = 0
        self.width: int = 1280
        self.height: int = 720
        self.slot_count: int = 3
        self.battle_type: str = "unknown"
        self.scene_tags: List[str] = []
        self.formation: List[str] = []
        self.enemy_formation: List[str] = []
        self.has_enemy_students: bool = False
        self.yolo_classes: List[str] = self._load_global_yolo_classes()
        self.label_sha256: str = ""
        self.ref_frame: Optional[np.ndarray] = None

        self.label_source: np.ndarray = np.empty(0, dtype=np.uint8)
        self.valid_mask: np.ndarray = np.empty(0, dtype=np.uint8)
        self.yolo_box_offset: np.ndarray = np.zeros(1, dtype=np.int64)
        self.yolo_cls: np.ndarray = np.empty(0, dtype=np.int32)
        self.yolo_cx: np.ndarray = np.empty(0, dtype=np.float32)
        self.yolo_cy: np.ndarray = np.empty(0, dtype=np.float32)
        self.yolo_w: np.ndarray = np.empty(0, dtype=np.float32)
        self.yolo_h: np.ndarray = np.empty(0, dtype=np.float32)
        self.yolo_conf: np.ndarray = np.empty(0, dtype=np.float32)

        self._bind()
        self.review_sha256 = sha256_file(self.sample_dir / "ai_review.json") if self.sample_dir else ""

    def _load_global_yolo_classes(self) -> List[str]:
        if self.battle_root is not None:
            yp = self.battle_root / "yolo_classes.yaml"
            if yp.is_file():
                doc = yaml.safe_load(yp.read_text(encoding="utf-8")) or {}
                names = doc.get("names", {})
                if isinstance(names, list):
                    return [str(x) for x in names]
                if isinstance(names, Mapping):
                    return [str(v) for _, v in sorted((int(k), v) for k, v in names.items())]
        return []

    def _bind(self) -> None:
        st = self._store
        if st is not None:
            meta = getattr(st, "metadata", None)
            meta_dict = meta if isinstance(meta, Mapping) else {}
            if self.sample_dir is None and getattr(st, "sample_dir", None) is not None:
                self.sample_dir = Path(getattr(st, "sample_dir"))
            self.frame_count = int(getattr(st, "frame_count", 0))
            self.width = int(getattr(st, "width", None) or meta_dict.get("width") or 1280)
            self.height = int(getattr(st, "height", None) or meta_dict.get("height") or 720)
            self.slot_count = int(getattr(st, "slot_count", None) or meta_dict.get("slot_count") or 3)
            self.battle_type = str(getattr(st, "battle_type", None) or meta_dict.get("battle_type") or "unknown")
            self.scene_tags = parse_formation_field(
                getattr(st, "scene_tags", None) if getattr(st, "scene_tags", None) is not None else meta_dict.get("scene_tags")
            )
            self.formation = parse_formation_field(
                getattr(st, "formation", None) if getattr(st, "formation", None) is not None else meta_dict.get("formation")
            )
            self.enemy_formation = parse_formation_field(
                getattr(st, "enemy_formation", None)
                if getattr(st, "enemy_formation", None) is not None
                else meta_dict.get("enemy_formation")
            )
            explicit_has_enemy = getattr(st, "has_enemy_students", None)
            if explicit_has_enemy is None:
                explicit_has_enemy = meta_dict.get("has_enemy_students")
            self.has_enemy_students = bool(explicit_has_enemy) or detect_has_enemy_students(
                battle_type=self.battle_type,
                scene_tags=self.scene_tags,
                enemy_formation=self.enemy_formation,
            )
            local_cls = list(getattr(st, "yolo_class_names", ()) or getattr(st, "yolo_classes", ()) or ())
            if len(local_cls) > len(self.yolo_classes):
                self.yolo_classes = [str(c) for c in local_cls]
            self.label_sha256 = str(getattr(st, "labels_sha256", "") or getattr(st, "label_sha256", ""))
            rf = getattr(st, "ref_frame", None)
            if rf is not None:
                self.ref_frame = np.asarray(rf, dtype=np.int32)
            self.label_source = np.asarray(getattr(st, "label_source", np.zeros(self.frame_count, dtype=np.uint8)), dtype=np.uint8)
            self.valid_mask = np.asarray(getattr(st, "valid_mask", np.zeros(self.frame_count, dtype=np.uint8)), dtype=np.uint8)
            self.yolo_box_offset = np.asarray(
                getattr(st, "yolo_box_offset", np.zeros(self.frame_count + 1, dtype=np.int64)),
                dtype=np.int64,
            )
            self.yolo_cls = np.asarray(getattr(st, "yolo_cls", np.empty(0, dtype=np.int32)), dtype=np.int32)
            self.yolo_cx = np.asarray(getattr(st, "yolo_cx", np.empty(0, dtype=np.float32)), dtype=np.float32)
            self.yolo_cy = np.asarray(getattr(st, "yolo_cy", np.empty(0, dtype=np.float32)), dtype=np.float32)
            self.yolo_w = np.asarray(getattr(st, "yolo_w", np.empty(0, dtype=np.float32)), dtype=np.float32)
            self.yolo_h = np.asarray(getattr(st, "yolo_h", np.empty(0, dtype=np.float32)), dtype=np.float32)
            raw_conf = getattr(st, "yolo_conf", None)
            self.yolo_conf = (
                np.asarray(raw_conf, dtype=np.float32)
                if raw_conf is not None and len(raw_conf) == len(self.yolo_cls)
                else np.ones(len(self.yolo_cls), dtype=np.float32)
            )
            return

        if self.sample_dir is None or not self.sample_dir.is_dir():
            raise FileNotFoundError(f"Sample directory not found for '{self.sample_id}': {self.sample_dir}")

        # Ensure `mcap_dataset_reader` and `baas_battle_recording_pb2` are importable
        py_root = Path(__file__).resolve().parents[2]
        if str(py_root) not in sys.path:
            sys.path.insert(0, str(py_root))
        from sync_battle_index import _ensure_pb2_importable

        _ensure_pb2_importable()
        import baas_battle_recording_pb2 as pb
        from mcap_dataset_reader import McapBattleSample

        cd = read_sample_metadata_custom_data(self.sample_dir)
        if any(self.sample_dir.glob("*.mcap")):
            self._mcap_sample = McapBattleSample(self.sample_dir)
            m = self._mcap_sample.meta
            self.frame_count = int(self._mcap_sample.frame_count)
            self.width = int(m.width or 1280)
            self.height = int(m.height or 720)
            self.slot_count = int(m.slot_count or 3)
            self.battle_type = m.battle_type or str(cd.get("baas.battle_type") or "unknown")
            self.scene_tags = list(m.scene_tags) or parse_formation_field(cd.get("baas.scene_tags"))
            self.formation = list(m.formation) or parse_formation_field(cd.get("baas.formation"))
            self.enemy_formation = parse_formation_field(getattr(m, "enemy_formation", None)) or parse_formation_field(
                cd.get("baas.enemy_formation")
            )
            self.ref_frame = np.asarray(self._mcap_sample.ref_frame, dtype=np.int32)
        elif (self.sample_dir / "metadata.yaml").is_file():
            self.frame_count = int(cd.get("baas.frame_count", 0))
            self.slot_count = int(cd.get("baas.slot_count", 3))
            self.battle_type = str(cd.get("baas.battle_type") or "unknown")
            self.scene_tags = parse_formation_field(cd.get("baas.scene_tags"))
            self.formation = parse_formation_field(cd.get("baas.formation"))
            self.enemy_formation = parse_formation_field(cd.get("baas.enemy_formation"))
        self.has_enemy_students = detect_has_enemy_students(
            battle_type=self.battle_type,
            scene_tags=self.scene_tags,
            enemy_formation=self.enemy_formation,
        )

        lp = self.sample_dir / "labels.pb"
        if lp.is_file():
            raw_bytes = lp.read_bytes()
            self.label_sha256 = hashlib.sha256(raw_bytes).hexdigest()
            tbl = pb.BattleLabelTable()
            tbl.ParseFromString(raw_bytes)
            if self.frame_count == 0:
                self.frame_count = int(tbl.frame_count)
            if len(tbl.yolo_class_names) > len(self.yolo_classes):
                self.yolo_classes = list(tbl.yolo_class_names)
            self.label_source = (
                np.asarray(tbl.label_source, dtype=np.uint8)
                if len(tbl.label_source) == self.frame_count
                else np.zeros(self.frame_count, dtype=np.uint8)
            )
            self.valid_mask = (
                np.asarray(tbl.valid_mask, dtype=np.uint8)
                if len(tbl.valid_mask) == self.frame_count
                else np.zeros(self.frame_count, dtype=np.uint8)
            )
            self.yolo_box_offset = (
                np.asarray(tbl.yolo_box_offset, dtype=np.int64)
                if len(tbl.yolo_box_offset) == self.frame_count + 1
                else np.zeros(self.frame_count + 1, dtype=np.int64)
            )
            self.yolo_cls = np.asarray(tbl.yolo_cls, dtype=np.int32)
            self.yolo_cx = np.asarray(tbl.yolo_cx, dtype=np.float32)
            self.yolo_cy = np.asarray(tbl.yolo_cy, dtype=np.float32)
            self.yolo_w = np.asarray(tbl.yolo_w, dtype=np.float32)
            self.yolo_h = np.asarray(tbl.yolo_h, dtype=np.float32)
            self.yolo_conf = (
                np.asarray(tbl.yolo_conf, dtype=np.float32)
                if len(tbl.yolo_conf) == len(self.yolo_cls)
                else np.ones(len(self.yolo_cls), dtype=np.float32)
            )
        else:
            self.label_source = np.zeros(self.frame_count, dtype=np.uint8)
            self.valid_mask = np.zeros(self.frame_count, dtype=np.uint8)
            self.yolo_box_offset = np.zeros(self.frame_count + 1, dtype=np.int64)

    def close(self) -> None:
        if self._mcap_sample is not None:
            self._mcap_sample.close()
            self._mcap_sample = None

    def __enter__(self) -> "_SampleAdapter":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def get_frame_boxes(self, frame_idx: int) -> List[Dict[str, Any]]:
        if frame_idx < 0 or frame_idx >= self.frame_count or len(self.yolo_box_offset) != self.frame_count + 1:
            return []
        b0, b1 = int(self.yolo_box_offset[frame_idx]), int(self.yolo_box_offset[frame_idx + 1])
        out: List[Dict[str, Any]] = []
        for bi in range(b0, b1):
            cid = int(self.yolo_cls[bi])
            cname = self.yolo_classes[cid] if 0 <= cid < len(self.yolo_classes) else f"class_{cid}"
            out.append(
                {
                    "box_idx": bi - b0,
                    "cls_id": cid,
                    "cls_name": cname,
                    "cx": float(self.yolo_cx[bi]),
                    "cy": float(self.yolo_cy[bi]),
                    "w": float(self.yolo_w[bi]),
                    "h": float(self.yolo_h[bi]),
                    "conf": float(self.yolo_conf[bi]) if bi < len(self.yolo_conf) else 1.0,
                }
            )
        return out

    def read_frame_bgr(self, frame_idx: int) -> Optional[np.ndarray]:
        if frame_idx < 0 or frame_idx >= self.frame_count:
            return None
        if self._store is not None:
            try:
                if hasattr(self._store, "read_frame_bgr"):
                    return self._store.read_frame_bgr(frame_idx)
                if hasattr(self._store, "get_frame_png_bytes"):
                    raw = self._store.get_frame_png_bytes(frame_idx)
                    if raw is not None:
                        return cv2.imdecode(np.frombuffer(raw, dtype=np.uint8), cv2.IMREAD_COLOR)
                mcap = getattr(self._store, "mcap", None) or getattr(self._store, "sample", None) or getattr(self._store, "_mcap_sample", None)
                if mcap is not None and hasattr(mcap, "read_frame_bgr"):
                    return mcap.read_frame_bgr(frame_idx)
            except Exception:
                return None
        if self._mcap_sample is not None:
            return self._mcap_sample.read_frame_bgr(frame_idx)
        return None

    def read_frame_gray(self, frame_idx: int) -> Optional[np.ndarray]:
        bgr = self.read_frame_bgr(frame_idx)
        return cv2.cvtColor(bgr, cv2.COLOR_BGR2GRAY) if bgr is not None else None


class AssistService:
    """High-level facade for YOLO `.onnx` pre-labeling, VLM 2-stage grounding, 4-DoF tracking & QA."""

    def __init__(
        self,
        battle_root: Path | str | None = None,
        appdata_dir: Path | str | None = None,
        catalog_dir: Path | str | None = None,
        vlm_transport_fn: Optional[Callable[..., Dict[str, Any]]] = None,
    ) -> None:
        self.battle_root = Path(battle_root) if battle_root else None
        self.appdata_dir = default_appdata_dir(appdata_dir)
        self.schaledb = SchaleDbCatalog(catalog_dir=catalog_dir, battle_root=self.battle_root)
        self.yolo_manager = YoloModelManager(battle_root=self.battle_root, appdata_dir=self.appdata_dir)
        self.vlm_config = VlmConfigManager(appdata_dir=self.appdata_dir)
        self.vlm_grounder = VlmGrounder(
            config_mgr=self.vlm_config,
            schaledb=self.schaledb,
            transport_fn=vlm_transport_fn,
        )
        self.tracker = BoxTracker4DoF()
        self.renderer = VisualPromptRenderer(appdata_dir=self.appdata_dir, schaledb=self.schaledb)

    def set_battle_root(self, battle_root: Path | str | None) -> None:
        self.battle_root = Path(battle_root) if battle_root else None
        self.yolo_manager.set_battle_root(self.battle_root)

    def resolve_formation_roles(
        self,
        formation: Sequence[str],
        yolo_classes: Sequence[str] | Mapping[str, int] = (),
    ) -> List[Dict[str, Any]]:
        return self.schaledb.resolve_formation_roles(formation=formation, yolo_classes=yolo_classes)

    def list_yolo_models(self) -> List[Dict[str, Any]]:
        return self.yolo_manager.list_models()

    def register_yolo_model(
        self,
        onnx_path: Path | str,
        yaml_path: Path | str | None = None,
        name: Optional[str] = None,
        preprocess_mode: str = "auto",
        model_id: Optional[str] = None,
    ) -> Dict[str, Any]:
        return self.yolo_manager.register_model(
            onnx_path=onnx_path,
            yaml_path=yaml_path,
            name=name,
            preprocess_mode=preprocess_mode,
            model_id=model_id,
        )

    def get_vlm_config(self) -> Dict[str, Any]:
        return self.vlm_config.get_public_config()

    def update_vlm_config(self, payload: Mapping[str, Any]) -> Dict[str, Any]:
        return self.vlm_config.update_config(payload)

    def render_inspection_view(
        self,
        sample_id: str,
        mode: str = "som_frame",
        *,
        battle_root: Path | str | None = None,
        sample_dir: Path | str | None = None,
        store: Any = None,
        frame_idx: int = 0,
        frame_indices: Optional[Sequence[int]] = None,
        span_step: int = 2,
        boxes_override: Optional[Sequence[Mapping[str, Any]]] = None,
        crop_items: Optional[Sequence[Mapping[str, Any]]] = None,
        quality: int = 85,
    ) -> Dict[str, Any]:
        eff_root = Path(battle_root) if battle_root else self.battle_root
        eff_sdir = Path(sample_dir) if sample_dir else None
        with _SampleAdapter(sample_id, eff_root, eff_sdir, store=store) as ad:
            if mode == "formation_header":
                hdr, legend = self.renderer.build_formation_header_image(
                    ad.formation,
                    ad.yolo_classes,
                    enemy_formation=ad.enemy_formation,
                )
                out_path, fbytes = self.renderer._save_webp(hdr, f"v1_hdr_{sample_id}", quality=quality)
                return {
                    "view_id": out_path.stem,
                    "mode": "formation_header",
                    "sample_id": sample_id,
                    "view_path": str(out_path),
                    "file_size_bytes": fbytes,
                    "width": int(hdr.shape[1]),
                    "height": int(hdr.shape[0]),
                    "formation_legend": legend,
                }

            if mode == "crop_grid":
                items = list(crop_items) if crop_items is not None else []
                if not items:
                    # Default: sample up to 24 labeled boxes evenly across the session
                    stride = max(1, ad.frame_count // 12)
                    for t in range(0, ad.frame_count, stride):
                        for b in ad.get_frame_boxes(t):
                            items.append({"frame_idx": t, **b})
                            if len(items) >= 24:
                                break
                        if len(items) >= 24:
                            break
                return self.renderer.render_crop_grid(
                    sample_id=sample_id,
                    crop_items=items,
                    read_frame_fn=ad.read_frame_bgr,
                    formation=ad.formation,
                    enemy_formation=ad.enemy_formation,
                    yolo_classes=ad.yolo_classes,
                    quality=quality,
                )

            if mode == "temporal_strip":
                if frame_indices:
                    f_list = [max(0, min(ad.frame_count - 1, int(f))) for f in frame_indices]
                else:
                    k = max(1, int(span_step))
                    f_list = [
                        max(0, min(ad.frame_count - 1, frame_idx + d * k))
                        for d in (-2, -1, 0, 1, 2)
                    ]
                boxes_map = {f: ad.get_frame_boxes(f) for f in set(f_list)}
                return self.renderer.render_temporal_strip(
                    sample_id=sample_id,
                    frame_indices=f_list,
                    read_frame_fn=ad.read_frame_bgr,
                    boxes_by_frame=boxes_map,
                    quality=quality,
                )

            # Default V2 `som_frame`
            t = max(0, min(ad.frame_count - 1, int(frame_idx)))
            im = ad.read_frame_bgr(t)
            if im is None:
                raise ValidationFailureError("Missing frame. Cannot render an inspection view.")
            boxes = list(boxes_override) if boxes_override is not None else ad.get_frame_boxes(t)
            return self.renderer.render_som_frame(
                sample_id=sample_id,
                frame_idx=t,
                frame_bgr=im,
                boxes=boxes,
                formation=ad.formation,
                enemy_formation=ad.enemy_formation,
                yolo_classes=ad.yolo_classes,
                slot_count=ad.slot_count,
                quality=quality,
            )

    def _partition_protected_and_writable(
        self,
        ad: _SampleAdapter,
        per_frame_boxes: Mapping[int, Sequence[Mapping[str, Any]]],
        rule_id: str,
        reason_prefix: str,
        *,
        force_stage_proposals: bool = False,
        proposed_boxes_by_frame: Optional[Mapping[int, Sequence[Mapping[str, Any]]]] = None,
        dedup_proposal_entities: bool = False,
    ) -> Tuple[List[Dict[str, Any]], List[Dict[str, Any]]]:
        """Enforce `HUMAN_VERIFIED` (`2`) / `HUMAN_SKIP` (`3`) write-protection (`#10` / `#12`)."""
        operations: List[Dict[str, Any]] = []
        diverted_issues: List[Dict[str, Any]] = []
        seen_entities: set[int] = set()
        seen_prop_entities: set[int] = set()

        def _clean_box_list(raw_seq: Sequence[Mapping[str, Any]]) -> List[Dict[str, Any]]:
            out_b: List[Dict[str, Any]] = []
            for b in raw_seq:
                if b.get("is_unassigned_proposal"):
                    continue
                entry: Dict[str, Any] = {
                    "cx": round(float(b["cx"]), 6),
                    "cy": round(float(b["cy"]), 6),
                    "w": round(float(b["w"]), 6),
                    "h": round(float(b["h"]), 6),
                    "conf": round(float(b.get("conf", 0.85)), 4),
                }
                if b.get("cls_id") is not None and int(b["cls_id"]) >= 0:
                    cid = int(b["cls_id"])
                    if cid >= len(ad.yolo_classes) or (b.get("cls_name") and b["cls_name"] != ad.yolo_classes[cid]):
                        raise ValidationFailureError("Candidate class id and name disagree.")
                    entry["cls_id"] = cid
                    entry["cls_name"] = ad.yolo_classes[cid]
                elif b.get("cls_name"):
                    entry["cls_name"] = str(b["cls_name"])
                else:
                    continue
                out_b.append(entry)
            return out_b

        for t, boxes in sorted(per_frame_boxes.items()):
            if t < 0 or t >= ad.frame_count:
                continue
            clean_boxes = _clean_box_list(boxes)
            ghost_boxes = (
                _clean_box_list(proposed_boxes_by_frame[t])
                if proposed_boxes_by_frame is not None and t in proposed_boxes_by_frame
                else clean_boxes
            )

            cur_src = int(ad.label_source[t]) if t < len(ad.label_source) else 0
            if cur_src == LABEL_SOURCE_HUMAN_SKIP:
                continue
            patch_op: Dict[str, Any] = {
                "op": "replace_frame_boxes",
                "frame_idx": int(t),
                "boxes": clean_boxes,
                "expand_duplicate_run": False,
            }

            if force_stage_proposals or cur_src == LABEL_SOURCE_HUMAN_VERIFIED or (
                cur_src == LABEL_SOURCE_AUTO_PRELABEL and ad.yolo_box_offset[t+1] > ad.yolo_box_offset[t]
            ):
                if dedup_proposal_entities and ad.ref_frame is not None and t < len(ad.ref_frame):
                    peid = int(ad.ref_frame[t])
                    if peid >= 0:
                        if peid in seen_prop_entities:
                            continue
                        seen_prop_entities.add(peid)
                digest = compute_csr_slice_digest(
                    ad.yolo_box_offset, ad.yolo_cls, ad.yolo_cx, ad.yolo_cy, ad.yolo_w, ad.yolo_h, t, t
                )
                src_note = (
                    "HUMAN_VERIFIED"
                    if cur_src == LABEL_SOURCE_HUMAN_VERIFIED
                    else f"source={cur_src}"
                )
                signature = hashlib.sha256(repr((digest, patch_op)).encode()).hexdigest()[:16]
                diverted_issues.append(
                    {
                        "id": f"prop-{rule_id.lower().replace('_', '-')}-{t:06d}-{signature}",
                        "rule_id": rule_id,
                        "severity": "info",
                        "status": "open",
                        "target_label_source": cur_src if cur_src in (1, 2) else LABEL_SOURCE_AUTO_PRELABEL,
                        "start_frame": int(t),
                        "end_frame": int(t),
                        "anchor_frame": int(t),
                        "anchor_frame_box_digest": digest,
                        "evidence_view": None,
                        "message": f"{reason_prefix}: frame {t} ({src_note}); {len(ghost_boxes)} candidate boxes.",
                        "proposed_patch": patch_op,
                        "proposed_boxes": ghost_boxes,
                        "stale": False,
                        "resolution_note": "",
                    }
                )
                continue

            if ad.ref_frame is not None and t < len(ad.ref_frame):
                eid = int(ad.ref_frame[t])
                if eid >= 0:
                    if eid in seen_entities:
                        continue
                    seen_entities.add(eid)
            operations.append(patch_op)

        return operations, diverted_issues

    def _persist_staged_issues(
        self,
        ad: _SampleAdapter,
        store: Any,
        sample_id: str,
        issues: List[Dict[str, Any]],
        reviewer: str,
    ) -> Optional[str]:
        if not issues:
            return None
        if store is not None and hasattr(store, "manage_review") and getattr(store, "sample_dir", None) is not None:
            # A repeat scan must neither reopen a dismissed suggestion nor
            # let it prevent new suggestions on other frames from being staged.
            current = store.get_review_report()
            if current["review_sha256"] != ad.review_sha256 or current["labels_sha256"] != ad.label_sha256:
                raise RevisionConflictError("Review or labels changed during candidate generation.")
            known = {item["id"] for item in current["report"]["issues"]}
            issues[:] = [item for item in issues if item["id"] not in known]
            if not issues:
                return None
            store.manage_review(
                op="upsert_issues",
                issues=issues,
                reviewer=reviewer,
                decision="pending",
                expected_labels_sha256=ad.label_sha256,
                expected_review_sha256=ad.review_sha256,
                actor="ai_agent",
            )
            return str(Path(store.sample_dir) / "ai_review.json")
        raise ValidationFailureError("Staging proposals requires a live sample store.")

    def _joint_prelabel(self, ad, store, params, start, end, mode):
        """Merge old labels, visible student detections and independent bars in one proposal."""
        from .joint import collect_candidates

        if params.get("inference_only") and mode != "preview":
            raise ValidationFailureError("Independent inference cannot stage or apply proposals.")
        merged, additions, summary, uncertain = collect_candidates(self, ad, params, start, end)
        if params.get("inference_only"):
            # Never expose missed detections as executable empty replacements.
            return dict(sample_id=ad.sample_id, task="joint_prelabel", status="ok",
                        labels_sha256=ad.label_sha256, commit_mode="preview", summary=summary,
                        operations=[], issues=[], views=[], patch_result=None, sidecar_path=None,
                        independent_predictions=[{"frame_idx": f, "boxes": boxes} for f, boxes in merged.items()],
                        tier_b_proposals=uncertain, requires_human_review=True)
        ops, proposals = self._partition_protected_and_writable(
            ad, merged, "ASSIST_JOINT", "Verify students, bars and omissions",
            force_stage_proposals=mode == "stage_proposals", proposed_boxes_by_frame=additions,
            dedup_proposal_entities=True,
        )
        path = (self._persist_staged_issues(ad, store, ad.sample_id, proposals, "ai-joint")
                if mode == "stage_proposals" else None)
        summary.update(writable_operations=len(ops), staged_proposals=len(proposals) if path else 0)
        return dict(sample_id=ad.sample_id, task="joint_prelabel", status="ok",
                    labels_sha256=ad.label_sha256, commit_mode=mode, summary=summary,
                    operations=ops, issues=proposals, views=[], patch_result=None, sidecar_path=path,
                    tier_b_proposals=uncertain, requires_human_review=True)

    def run_assist_task(
        self,
        sample_id: str,
        task: str,
        params: Optional[Mapping[str, Any]] = None,
        *,
        battle_root: Path | str | None = None,
        sample_dir: Path | str | None = None,
        store: Any = None,
        apply_patch_fn: Optional[Callable[..., Dict[str, Any]]] = None,
    ) -> Dict[str, Any]:
        """Run an assisted-labeling or automated-QA task and return operations / sidecar issues."""
        p = dict(params or {})
        eff_root = Path(battle_root) if battle_root else self.battle_root
        eff_sdir = Path(sample_dir) if sample_dir else None
        raw_cm = str(p.get("commit_mode", "preview")).strip().lower()
        if raw_cm == "write_prelabel":
            commit_mode = "apply_prelabel"
        elif raw_cm == "stage_review_issues":
            commit_mode = "stage_proposals"
        else:
            commit_mode = raw_cm  # "preview" | "stage_proposals" | "apply_prelabel"
        if commit_mode not in ("preview", "stage_proposals", "apply_prelabel"):
            raise ValidationFailureError("Unsupported commit_mode.")
        task_norm = task.strip().lower()

        with _SampleAdapter(sample_id, eff_root, eff_sdir, store=store) as ad:
            check_revision(ad, p)
            if "expected_review_sha256" in p and p["expected_review_sha256"] != ad.review_sha256:
                raise RevisionConflictError("Review changed. Reload before staging suggestions.")
            if task_norm in (
                "inspect_box_edges",
                "audit_annotation_coverage",
                "validate_annotation_batch",
                "detect_high_risk_review_targets",
            ):
                if commit_mode != "preview":
                    raise ValidationFailureError("Inspection is read-only.")
                if task_norm == "inspect_box_edges":
                    return inspect_edges(ad, p)
                if task_norm == "detect_high_risk_review_targets":
                    return inspect_high_risk_frames(ad, p)
                roles = self.resolve_formation_roles(ad.formation, ad.yolo_classes)
                mains = [r["name"] for r in roles if r["role"] == "main"]
                return audit_frames(
                    ad,
                    p,
                    mains,
                    validate=task_norm == "validate_annotation_batch",
                    catalog=self.schaledb,
                    enemy_formation=ad.enemy_formation,
                    has_enemy_students=ad.has_enemy_students,
                )
            f_range = p.get("frame_range")
            if f_range is not None and (not isinstance(f_range, (list, tuple)) or len(f_range) != 2
                    or any(type(f) is not int for f in f_range)
                    or not 0 <= f_range[0] <= f_range[1] < ad.frame_count):
                raise ValidationFailureError("Invalid inclusive frame_range.")
            s_f = max(0, int(f_range[0])) if isinstance(f_range, (list, tuple)) and len(f_range) == 2 else 0
            e_f = (
                min(ad.frame_count - 1, int(f_range[1]))
                if isinstance(f_range, (list, tuple)) and len(f_range) == 2
                else max(0, ad.frame_count - 1)
            )

            if task_norm == "joint_prelabel":
                if commit_mode not in ("preview", "stage_proposals"):
                    raise ValidationFailureError("Joint candidates require visual review. Use preview or stage_proposals.")
                return self._joint_prelabel(ad, store, p, s_f, e_f, commit_mode)

            # 1) Non-combat / EX cut-in span detection
            if task_norm in ("detect_noncombat_spans", "noncombat_scan"):
                scan = detect_noncombat_spans(
                    frame_count=ad.frame_count,
                    read_frame_fn=ad.read_frame_bgr,
                    ref_frame=ad.ref_frame,
                    start_frame=s_f,
                    end_frame=e_f,
                    step_scan=int(p.get("step_scan", 3)),
                )
                ops: List[Dict[str, Any]] = []
                for sp in scan["noncombat_spans"]:
                    if sp["phase"] == "NO_HUD_ANIM":
                        # Only write frames that are not HUMAN_VERIFIED/SKIP
                        sp_s, sp_e = int(sp["start_frame"]), int(sp["end_frame"])
                        if not np.any(np.isin(ad.label_source[sp_s : sp_e + 1], [2, 3])):
                            ops.append({"op": "mark_empty_negative_range", "start_frame": sp_s, "end_frame": sp_e})
                # A HUD heuristic must never erase a real frame. Only an explicit human
                # review of a single frame may turn an EX candidate into a negative.
                empty = {f: [] for op in ops for f in range(op["start_frame"], op["end_frame"] + 1)
                         if int(ad.label_source[f]) == 0 and (ad.ref_frame is None or int(ad.ref_frame[f]) >= 0)}
                sidecar_path = None
                issues = []
                if commit_mode != "preview":
                    _, issues = self._partition_protected_and_writable(
                        ad, empty, "ASSIST_EX_CANDIDATE", "Check zero visible targets",
                        force_stage_proposals=True, dedup_proposal_entities=True,
                    )
                    sidecar_path = self._persist_staged_issues(ad, store, sample_id, issues, "ai-ex")
                    commit_mode = "stage_proposals"
                return {
                    "sample_id": sample_id,
                    "task": task,
                    "status": "ok",
                    "commit_mode": commit_mode,
                    "summary": {
                        "total_spans": len(scan["spans"]),
                        "noncombat_spans": len(scan["noncombat_spans"]),
                        "operations_count": len(ops),
                    },
                    "spans": scan["noncombat_spans"],
                    "operations": ops,
                    "issues": issues,
                    "sidecar_path": sidecar_path,
                    "views": [],
                    "patch_result": None,
                }

            # 2) Automated QA Scan (`QA-01..07`)
            if task_norm in ("qa_deterministic_scan", "qa_scan", "run_qa"):
                phases: Optional[List[str]] = None
                if bool(p.get("scan_hud_pixels", False)) and ad.frame_count > 0:
                    full_scan = detect_noncombat_spans(
                        frame_count=ad.frame_count,
                        read_frame_fn=ad.read_frame_bgr,
                        ref_frame=ad.ref_frame,
                        start_frame=0,
                        end_frame=ad.frame_count - 1,
                        step_scan=int(p.get("step_scan", 5)),
                    )
                    phases = full_scan["phase_by_frame"]

                report = run_qa_scan(
                    sample_id=sample_id,
                    frame_count=ad.frame_count,
                    label_source=ad.label_source,
                    valid_mask=ad.valid_mask,
                    yolo_box_offset=ad.yolo_box_offset,
                    yolo_cls=ad.yolo_cls,
                    yolo_cx=ad.yolo_cx,
                    yolo_cy=ad.yolo_cy,
                    yolo_w=ad.yolo_w,
                    yolo_h=ad.yolo_h,
                    yolo_conf=ad.yolo_conf,
                    class_names=ad.yolo_classes,
                    formation=ad.formation,
                    enemy_formation=ad.enemy_formation,
                    has_enemy_students=ad.has_enemy_students,
                    slot_count=ad.slot_count,
                    img_width=ad.width,
                    img_height=ad.height,
                    ref_frame=ad.ref_frame,
                    phase_by_frame=phases,
                    label_sha256=ad.label_sha256,
                    schaledb=self.schaledb,
                )
                views: List[Dict[str, Any]] = []
                if bool(p.get("render_spot_grid", False)) and report["spot_check_anchors"]:
                    views.append(
                        self.renderer.render_crop_grid(
                            sample_id=sample_id,
                            crop_items=report["spot_check_anchors"],
                            read_frame_fn=ad.read_frame_bgr,
                            formation=ad.formation,
                            enemy_formation=ad.enemy_formation,
                            yolo_classes=ad.yolo_classes,
                        )
                    )
                # Never replace the proposal sidecar with a QA report.
                sidecar_path = None
                commit_mode = "preview"
                if not report["summary"]["audited_labeled_frames"]:
                    report["decision"] = "pending"
                return {
                    "sample_id": sample_id,
                    "task": task,
                    "status": "ok",
                    "commit_mode": commit_mode,
                    "summary": report["summary"],
                    "decision": report["decision"],
                    "sidecar_path": sidecar_path,
                    "operations": [],
                    "issues": report["issues"],
                    "views": views,
                    "report": report,
                }

            # 3) Pluggable Trained YOLO `.onnx` Batch Pre-Labeling (`onnx_prelabel` / `yolo_prelabel`)
            if task_norm in ("onnx_prelabel", "yolo_prelabel"):
                stride = max(1, int(p.get("keyframe_stride") or p.get("stride") or 1))
                conf_th = float(p.get("conf_threshold", 0.55))
                agn_conf = float(p.get("agnostic_fallback_conf", 0.10 if p.get("class_agnostic_proposals", True) else 0.0))
                iou_th = float(p.get("iou_threshold", 0.45))
                nms_mode = str(p.get("nms_mode", "group"))
                skip_non_hud = bool(p.get("skip_non_combat_hud", True))
                interpolate = bool(p.get("interpolate_tracks", False))

                kf_tier_a: Dict[int, List[Dict[str, Any]]] = {}
                tier_b_crops: List[Dict[str, Any]] = []
                neg_frames: List[int] = []
                entity_res_cache: Dict[int, Tuple[str, Dict[str, List[Dict[str, Any]]]]] = {}

                known_students_set = set(self.schaledb.by_en_name.keys()) if self.schaledb.is_loaded else None
                allow_all_students = bool(ad.has_enemy_students and not ad.enemy_formation)
                for t in range(s_f, e_f + 1, stride):
                    eid = int(ad.ref_frame[t]) if ad.ref_frame is not None and t < len(ad.ref_frame) else t
                    if eid in entity_res_cache:
                        phase_t, det_t = entity_res_cache[eid]
                    else:
                        im = ad.read_frame_bgr(t)
                        if im is None:
                            continue
                        phase_t = classify_combat_frame_bgr(im) if skip_non_hud else "COMBAT_HUD"
                        det_t = (
                            self.yolo_manager.infer_frame(
                                im,
                                model_id=p.get("model_id"),
                                onnx_path=p.get("onnx_path"),
                                dataset_classes=ad.yolo_classes,
                                formation=ad.formation,
                                enemy_formation=ad.enemy_formation,
                                allow_all_students=allow_all_students,
                                known_students=known_students_set,
                                conf_threshold=conf_th,
                                agnostic_fallback_conf=agn_conf,
                                iou_threshold=iou_th,
                                nms_mode=nms_mode,
                            )
                            if phase_t == "COMBAT_HUD"
                            else {"tier_a": [], "tier_b": []}
                        )
                        entity_res_cache[eid] = (phase_t, det_t)

                    if phase_t != "COMBAT_HUD":
                        neg_frames.append(t)
                    else:
                        kf_tier_a[t] = det_t["tier_a"]
                        for tb in det_t["tier_b"]:
                            if len(tier_b_crops) < 36:
                                tier_b_crops.append({"frame_idx": t, "cls_name": f"?{tb['raw_model_cls_name']}", **tb})

                if interpolate and stride > 1 and kf_tier_a:
                    tracked = self.tracker.associate_and_propagate_keyframes(
                        keyframe_boxes=kf_tier_a,
                        start_frame=s_f,
                        end_frame=e_f,
                        get_gray_fn=ad.read_frame_gray,
                        img_width=ad.width,
                        img_height=ad.height,
                        ref_frame=ad.ref_frame,
                    )
                    per_frame = {t: [tb.to_dict() for tb in tbs] for t, tbs in tracked.items() if t not in neg_frames}
                else:
                    per_frame = dict(kf_tier_a)
                # A missed detection is not a negative. Keep the old labels on
                # populated frames and present their differences as proposals.
                per_frame = {f: boxes for f, boxes in per_frame.items() if boxes}
                ops, diverted = self._partition_protected_and_writable(
                    ad, per_frame, "ASSIST_ONNX_PROPOSAL", "YOLO pre-label",
                    force_stage_proposals=commit_mode == "stage_proposals",
                    dedup_proposal_entities=True,
                )
                sidecar_path = (
                    self._persist_staged_issues(ad, store, sample_id, diverted, "ai-onnx")
                    if diverted and commit_mode != "preview" else None
                )
                views = []
                if tier_b_crops and bool(p.get("render_tier_b_grid", False)):
                    views.append(
                        self.renderer.render_crop_grid(
                            sample_id=sample_id,
                            crop_items=tier_b_crops,
                            read_frame_fn=ad.read_frame_bgr,
                            formation=ad.formation,
                            enemy_formation=ad.enemy_formation,
                            yolo_classes=ad.yolo_classes,
                        )
                    )
                patch_res = (
                    apply_patch_fn(operations=ops, actor="ai_agent")
                    if (apply_patch_fn and commit_mode == "apply_prelabel" and ops)
                    else None
                )
                return {
                    "sample_id": sample_id,
                    "task": task,
                    "status": "ok",
                    "commit_mode": commit_mode,
                    "summary": {
                        "keyframes_inferred": len(kf_tier_a) + len(neg_frames),
                        "frames_produced": len(per_frame),
                        "tier_a_boxes": sum(len(v) for v in per_frame.values()),
                        "tier_b_unassigned_proposals": len(tier_b_crops),
                        "diverted_human_verified": sum(i["target_label_source"] == 2 for i in diverted),
                        "staged_proposals": len(diverted) if sidecar_path else 0,
                    },
                    "operations": ops,
                    "issues": diverted,
                    "tier_b_proposals": tier_b_crops,
                    "sidecar_path": sidecar_path,
                    "views": views,
                    "patch_result": patch_res,
                }

            # 4) Gemini / GPT 2-Stage Zoom Coordinate Grounding (`vlm_ground_boxes`)
            if task_norm in ("vlm_ground_boxes", "vlm_ground"):
                stride = max(1, int(p.get("keyframe_stride", 30)))
                f_indices = (
                    [int(x) for x in p["frame_indices"]]
                    if p.get("frame_indices")
                    else list(range(s_f, e_f + 1, stride))
                )
                targets = list(p.get("target_classes") or ())
                hdr_bgr, _ = (
                    self.renderer.build_formation_header_image(
                        ad.formation,
                        ad.yolo_classes,
                        enemy_formation=ad.enemy_formation,
                    )
                    if (ad.formation or ad.enemy_formation)
                    else (None, [])
                )

                kf_grounded: Dict[int, List[Dict[str, Any]]] = {}
                for kf in f_indices:
                    im = ad.read_frame_bgr(kf)
                    if im is None:
                        continue
                    existing = ad.get_frame_boxes(kf)
                    vlm_boxes = self.vlm_grounder.ground_frame_2stage(
                        im,
                        target_classes=targets,
                        formation=ad.formation,
                        enemy_formation=ad.enemy_formation,
                        has_enemy_students=ad.has_enemy_students,
                        dataset_classes=ad.yolo_classes,
                        slot_count=ad.slot_count,
                        locked_boxes=existing,
                        profile_id=p.get("provider_profile") or p.get("provider_id"),
                        model_override=p.get("model"),
                        two_stage_zoom=bool(p.get("two_stage_zoom", True)),
                        refine_grabcut=bool(p.get("refine_grabcut", False)),
                        formation_header_bgr=hdr_bgr,
                        include_hp_bars=bool(p.get("include_hp_bars", False)),
                    )
                    if vlm_boxes:
                        kf_grounded[kf] = existing + vlm_boxes

                if kf_grounded and bool(p.get("track_propagate", p.get("propagate_optical_flow", False))) and e_f > s_f:
                    tracked = self.tracker.associate_and_propagate_keyframes(
                        keyframe_boxes=kf_grounded,
                        start_frame=s_f,
                        end_frame=e_f,
                        get_gray_fn=ad.read_frame_gray,
                        img_width=ad.width,
                        img_height=ad.height,
                        ref_frame=ad.ref_frame,
                    )
                    per_frame = {t: [tb.to_dict() for tb in tbs] for t, tbs in tracked.items()}
                else:
                    per_frame = kf_grounded

                # Guard non-formation classes (Bosses / non-student entities): divert to `ai_review.json` proposals!
                formation_canon = {
                    self.schaledb.canonicalize_name(fn) or fn
                    for fn in [*ad.formation, *ad.enemy_formation]
                }
                allow_any_student_vlm = bool(ad.has_enemy_students and not ad.enemy_formation)
                safe_per_frame: Dict[int, List[Dict[str, Any]]] = {}
                non_form_issues: List[Dict[str, Any]] = []
                for t, blist in per_frame.items():
                    in_form_boxes = []
                    for b in blist:
                        cname = b.get("cls_name")
                        if (
                            b.get("cls_id") is not None
                            or cname == "stu_h_bar"
                            or (cname and cname in formation_canon and self.schaledb.is_known_student(cname))
                            or (allow_any_student_vlm and cname and self.schaledb.is_known_student(cname))
                        ):
                            in_form_boxes.append(b)
                        elif cname:
                            non_form_issues.append(
                                {
                                    "id": f"vlm-nonform-{t:06d}-{len(non_form_issues)+1}",
                                    "rule_id": "VLM_NEW_NON_FORMATION_CLASS",
                                    "severity": "info",
                                    "status": "open",
                                    "target_label_source": int(ad.label_source[t]) if t < len(ad.label_source) else 0,
                                    "start_frame": int(t),
                                    "end_frame": int(t),
                                    "anchor_frame": int(t),
                                    "anchor_frame_box_digest": "",
                                    "evidence_view": None,
                                    "message": f"VLM grounded non-formation target '{cname}' requiring human class approval.",
                                    "proposed_patch": {"op": "upsert_box", "frame_idx": int(t), "box": dict(b)},
                                    "proposed_boxes": [dict(b)],
                                    "stale": False,
                                    "resolution_note": "",
                                }
                            )
                    if in_form_boxes:
                        safe_per_frame[t] = in_form_boxes

                ops, diverted = self._partition_protected_and_writable(
                    ad,
                    safe_per_frame,
                    "ASSIST_VLM_GROUNDING",
                    "VLM 2-stage grounding",
                    force_stage_proposals=(commit_mode == "stage_proposals"),
                )
                all_issues = diverted + non_form_issues
                sidecar_path = (
                    self._persist_staged_issues(ad, store, sample_id, all_issues, reviewer="ai-vlm-grounder")
                    if (all_issues and commit_mode in ("stage_proposals", "apply_prelabel"))
                    else None
                )
                patch_res = (
                    apply_patch_fn(operations=ops, actor="ai_agent")
                    if (apply_patch_fn and commit_mode == "apply_prelabel" and ops)
                    else None
                )
                return {
                    "sample_id": sample_id,
                    "task": task,
                    "status": "ok",
                    "commit_mode": commit_mode,
                    "sidecar_path": sidecar_path,
                    "summary": {
                        "keyframes_queried": len(kf_grounded),
                        "frames_produced": len(safe_per_frame),
                        "writable_operations": len(ops),
                        "staged_issues": len(all_issues) if sidecar_path else 0,
                    },
                    "operations": ops,
                    "issues": all_issues,
                    "views": [],
                    "patch_result": patch_res,
                }

            # 4B) Structural Head-Top & Smoke-Frame `#12 · stu_h_bar` Outer-Frame Grounding (`ground_hp_bars`)
            if task_norm in ("ground_hp_bars", "snap_hp_bars", "backfill_hp_bars"):
                stride = max(1, int(p.get("keyframe_stride") or p.get("stride") or 1))
                skip_non_hud = bool(p.get("skip_non_combat_hud", True))
                min_score = float(p.get("min_score", 0.46))
                scan_unanchored_opt = p.get("scan_unanchored")
                seed_pts = p.get("seed_points")
                dedup_ent = bool(p.get("dedup_entities", True))

                merged_per_frame: Dict[int, List[Dict[str, Any]]] = {}
                new_bars_by_frame: Dict[int, List[Dict[str, Any]]] = {}
                crop_preview_items: List[Dict[str, Any]] = []
                seen_eids: set[int] = set()
                frames_scanned = 0
                total_new_bars = 0

                f_indices = (
                    [int(x) for x in p["frame_indices"]]
                    if p.get("frame_indices")
                    else list(range(s_f, e_f + 1, stride))
                )
                for t in f_indices:
                    if t < 0 or t >= ad.frame_count:
                        continue
                    cur_src = int(ad.label_source[t]) if t < len(ad.label_source) else 0
                    if cur_src == LABEL_SOURCE_HUMAN_SKIP:
                        continue
                    if dedup_ent and ad.ref_frame is not None and t < len(ad.ref_frame):
                        eid = int(ad.ref_frame[t])
                        if eid >= 0:
                            if eid in seen_eids:
                                continue
                            seen_eids.add(eid)

                    im = ad.read_frame_bgr(t)
                    if im is None:
                        continue
                    frames_scanned += 1
                    if skip_non_hud and classify_combat_frame_bgr(im) != "COMBAT_HUD":
                        continue

                    existing = ad.get_frame_boxes(t)
                    new_bars = ground_hp_bars_on_frame(
                        im,
                        existing_boxes=existing,
                        seed_points=seed_pts,
                        dataset_classes=ad.yolo_classes,
                        formation=ad.formation,
                        ally_formation=ad.formation,
                        enemy_formation=ad.enemy_formation,
                        slot_count=ad.slot_count,
                        schaledb=self.schaledb,
                        scan_unanchored=None if scan_unanchored_opt is None else bool(scan_unanchored_opt),
                        min_score=min_score,
                    )
                    if not new_bars:
                        continue

                    total_new_bars += len(new_bars)
                    merged_per_frame[t] = [*existing, *new_bars]
                    new_bars_by_frame[t] = new_bars
                    for nb in new_bars:
                        if len(crop_preview_items) < 24:
                            crop_preview_items.append({"frame_idx": t, **nb})

                ops, diverted = self._partition_protected_and_writable(
                    ad,
                    merged_per_frame,
                    "ASSIST_HP_BAR_GROUNDING",
                    "HP bar outer-frame grounder",
                    force_stage_proposals=(commit_mode == "stage_proposals"),
                    proposed_boxes_by_frame=new_bars_by_frame,
                    dedup_proposal_entities=dedup_ent,
                )
                views = []
                if crop_preview_items and bool(p.get("render_crop_grid", False)):
                    views.append(
                        self.renderer.render_crop_grid(
                            sample_id=sample_id,
                            crop_items=crop_preview_items,
                            read_frame_fn=ad.read_frame_bgr,
                            formation=ad.formation,
                            enemy_formation=ad.enemy_formation,
                            yolo_classes=ad.yolo_classes,
                        )
                    )
                sidecar_path = (
                    self._persist_staged_issues(ad, store, sample_id, diverted, reviewer="ai-hp-bar-grounder")
                    if (diverted and commit_mode in ("stage_proposals", "apply_prelabel"))
                    else None
                )
                patch_res = (
                    apply_patch_fn(operations=ops, actor="ai_agent")
                    if (apply_patch_fn and commit_mode == "apply_prelabel" and ops)
                    else None
                )
                return {
                    "sample_id": sample_id,
                    "task": task,
                    "status": "ok",
                    "commit_mode": commit_mode,
                    "sidecar_path": sidecar_path,
                    "summary": {
                        "frames_scanned": frames_scanned,
                        "frames_with_new_hp_bars": len(new_bars_by_frame),
                        "hp_bars_grounded": total_new_bars,
                        "writable_operations": len(ops),
                        "staged_proposals": len(diverted) if sidecar_path else 0,
                    },
                    "operations": ops,
                    "issues": diverted,
                    "views": views,
                    "patch_result": patch_res,
                }

            # 5) 4-DoF Bidirectional Optical-Flow Box Tracking (`track_boxes_4dof` / `propagate_tracks`)
            if task_norm in ("track_boxes_4dof", "propagate_tracks"):
                only_cls = p.get("only_classes")
                excl_cls = p.get("exclude_classes")

                seed_frames = p.get("seed_frames")
                kf_seeds: Dict[int, List[Dict[str, Any]]] = {}
                if isinstance(seed_frames, Mapping):
                    for k, v in seed_frames.items():
                        fb = filter_boxes_by_class_filter(
                            list(v),
                            only_classes=only_cls,
                            exclude_classes=excl_cls,
                            class_names=ad.yolo_classes,
                        )
                        if fb:
                            kf_seeds[int(k)] = fb
                elif isinstance(seed_frames, (list, tuple)):
                    for sf in seed_frames:
                        fb = filter_boxes_by_class_filter(
                            ad.get_frame_boxes(int(sf)),
                            only_classes=only_cls,
                            exclude_classes=excl_cls,
                            class_names=ad.yolo_classes,
                        )
                        if fb:
                            kf_seeds[int(sf)] = fb
                elif p.get("seed_frame") is not None:
                    sf = int(p["seed_frame"])
                    fb = filter_boxes_by_class_filter(
                        ad.get_frame_boxes(sf),
                        only_classes=only_cls,
                        exclude_classes=excl_cls,
                        class_names=ad.yolo_classes,
                    )
                    if fb:
                        kf_seeds[sf] = fb
                else:
                    # Default: use HUMAN_VERIFIED frames inside `[s_f, e_f]` as anchors, falling back to AUTO_PRELABEL
                    for target_src in (LABEL_SOURCE_HUMAN_VERIFIED, LABEL_SOURCE_AUTO_PRELABEL):
                        for t in range(s_f, e_f + 1):
                            if int(ad.label_source[t]) == target_src:
                                fb = filter_boxes_by_class_filter(
                                    ad.get_frame_boxes(t),
                                    only_classes=only_cls,
                                    exclude_classes=excl_cls,
                                    class_names=ad.yolo_classes,
                                )
                                if fb:
                                    kf_seeds[t] = fb
                        if kf_seeds:
                            break

                tracked = self.tracker.associate_and_propagate_keyframes(
                    keyframe_boxes=kf_seeds,
                    start_frame=s_f,
                    end_frame=e_f,
                    get_gray_fn=ad.read_frame_gray,
                    img_width=ad.width,
                    img_height=ad.height,
                    ref_frame=ad.ref_frame,
                    only_classes=only_cls,
                    exclude_classes=excl_cls,
                    class_names=ad.yolo_classes,
                )
                per_frame: Dict[int, List[Dict[str, Any]]] = {}
                proposed_only: Dict[int, List[Dict[str, Any]]] = {}
                for t, tbs in tracked.items():
                    if t in kf_seeds or not tbs:
                        continue
                    t_dicts = [tb.to_dict() for tb in tbs]
                    proposed_only[t] = t_dicts
                    # Class filtering returns copies. Compare values, not object identity.
                    existing = ad.get_frame_boxes(t)
                    replaced = filter_boxes_by_class_filter(
                        existing, only_classes=only_cls, exclude_classes=excl_cls,
                        class_names=ad.yolo_classes,
                    )
                    untouched = [b for b in existing if b not in replaced]
                    per_frame[t] = [*untouched, *t_dicts]

                ops, diverted = self._partition_protected_and_writable(
                    ad,
                    per_frame,
                    "ASSIST_4DOF_TRACK",
                    "4-DoF tracker",
                    force_stage_proposals=(commit_mode == "stage_proposals"),
                    proposed_boxes_by_frame=proposed_only,
                )
                sidecar_path = (
                    self._persist_staged_issues(ad, store, sample_id, diverted, reviewer="ai-4dof-tracker")
                    if (diverted and commit_mode in ("stage_proposals", "apply_prelabel"))
                    else None
                )
                patch_res = (
                    apply_patch_fn(operations=ops, actor="ai_agent")
                    if (apply_patch_fn and commit_mode == "apply_prelabel" and ops)
                    else None
                )
                return {
                    "sample_id": sample_id,
                    "task": task,
                    "status": "ok",
                    "commit_mode": commit_mode,
                    "sidecar_path": sidecar_path,
                    "summary": {
                        "seed_keyframes": len(kf_seeds),
                        "propagated_frames": len(per_frame),
                        "writable_operations": len(ops),
                        "staged_proposals": len(diverted) if sidecar_path else 0,
                    },
                    "operations": ops,
                    "issues": diverted,
                    "views": [],
                    "patch_result": patch_res,
                }

            raise ValueError(f"Unsupported assist task: '{task}'")
