"""Battle annotation MCP Server (`stdio` Auto-Proxy + Streamable HTTP Dispatcher) & Deterministic JSON CLI.

Entrypoints:
  - `baas-annotator serve --battle-root <dir> --host 127.0.0.1 --port 8765`
  - `baas-annotator mcp   --battle-root <dir>`
  - `baas-annotator {overview,sample,frames,render,assist,patch,review,classes,sync,export-yolo} ...`

Exit codes:
  - `0`: success
  - `1`: usage / IO / missing resource error
  - `2`: validation / schema error
  - `3`: CAS conflict (`REVISION_CONFLICT`), writer lease (`UI_LEASE_ACTIVE`),
         `HUMAN_VERIFIED_PROTECTED`, `FORMATION_PRIOR_REQUIRED`, or `PARTIAL_CACHE_SYNC_BLOCKED`
"""

from __future__ import annotations

import argparse
import base64
import io
import json
import logging
import os
import sys
from contextlib import contextmanager
from pathlib import Path
from typing import Any, Callable, Dict, Iterator, List, Optional, Sequence, Tuple

from filelock import FileLock

from sync_battle_index import PartialCacheSyncBlockedError, sync_battle_dataset

from . import __version__
from .calibration import calibration_queue
from .columnar_store import BattleDatasetWorkspace, ColumnarSampleStore
from .models import (
    AnnotatorError,
    HumanVerifiedProtectedError,
    LeaseConflictError,
    RevisionConflictError,
    ValidationFailureError,
)

MCP_PROTOCOL_VERSION = "2025-03-26"

_BOX_SCHEMA = {
    "type": "object", "required": ["cx", "cy", "w", "h"],
    "properties": {
        "cls_name": {"type": "string"}, "cls_id": {"type": "integer"},
        **{k: {"type": "number", "minimum": 0, "maximum": 1} for k in ("cx", "cy", "w", "h")},
    },
}
_INSPECTIONS = {"inspect_box_edges", "audit_annotation_coverage", "validate_annotation_batch"}


def _inspection_tool(name, description, required, properties):
    return {
        "name": name, "description": description,
        "inputSchema": {
            "type": "object", "required": ["sample_id", *required],
            "properties": {"sample_id": {"type": "string"},
                           "expected_labels_sha256": {"type": "string"}, **properties},
        },
    }


