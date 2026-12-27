"""Validate MCAP + labels.pb battle recordings and rebuild all repository stats/index files.

Atomically derives read-only materialized tables from immutable `samples/<id>/*_0.mcap`
(or Zero-MCAP Skeleton `samples/<id>/metadata.yaml` + cached `manifest.parquet`/`dataset_index.pb`),
mutable `samples/<id>/labels.pb`, `yolo_classes.yaml`, and `annotation_tasks.json`:
  - `manifest.parquet`              (1 row per session: metadata + workflow + frame completion)
  - `tables/class_stats.parquet`    (1 row per YOLO class or recorded formation student)
  - `tables/mode_stats.parquet`     (1 row per (server, battle_type, slot_count) bucket)
  - `dataset_index.pb`              (Protobuf3 DatasetIndex for C++/Python tooling)
  - `annotation_tasks.json`         (Synced task ledger preserving owner/split/review state)
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

import pyarrow as pa
import pyarrow.parquet as pq
import yaml

_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

from baas_annotator.models import (  # noqa: E402
    detect_has_enemy_students,
    parse_formation_field,
    read_sample_metadata_custom_data,
)


class PartialCacheSyncBlockedError(ValueError):
    """Raised when local samples/ is missing sessions recorded in manifest.parquet without --allow-prune."""

    def __init__(self, missing_samples: Sequence[str], resolved_count: int, existing_count: int) -> None:
        self.code = "PARTIAL_CACHE_SYNC_BLOCKED"
        self.status_code = 409
        self.missing_samples = list(missing_samples)
        self.resolved_count = resolved_count
        self.existing_count = existing_count
        preview = ", ".join(self.missing_samples[:8])
        if len(self.missing_samples) > 8:
            preview += f", ... (+{len(self.missing_samples) - 8} more)"
        super().__init__(
            f"Refusing to sync partial local cache ({resolved_count}/{existing_count} samples present; "
            f"missing: {preview}). Pull the 161 KiB zero-MCAP skeleton first or pass --allow-prune."
        )


def _ensure_pb2_importable(pb2_dir: Optional[Path] = None) -> None:
    """Locate generated `baas_battle_recording_pb2.py` from explicit arg, local dir, or BAAS_Cpp build."""
    candidates: List[Path] = []
    if pb2_dir is not None:
        candidates.append(pb2_dir)
    repo_root = _THIS_DIR.parents[3]  # BAAS_Cpp root
    candidates.extend(
        [
            _THIS_DIR,
            repo_root / "build" / "conan-windows-msvc-release-tools" / "generated" / "battle_recorder",
            repo_root / "build" / "generated" / "battle_recorder",
        ]
    )
    for c in candidates:
        if (c / "baas_battle_recording_pb2.py").is_file():
            if str(c) not in sys.path:
                sys.path.insert(0, str(c))
            return


LABEL_SOURCE_UNLABELED = 0
LABEL_SOURCE_AUTO_PRELABEL = 1
LABEL_SOURCE_HUMAN_VERIFIED = 2
LABEL_SOURCE_HUMAN_SKIP = 3

VALID_MASK_COST = 0x01
VALID_MASK_TIMER = 0x02
VALID_MASK_BOSS_HP = 0x04
VALID_MASK_SKILL_SLOTS = 0x08
VALID_MASK_YOLO_BOXES = 0x10
VALID_MASK_BATTLE_PHASE = 0x20
VALID_MASK_HUD_ANY = (
    VALID_MASK_COST | VALID_MASK_TIMER | VALID_MASK_BOSS_HP | VALID_MASK_SKILL_SLOTS | VALID_MASK_BATTLE_PHASE
)

EXPLICIT_WORKFLOW_STATES = {"submitted", "rework", "approved"}
VALID_SPLITS = {"unassigned", "train", "val", "golden_eval"}


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _write_text_atomic(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    os.replace(tmp, path)


def _write_bytes_atomic(path: Path, payload: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + f".{os.getpid()}.tmp")
    with open(tmp, "wb") as f:
        f.write(payload)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _format_yolo_classes_yaml_text(class_names: Sequence[str]) -> str:
    header = (
        "# Canonical append-only YOLO class registry for Pur1fy/BAAS-Dataset.\n"
        "# RULE: NEVER renumber or remove existing IDs (0..16 preserved from legacy labels.yaml).\n"
        "# Always append new students/bosses strictly at the tail.\n"
        "names:\n"
    )
    yaml_indicator_starts = ("*", "&", "!", "%", "@", "`", "'", '"', "?", "-")
    yaml_special_chars = (":", "#", "{", "}", "[", "]", ",")
    lines = [header]
    for cid, raw_name in enumerate(class_names):
        cname = str(raw_name).strip()
        needs_quote = (
            not cname
            or cname.startswith(yaml_indicator_starts)
            or any(ch in cname for ch in yaml_special_chars)
        )
        if needs_quote:
            escaped = cname.replace("\\", "\\\\").replace('"', '\\"')
            lines.append(f'  {cid}: "{escaped}"\n')
        else:
            lines.append(f"  {cid}: {cname}\n")
    return "".join(lines)


def _load_schaledb_canonicalizer(battle_root: Path) -> Optional[Callable[[str], Optional[str]]]:
    try:
        from baas_annotator.assist.schaledb import SchaleDbCatalog

        cat = SchaleDbCatalog(battle_root=battle_root)
        if cat.is_loaded:
            return cat.canonicalize_name
    except Exception:
        pass
    return None


def _validate_and_normalize_pb_vocab(
    sample_id: str,
    raw_names: Sequence[str],
    canonicalize_fn: Optional[Callable[[str], Optional[str]]] = None,
) -> List[str]:
    normalized: List[str] = []
    seen: set[str] = set()
    for idx, raw in enumerate(raw_names):
        clean = str(raw).strip()
        if not clean:
            raise ValueError(f"[{sample_id}] blank class name at index {idx} in labels.yolo_class_names")
        if canonicalize_fn is not None:
            resolved = canonicalize_fn(clean)
            if resolved:
                clean = resolved
        if clean in seen:
            raise ValueError(f"[{sample_id}] duplicate class name {clean!r} in labels.yolo_class_names")
        seen.add(clean)
        normalized.append(clean)
    return normalized


def _write_parquet_atomic(path: Path, table: pa.Table) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".parquet.tmp")
    pq.write_table(table, tmp, compression="zstd")
    os.replace(tmp, path)


def load_yolo_classes(classes_yaml: Path) -> List[str]:
    """Load canonical append-only YOLO class names (0..N-1) from yolo_classes.yaml."""
    if not classes_yaml.is_file():
        return []
    raw = yaml.safe_load(classes_yaml.read_text(encoding="utf-8")) or {}
    names = raw.get("names", {})
    if isinstance(names, list):
        return [str(x) for x in names]
    if isinstance(names, dict):
        items = sorted((int(k), str(v)) for k, v in names.items())
        expected_ids = list(range(len(items)))
        actual_ids = [k for k, _ in items]
        if actual_ids != expected_ids:
            raise ValueError(f"Non-contiguous class IDs in {classes_yaml}: {actual_ids}")
        return [v for _, v in items]
    raise ValueError(f"Unsupported names format in {classes_yaml}")


def validate_and_summarize_labels(
    sample_id: str,
    frame_count: int,
    labels: Any,
    global_classes: Sequence[str],
    *,
    canonicalize_fn: Optional[Callable[[str], Optional[str]]] = None,
) -> Dict[str, Any]:
    """Validate BattleLabelTable invariants and compute per-sample & per-class aggregates.

    Supports distributed `labels.yolo_class_names` tail ordering by resolving box classes
    through canonical class names (`labels.yolo_class_names[cid]` -> `global_classes` ID).
    """
    if int(labels.frame_count) != frame_count:
        raise ValueError(f"[{sample_id}] labels.frame_count={labels.frame_count} != mcap.frame_count={frame_count}")

    local_classes = _validate_and_normalize_pb_vocab(
        sample_id,
        list(labels.yolo_class_names),
        canonicalize_fn=canonicalize_fn,
    )
    effective_classes = list(global_classes)
    global_id_by_name = {cname: idx for idx, cname in enumerate(effective_classes)}
    for cname in local_classes:
        if cname not in global_id_by_name:
            global_id_by_name[cname] = len(effective_classes)
            effective_classes.append(cname)

    vocab_for_boxes = local_classes if local_classes else effective_classes
    lut_to_global = [global_id_by_name[cname] for cname in vocab_for_boxes]

    sources = list(labels.label_source)
    masks = list(labels.valid_mask)
    if len(sources) not in (0, frame_count):
        raise ValueError(f"[{sample_id}] len(label_source)={len(sources)} != {frame_count}")
    if len(masks) not in (0, frame_count):
        raise ValueError(f"[{sample_id}] len(valid_mask)={len(masks)} != {frame_count}")

    offsets = list(labels.yolo_box_offset)
    n_boxes = len(labels.yolo_cls)
    if len(offsets) not in (0, frame_count + 1):
        raise ValueError(f"[{sample_id}] len(yolo_box_offset)={len(offsets)} expected 0 or {frame_count + 1}")
    if offsets:
        if offsets[0] != 0 or offsets[-1] != n_boxes:
            raise ValueError(
                f"[{sample_id}] invalid CSR bounds: offsets[0]={offsets[0]}, offsets[-1]={offsets[-1]}, n_boxes={n_boxes}"
            )
        for i in range(frame_count):
            if offsets[i + 1] < offsets[i]:
                raise ValueError(f"[{sample_id}] non-monotonic yolo_box_offset at frame {i}")
    if not (
        len(labels.yolo_cx) == n_boxes
        and len(labels.yolo_cy) == n_boxes
        and len(labels.yolo_w) == n_boxes
        and len(labels.yolo_h) == n_boxes
    ):
        raise ValueError(f"[{sample_id}] YOLO box coordinate column length mismatch (expected {n_boxes})")

    confs = list(labels.yolo_conf)
    if len(confs) not in (0, n_boxes):
        raise ValueError(f"[{sample_id}] len(yolo_conf)={len(confs)} expected 0 or {n_boxes}")

    max_cls = len(vocab_for_boxes)
    for bi in range(n_boxes):
        cid = int(labels.yolo_cls[bi])
        if cid < 0 or (max_cls > 0 and cid >= max_cls):
            raise ValueError(f"[{sample_id}] box {bi} has out-of-range class id {cid} (num_classes={max_cls})")
        for coord_name, val in (
            ("cx", labels.yolo_cx[bi]),
            ("cy", labels.yolo_cy[bi]),
            ("w", labels.yolo_w[bi]),
            ("h", labels.yolo_h[bi]),
        ):
            if not (0.0 <= float(val) <= 1.0):
                raise ValueError(f"[{sample_id}] box {bi} {coord_name}={val} out of [0, 1]")
        if confs and not (0.0 <= float(confs[bi]) <= 1.0):
            raise ValueError(f"[{sample_id}] box {bi} conf={confs[bi]} out of [0, 1]")

    yolo_verified_frames = 0
    yolo_prelabeled_frames = 0
    yolo_negative_frames = 0
    hud_verified_frames = 0
    verified_box_count = 0
    prelabeled_box_count = 0

    # Per-class counters within this sample
    cls_verified_frames: Dict[int, int] = collections.defaultdict(int)
    cls_verified_boxes: Dict[int, int] = collections.defaultdict(int)
    cls_prelabeled_boxes: Dict[int, int] = collections.defaultdict(int)
    labeled_class_ids: set[int] = set()

    for t in range(frame_count):
        src = int(sources[t]) if sources else (LABEL_SOURCE_HUMAN_VERIFIED if (offsets and offsets[t] < offsets[t + 1]) else 0)
        msk = int(masks[t]) if masks else (VALID_MASK_YOLO_BOXES if (offsets and offsets[t] < offsets[t + 1]) else 0)

        b0 = int(offsets[t]) if offsets else 0
        b1 = int(offsets[t + 1]) if offsets else 0
        frame_boxes = b1 - b0

        if src == LABEL_SOURCE_HUMAN_VERIFIED and (msk & VALID_MASK_HUD_ANY):
            hud_verified_frames += 1

        if src == LABEL_SOURCE_HUMAN_VERIFIED and (msk & VALID_MASK_YOLO_BOXES):
            yolo_verified_frames += 1
            verified_box_count += frame_boxes
            if frame_boxes == 0:
                yolo_negative_frames += 1
            seen_in_frame: set[int] = set()
            for bi in range(b0, b1):
                raw_cid = int(labels.yolo_cls[bi])
                cid = lut_to_global[raw_cid] if raw_cid < len(lut_to_global) else raw_cid
                cls_verified_boxes[cid] += 1
                seen_in_frame.add(cid)
                labeled_class_ids.add(cid)
            for cid in seen_in_frame:
                cls_verified_frames[cid] += 1
        elif src == LABEL_SOURCE_AUTO_PRELABEL and (msk & VALID_MASK_YOLO_BOXES):
            yolo_prelabeled_frames += 1
            prelabeled_box_count += frame_boxes
            for bi in range(b0, b1):
                raw_cid = int(labels.yolo_cls[bi])
                cid = lut_to_global[raw_cid] if raw_cid < len(lut_to_global) else raw_cid
                cls_prelabeled_boxes[cid] += 1
                labeled_class_ids.add(cid)

    labeled_class_names = sorted(
        effective_classes[cid] if cid < len(effective_classes) else f"class_{cid}"
        for cid in labeled_class_ids
    )

    return {
        "yolo_verified_frames": yolo_verified_frames,
        "yolo_prelabeled_frames": yolo_prelabeled_frames,
        "yolo_negative_frames": yolo_negative_frames,
        "yolo_box_count": n_boxes,
        "verified_box_count": verified_box_count,
        "prelabeled_box_count": prelabeled_box_count,
        "hud_verified_frames": hud_verified_frames,
        "labeled_classes": labeled_class_names,
        "cls_verified_frames": dict(cls_verified_frames),
        "cls_verified_boxes": dict(cls_verified_boxes),
        "cls_prelabeled_boxes": dict(cls_prelabeled_boxes),
    }


def derive_workflow_state(
    existing_state: Optional[str],
    has_labels: bool,
    frame_count: int,
    yolo_verified_frames: int,
    yolo_prelabeled_frames: int,
    hud_verified_frames: int,
) -> str:
    """Derive SyncWorkflowState-compatible status while honoring explicit review states."""
    if existing_state in EXPLICIT_WORKFLOW_STATES and has_labels:
        return existing_state
    if not has_labels:
        return "raw"
    if yolo_verified_frames >= frame_count and frame_count > 0:
        return "annotated"
    if yolo_verified_frames > 0 or hud_verified_frames > 0:
        return "annotating"
    if yolo_prelabeled_frames > 0:
        return "prelabeled"
    return "raw"


def _split_csv_clean(raw: Any) -> List[str]:
    return parse_formation_field(raw)


def _hydrate_skeleton_sample_meta(
    sdir: Path,
    existing_manifest_row: Optional[Dict[str, Any]],
    existing_index_entry: Optional[Any],
) -> Dict[str, Any]:
    """Reconstruct the immutable sample metadata fields when *_0.mcap is absent locally."""
    md_path = sdir / "metadata.yaml"
    doc: Dict[str, Any] = {}
    if md_path.is_file():
        loaded = yaml.safe_load(md_path.read_text(encoding="utf-8")) or {}
        doc = loaded.get("rosbag2_bagfile_information") or {}
    cd = doc.get("custom_data") or {}
    rel_files = doc.get("relative_file_paths") or []
    mr = existing_manifest_row or {}

    sid = str(cd.get("baas.sample_id") or mr.get("sample_id") or sdir.name)
    mcap_filename = str(
        (rel_files[0] if rel_files else None)
        or mr.get("mcap_filename")
        or (getattr(existing_index_entry, "mcap_filename", "") if existing_index_entry is not None else "")
        or f"{sid}_0.mcap"
    )
    res_str = str(cd.get("baas.resolution") or "")
    if "x" in res_str.lower():
        w_s, h_s = res_str.lower().split("x", 1)
        width, height = int(w_s), int(h_s)
    else:
        width = int(mr.get("width") or 1280)
        height = int(mr.get("height") or 720)

    slot_count = int(cd.get("baas.slot_count") or mr.get("slot_count") or 3)
    default_max_cost = 20.0 if slot_count == 5 else 10.0
    max_cost = float(mr["max_cost"]) if "max_cost" in mr and mr["max_cost"] is not None else default_max_cost
    screenshot_method = str(cd.get("baas.screenshot_method") or mr.get("screenshot_method") or "unknown")
    emulator = str(mr.get("emulator") or ("mumu" if screenshot_method == "nemu" else "unknown"))
    mcap_size_mb = round(float(mr.get("mcap_size_mb") or 0.0), 2)
    recovered = bool(getattr(existing_index_entry, "recovered", False)) if existing_index_entry is not None else False

    frame_count = int(cd.get("baas.frame_count") or mr.get("frame_count") or doc.get("message_count") or 0)
    unique_pngs = int(cd.get("baas.unique_png_count") or mr.get("unique_png_count") or doc.get("message_count") or frame_count)
    battle_type = str(cd.get("baas.battle_type") or mr.get("battle_type") or "unknown")
    formation = _split_csv_clean(cd.get("baas.formation")) if "baas.formation" in cd else _split_csv_clean(mr.get("formation"))
    enemy_formation = (
        _split_csv_clean(cd.get("baas.enemy_formation"))
        if "baas.enemy_formation" in cd
        else _split_csv_clean(mr.get("enemy_formation"))
    )
    scene_tags = _split_csv_clean(cd.get("baas.scene_tags")) if "baas.scene_tags" in cd else _split_csv_clean(mr.get("scene_tags"))
    has_enemy_students = detect_has_enemy_students(
        battle_type=battle_type,
        scene_tags=scene_tags,
        enemy_formation=enemy_formation,
    )

    return {
        "sample_id": sid,
        "mcap_filename": mcap_filename,
        "capture_mode": str(cd.get("baas.capture_mode") or mr.get("capture_mode") or "session"),
        "server": str(cd.get("baas.server") or mr.get("server") or "unknown"),
        "language": str(cd.get("baas.language") or mr.get("language") or "unknown"),
        "emulator": emulator,
        "screenshot_method": screenshot_method,
        "battle_type": battle_type,
        "boss": str(cd.get("baas.boss") or mr.get("boss") or ""),
        "slot_count": slot_count,
        "max_cost": max_cost,
        "width": width,
        "height": height,
        "target_fps": float(cd.get("baas.target_fps") if "baas.target_fps" in cd else (mr.get("target_fps") or 0.0)),
        "actual_fps": float(cd.get("baas.actual_fps") if "baas.actual_fps" in cd else (mr.get("actual_fps") or 0.0)),
        "frame_count": frame_count,
        "unique_png_count": unique_pngs,
        "mcap_size_mb": mcap_size_mb,
        "capture_p50_ms": float(cd.get("baas.capture_p50_ms") if "baas.capture_p50_ms" in cd else (mr.get("capture_p50_ms") or 0.0)),
        "capture_p95_ms": float(cd.get("baas.capture_p95_ms") if "baas.capture_p95_ms" in cd else (mr.get("capture_p95_ms") or 0.0)),
        "jitter_p95_ms": float(cd.get("baas.jitter_p95_ms") if "baas.jitter_p95_ms" in cd else (mr.get("jitter_p95_ms") or 0.0)),
        "formation": formation,
        "enemy_formation": enemy_formation,
        "has_enemy_students": has_enemy_students,
        "scene_tags": scene_tags,
        "created_at": str(cd.get("baas.created_at") or mr.get("created_at") or ""),
        "recovered": recovered,
    }


def sync_battle_dataset(
    battle_root: Path,
    *,
    dataset_version: str = "battle-raw-v1-cn-30k",
    pb2_dir: Optional[Path] = None,
    allow_prune: bool = False,
    canonicalize_in_place: bool = True,
    check_only: bool = False,
) -> Dict[str, Any]:
    """Validate all MCAP/skeleton + labels.pb samples, reconcile distributed vocabularies, and rebuild index files."""
    _ensure_pb2_importable(pb2_dir)
    import numpy as np

    import baas_battle_recording_pb2 as pb
    from mcap_dataset_reader import McapBattleSample

    samples_root = battle_root / "samples"
    classes_yaml = battle_root / "yolo_classes.yaml"
    tasks_json_path = battle_root / "annotation_tasks.json"
    manifest_pq_path = battle_root / "manifest.parquet"
    class_stats_pq_path = battle_root / "tables" / "class_stats.parquet"
    mode_stats_pq_path = battle_root / "tables" / "mode_stats.parquet"
    dataset_index_pb_path = battle_root / "dataset_index.pb"

    global_classes = list(load_yolo_classes(classes_yaml))
    canonicalize_fn = _load_schaledb_canonicalizer(battle_root)
    do_write_index = not bool(check_only)
    do_canonicalize = bool(canonicalize_in_place) and not bool(check_only)
    existing_tasks_doc: Dict[str, Any] = {}
    if tasks_json_path.is_file():
        existing_tasks_doc = json.loads(tasks_json_path.read_text(encoding="utf-8"))
    existing_tasks: Dict[str, Dict[str, Any]] = existing_tasks_doc.get("tasks", {})

    existing_manifest_by_id: Dict[str, Dict[str, Any]] = {}
    if manifest_pq_path.is_file():
        prev_tbl = pq.read_table(manifest_pq_path)
        for row in prev_tbl.to_pylist():
            if row.get("sample_id"):
                existing_manifest_by_id[str(row["sample_id"])] = row

    existing_index_by_id: Dict[str, Any] = {}
    if dataset_index_pb_path.is_file():
        prev_idx = pb.DatasetIndex()
        prev_idx.ParseFromString(dataset_index_pb_path.read_bytes())
        for ent in prev_idx.samples:
            if ent.sample_id:
                existing_index_by_id[str(ent.sample_id)] = ent

    if samples_root.is_dir():
        sample_dirs = sorted(
            p
            for p in samples_root.iterdir()
            if p.is_dir() and ((p / "metadata.yaml").is_file() or bool(list(p.glob("*.mcap"))))
        )
    else:
        sample_dirs = []

    # Hard Shrink Guard: protect partial local caches against wiping out unpulled remote sessions.
    if existing_manifest_by_id and not allow_prune:
        resolved_dir_names = {p.name for p in sample_dirs}
        missing = sorted(sid for sid in existing_manifest_by_id if sid not in resolved_dir_names)
        if missing:
            raise PartialCacheSyncBlockedError(
                missing_samples=missing,
                resolved_count=len(sample_dirs),
                existing_count=len(existing_manifest_by_id),
            )

    # Pass 1: Discover and reconcile distributed labels.pb vocabularies into root yolo_classes.yaml.
    added_classes: List[str] = []
    preloaded_local_vocab: Dict[Path, List[str]] = {}
    global_seen = set(global_classes)
    for sdir in sample_dirs:
        lp = sdir / "labels.pb"
        if not lp.is_file():
            continue
        probe_pb = pb.BattleLabelTable()
        probe_pb.ParseFromString(lp.read_bytes())
        sid_hint = probe_pb.sample_id or sdir.name
        norm_local = _validate_and_normalize_pb_vocab(
            sid_hint,
            list(probe_pb.yolo_class_names),
            canonicalize_fn=canonicalize_fn,
        )
        # Validate box IDs against sample's own local vocab (or global fallback if legacy empty) before merging!
        ref_vocab_len = len(norm_local) if norm_local else len(global_classes)
        for bi, raw_cid in enumerate(probe_pb.yolo_cls):
            cid = int(raw_cid)
            if cid < 0 or (ref_vocab_len > 0 and cid >= ref_vocab_len):
                raise ValueError(
                    f"[{sid_hint}] box {bi} has out-of-range class id {cid} (local_vocab_len={ref_vocab_len})"
                )
        preloaded_local_vocab[sdir] = norm_local
        for cname in norm_local:
            if cname not in global_seen:
                global_seen.add(cname)
                global_classes.append(cname)
                added_classes.append(cname)

    if do_canonicalize and (added_classes or (not classes_yaml.is_file() and global_classes)):
        _write_text_atomic(classes_yaml, _format_yolo_classes_yaml_text(global_classes))

    global_id_by_name = {cname: idx for idx, cname in enumerate(global_classes)}
    canonicalized_samples: List[str] = []
    pending_canonicalization_samples: List[str] = []

    manifest_rows: List[Dict[str, Any]] = []
    new_tasks: Dict[str, Dict[str, Any]] = {}
    pb_index = pb.DatasetIndex()
    pb_index.schema_version = 2

    # Class / student accumulators keyed by canonical name.
    registered_id_by_name = {name: idx for idx, name in enumerate(global_classes)}
    class_agg: Dict[str, Dict[str, Any]] = {}
    for idx, cname in enumerate(global_classes):
        class_agg[cname] = {
            "class_id": idx,
            "class_name": cname,
            "is_registered_class": True,
            "sessions_in_formation": 0,
            "sessions_labeled": 0,
            "verified_frames": 0,
            "verified_boxes": 0,
            "prelabeled_boxes": 0,
            "golden_eval_boxes": 0,
        }

    # Mode aggregate accumulators keyed by (server, battle_type, slot_count).
    mode_agg: Dict[Tuple[str, str, int], Dict[str, Any]] = collections.defaultdict(
        lambda: {
            "sessions": 0,
            "labeled_sessions": 0,
            "total_frames": 0,
            "unique_png_count": 0,
            "yolo_verified_frames": 0,
            "yolo_box_count": 0,
            "hud_verified_frames": 0,
            "total_mb": 0.0,
            "students": set(),
        }
    )

    total_frames_all = 0
    total_verified_frames_all = 0
    total_boxes_all = 0

    for sdir in sample_dirs:
        has_local_mcap = bool(list(sdir.glob("*.mcap")))
        if has_local_mcap:
            with McapBattleSample(sdir) as sample:
                m = sample.meta
                sid = m.sample_id or sdir.name
                cd = read_sample_metadata_custom_data(sdir)
                battle_type = m.battle_type or str(cd.get("baas.battle_type") or "unknown")
                scene_tags_mcap = list(m.scene_tags) or _split_csv_clean(cd.get("baas.scene_tags"))
                enemy_formation_mcap = _split_csv_clean(getattr(m, "enemy_formation", None)) or _split_csv_clean(
                    cd.get("baas.enemy_formation")
                )
                smeta = {
                    "sample_id": sid,
                    "mcap_filename": sample.mcap_path.name,
                    "capture_mode": m.capture_mode or "session",
                    "server": m.server or "unknown",
                    "language": m.language or "unknown",
                    "emulator": m.emulator or "unknown",
                    "screenshot_method": m.screenshot_method or "unknown",
                    "battle_type": battle_type,
                    "boss": m.boss or "",
                    "slot_count": int(m.slot_count),
                    "max_cost": float(m.max_cost),
                    "width": int(m.width),
                    "height": int(m.height),
                    "target_fps": float(m.target_fps),
                    "actual_fps": float(m.actual_fps),
                    "frame_count": int(sample.frame_count),
                    "unique_png_count": int(sample.entity_count),
                    "mcap_size_mb": round(sample.mcap_path.stat().st_size / (1024.0 * 1024.0), 2),
                    "capture_p50_ms": float(m.capture_latency_p50_ms),
                    "capture_p95_ms": float(m.capture_latency_p95_ms),
                    "jitter_p95_ms": float(m.jitter_p95_ms),
                    "formation": list(m.formation),
                    "enemy_formation": enemy_formation_mcap,
                    "has_enemy_students": detect_has_enemy_students(
                        battle_type=battle_type,
                        scene_tags=scene_tags_mcap,
                        enemy_formation=enemy_formation_mcap,
                    ),
                    "scene_tags": scene_tags_mcap,
                    "created_at": m.created_at or "",
                    "recovered": bool(m.recovered),
                }
                labels = sample.load_labels()
                labels_path = sample.labels_path
        else:
            smeta = _hydrate_skeleton_sample_meta(
                sdir,
                existing_manifest_by_id.get(sdir.name),
                existing_index_by_id.get(sdir.name),
            )
            labels_path = sdir / "labels.pb"
            if labels_path.is_file():
                labels = pb.BattleLabelTable()
                labels.ParseFromString(labels_path.read_bytes())
            else:
                labels = None

        sid = smeta["sample_id"]
        frame_count = int(smeta["frame_count"])
        unique_pngs = int(smeta["unique_png_count"])
        mcap_size_mb = float(smeta["mcap_size_mb"])
        formation = list(smeta["formation"])
        enemy_formation = list(smeta.get("enemy_formation") or [])
        has_enemy_students = bool(smeta.get("has_enemy_students", False))
        scene_tags = list(smeta["scene_tags"])

        prev_task = existing_tasks.get(sid, {})
        split = prev_task.get("split", "unassigned")
        if split not in VALID_SPLITS:
            split = "unassigned"
        owner = prev_task.get("owner")
        rework_count = int(prev_task.get("rework_count", 0))
        review_notes = str(prev_task.get("review_notes", ""))
        rule_ver = prev_task.get("rule_ver")
        yolo_model_ver = prev_task.get("yolo_model_ver")

        has_labels = labels is not None
        if has_labels:
            raw_local = list(labels.yolo_class_names)
            norm_local = preloaded_local_vocab.get(sdir) or _validate_and_normalize_pb_vocab(
                sid, raw_local, canonicalize_fn=canonicalize_fn
            )
            vocab_for_lut = norm_local if norm_local else global_classes
            lut_arr = np.array([global_id_by_name[cname] for cname in vocab_for_lut], dtype=np.int32)
            needs_remap = bool(
                len(labels.yolo_cls) > 0 and any(int(lut_arr[i]) != i for i in range(len(lut_arr)))
            )
            needs_vocab_sync = raw_local != global_classes

            if needs_remap or needs_vocab_sync:
                if len(labels.yolo_cls) > 0 and len(lut_arr) > 0:
                    cls_np = np.asarray(labels.yolo_cls, dtype=np.int32)
                    remapped_cls = lut_arr[cls_np]
                    del labels.yolo_cls[:]
                    labels.yolo_cls.extend(remapped_cls.tolist())
                del labels.yolo_class_names[:]
                labels.yolo_class_names.extend(global_classes)
                if do_canonicalize:
                    _write_bytes_atomic(labels_path, labels.SerializeToString())
                    canonicalized_samples.append(sid)
                else:
                    pending_canonicalization_samples.append(sid)

        label_sha256 = _sha256_file(labels_path) if has_labels else ""

        if has_labels:
            lstats = validate_and_summarize_labels(
                sid,
                frame_count,
                labels,
                global_classes,
                canonicalize_fn=canonicalize_fn,
            )
        else:
            lstats = {
                "yolo_verified_frames": 0,
                "yolo_prelabeled_frames": 0,
                "yolo_negative_frames": 0,
                "yolo_box_count": 0,
                "verified_box_count": 0,
                "prelabeled_box_count": 0,
                "hud_verified_frames": 0,
                "labeled_classes": [],
                "cls_verified_frames": {},
                "cls_verified_boxes": {},
                "cls_prelabeled_boxes": {},
            }

        wf_state = derive_workflow_state(
            prev_task.get("workflow_state") or prev_task.get("status"),
            has_labels,
            frame_count,
            lstats["yolo_verified_frames"],
            lstats["yolo_prelabeled_frames"],
            lstats["hud_verified_frames"],
        )
        yolo_ratio = round(lstats["yolo_verified_frames"] / frame_count, 4) if frame_count > 0 else 0.0
        hud_ratio = round(lstats["hud_verified_frames"] / frame_count, 4) if frame_count > 0 else 0.0
        updated_at = (
            (labels.updated_at if has_labels and labels.updated_at else None)
            or prev_task.get("updated_at")
            or smeta["created_at"]
            or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        )

        # Update per-student formation presence (ally and explicit enemy rosters).
        for student_name in set(formation) | set(enemy_formation):
            if student_name not in class_agg:
                class_agg[student_name] = {
                    "class_id": registered_id_by_name.get(student_name, -1),
                    "class_name": student_name,
                    "is_registered_class": student_name in registered_id_by_name,
                    "sessions_in_formation": 0,
                    "sessions_labeled": 0,
                    "verified_frames": 0,
                    "verified_boxes": 0,
                    "prelabeled_boxes": 0,
                    "golden_eval_boxes": 0,
                }
            class_agg[student_name]["sessions_in_formation"] += 1

        # Update per-class labeled statistics.
        all_cids = (
            set(lstats["cls_verified_frames"].keys())
            | set(lstats["cls_verified_boxes"].keys())
            | set(lstats["cls_prelabeled_boxes"].keys())
        )
        for cid in all_cids:
            cname = global_classes[cid] if cid < len(global_classes) else f"class_{cid}"
            if cname not in class_agg:
                class_agg[cname] = {
                    "class_id": cid,
                    "class_name": cname,
                    "is_registered_class": True,
                    "sessions_in_formation": 0,
                    "sessions_labeled": 0,
                    "verified_frames": 0,
                    "verified_boxes": 0,
                    "prelabeled_boxes": 0,
                    "golden_eval_boxes": 0,
                }
            agg = class_agg[cname]
            vf = int(lstats["cls_verified_frames"].get(cid, 0))
            vb = int(lstats["cls_verified_boxes"].get(cid, 0))
            pbx = int(lstats["cls_prelabeled_boxes"].get(cid, 0))
            if vf > 0 or vb > 0:
                agg["sessions_labeled"] += 1
            agg["verified_frames"] += vf
            agg["verified_boxes"] += vb
            agg["prelabeled_boxes"] += pbx
            if split == "golden_eval":
                agg["golden_eval_boxes"] += vb

        # Update mode aggregates.
        mkey = (smeta["server"], smeta["battle_type"], int(smeta["slot_count"]))
        ma = mode_agg[mkey]
        ma["sessions"] += 1
        if lstats["yolo_verified_frames"] > 0 or lstats["hud_verified_frames"] > 0:
            ma["labeled_sessions"] += 1
        ma["total_frames"] += frame_count
        ma["unique_png_count"] += unique_pngs
        ma["yolo_verified_frames"] += lstats["yolo_verified_frames"]
        ma["yolo_box_count"] += lstats["yolo_box_count"]
        ma["hud_verified_frames"] += lstats["hud_verified_frames"]
        ma["total_mb"] += mcap_size_mb
        ma["students"].update(formation)
        ma["students"].update(enemy_formation)
        ma["students"].update(lstats["labeled_classes"])

        total_frames_all += frame_count
        total_verified_frames_all += lstats["yolo_verified_frames"]
        total_boxes_all += lstats["yolo_box_count"]

        manifest_rows.append(
            {
                "sample_id": sid,
                "relative_path": f"samples/{sid}",
                "mcap_filename": smeta["mcap_filename"],
                "capture_mode": smeta["capture_mode"],
                "server": smeta["server"],
                "language": smeta["language"],
                "emulator": smeta["emulator"],
                "screenshot_method": smeta["screenshot_method"],
                "battle_type": smeta["battle_type"],
                "boss": smeta["boss"],
                "slot_count": int(smeta["slot_count"]),
                "max_cost": float(smeta["max_cost"]),
                "width": int(smeta["width"]),
                "height": int(smeta["height"]),
                "target_fps": round(float(smeta["target_fps"]), 3),
                "actual_fps": round(float(smeta["actual_fps"]), 3),
                "frame_count": frame_count,
                "unique_png_count": unique_pngs,
                "mcap_size_mb": mcap_size_mb,
                "capture_p50_ms": round(float(smeta["capture_p50_ms"]), 3),
                "capture_p95_ms": round(float(smeta["capture_p95_ms"]), 3),
                "jitter_p95_ms": round(float(smeta["jitter_p95_ms"]), 3),
                "formation": formation,
                "enemy_formation": enemy_formation,
                "has_enemy_students": has_enemy_students,
                "scene_tags": scene_tags,
                "created_at": smeta["created_at"],
                "has_labels_pb": has_labels,
                "workflow_state": wf_state,
                "split": split,
                "owner": owner or "",
                "rework_count": rework_count,
                "yolo_verified_frames": lstats["yolo_verified_frames"],
                "yolo_prelabeled_frames": lstats["yolo_prelabeled_frames"],
                "yolo_negative_frames": lstats["yolo_negative_frames"],
                "yolo_verified_ratio": yolo_ratio,
                "yolo_box_count": lstats["yolo_box_count"],
                "hud_verified_frames": lstats["hud_verified_frames"],
                "hud_verified_ratio": hud_ratio,
                "labeled_classes": lstats["labeled_classes"],
                "label_sha256": label_sha256,
                "updated_at": updated_at,
            }
        )

        new_tasks[sid] = {
            "workflow_state": wf_state,
            "split": split,
            "owner": owner,
            "rework_count": rework_count,
            "review_notes": review_notes,
            "frame_count": frame_count,
            "yolo_verified_frames": lstats["yolo_verified_frames"],
            "yolo_prelabeled_frames": lstats["yolo_prelabeled_frames"],
            "yolo_box_count": lstats["yolo_box_count"],
            "hud_verified_frames": lstats["hud_verified_frames"],
            "slot_count": int(smeta["slot_count"]),
            "battle_type": smeta["battle_type"],
            "boss": smeta["boss"],
            "rule_ver": rule_ver,
            "yolo_model_ver": yolo_model_ver,
            "label_sha256": label_sha256,
            "updated_at": updated_at,
        }

        entry = pb_index.samples.add()
        entry.sample_id = sid
        entry.relative_path = f"samples/{sid}"
        entry.mcap_filename = smeta["mcap_filename"]
        entry.storage_format = "mcap"
        entry.capture_mode = smeta["capture_mode"]
        entry.server = smeta["server"]
        entry.language = smeta["language"]
        entry.screenshot_method = smeta["screenshot_method"]
        entry.width = int(smeta["width"])
        entry.height = int(smeta["height"])
        entry.target_fps = float(smeta["target_fps"])
        entry.frame_count = frame_count
        entry.unique_png_count = unique_pngs
        entry.scene_tags.extend(scene_tags)
        entry.recovered = bool(smeta["recovered"])
        entry.has_labels_pb = has_labels

    # Secondary post-hydration shrink check by canonical sample_id.
    if existing_manifest_by_id and not allow_prune:
        resolved_sids = {r["sample_id"] for r in manifest_rows}
        missing_by_sid = sorted(sid for sid in existing_manifest_by_id if sid not in resolved_sids)
        if missing_by_sid:
            raise PartialCacheSyncBlockedError(
                missing_samples=missing_by_sid,
                resolved_count=len(resolved_sids),
                existing_count=len(existing_manifest_by_id),
            )

    # 1. Write manifest.parquet
    manifest_schema = pa.schema(
        [
            ("sample_id", pa.string()),
            ("relative_path", pa.string()),
            ("mcap_filename", pa.string()),
            ("capture_mode", pa.string()),
            ("server", pa.string()),
            ("language", pa.string()),
            ("emulator", pa.string()),
            ("screenshot_method", pa.string()),
            ("battle_type", pa.string()),
            ("boss", pa.string()),
            ("slot_count", pa.int32()),
            ("max_cost", pa.float32()),
            ("width", pa.int32()),
            ("height", pa.int32()),
            ("target_fps", pa.float32()),
            ("actual_fps", pa.float32()),
            ("frame_count", pa.int32()),
            ("unique_png_count", pa.int32()),
            ("mcap_size_mb", pa.float64()),
            ("capture_p50_ms", pa.float32()),
            ("capture_p95_ms", pa.float32()),
            ("jitter_p95_ms", pa.float32()),
            ("formation", pa.list_(pa.string())),
            ("enemy_formation", pa.list_(pa.string())),
            ("has_enemy_students", pa.bool_()),
            ("scene_tags", pa.list_(pa.string())),
            ("created_at", pa.string()),
            ("has_labels_pb", pa.bool_()),
            ("workflow_state", pa.string()),
            ("split", pa.string()),
            ("owner", pa.string()),
            ("rework_count", pa.int32()),
            ("yolo_verified_frames", pa.int32()),
            ("yolo_prelabeled_frames", pa.int32()),
            ("yolo_negative_frames", pa.int32()),
            ("yolo_verified_ratio", pa.float32()),
            ("yolo_box_count", pa.int32()),
            ("hud_verified_frames", pa.int32()),
            ("hud_verified_ratio", pa.float32()),
            ("labeled_classes", pa.list_(pa.string())),
            ("label_sha256", pa.string()),
            ("updated_at", pa.string()),
        ]
    )
    if do_write_index:
        _write_parquet_atomic(manifest_pq_path, pa.Table.from_pylist(manifest_rows, schema=manifest_schema))

    # 2. Write tables/class_stats.parquet (registered classes 0..N-1 first, then recorded-only students).
    class_rows = sorted(
        class_agg.values(),
        key=lambda r: (
            0 if r["is_registered_class"] else 1,
            r["class_id"] if r["is_registered_class"] else -r["sessions_in_formation"],
            r["class_name"],
        ),
    )
    class_schema = pa.schema(
        [
            ("class_id", pa.int32()),
            ("class_name", pa.string()),
            ("is_registered_class", pa.bool_()),
            ("sessions_in_formation", pa.int32()),
            ("sessions_labeled", pa.int32()),
            ("verified_frames", pa.int32()),
            ("verified_boxes", pa.int32()),
            ("prelabeled_boxes", pa.int32()),
            ("golden_eval_boxes", pa.int32()),
        ]
    )
    if do_write_index:
        _write_parquet_atomic(class_stats_pq_path, pa.Table.from_pylist(class_rows, schema=class_schema))

    # 3. Write tables/mode_stats.parquet.
    mode_rows = []
    for (srv, btype, slots), ma in sorted(mode_agg.items()):
        tf = ma["total_frames"]
        mode_rows.append(
            {
                "server": srv,
                "battle_type": btype,
                "slot_count": slots,
                "sessions": ma["sessions"],
                "labeled_sessions": ma["labeled_sessions"],
                "total_frames": tf,
                "unique_png_count": ma["unique_png_count"],
                "yolo_verified_frames": ma["yolo_verified_frames"],
                "yolo_verified_ratio": round(ma["yolo_verified_frames"] / tf, 4) if tf > 0 else 0.0,
                "yolo_box_count": ma["yolo_box_count"],
                "hud_verified_frames": ma["hud_verified_frames"],
                "total_gib": round(ma["total_mb"] / 1024.0, 2),
                "unique_students": len(ma["students"]),
            }
        )
    mode_schema = pa.schema(
        [
            ("server", pa.string()),
            ("battle_type", pa.string()),
            ("slot_count", pa.int32()),
            ("sessions", pa.int32()),
            ("labeled_sessions", pa.int32()),
            ("total_frames", pa.int32()),
            ("unique_png_count", pa.int32()),
            ("yolo_verified_frames", pa.int32()),
            ("yolo_verified_ratio", pa.float32()),
            ("yolo_box_count", pa.int32()),
            ("hud_verified_frames", pa.int32()),
            ("total_gib", pa.float64()),
            ("unique_students", pa.int32()),
        ]
    )
    if do_write_index:
        _write_parquet_atomic(mode_stats_pq_path, pa.Table.from_pylist(mode_rows, schema=mode_schema))

    # 4. Write dataset_index.pb.
    pb_index.total_samples = len(manifest_rows)
    pb_index.total_frames = total_frames_all
    if do_write_index:
        _write_bytes_atomic(dataset_index_pb_path, pb_index.SerializeToString())

    # 5. Write annotation_tasks.json.
    tasks_doc = {
        "schema_version": 2,
        "dataset_version": dataset_version,
        "total_samples": len(manifest_rows),
        "total_frames": total_frames_all,
        "total_yolo_verified_frames": total_verified_frames_all,
        "total_yolo_boxes": total_boxes_all,
        "tasks": new_tasks,
    }
    if do_write_index:
        _write_text_atomic(tasks_json_path, json.dumps(tasks_doc, ensure_ascii=False, indent=2) + "\n")

    return {
        "dataset_version": dataset_version,
        "check_only": bool(check_only),
        "samples": len(manifest_rows),
        "total_frames": total_frames_all,
        "yolo_verified_frames": total_verified_frames_all,
        "total_verified_frames": total_verified_frames_all,
        "yolo_boxes": total_boxes_all,
        "total_boxes": total_boxes_all,
        "class_rows": len(class_rows),
        "mode_rows": len(mode_rows),
        "added_classes": added_classes,
        "canonicalized_samples": canonicalized_samples,
        "pending_canonicalization_samples": pending_canonicalization_samples,
        "manifest_sha256": _sha256_file(manifest_pq_path) if manifest_pq_path.is_file() else "",
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--battle-root", type=Path, required=True, help="Root containing samples/ & yolo_classes.yaml.")
    parser.add_argument("--dataset-version", type=str, default="battle-raw-v1-cn-30k")
    parser.add_argument("--pb2-dir", type=Path, default=None, help="Directory containing baas_battle_recording_pb2.py.")
    parser.add_argument(
        "--allow-prune",
        action="store_true",
        help="Allow rebuilding index when local samples/ has fewer sessions than existing manifest.parquet.",
    )
    parser.add_argument(
        "--check-only",
        action="store_true",
        help="Dry-run validation and distributed vocabulary check without modifying labels.pb or index files.",
    )
    parser.add_argument(
        "--no-canonicalize",
        action="store_true",
        help="Rebuild index tables without rewriting divergent labels.pb files in-place.",
    )
    args = parser.parse_args()

    try:
        res = sync_battle_dataset(
            args.battle_root,
            dataset_version=args.dataset_version,
            pb2_dir=args.pb2_dir,
            allow_prune=args.allow_prune,
            canonicalize_in_place=not args.no_canonicalize,
            check_only=args.check_only,
        )
    except PartialCacheSyncBlockedError as exc:
        print(f"[sync-battle-index] ERROR ({exc.code}): {exc}", file=sys.stderr)
        return 3
    print(
        f"[sync-battle-index] samples={res['samples']} frames={res['total_frames']} "
        f"yolo_verified={res['yolo_verified_frames']} boxes={res['yolo_boxes']} "
        f"class_rows={res['class_rows']} mode_rows={res['mode_rows']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
