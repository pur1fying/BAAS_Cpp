"""Frozen evaluation split and local receipts for independently verified frame labels."""

from __future__ import annotations

import json
from pathlib import Path

from .calibration_metrics import box_xyxy, evaluate_frame, student_classes
from .models import (
    LABEL_SOURCE_HUMAN_VERIFIED, VALID_MASK_YOLO_BOXES, LeaseConflictError,
    RevisionConflictError, ValidationFailureError, atomic_write_json, local_appdata_dir,
    sha256_bytes, utc_now_iso,
)


SPLITS = json.loads(Path(__file__).with_name("calibration_v1.json").read_text(encoding="utf-8"))


def _receipt_path(workspace, appdata, sample_id, frame_idx):
    namespace = sha256_bytes(str(workspace.battle_root.resolve()).encode("utf-8"))
    return (Path(appdata or local_appdata_dir()) / "calibration-v1" / namespace
            / sample_id / f"{frame_idx}.json")


def _fingerprint(store, frame):
    # Keep labels.pb authoritative. Edits to unrelated frames should not invalidate this review.
    rows = store.query_frames(frame_range=[frame, frame], dedup_entities=False)["frames"]
    if not rows or rows[0]["label_source"] != LABEL_SOURCE_HUMAN_VERIFIED:
        return None
    if not (rows[0]["valid_mask"] & VALID_MASK_YOLO_BOXES):
        return None
    data = [store.compute_slice_box_digest(frame, frame), rows[0]["entity_id"], store.width, store.height,
            [(b["cls_name"], box_xyxy(b, store.width, store.height)) for b in rows[0]["boxes"]]]
    return sha256_bytes(json.dumps(data, ensure_ascii=False).encode("utf-8"))


def _matches(file, store, frame):
    if not file.is_file() or not store.has_local_mcap or frame >= store.frame_count:
        return False
    try:
        receipt = json.loads(file.read_text(encoding="utf-8"))
        if (not isinstance(receipt, dict) or receipt.get("sample_id") != store.sample_id
                or type(receipt.get("frame_idx")) is not int or receipt["frame_idx"] != frame):
            return False
        fp = _fingerprint(store, frame)
        png = store.get_frame_png_bytes(frame)
        return bool(fp and fp == receipt.get("fingerprint") and png
                    and receipt.get("png_sha256") == sha256_bytes(png))
    except (OSError, ValueError):
        return False


def calibration_queue(workspace, appdata=None):
    entries = []
    for split, samples in SPLITS.items():
        for spec in samples:
            sid = spec["sample_id"]
            folder = workspace.samples_root / sid
            available = folder.is_dir() and any(folder.glob("*.mcap"))
            for frame in spec["frame_indices"]:
                file = _receipt_path(workspace, appdata, sid, frame)
                confirmed = False
                if available and file.is_file():
                    store = workspace.get_sample_store(sid, canonicalize_in_place=False)
                    with store.locked_snapshot(exclusive=False):
                        confirmed = _matches(file, store, frame)
                entries.append(dict(split=split, sample_id=sid, frame_idx=frame,
                                    available=available, confirmed=confirmed))
    return {"version": 1, "frame_base": 0, "entries": entries,
            "confirmed": sum(e["confirmed"] for e in entries)}


def confirm_reference(workspace, appdata, sample_id, body):
    """A local human-only receipt. Never changes a label, a proposal or an export flag."""
    frame = body.get("frame_idx")
    if type(frame) is not int or not any(
        s["sample_id"] == sample_id and frame in s["frame_indices"]
        for specs in SPLITS.values() for s in specs
    ):
        raise ValidationFailureError("Frame is not in the calibration queue.")
    if (body.get("actor") != "human_ui" or body.get("body_checked") is not True
            or body.get("hp_checked") is not True):
        raise ValidationFailureError("Human checks of bodies and bars are required.")
    store = workspace.get_sample_store(sample_id, canonicalize_in_place=False)
    with store.locked_snapshot():
        if store.writer_lease != "ui":
            raise LeaseConflictError("MCP_LEASE_ACTIVE", "Return the writer lease to the UI first.")
        if body.get("expected_labels_sha256") != store.labels_sha256:
            raise RevisionConflictError("Reopen the frame after the labels changed.")
        if store.sample_id != sample_id or frame >= store.frame_count or not store.has_local_mcap:
            raise ValidationFailureError("A local recording is required.")
        try:
            fp = _fingerprint(store, frame)
            png = store.get_frame_png_bytes(frame)
            image = store.read_frame_bgr(frame) if png else None
        except (OSError, ValueError) as exc:
            raise ValidationFailureError("Invalid reference geometry or unreadable frame.") from exc
        if not fp or image is None or image.shape[:2] != (store.height, store.width):
            raise ValidationFailureError("Verify the entire frame and save before confirmation.")
        receipt = dict(sample_id=sample_id, frame_idx=frame, fingerprint=fp,
                       png_sha256=sha256_bytes(png), confirmed_at=utc_now_iso())
        atomic_write_json(_receipt_path(workspace, appdata, sample_id, frame), receipt)
        return {"confirmed": True, **receipt}


def attach_calibration_metrics(workspace, appdata, store, report, operations, *, catalog=None):
    """Only count independently confirmed references. A preview can never create one."""
    by_frame = {op["frame_idx"]: op["boxes"] for op in operations}
    mains = [r["name"] for r in catalog.resolve_formation_roles(store.formation)
             if r["role"] == "main"] if catalog else store.formation
    with store.locked_snapshot(exclusive=False):
        if store.labels_sha256 != report["labels_sha256"]:
            raise RevisionConflictError("The reference labels changed during validation.")
        allowed = {f for specs in SPLITS.values() for sample in specs
                   if sample["sample_id"] == store.sample_id for f in sample["frame_indices"]}
        for row in report["frames"]:
            frame = row["frame_idx"]
            if frame in allowed and _matches(
                _receipt_path(workspace, appdata, store.sample_id, frame), store, frame
            ):
                refs = store.query_frames(frame_range=[frame, frame])["frames"][0]["boxes"]
                candidates = []
                for b in by_frame[frame]:
                    cid = b.get("cls_id", b.get("cls"))
                    name = b.get("cls_name") or store.yolo_class_names[cid]
                    candidates.append({**b, "cls_name": name})
                try:
                    body_names = student_classes(
                        (b["cls_name"] for b in refs + candidates),
                        mains,
                        catalog,
                        enemy_formation=getattr(store, "enemy_formation", ()),
                        has_enemy_students=bool(getattr(store, "has_enemy_students", False)),
                    )
                    row["metrics"] = evaluate_frame(refs, candidates, store.width, store.height, body_names=body_names)
                except ValueError as exc:
                    raise ValidationFailureError(str(exc)) from exc