MCP_TOOL_SCHEMAS: List[Dict[str, Any]] = [
    {
        "name": "get_calibration_queue",
        "description": "Read the fixed calibration, regression and holdout splits and human confirmation counts.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    _inspection_tool(
        "inspect_box_edges",
        "Inspect one body or stu_h_bar candidate. Pass a normalized box with cls_name or a stored box_idx. "
        "Returns raw and overlay PNGs (candidate, estimate and optional reference), half-open original pixel "
        "bounds and uncertainty. Optional enhanced_view / include_ruler / neighbor_boxes / include_ui_alerts / "
        "include_clahe / include_triplet add exterior 1/5/10px vernier ruler, dashed-gray neighbor isolation, "
        "UI bubble alert layer, and 3-panel CLAHE/adjacent audit triplet. Read only. Never implies verification.",
        ["frame_idx"],
        {"frame_idx": {"type": "integer", "minimum": 0}, "box": _BOX_SCHEMA,
         "box_idx": {"type": "integer", "minimum": 0}, "reference_box": _BOX_SCHEMA,
         "neighbor_boxes": {"type": "array", "items": {"type": "object"}},
         "include_neighbors": {"type": "boolean", "default": False},
         "include_ruler": {"type": "boolean", "default": False},
         "include_ui_alerts": {"type": "boolean", "default": False},
         "include_clahe": {"type": "boolean", "default": False},
         "include_triplet": {"type": "boolean", "default": False},
         "adjacent_frame_idx": {"type": "integer", "minimum": 0},
         "enhanced_view": {"type": "boolean", "default": False},
         "zoom": {"type": "integer", "minimum": 1, "maximum": 16, "default": 6},
         "padding": {"type": "integer", "minimum": 0, "maximum": 128, "default": 12},
         "return_mcp_image": {"type": "boolean", "default": True}},
    ),
    _inspection_tool(
        "audit_annotation_coverage",
        "Count saved bodies and bars separately, flag missing classes, overlaps and outliers. "
        "No detection count proves visibility. Always check the original frame.",
        ["frame_indices"],
        {"frame_indices": {"type": "array", "minItems": 1, "maxItems": 100,
                           "items": {"type": "integer", "minimum": 0}}},
    ),
    _inspection_tool(
        "validate_annotation_batch",
        "Read-only diff and structural validation for 1..100 complete single-frame replacements. "
        "Uses independently confirmed calibration labels for metrics only. Does not approve any change.",
        ["operations"],
        {"operations": {"type": "array", "minItems": 1, "maxItems": 100,
                        "items": {"type": "object", "required": ["op", "frame_idx", "boxes", "expand_duplicate_run"],
                                  "properties": {"op": {"const": "replace_frame_boxes"},
                                                 "frame_idx": {"type": "integer", "minimum": 0},
                                                 "expand_duplicate_run": {"const": False},
                                                 "boxes": {"type": "array", "items": _BOX_SCHEMA}}}}},
    ),
    {
        "name": "get_dataset_overview",
        "description": (
            "Return dataset summary, registered YOLO classes (0..N-1), disk cache usage, "
            "and paginated sample rows (<4 KB token budget)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "filter_state": {
                    "type": "string",
                    "description": "Optional workflow_state filter (raw, prelabeled, annotating, annotated, submitted, rework, approved).",
                },
                "missing_class": {
                    "type": "string",
                    "description": "Optional student name filter matching formation or unregistered_formation_members.",
                },
                "has_open_issues": {
                    "type": "boolean",
                    "description": "If set, filter samples with/without open ai_review.json issues.",
                },
                "limit": {"type": "integer", "default": 50, "minimum": 1, "maximum": 200},
                "offset": {"type": "integer", "default": 0, "minimum": 0},
            },
        },
    },
    {
        "name": "inspect_sample",
        "description": (
            "Inspect one battle sample: metadata, squad formation_roles ([Main] vs [Support]), "
            "enemy_formation / enemy_formation_roles / has_enemy_students, "
            "labels_sha256, writer_lease, box stats (incl. hp_bar_box_count & frames_missing_hp_bars_with_chars "
            "for #12 stu_h_bar backfill auditing), and compact RLE timeline spans."
        ),
        "inputSchema": {
            "type": "object",
            "required": ["sample_id"],
            "properties": {
                "sample_id": {"type": "string"},
            },
        },
    },
    {
        "name": "query_frames",
        "description": (
            "Query token-bounded frames and normalized YOLO boxes with duplicate-entity deduplication "
            "(hard-capped at limit <= 100)."
        ),
        "inputSchema": {
            "type": "object",
            "required": ["sample_id"],
            "properties": {
                "sample_id": {"type": "string"},
                "frame_range": {
                    "type": "array",
                    "items": {"type": "integer"},
                    "minItems": 2,
                    "maxItems": 2,
                    "description": "Inclusive [start_frame, end_frame] (0-based).",
                },
                "stride": {"type": "integer", "default": 1, "minimum": 1},
                "label_sources": {
                    "type": "array",
                    "items": {"type": "integer", "enum": [0, 1, 2, 3]},
                    "description": "Filter by label_source (0=UNLABELED, 1=AUTO_PRELABEL, 2=HUMAN_VERIFIED, 3=HUMAN_SKIP).",
                },
                "dedup_entities": {"type": "boolean", "default": True},
                "anomaly_rule": {
                    "type": "string",
                    "description": "Optional filter: 'manual_flags', 'low_conf', or QA rule prefix (e.g. 'qa-04').",
                },
                "max_conf_threshold": {"type": "number", "default": 0.45},
                "limit": {"type": "integer", "default": 25, "minimum": 1, "maximum": 100},
            },
        },
    },
    {
        "name": "render_inspection_view",
        "description": (
            "Render a compact cached WebP visual inspection artifact (V1 formation_header, V2 som_frame "
            "with 1px non-obscuring stu_h_bar endcap ticks, V3 crop_grid with ~2x upscaled sub-10px HP bar & "
            "raid chibi tiles, or V4 temporal_strip) and return its local view_path (<2 KB JSON)."
        ),
        "inputSchema": {
            "type": "object",
            "required": ["sample_id"],
            "properties": {
                "sample_id": {"type": "string"},
                "mode": {
                    "type": "string",
                    "enum": ["formation_header", "som_frame", "crop_grid", "temporal_strip"],
                    "default": "som_frame",
                },
                "frame_idx": {"type": "integer", "default": 0, "minimum": 0},
                "frame_indices": {"type": "array", "items": {"type": "integer"}},
                "span_step": {"type": "integer", "default": 2, "minimum": 1},
                "crop_items": {"type": "array", "items": {"type": "object"}},
                "boxes_override": {"type": "array", "items": {"type": "object"}},
                "return_mcp_image": {
                    "type": "boolean",
                    "default": False,
                    "description": "If true and WebP <= 256 KB, attach inline base64 image block.",
                },
            },
        },
    },
    {
        "name": "run_auto_assist",
        "description": (
            "Execute automated YOLO ONNX pre-labeling, structural #12 stu_h_bar outer-frame grounding/backfill, "
            "2-stage VLM coordinate grounding, class-filtered 4-DoF optical-flow tracking (e.g. only_classes=['stu_h_bar'] "
            "across smoke spans), non-combat HUD span detection, or deterministic QA-01..07 scan."
        ),
        "inputSchema": {
            "type": "object",
            "required": ["sample_id", "task"],
            "properties": {
                "sample_id": {"type": "string"},
                "task": {
                    "type": "string",
                    "enum": [
                        "joint_prelabel",
                        "onnx_prelabel",
                        "yolo_prelabel",
                        "ground_hp_bars",
                        "vlm_ground_boxes",
                        "track_boxes_4dof",
                        "detect_noncombat_spans",
                        "detect_high_risk_review_targets",
                        "qa_deterministic_scan",
                    ],
                },
                "params": {
                    "type": "object",
                    "description": (
                        "Task parameters: commit_mode ('preview'|'stage_proposals'|'apply_prelabel'), "
                        "frame_range ([start, end] inclusive), stride, only_classes (e.g. ['stu_h_bar'] for smoke-span "
                        "4-DoF tracking), exclude_classes, include_hp_bars (bool for vlm_ground_boxes), "
                        "scan_unanchored / seed_points (for ground_hp_bars on 0-char smoke frames), model_id."
                    ),
                    "properties": {
                        "commit_mode": {
                            "type": "string",
                            "enum": ["preview", "stage_proposals", "apply_prelabel"],
                        },
                        "frame_range": {
                            "type": "array",
                            "items": {"type": "integer"},
                            "minItems": 2,
                            "maxItems": 2,
                        },
                        "stride": {"type": "integer", "minimum": 1},
                        "only_classes": {"type": "array", "items": {"type": "string"}},
                        "exclude_classes": {"type": "array", "items": {"type": "string"}},
                        "seed_frames": {"oneOf": [{"type": "array", "items": {"type": "integer"}}, {"type": "object"}]},
                        "frame_indices": {"type": "array", "items": {"type": "integer"}},
                        "scan_hud_pixels": {"type": "boolean"},
                        "step_scan": {"type": "integer", "minimum": 1},
                        "expected_labels_sha256": {"type": "string"},
                        "expected_review_sha256": {"type": "string"},
                        "write_sidecar": {"type": "boolean", "const": False},
                        "inference_only": {"type": "boolean", "default": False,
                                           "description": "Joint preview only. Ignore all stored boxes and retain empty predictions for independent calibration."},
                        "interpolate_tracks": {"type": "boolean", "default": False},
                        "skip_non_combat_hud": {"type": "boolean"},
                        "track_propagate": {"type": "boolean"},
                        "target_classes": {"type": "array", "items": {"type": "string"}},
                        "include_hp_bars": {"type": "boolean"},
                        "scan_unanchored": {"type": "boolean"},
                        "seed_points": {
                            "type": "array",
                            "items": {"type": "array", "items": {"type": "number"}, "minItems": 2, "maxItems": 2},
                        },
                        "render_crop_grid": {"type": "boolean"},
                        "model_id": {"type": "string"},
                    },
                },
            },
        },
    },
    {
        "name": "apply_label_operations",
        "description": (
            "Atomically apply TypedLabelOperation[] to samples/<sample_id>/labels.pb as ai_agent (AUTO_PRELABEL=1). "
            "Never overwrites HUMAN_VERIFIED (2) or HUMAN_SKIP (3) frames."
        ),
        "inputSchema": {
            "type": "object",
            "required": ["sample_id", "operations"],
            "properties": {
                "sample_id": {"type": "string"},
                "expected_labels_sha256": {"type": "string"},
                "preview_only": {"type": "boolean", "default": False},
                "on_human_verified": {
                    "type": "string",
                    "enum": ["reject", "skip_and_propose"],
                    "default": "reject",
                },
                "operations": {
                    "type": "array",
                    "items": {"type": "object"},
                },
            },
        },
    },
    {
        "name": "manage_review_and_proposals",
        "description": (
            "Read or stage open review issues. Acceptance and verification are human-only. Sidecar "
            "samples/<sample_id>/ai_review.json with dual SHA-256 CAS."
        ),
        "inputSchema": {
            "type": "object",
            "required": ["sample_id", "op"],
            "properties": {
                "sample_id": {"type": "string"},
                "op": {
                    "type": "string",
                    "enum": ["list", "upsert_issues"],
                },
                "issues": {"type": "array", "items": {"type": "object"}},
                "reviewer": {"type": "string"},
                "decision": {"type": "string", "enum": ["pending"]},
                "expected_review_sha256": {"type": "string"},
                "expected_labels_sha256": {"type": "string"},
            },
        },
    },
    {
        "name": "register_yolo_class",
        "description": (
            "Append a canonical student class (or built-in 'stu_h_bar') to the tail of yolo_classes.yaml "
            "(preserving IDs 0..16+). AI agents may register students present in recorded sample formations or "
            "enemy_formations, any known SchaleDB student when workspace samples have has_enemy_students=True "
            "without explicit enemy_formation, plus universal 'stu_h_bar'."
        ),
        "inputSchema": {
            "type": "object",
            "required": ["class_name"],
            "properties": {
                "class_name": {"type": "string"},
                "expected_classes_sha256": {"type": "string"},
            },
        },
    },
    {
        "name": "sync_dataset_index",
        "description": (
            "Reconcile distributed samples/<id>/labels.pb vocabularies into root yolo_classes.yaml, "
            "canonicalize divergent yolo_cls IDs in-place, and atomically rebuild manifest.parquet, "
            "tables/class_stats.parquet, tables/mode_stats.parquet, dataset_index.pb, and annotation_tasks.json."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "allow_prune": {"type": "boolean", "default": False},
                "check_only": {"type": "boolean", "default": False},
                "canonicalize_in_place": {"type": "boolean", "default": True},
                "dataset_version": {"type": "string", "default": "battle-raw-v1-cn-30k"},
            },
        },
    },
    {
        "name": "export_yolo_dataset",
        "description": (
            "Export deduplicated MCAP + labels.pb keyframes to compact 0..K-1 Ultralytics YOLO layout "
            "(filtering empty/rare classes below min_boxes / min_frames and guarding against false-negative "
            "background contamination via drop_frame / strip_box). IMPORTANT: Before exporting with stu_h_bar "
            "active, backfill stu_h_bar onto legacy character-only HUMAN_VERIFIED samples via ground_hp_bars "
            "(or scope sample_ids) so visible HP bars on legacy frames are never exported as background."
        ),
        "inputSchema": {
            "type": "object",
            "required": ["output_dir"],
            "properties": {
                "output_dir": {"type": "string"},
                "min_boxes": {"type": "integer", "default": 50, "minimum": 0},
                "min_frames": {"type": "integer", "default": 0, "minimum": 0},
                "val_ratio": {"type": "number", "default": 0.15, "minimum": 0.0, "maximum": 0.95},
                "stride": {"type": "integer", "default": 1, "minimum": 1},
                "only_verified": {"type": "boolean", "const": True, "default": True},
                "keep_empty_classes": {"type": "boolean", "default": False},
                "excluded_box_policy": {
                    "type": "string",
                    "enum": ["drop_frame", "strip_box"],
                    "default": "drop_frame",
                },
                "sample_ids": {"type": "array", "items": {"type": "string"}},
            },
        },
    },
]


@contextmanager
def _optional_sample_filelock(sample_dir: Path, enabled: bool) -> Iterator[None]:
    if not enabled:
        yield
        return
    lock = FileLock(str(sample_dir / ".annotator.lock"), timeout=15.0)
    with lock:
        yield


class McpToolDispatcher:
    """Shared tool executor used by Streamable HTTP `/mcp`, `stdio` MCP, and deterministic CLI."""

    def __init__(
        self,
        workspace: BattleDatasetWorkspace,
        *,
        assist_getter: Optional[Callable[[], Any]] = None,
        enforce_lease: bool = False,
        use_filelock: bool = True,
        on_event: Optional[Callable[[Dict[str, Any]], None]] = None,
        appdata_dir: Optional[Path] = None,
    ) -> None:
        self.workspace = workspace
        self.appdata_dir = appdata_dir
        self._assist_getter = assist_getter
        self.enforce_lease = enforce_lease
        self.use_filelock = use_filelock
        self._on_event = on_event
        self._lazy_assist: Any = None

    def _get_assist(self) -> Any:
        if self._assist_getter is not None:
            return self._assist_getter()
        if self._lazy_assist is None:
            try:
                from .assist import AssistService

                self._lazy_assist = AssistService(battle_root=self.workspace.battle_root)
            except Exception:
                self._lazy_assist = None
        return self._lazy_assist

    def _emit(self, event: Dict[str, Any]) -> None:
        if self._on_event is not None:
            self._on_event(event)

    def _known_schaledb_names(self) -> Optional[set[str]]:
        assist = self._get_assist()
        if assist is not None and getattr(getattr(assist, "schaledb", None), "is_loaded", False):
            return set(assist.schaledb.by_en_name.keys())
        return None

    def _resolve_formation_roles(self, store: ColumnarSampleStore) -> Optional[List[Dict[str, Any]]]:
        assist = self._get_assist()
        if assist is not None and hasattr(assist, "resolve_formation_roles"):
            try:
                return assist.resolve_formation_roles(store.formation, store.yolo_class_names)
            except Exception:
                return None
        return None

    def _resolve_enemy_formation_roles(self, store: ColumnarSampleStore) -> Optional[List[Dict[str, Any]]]:
        if not store.enemy_formation:
            return []
        assist = self._get_assist()
        if assist is not None and hasattr(assist, "resolve_formation_roles"):
            try:
                return assist.resolve_formation_roles(store.enemy_formation, store.yolo_class_names)
            except Exception:
                return None
        return None

    def call_tool(self, name: str, arguments: Optional[Dict[str, Any]] = None) -> Tuple[Dict[str, Any], List[Dict[str, Any]]]:
        args = dict(arguments or {})
        extra_content: List[Dict[str, Any]] = []

        if "sample_id" in args:
            sid = args.get("sample_id")
            if not isinstance(sid, str) or not sid.strip() or sid in (".", "..") or Path(sid).name != sid:
                raise ValidationFailureError("Invalid sample_id.")
        if name == "get_calibration_queue":
            return calibration_queue(self.workspace, self.appdata_dir), extra_content
        if name in _INSPECTIONS:
            sid = str(args.pop("sample_id", "")).strip()
            if not sid:
                raise ValidationFailureError("sample_id is required.")
            if args.get("commit_mode", "preview") != "preview":
                raise ValidationFailureError("Inspection is read-only.")
            include_images = args.pop("return_mcp_image", True)
            res, _ = self.call_tool("run_auto_assist", {"sample_id": sid, "task": name, "params": args})
            if name == "inspect_box_edges":
                info = res["inspection"]
                for key in ("png_base64", "comparison_png_base64", "clahe_png_base64", "triplet_png_base64"):
                    if key in info:
                        encoded = info.pop(key)
                        if include_images:
                            extra_content.append({"type": "image", "mimeType": "image/png", "data": encoded})
            return res, extra_content

        if name == "get_dataset_overview":
            ov = self.workspace.get_overview(limit=0)
            samples = list(ov["samples"])
            f_state = args.get("filter_state")
            if f_state:
                samples = [s for s in samples if str(s.get("workflow_state", "")).lower() == str(f_state).strip().lower()]
            missing_cls = args.get("missing_class")
            if missing_cls:
                needle = str(missing_cls).strip()
                samples = [
                    s
                    for s in samples
                    if needle in (s.get("formation") or [])
                    or needle in (s.get("enemy_formation") or [])
                    or needle in (s.get("unregistered_formation_members") or [])
                    or needle in (s.get("unregistered_enemy_formation_members") or [])
                ]
            if args.get("has_open_issues") is not None:
                want = bool(args["has_open_issues"])
                samples = [s for s in samples if bool(s.get("has_open_issues")) == want]

            limit = max(1, min(200, int(args.get("limit", 50))))
            offset = max(0, int(args.get("offset", 0)))
            paged = samples[offset : offset + limit]
            res = {
                "battle_root": ov["battle_root"],
                "disk": ov["disk"],
                "yolo_classes": ov["yolo_classes"],
                "classes_sha256": ov["classes_sha256"],
                "total_samples": ov["total_samples"],
                "filtered_samples": len(samples),
                "returned_samples": len(paged),
                "total_frames": ov["total_frames"],
                "total_verified_frames": ov["total_verified_frames"],
                "total_boxes": ov["total_boxes"],
                "samples": paged,
            }
            return res, extra_content

        if name == "inspect_sample":
            sid = str(args.get("sample_id") or "").strip()
            if not sid:
                raise ValidationFailureError("sample_id is required.")
            store = self.workspace.get_sample_store(sid)
            roles = self._resolve_formation_roles(store)
            enemy_roles = self._resolve_enemy_formation_roles(store)
            return store.inspect_sample_compact(
                formation_roles=roles,
                enemy_formation_roles=enemy_roles,
            ), extra_content

        if name == "query_frames":
            sid = str(args.get("sample_id") or "").strip()
            if not sid:
                raise ValidationFailureError("sample_id is required.")
            store = self.workspace.get_sample_store(sid)
            return (
                store.query_frames(
                    frame_range=args.get("frame_range"),
                    stride=int(args.get("stride", 1)),
                    label_sources=args.get("label_sources"),
                    dedup_entities=bool(args.get("dedup_entities", True)),
                    anomaly_rule=args.get("anomaly_rule"),
                    max_conf_threshold=float(args.get("max_conf_threshold", 0.45)),
                    limit=int(args.get("limit", 25)),
                ),
                extra_content,
            )

        if name == "render_inspection_view":
            sid = str(args.get("sample_id") or "").strip()
            if not sid:
                raise ValidationFailureError("sample_id is required.")
            assist = self._get_assist()
            if assist is None:
                raise AnnotatorError("ASSIST_UNAVAILABLE", "baas_annotator.assist module is not available.", status_code=501)
            store = self.workspace.get_sample_store(sid)
            view_res = assist.render_inspection_view(
                sid,
                mode=str(args.get("mode") or "som_frame"),
                store=store,
                frame_idx=int(args.get("frame_idx", 0)),
                frame_indices=args.get("frame_indices"),
                span_step=int(args.get("span_step", 2)),
                crop_items=args.get("crop_items"),
                boxes_override=args.get("boxes_override"),
            )
            if bool(args.get("return_mcp_image", False)):
                vp = Path(str(view_res.get("view_path") or ""))
                if vp.is_file() and vp.stat().st_size <= 262_144:
                    extra_content.append(
                        {
                            "type": "image",
                            "data": base64.b64encode(vp.read_bytes()).decode("ascii"),
                            "mimeType": "image/webp",
                        }
                    )
            return view_res, extra_content

        if name == "run_auto_assist":
            sid = str(args.get("sample_id") or "").strip()
            task = str(args.get("task") or "").strip()
            if not sid or not task:
                raise ValidationFailureError("sample_id and task are required.")
            assist = self._get_assist()
            if assist is None:
                raise AnnotatorError("ASSIST_UNAVAILABLE", "baas_annotator.assist module is not available.", status_code=501)
            store = self.workspace.get_sample_store(sid)
            known_names = self._known_schaledb_names()

            def _auto_reg(cname: str) -> int:
                reg = self.workspace.register_class(
                    cname,
                    actor="ai_agent",
                    known_schaledb_names=known_names,
                    sample_id=sid,
                )
                return int(reg["cls_id"])

            params = args.get("params") or {}
            if not isinstance(params, dict):
                raise ValidationFailureError("params must be an object.")
            base_sha = params.get("expected_labels_sha256", store.labels_sha256)

            def _apply_patch_cb(operations: Sequence[Dict[str, Any]], actor: Any = "ai_agent") -> Dict[str, Any]:
                pr = store.apply_operations(
                    operations,
                    actor="ai_agent",
                    on_human_verified="reject",
                    expected_labels_sha256=base_sha,
                    enforce_lease=self.enforce_lease,
                    auto_register_class_fn=_auto_reg,
                )
                if pr.applied and pr.labels_sha256 != pr.prev_sha256:
                    self._emit(
                        {
                            "type": "labels_updated",
                            "sample_id": sid,
                            "prev_sha256": pr.prev_sha256,
                            "labels_sha256": pr.labels_sha256,
                            "actor": "ai_agent",
                            "changed_ranges": pr.diff_ranges,
                            "summary": f"Assist {task} updated {pr.mutated_frames} frames",
                        }
                    )
                return pr.to_dict()

            store.active_tool = f"run_auto_assist:{task}"
            try:
                res = assist.run_assist_task(
                    sid,
                    task,
                    params=args.get("params") or {},
                    store=store,
                    apply_patch_fn=_apply_patch_cb,
                )
            except ValueError as exc:
                raise ValidationFailureError(str(exc)) from exc
            finally:
                store.active_tool = None

            if task == "validate_annotation_batch":
                from .calibration import attach_calibration_metrics
                attach_calibration_metrics(self.workspace, self.appdata_dir, store, res, params["operations"],
                                           catalog=assist.schaledb)
            if res.get("sidecar_path"):
                rev = store.get_review_report()
                self._emit(
                    {
                        "type": "review_updated",
                        "sample_id": sid,
                        "review_sha256": rev["review_sha256"],
                        "label_sha256": rev["labels_sha256"],
                        "open_count": rev["report"]["summary"]["open_count"],
                    }
                )
            return res, extra_content

        if name == "apply_label_operations":
            sid = str(args.get("sample_id") or "").strip()
            ops = args.get("operations")
            if not sid or not isinstance(ops, list):
                raise ValidationFailureError("sample_id and operations[] are required.")
            store = self.workspace.get_sample_store(sid)
            known_names = self._known_schaledb_names()

            def _auto_reg(cname: str) -> int:
                reg = self.workspace.register_class(
                    cname,
                    actor="ai_agent",
                    known_schaledb_names=known_names,
                    sample_id=sid,
                )
                return int(reg["cls_id"])

            pr = store.apply_operations(
                ops,
                expected_labels_sha256=args.get("expected_labels_sha256"),
                actor="ai_agent",
                preview_only=bool(args.get("preview_only", False)),
                on_human_verified=str(args.get("on_human_verified") or "reject"),
                enforce_lease=self.enforce_lease,
                auto_register_class_fn=_auto_reg,
            )
            if pr.applied and pr.labels_sha256 != pr.prev_sha256:
                self._emit(
                    {
                        "type": "labels_updated",
                        "sample_id": sid,
                        "prev_sha256": pr.prev_sha256,
                        "labels_sha256": pr.labels_sha256,
                        "actor": "ai_agent",
                        "changed_ranges": pr.diff_ranges,
                        "summary": f"MCP patch updated {pr.mutated_frames} frames",
                    }
                )
            if pr.diverted_proposal_ids:
                rev = store.get_review_report()
                self._emit(
                    {
                        "type": "review_updated",
                        "sample_id": sid,
                        "review_sha256": rev["review_sha256"],
                        "label_sha256": rev["labels_sha256"],
                        "open_count": rev["report"]["summary"]["open_count"],
                    }
                )
            return pr.to_dict(), extra_content

        if name == "manage_review_and_proposals":
            sid = str(args.get("sample_id") or "").strip()
            op = str(args.get("op") or "").strip()
            if not sid or not op:
                raise ValidationFailureError("sample_id and op are required.")
            store = self.workspace.get_sample_store(sid)
            if op not in ("list", "upsert_issues"):
                raise ValidationFailureError("Only a human reviewer can resolve or verify proposals.")
            res = store.manage_review(
                op=op, issues=args.get("issues"), reviewer=args.get("reviewer"),
                decision=args.get("decision"), expected_review_sha256=args.get("expected_review_sha256"),
                expected_labels_sha256=args.get("expected_labels_sha256"), actor="ai_agent",
            )
            if op != "list":
                self._emit(
                    {
                        "type": "review_updated",
                        "sample_id": sid,
                        "review_sha256": res["review_sha256"],
                        "label_sha256": res["labels_sha256"],
                        "open_count": res["report"]["summary"]["open_count"],
                    }
                )
            return res, extra_content

        if name == "register_yolo_class":
            cname = str(args.get("class_name") or args.get("name") or "").strip()
            if not cname:
                raise ValidationFailureError("class_name is required.")
            with _optional_sample_filelock(self.workspace.battle_root, self.use_filelock):
                res = self.workspace.register_class(
                    cname,
                    actor="ai_agent",
                    expected_classes_sha256=args.get("expected_classes_sha256"),
                    known_schaledb_names=self._known_schaledb_names(),
                )
            return res, extra_content

        if name == "sync_dataset_index":
            allow_prune = bool(args.get("allow_prune", False))
            check_only = bool(args.get("check_only", False))
            canonicalize_in_place = bool(args.get("canonicalize_in_place", True))
            ds_ver = str(args.get("dataset_version") or "battle-raw-v1-cn-30k")
            try:
                with _optional_sample_filelock(self.workspace.battle_root, self.use_filelock):
                    summary = sync_battle_dataset(
                        self.workspace.battle_root,
                        dataset_version=ds_ver,
                        allow_prune=allow_prune,
                        canonicalize_in_place=canonicalize_in_place,
                        check_only=check_only,
                    )
            except PartialCacheSyncBlockedError as exc:
                raise AnnotatorError(
                    exc.code,
                    str(exc),
                    status_code=409,
                    exit_code=3,
                    details={
                        "missing_samples": exc.missing_samples[:32],
                        "resolved_count": exc.resolved_count,
                        "existing_count": exc.existing_count,
                    },
                ) from exc
            except ValueError as exc:
                raise ValidationFailureError(str(exc), code="DATASET_SYNC_VALIDATION_FAILED") from exc

            for c_sid in summary.get("canonicalized_samples") or []:
                self.workspace.invalidate_sample(c_sid)

            if not check_only:
                self._emit(
                    {
                        "type": "index_synced",
                        "dataset_version": summary["dataset_version"],
                        "total_verified_frames": summary["total_verified_frames"],
                        "total_boxes": summary["total_boxes"],
                    }
                )
            return summary, extra_content

        if name == "export_yolo_dataset":
            raw_out = str(args.get("output_dir") or "").strip()
            if not raw_out:
                raise ValidationFailureError("output_dir is required.")
            sids = args.get("sample_ids")
            sample_ids = [str(x) for x in sids] if isinstance(sids, list) else None
            res = self.workspace.export_yolo(
                raw_out,
                min_boxes=int(args.get("min_boxes", 50)),
                min_frames=int(args.get("min_frames", 0)),
                val_ratio=float(args.get("val_ratio", 0.15)),
                stride=int(args.get("stride", 1)),
                only_verified=bool(args.get("only_verified", True)),
                keep_empty_classes=bool(args.get("keep_empty_classes", False)),
                excluded_box_policy=str(args.get("excluded_box_policy") or "drop_frame"),
                sample_ids=sample_ids,
            )
            return res, extra_content

        raise AnnotatorError("UNKNOWN_MCP_TOOL", f"Unknown MCP tool: {name!r}", status_code=404)

    def handle_jsonrpc(self, msg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
        """Process one JSON-RPC 2.0 request/notification dict and return response dict (or None for notifications)."""
        if not isinstance(msg, dict) or msg.get("jsonrpc") != "2.0":
            return {
                "jsonrpc": "2.0",
                "id": msg.get("id") if isinstance(msg, dict) else None,
                "error": {"code": -32600, "message": "Invalid JSON-RPC 2.0 request"},
            }

        method = str(msg.get("method") or "")
        has_id = "id" in msg
        req_id = msg.get("id")
        params = msg.get("params") if isinstance(msg.get("params"), dict) else {}

        if not has_id:
            # JSON-RPC 2.0 notification (e.g. notifications/initialized, notifications/cancelled)
            return None

        if method == "initialize":
            client_proto = str(params.get("protocolVersion") or MCP_PROTOCOL_VERSION)
            negotiated = client_proto if client_proto in ("2024-11-05", "2025-03-26") else MCP_PROTOCOL_VERSION
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "protocolVersion": negotiated,
                    "capabilities": {"tools": {"listChanged": False}},
                    "serverInfo": {"name": "baas-battle-annotator", "version": __version__},
                },
            }

        if method == "ping":
            return {"jsonrpc": "2.0", "id": req_id, "result": {}}

        if method == "tools/list":
            return {"jsonrpc": "2.0", "id": req_id, "result": {"tools": MCP_TOOL_SCHEMAS}}

        if method == "tools/call":
            tool_name = str(params.get("name") or "")
            tool_args = params.get("arguments") if isinstance(params.get("arguments"), dict) else {}
            try:
                res_dict, extra_blocks = self.call_tool(tool_name, tool_args)
                return {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "content": [
                            {"type": "text", "text": json.dumps(res_dict, ensure_ascii=False)},
                            *extra_blocks,
                        ],
                        "structuredContent": res_dict,
                        "isError": False,
                    },
                }
            except AnnotatorError as exc:
                err_obj = exc.to_dict()
                return {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "content": [{"type": "text", "text": json.dumps(err_obj, ensure_ascii=False)}],
                        "structuredContent": err_obj,
                        "isError": True,
                    },
                }
            except Exception as exc:
                err_obj = {"code": "INTERNAL_ERROR", "error": "INTERNAL_ERROR", "message": str(exc)}
                return {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "content": [{"type": "text", "text": json.dumps(err_obj, ensure_ascii=False)}],
                        "structuredContent": err_obj,
                        "isError": True,
                    },
                }

        return {
            "jsonrpc": "2.0",
            "id": req_id,
            "error": {"code": -32601, "message": f"Method not found: {method}"},
        }


# =====================================================================
# Zero Split-Brain Auto-Proxy & Windows Binary `stdio` Loop
# =====================================================================


def _discover_live_daemon_mcp_url(battle_root: Path) -> Optional[str]:
    marker = battle_root / ".annotator_daemon.json"
    if not marker.is_file():
        return None
    try:
        import httpx

        info = json.loads(marker.read_text(encoding="utf-8"))
        host = str(info.get("host") or "127.0.0.1")
        if host not in ("127.0.0.1", "localhost", "::1"):
            return None
        if host == "::1":
            host = "[::1]"
        port = int(info.get("port") or 8765)
        base = f"http://{host}:{port}"
        with httpx.Client(trust_env=False, timeout=0.6) as client:
            r = client.get(f"{base}/api/v1/health")
            if r.status_code == 200:
                remote_root = Path(str(r.json().get("battle_root") or "")).resolve()
                if remote_root == battle_root.resolve():
                    if not r.json().get("capabilities", {}).get("verified_pixel_review"):
                        raise AnnotatorError("DAEMON_UPDATE_REQUIRED",
                                             "Restart the companion to enable verified pixel review.", exit_code=3)
                    return f"{base}/mcp"
    except AnnotatorError:
        raise
    except Exception:
        return None
    return None


def run_stdio_mcp_loop(battle_root: Path) -> int:
    """Run newline-delimited JSON-RPC 2.0 MCP transport over binary stdin/stdout."""
    logging.basicConfig(stream=sys.stderr, level=logging.WARNING, format="[baas-mcp] %(levelname)s: %(message)s")

    if os.name == "nt":
        try:
            import msvcrt

            msvcrt.setmode(sys.stdin.fileno(), os.O_BINARY)
            msvcrt.setmode(sys.stdout.fileno(), os.O_BINARY)
        except (io.UnsupportedOperation, OSError, AttributeError):
            pass

    in_buf = getattr(sys.stdin, "buffer", None)
    out_buf = getattr(sys.stdout, "buffer", None)

    workspace = BattleDatasetWorkspace(battle_root)
    local_dispatcher = McpToolDispatcher(workspace, enforce_lease=False, use_filelock=True)

    import httpx

    http_client = httpx.Client(trust_env=False, timeout=180.0)
    try:
        while True:
            raw_line = in_buf.readline() if in_buf is not None else sys.stdin.readline().encode("utf-8")
            if not raw_line:
                break
            line_str = raw_line.decode("utf-8", errors="replace").strip()
            if not line_str:
                continue

            try:
                msg = json.loads(line_str)
            except ValueError as exc:
                resp: Optional[Dict[str, Any]] = {
                    "jsonrpc": "2.0",
                    "id": None,
                    "error": {"code": -32700, "message": f"Parse error: {exc}"},
                }
            else:
                try:
                    proxy_url = _discover_live_daemon_mcp_url(workspace.battle_root)
                    resp = None
                except AnnotatorError as exc:
                    proxy_url = None
                    resp = {"jsonrpc": "2.0", "id": msg.get("id"),
                            "error": {"code": -32000, "message": str(exc)}}
                    if "id" not in msg:
                        continue
                if proxy_url is not None:
                    try:
                        pr = http_client.post(proxy_url, json=msg)
                        if pr.status_code == 202 or not pr.content:
                            resp = None
                        elif pr.status_code == 200:
                            resp = pr.json()
                        else:
                            raise RuntimeError("Unexpected response from the annotator daemon.")
                    except (httpx.HTTPError, RuntimeError, ValueError):
                        # The first request might already have committed. Never replay it locally.
                        if "id" in msg:
                            resp = {"jsonrpc": "2.0", "id": msg["id"], "error": {
                                "code": -32000, "message": "Daemon unavailable. Reload both revisions before retrying."
                            }}
                elif resp is None:
                    resp = local_dispatcher.handle_jsonrpc(msg)

            if resp is not None:
                encoded = (json.dumps(resp, ensure_ascii=False) + "\n").encode("utf-8")
                if out_buf is not None:
                    out_buf.write(encoded)
                    out_buf.flush()
                else:
                    sys.stdout.write(encoded.decode("utf-8"))
                    sys.stdout.flush()
    finally:
        http_client.close()
        workspace.close_all()
    return 0


# =====================================================================
# Deterministic 1:1 JSON CLI (`baas-annotator`)
# =====================================================================


def _default_battle_root() -> Path:
    env = os.environ.get("BAAS_BATTLE_ROOT")
    if env:
        return Path(env)
    candidate = Path("D:/github/datasets/baas_autofight_v2")
    if candidate.is_dir():
        return candidate
    return Path.cwd()


def build_cli_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="baas-annotator", description="BAAS Battle Dataset Companion Daemon, MCP & CLI")
    p.add_argument(
        "--battle-root",
        type=Path,
        default=_default_battle_root(),
        help="Path to local battle_recordings root (containing manifest.parquet & samples/).",
    )
    sub = p.add_subparsers(dest="command", required=True)

    # serve
    sp_serve = sub.add_parser("serve", help="Run loopback FastAPI + WebSocket + Streamable HTTP MCP daemon.")
    sp_serve.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_serve.add_argument("--host", default="127.0.0.1")
    sp_serve.add_argument("--port", type=int, default=8765)

    # mcp
    sp_mcp = sub.add_parser("mcp", help="Run stdio JSON-RPC 2.0 MCP server (auto-proxies if daemon is live).")
    sp_mcp.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)

    # overview
    sp_ov = sub.add_parser("overview", help="Get dataset overview.")
    sp_ov.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_ov.add_argument("--filter-state", default=None)
    sp_ov.add_argument("--missing-class", default=None)
    sp_ov.add_argument("--has-open-issues", action="store_true", default=None)
    sp_ov.add_argument("--limit", type=int, default=50)
    sp_ov.add_argument("--offset", type=int, default=0)
    sp_ov.add_argument("--json", action="store_true", default=True)

    sp_cal = sub.add_parser("calibration", help="List the read-only calibration queue.")
    sp_cal.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)

    # sample
    sp_sm = sub.add_parser("sample", help="Inspect one sample.")
    sp_sm.add_argument("sample_id")
    sp_sm.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_sm.add_argument("--json", action="store_true", default=True)

    # frames
    sp_fr = sub.add_parser("frames", help="Query sample frames and YOLO boxes.")
    sp_fr.add_argument("sample_id")
    sp_fr.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_fr.add_argument("--range", nargs=2, type=int, metavar=("START", "END"), default=None)
    sp_fr.add_argument("--stride", type=int, default=1)
    sp_fr.add_argument("--sources", default=None, help="Comma-separated label_source codes, e.g. 0,1")
    sp_fr.add_argument("--no-dedup", action="store_true")
    sp_fr.add_argument("--anomaly-rule", default=None)
    sp_fr.add_argument("--limit", type=int, default=25)
    sp_fr.add_argument("--json", action="store_true", default=True)

    # render
    sp_rn = sub.add_parser("render", help="Render WebP visual inspection view (V1..V4).")
    sp_rn.add_argument("sample_id")
    sp_rn.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_rn.add_argument("--mode", default="som_frame", choices=["formation_header", "som_frame", "crop_grid", "temporal_strip"])
    sp_rn.add_argument("--frame", type=int, default=0)
    sp_rn.add_argument("--frames", default=None, help="Comma-separated frame indices for temporal_strip.")
    sp_rn.add_argument("--span-step", type=int, default=2)
    sp_rn.add_argument("--json", action="store_true", default=True)

    # assist
    sp_as = sub.add_parser("assist", help="Run assisted pre-labeling, VLM grounding, 4-DoF tracking, or QA scan.")
    sp_as.add_argument("sample_id")
    sp_as.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_as.add_argument("--task", required=True)
    sp_as.add_argument("--params-json", default="{}")
    sp_as.add_argument("--commit-mode", default=None, choices=["preview", "stage_proposals", "apply_prelabel"])
    sp_as.add_argument("--json", action="store_true", default=True)

    # patch
    sp_pt = sub.add_parser("patch", help="Apply TypedLabelOperation[] batch to labels.pb.")
    sp_pt.add_argument("sample_id")
    sp_pt.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    grp = sp_pt.add_mutually_exclusive_group(required=True)
    grp.add_argument("--ops-json", help="Inline JSON array of TypedLabelOperation objects.")
    grp.add_argument("--ops-file", type=Path, help="Path to JSON file containing TypedLabelOperation[] (or {'operations': [...]}).")
    sp_pt.add_argument("--expected-sha256", default=None)
    sp_pt.add_argument("--preview", action="store_true")
    sp_pt.add_argument("--on-human-verified", default="reject", choices=["reject", "skip_and_propose"])
    sp_pt.add_argument("--json", action="store_true", default=True)

    # review
    sp_rv = sub.add_parser("review", help="List or stage pending issues in ai_review.json.")
    sp_rv.add_argument("sample_id")
    sp_rv.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_rv.add_argument("--op", default="list", choices=["list", "upsert_issues"])
    sp_rv.add_argument("--issues-json", default=None)
    sp_rv.add_argument("--expected-review-sha256", default=None)
    sp_rv.add_argument("--expected-labels-sha256", default=None)
    sp_rv.add_argument("--json", action="store_true", default=True)

    # classes
    sp_cl = sub.add_parser("classes", help="Manage append-only yolo_classes.yaml.")
    sp_cl_sub = sp_cl.add_subparsers(dest="classes_cmd", required=True)
    sp_cl_add = sp_cl_sub.add_parser("add", help="Append a canonical student class.")
    sp_cl_add.add_argument("class_name")
    sp_cl_add.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_cl_add.add_argument("--expected-sha256", default=None)
    sp_cl_add.add_argument("--json", action="store_true", default=True)

    # sync
    sp_sy = sub.add_parser("sync", help="Reconcile labels.pb vocabularies and rebuild manifest/stats Parquet + dataset_index.pb.")
    sp_sy.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_sy.add_argument("--allow-prune", action="store_true")
    sp_sy.add_argument("--check-only", action="store_true")
    sp_sy.add_argument("--no-canonicalize", action="store_true")
    sp_sy.add_argument("--dataset-version", default="battle-raw-v1-cn-30k")
    sp_sy.add_argument("--json", action="store_true", default=True)

    # export-yolo
    sp_ex = sub.add_parser("export-yolo", help="Export compact 0..K-1 YOLO training dataset with rare-class contamination guard.")
    sp_ex.add_argument("--battle-root", type=Path, dest="sub_battle_root", default=None)
    sp_ex.add_argument("--output-dir", type=Path, required=True)
    sp_ex.add_argument("--min-boxes", type=int, default=50)
    sp_ex.add_argument("--min-frames", type=int, default=0)
    sp_ex.add_argument("--val-ratio", type=float, default=0.15)
    sp_ex.add_argument("--stride", type=int, default=1)
    sp_ex.add_argument("--only-verified", action="store_true", default=True,
                       help="Production exports require human verification.")
    sp_ex.add_argument("--keep-empty-classes", action="store_true")
    sp_ex.add_argument("--excluded-box-policy", choices=["drop_frame", "strip_box"], default="drop_frame")
    sp_ex.add_argument("--samples", default=None, help="Optional comma-separated sample_id filter.")
    sp_ex.add_argument("--json", action="store_true", default=True)

    return p


def _emit_cli_json(doc: Any, *, stream: Any = None) -> None:
    target = stream if stream is not None else sys.stdout
    target.write(json.dumps(doc, ensure_ascii=False, indent=2) + "\n")
    target.flush()


def run_cli(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_cli_parser()
    ns = parser.parse_args(argv)
    battle_root: Path = (getattr(ns, "sub_battle_root", None) or ns.battle_root).expanduser().resolve()

    if ns.command == "serve":
        from .server import run_server

        run_server(battle_root=battle_root, host=ns.host, port=ns.port)
        return 0

    if ns.command == "mcp":
        return run_stdio_mcp_loop(battle_root)

    # Map CLI subcommand -> shared MCP tool name + arguments!
    try:
        if ns.command == "overview":
            tool_name = "get_dataset_overview"
            tool_args: Dict[str, Any] = {
                "filter_state": ns.filter_state,
                "missing_class": ns.missing_class,
                "has_open_issues": ns.has_open_issues,
                "limit": ns.limit,
                "offset": ns.offset,
            }
        elif ns.command == "calibration":
            tool_name, tool_args = "get_calibration_queue", {}
        elif ns.command == "sample":
            tool_name = "inspect_sample"
            tool_args = {"sample_id": ns.sample_id}
        elif ns.command == "frames":
            sources = [int(x.strip()) for x in ns.sources.split(",") if x.strip()] if ns.sources else None
            tool_name = "query_frames"
            tool_args = {
                "sample_id": ns.sample_id,
                "frame_range": ns.range,
                "stride": ns.stride,
                "label_sources": sources,
                "dedup_entities": not ns.no_dedup,
                "anomaly_rule": ns.anomaly_rule,
                "limit": ns.limit,
            }
        elif ns.command == "render":
            f_list = [int(x.strip()) for x in ns.frames.split(",") if x.strip()] if ns.frames else None
            tool_name = "render_inspection_view"
            tool_args = {
                "sample_id": ns.sample_id,
                "mode": ns.mode,
                "frame_idx": ns.frame,
                "frame_indices": f_list,
                "span_step": ns.span_step,
            }
        elif ns.command == "assist":
            params_obj = json.loads(ns.params_json) if ns.params_json else {}
            if ns.commit_mode:
                params_obj["commit_mode"] = ns.commit_mode
            tool_name = "run_auto_assist"
            tool_args = {"sample_id": ns.sample_id, "task": ns.task, "params": params_obj}
        elif ns.command == "patch":
            if ns.ops_file is not None:
                loaded = json.loads(ns.ops_file.read_text(encoding="utf-8"))
                ops_list = loaded["operations"] if isinstance(loaded, dict) and "operations" in loaded else loaded
            else:
                ops_list = json.loads(ns.ops_json)
            tool_name = "apply_label_operations"
            tool_args = {
                "sample_id": ns.sample_id,
                "operations": ops_list,
                "expected_labels_sha256": ns.expected_sha256,
                "preview_only": ns.preview,
                "on_human_verified": ns.on_human_verified,
            }
        elif ns.command == "review":
            issues_list = json.loads(ns.issues_json) if ns.issues_json else None
            tool_name = "manage_review_and_proposals"
            tool_args = {
                "sample_id": ns.sample_id,
                "op": ns.op,
                "issues": issues_list,
                "expected_review_sha256": ns.expected_review_sha256,
                "expected_labels_sha256": ns.expected_labels_sha256,
            }
        elif ns.command == "classes":
            tool_name = "register_yolo_class"
            tool_args = {"class_name": ns.class_name, "expected_classes_sha256": ns.expected_sha256}
        elif ns.command == "sync":
            tool_name = "sync_dataset_index"
            tool_args = {
                "allow_prune": ns.allow_prune,
                "check_only": ns.check_only,
                "canonicalize_in_place": not ns.no_canonicalize,
                "dataset_version": ns.dataset_version,
            }
        elif ns.command == "export-yolo":
            sids = [x.strip() for x in ns.samples.split(",") if x.strip()] if ns.samples else None
            tool_name = "export_yolo_dataset"
            tool_args = {
                "output_dir": str(ns.output_dir.expanduser().resolve()),
                "min_boxes": ns.min_boxes,
                "min_frames": ns.min_frames,
                "val_ratio": ns.val_ratio,
                "stride": ns.stride,
                "only_verified": ns.only_verified,
                "keep_empty_classes": ns.keep_empty_classes,
                "excluded_box_policy": ns.excluded_box_policy,
                "sample_ids": sids,
            }
        else:
            raise AnnotatorError("UNKNOWN_COMMAND", f"Unknown command: {ns.command}", exit_code=1)

        # Auto-proxy through live daemon if active so UI leases & WebSocket events fire live!
        proxy_url = _discover_live_daemon_mcp_url(battle_root)
        if proxy_url is not None:
            import httpx

            rpc_req = {
                "jsonrpc": "2.0",
                "id": "cli-1",
                "method": "tools/call",
                "params": {"name": tool_name, "arguments": tool_args},
            }
            with httpx.Client(trust_env=False, timeout=180.0) as client:
                r = client.post(proxy_url, json=rpc_req)
                if r.status_code == 200:
                    rpc_res = r.json().get("result") or {}
                    sc = rpc_res.get("structuredContent") or {}
                    if rpc_res.get("isError"):
                        err_code = str(sc.get("code") or sc.get("error") or "ERROR")
                        exit_c = (
                            3
                            if err_code
                            in (
                                "REVISION_CONFLICT",
                                "UI_LEASE_ACTIVE",
                                "MCP_LEASE_ACTIVE",
                                "HUMAN_VERIFIED_PROTECTED",
                                "PARTIAL_CACHE_SYNC_BLOCKED",
                                "FORMATION_PRIOR_REQUIRED",
                            )
                            else (2 if "VALIDATION" in err_code else 1)
                        )
                        _emit_cli_json(sc, stream=sys.stderr)
                        return exit_c
                    _emit_cli_json(sc)
                    return 0
                raise AnnotatorError("DAEMON_UNAVAILABLE", "Reload revisions before retrying.", exit_code=3)

        workspace = BattleDatasetWorkspace(battle_root)
        try:
            dispatcher = McpToolDispatcher(workspace, enforce_lease=False, use_filelock=True)
            res_dict, _ = dispatcher.call_tool(tool_name, tool_args)
            _emit_cli_json(res_dict)
            return 0
        finally:
            workspace.close_all()

    except (
        RevisionConflictError,
        LeaseConflictError,
        HumanVerifiedProtectedError,
    ) as exc:
        _emit_cli_json(exc.to_dict(), stream=sys.stderr)
        return 3
    except ValidationFailureError as exc:
        _emit_cli_json(exc.to_dict(), stream=sys.stderr)
        return 2
    except AnnotatorError as exc:
        _emit_cli_json(exc.to_dict(), stream=sys.stderr)
        return int(exc.exit_code or 1)
    except Exception as exc:
        _emit_cli_json({"code": "CLI_ERROR", "error": "CLI_ERROR", "message": str(exc)}, stream=sys.stderr)
        return 1


def main() -> None:
    raise SystemExit(run_cli())


if __name__ == "__main__":
    main()
