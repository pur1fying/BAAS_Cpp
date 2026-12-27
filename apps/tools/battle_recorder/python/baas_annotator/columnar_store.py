"""100,000-Frame / 400,000-Box Vectorized Columnar Label Store & Fast Packed Protobuf Codec.

Achieves sub-15 ms CSR splicing + packed Protobuf serialization on 100k-frame / 400k-box
BattleLabelTable payloads without allocating millions of boxed Python ints/floats.
"""

from __future__ import annotations

import base64
import hashlib
import json
import secrets
import struct
import threading
import time
from contextlib import contextmanager, nullcontext
from pathlib import Path
from typing import Any, Callable, Dict, Iterator, List, Optional, Sequence, Tuple

import numpy as np
import pyarrow.parquet as pq
import yaml
from filelock import FileLock

import baas_battle_recording_pb2 as pb
from mcap_dataset_reader import McapBattleSample

from .models import (
    CLOSED_OPERATION_TYPES,
    LABEL_SOURCE_AUTO_PRELABEL,
    LABEL_SOURCE_HUMAN_SKIP,
    LABEL_SOURCE_HUMAN_VERIFIED,
    LABEL_SOURCE_UNLABELED,
    VALID_MASK_BATTLE_PHASE,
    VALID_MASK_BOSS_HP,
    VALID_MASK_COST,
    VALID_MASK_SKILL_SLOTS,
    VALID_MASK_TIMER,
    VALID_MASK_YOLO_BOXES,
    AnnotatorError,
    HumanVerifiedProtectedError,
    LeaseConflictError,
    PatchResult,
    RevisionConflictError,
    ValidationFailureError,
    append_yolo_class_atomic,
    atomic_write_bytes,
    atomic_write_json,
    detect_has_enemy_students,
    load_review_sidecar,
    load_yolo_classes_yaml,
    make_review_issue,
    merge_yolo_classes_atomic,
    normalize_actor_role,
    parse_formation_field,
    read_sample_metadata_custom_data,
    resolve_class_ref,
    save_review_sidecar_cas,
    sha256_bytes,
    sha256_file,
    utc_now_iso,
    validate_local_yolo_vocab,
)

# =====================================================================
# Fast Zero-Boxed-Float Packed Protobuf3 Wire Codec for BattleLabelTable
# =====================================================================

# Field numbers in baas.recording.v1.BattleLabelTable (baas_battle_recording.proto:76-120)
_F_LABEL_SOURCE = 5
_F_VALID_MASK = 6
_F_YOLO_BOX_OFFSET = 15
_F_YOLO_CLS = 16
_F_YOLO_CX = 17
_F_YOLO_CY = 18
_F_YOLO_W = 19
_F_YOLO_H = 20
_F_YOLO_CONF = 21

_FAST_PACKED_VARINT_FIELDS = frozenset({_F_LABEL_SOURCE, _F_VALID_MASK, _F_YOLO_BOX_OFFSET, _F_YOLO_CLS})
_FAST_PACKED_FLOAT_FIELDS = frozenset({_F_YOLO_CX, _F_YOLO_CY, _F_YOLO_W, _F_YOLO_H, _F_YOLO_CONF})
_FAST_ALL_FIELDS = _FAST_PACKED_VARINT_FIELDS | _FAST_PACKED_FLOAT_FIELDS


def _encode_varint_scalar(val: int) -> bytes:
    out = bytearray()
    v = int(val)
    while v >= 0x80:
        out.append((v & 0x7F) | 0x80)
        v >>= 7
    out.append(v)
    return bytes(out)


def _decode_varint_scalar(buf: memoryview, pos: int) -> Tuple[int, int]:
    result = 0
    shift = 0
    n = len(buf)
    while pos < n:
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            return result, pos
        shift += 7
    raise ValueError("Truncated Protobuf varint.")


def _encode_uint32_varints_np(vals: np.ndarray) -> bytes:
    """Encode an array of non-negative uint32 integers into packed Protobuf varints in vectorized NumPy."""
    if vals.size == 0:
        return b""
    if vals.dtype == np.uint8:
        max_v = int(vals.max())
        if max_v < 0x80:
            return np.ascontiguousarray(vals).tobytes()
    u64 = np.asarray(vals, dtype=np.uint64)
    max_v = int(u64.max())
    if max_v < 0x80:
        return u64.astype(np.uint8).tobytes()
    if max_v < 0x4000:
        k = 2
    elif max_v < 0x200000:
        k = 3
    elif max_v < 0x10000000:
        k = 4
    else:
        k = 5

    shifts = np.arange(k, dtype=np.uint64) * np.uint64(7)
    chunks = ((u64[:, None] >> shifts[None, :]) & np.uint64(0x7F)).astype(np.uint8)
    has_more = (u64[:, None] >> (shifts[None, :] + np.uint64(7))) > 0
    chunks |= has_more.astype(np.uint8) << np.uint8(7)
    active = np.ones((u64.size, k), dtype=bool)
    active[:, 1:] = (u64[:, None] >> shifts[None, 1:]) > 0
    return chunks[active].tobytes()


def _decode_uint32_varints_np(raw_slice: memoryview, *, out_dtype: Any = np.int32) -> np.ndarray:
    """Decode packed uint32 Protobuf varints into a contiguous NumPy array without Python loops."""
    if len(raw_slice) == 0:
        return np.empty(0, dtype=out_dtype)
    raw_u8 = np.frombuffer(raw_slice, dtype=np.uint8)
    if int(raw_u8.max()) < 0x80:
        return raw_u8.astype(out_dtype, copy=True)

    ends = np.flatnonzero((raw_u8 & np.uint8(0x80)) == 0)
    if ends.size == 0:
        raise ValueError("Malformed packed varint buffer (missing terminator byte).")
    starts = np.empty_like(ends)
    starts[0] = 0
    if ends.size > 1:
        starts[1:] = ends[:-1] + 1
    lens = ends - starts + 1
    max_len = int(lens.max())
    if max_len > 10:
        raise ValueError("Varint exceeds 64-bit length.")

    acc = raw_u8[starts].astype(np.uint64) & np.uint64(0x7F)
    for b in range(1, max_len):
        mask = lens > b
        idx = starts[mask] + b
        acc[mask] |= (raw_u8[idx].astype(np.uint64) & np.uint64(0x7F)) << np.uint64(7 * b)
    return acc.astype(out_dtype)


def _pack_len_delimited_field(field_number: int, payload: bytes) -> bytes:
    if not payload:
        return b""
    tag = (field_number << 3) | 2
    return _encode_varint_scalar(tag) + _encode_varint_scalar(len(payload)) + payload


def _pack_float32_field(field_number: int, arr: np.ndarray) -> bytes:
    if arr.size == 0:
        return b""
    payload = np.ascontiguousarray(arr, dtype="<f4").tobytes()
    return _pack_len_delimited_field(field_number, payload)


def parse_battle_label_table_fast(raw_bytes: bytes, expected_frame_count: Optional[int] = None) -> Dict[str, Any]:
    """Parse BattleLabelTable binary payload directly into contiguous NumPy CSR arrays."""
    mv = memoryview(raw_bytes)
    n = len(mv)
    pos = 0

    varint_chunks: Dict[int, List[np.ndarray]] = {f: [] for f in _FAST_PACKED_VARINT_FIELDS}
    float_chunks: Dict[int, List[np.ndarray]] = {f: [] for f in _FAST_PACKED_FLOAT_FIELDS}
    header_slices: List[bytes] = []

    while pos < n:
        chunk_start = pos
        tag, pos = _decode_varint_scalar(mv, pos)
        field_num = tag >> 3
        wire_type = tag & 0x07

        if wire_type == 2:
            length, pos = _decode_varint_scalar(mv, pos)
            end_pos = pos + length
            if end_pos > n:
                raise ValueError("Truncated length-delimited field in BattleLabelTable.")
            if field_num in _FAST_PACKED_FLOAT_FIELDS:
                if length % 4 != 0:
                    raise ValueError(f"Field {field_num} packed float length {length} not divisible by 4.")
                float_chunks[field_num].append(np.frombuffer(mv[pos:end_pos], dtype="<f4").copy())
            elif field_num in _FAST_PACKED_VARINT_FIELDS:
                dt = np.uint8 if field_num in (_F_LABEL_SOURCE, _F_VALID_MASK) else np.int32
                varint_chunks[field_num].append(_decode_uint32_varints_np(mv[pos:end_pos], out_dtype=dt))
            else:
                header_slices.append(bytes(mv[chunk_start:end_pos]))
            pos = end_pos
        elif wire_type == 0:
            val, pos = _decode_varint_scalar(mv, pos)
            if field_num in _FAST_PACKED_VARINT_FIELDS:
                dt = np.uint8 if field_num in (_F_LABEL_SOURCE, _F_VALID_MASK) else np.int32
                varint_chunks[field_num].append(np.array([val], dtype=dt))
            else:
                header_slices.append(bytes(mv[chunk_start:pos]))
        elif wire_type == 5:
            end_pos = pos + 4
            if end_pos > n:
                raise ValueError("Truncated fixed32 field in BattleLabelTable.")
            if field_num in _FAST_PACKED_FLOAT_FIELDS:
                float_chunks[field_num].append(np.frombuffer(mv[pos:end_pos], dtype="<f4").copy())
            else:
                header_slices.append(bytes(mv[chunk_start:end_pos]))
            pos = end_pos
        elif wire_type == 1:
            end_pos = pos + 8
            if end_pos > n:
                raise ValueError("Truncated fixed64 field in BattleLabelTable.")
            header_slices.append(bytes(mv[chunk_start:end_pos]))
            pos = end_pos
        else:
            raise ValueError(f"Unsupported Protobuf wire_type={wire_type} in BattleLabelTable.")

    header_pb = pb.BattleLabelTable()
    if header_slices:
        header_pb.ParseFromString(b"".join(header_slices))

    frame_count = int(header_pb.frame_count) if header_pb.frame_count else int(expected_frame_count or 0)
    if expected_frame_count is not None and frame_count != int(expected_frame_count):
        if int(header_pb.frame_count) != 0:
            raise ValidationFailureError(
                f"labels.frame_count={header_pb.frame_count} != sample.frame_count={expected_frame_count}"
            )
        frame_count = int(expected_frame_count)

    def _cat(chunks: List[np.ndarray], dtype: Any) -> np.ndarray:
        if not chunks:
            return np.empty(0, dtype=dtype)
        if len(chunks) == 1:
            return np.ascontiguousarray(chunks[0], dtype=dtype)
        return np.ascontiguousarray(np.concatenate(chunks), dtype=dtype)

    label_source = _cat(varint_chunks[_F_LABEL_SOURCE], np.uint8)
    valid_mask = _cat(varint_chunks[_F_VALID_MASK], np.uint8)
    yolo_box_offset = _cat(varint_chunks[_F_YOLO_BOX_OFFSET], np.int32)
    yolo_cls = _cat(varint_chunks[_F_YOLO_CLS], np.int32)
    yolo_cx = _cat(float_chunks[_F_YOLO_CX], np.float32)
    yolo_cy = _cat(float_chunks[_F_YOLO_CY], np.float32)
    yolo_w = _cat(float_chunks[_F_YOLO_W], np.float32)
    yolo_h = _cat(float_chunks[_F_YOLO_H], np.float32)
    yolo_conf = _cat(float_chunks[_F_YOLO_CONF], np.float32)

    n_boxes = int(yolo_cls.size)
    if yolo_box_offset.size == 0:
        yolo_box_offset = np.zeros(frame_count + 1, dtype=np.int32)
    elif yolo_box_offset.size != frame_count + 1:
        raise ValidationFailureError(
            f"yolo_box_offset length {yolo_box_offset.size} != frame_count + 1 ({frame_count + 1})"
        )

    if label_source.size == 0:
        label_source = np.zeros(frame_count, dtype=np.uint8)
        has_box = (yolo_box_offset[1:] > yolo_box_offset[:-1]) if frame_count > 0 else np.empty(0, dtype=bool)
        label_source[has_box] = LABEL_SOURCE_HUMAN_VERIFIED
    elif label_source.size != frame_count:
        raise ValidationFailureError(f"label_source length {label_source.size} != {frame_count}")

    if valid_mask.size == 0:
        valid_mask = np.zeros(frame_count, dtype=np.uint8)
        has_box = (yolo_box_offset[1:] > yolo_box_offset[:-1]) if frame_count > 0 else np.empty(0, dtype=bool)
        valid_mask[has_box] = VALID_MASK_YOLO_BOXES
    elif valid_mask.size != frame_count:
        raise ValidationFailureError(f"valid_mask length {valid_mask.size} != {frame_count}")

    if not (yolo_cx.size == n_boxes and yolo_cy.size == n_boxes and yolo_w.size == n_boxes and yolo_h.size == n_boxes):
        raise ValidationFailureError(f"YOLO coordinate column length mismatch (expected {n_boxes})")

    if yolo_conf.size == 0:
        yolo_conf = np.ones(n_boxes, dtype=np.float32)
    elif yolo_conf.size != n_boxes:
        raise ValidationFailureError(f"yolo_conf length {yolo_conf.size} != {n_boxes}")

    return {
        "header_pb": header_pb,
        "frame_count": frame_count,
        "label_source": label_source,
        "valid_mask": valid_mask,
        "yolo_box_offset": yolo_box_offset,
        "yolo_cls": yolo_cls,
        "yolo_cx": yolo_cx,
        "yolo_cy": yolo_cy,
        "yolo_w": yolo_w,
        "yolo_h": yolo_h,
        "yolo_conf": yolo_conf,
    }


def serialize_battle_label_table_fast(
    *,
    header_pb: pb.BattleLabelTable,
    sample_id: str,
    frame_count: int,
    updated_at: str,
    yolo_class_names: Sequence[str],
    label_source: np.ndarray,
    valid_mask: np.ndarray,
    yolo_box_offset: np.ndarray,
    yolo_cls: np.ndarray,
    yolo_cx: np.ndarray,
    yolo_cy: np.ndarray,
    yolo_w: np.ndarray,
    yolo_h: np.ndarray,
    yolo_conf: np.ndarray,
) -> bytes:
    """Serialize columnar NumPy arrays + header metadata into canonical Protobuf3 wire bytes."""
    meta = pb.BattleLabelTable()
    meta.CopyFrom(header_pb)
    # Clear the 9 CSR columns on meta because we emit them directly as packed wire chunks.
    del meta.label_source[:]
    del meta.valid_mask[:]
    del meta.yolo_box_offset[:]
    del meta.yolo_cls[:]
    del meta.yolo_cx[:]
    del meta.yolo_cy[:]
    del meta.yolo_w[:]
    del meta.yolo_h[:]
    del meta.yolo_conf[:]

    meta.schema_version = max(1, int(meta.schema_version or 1))
    meta.sample_id = sample_id
    meta.frame_count = int(frame_count)
    meta.updated_at = updated_at
    del meta.yolo_class_names[:]
    meta.yolo_class_names.extend(yolo_class_names)

    parts: List[bytes] = [
        meta.SerializeToString(),
        _pack_len_delimited_field(_F_LABEL_SOURCE, _encode_uint32_varints_np(label_source)),
        _pack_len_delimited_field(_F_VALID_MASK, _encode_uint32_varints_np(valid_mask)),
        _pack_len_delimited_field(_F_YOLO_BOX_OFFSET, _encode_uint32_varints_np(yolo_box_offset)),
        _pack_len_delimited_field(_F_YOLO_CLS, _encode_uint32_varints_np(yolo_cls)),
        _pack_float32_field(_F_YOLO_CX, yolo_cx),
        _pack_float32_field(_F_YOLO_CY, yolo_cy),
        _pack_float32_field(_F_YOLO_W, yolo_w),
        _pack_float32_field(_F_YOLO_H, yolo_h),
        _pack_float32_field(_F_YOLO_CONF, yolo_conf),
    ]
    return b"".join(parts)


# =====================================================================
# Vectorized RLE & IoU Helpers
# =====================================================================


def compute_ref_frame_rle(ref_frame: np.ndarray) -> List[List[int]]:
    """Return [[start_frame, run_length, entity_id], ...] in vectorized NumPy (<1.5 ms at 100k)."""
    n = int(ref_frame.size)
    if n == 0:
        return []
    arr = np.asarray(ref_frame, dtype=np.int32)
    changes = np.flatnonzero(arr[1:] != arr[:-1]) + 1
    starts = np.empty(changes.size + 1, dtype=np.int32)
    starts[0] = 0
    if changes.size > 0:
        starts[1:] = changes
    ends = np.empty_like(starts)
    if changes.size > 0:
        ends[:-1] = changes
    ends[-1] = n
    lengths = ends - starts
    vals = arr[starts]
    # Single vectorized tolist() on (R, 3) int32 matrix avoids per-element int() boxing loops.
    mat = np.column_stack((starts, lengths, vals))
    return mat.tolist()


def compute_timeline_spans_rle(label_source: np.ndarray, box_counts: np.ndarray, max_spans: int = 128) -> List[Dict[str, int]]:
    """Summarize timeline into compact label_source spans for MCP inspect_sample (<4 KB token budget)."""
    n = int(label_source.size)
    if n == 0:
        return []
    changes = np.flatnonzero(label_source[1:] != label_source[:-1]) + 1
    starts = np.empty(changes.size + 1, dtype=np.int32)
    starts[0] = 0
    if changes.size > 0:
        starts[1:] = changes
    ends = np.empty_like(starts)
    if changes.size > 0:
        ends[:-1] = changes - 1
    ends[-1] = n - 1

    spans: List[Dict[str, int]] = []
    limit = min(int(starts.size), max_spans)
    for i in range(limit):
        s = int(starts[i])
        e = int(ends[i])
        bc_slice = box_counts[s : e + 1]
        spans.append(
            {
                "start_frame": s,
                "end_frame": e,
                "label_source": int(label_source[s]),
                "box_count_min": int(bc_slice.min()) if bc_slice.size else 0,
                "box_count_max": int(bc_slice.max()) if bc_slice.size else 0,
            }
        )
    return spans


def _iou_cxcywh_one_to_many(
    box: Tuple[float, float, float, float],
    cx: np.ndarray,
    cy: np.ndarray,
    w: np.ndarray,
    h: np.ndarray,
) -> np.ndarray:
    if cx.size == 0:
        return np.empty(0, dtype=np.float32)
    bx, by, bw, bh = box
    ax1, ay1, ax2, ay2 = bx - bw * 0.5, by - bh * 0.5, bx + bw * 0.5, by + bh * 0.5
    bx1, by1, bx2, by2 = cx - w * 0.5, cy - h * 0.5, cx + w * 0.5, cy + h * 0.5
    ix1 = np.maximum(ax1, bx1)
    iy1 = np.maximum(ay1, by1)
    ix2 = np.minimum(ax2, bx2)
    iy2 = np.minimum(ay2, by2)
    iw = np.maximum(0.0, ix2 - ix1)
    ih = np.maximum(0.0, iy2 - iy1)
    inter = iw * ih
    union = np.maximum(1e-9, bw * bh + w * h - inter)
    return (inter / union).astype(np.float32)


def _coalesce_frame_ranges(frames_sorted: np.ndarray) -> List[List[int]]:
    if frames_sorted.size == 0:
        return []
    gaps = np.flatnonzero(frames_sorted[1:] > frames_sorted[:-1] + 1) + 1
    starts = np.empty(gaps.size + 1, dtype=np.int32)
    starts[0] = frames_sorted[0]
    if gaps.size > 0:
        starts[1:] = frames_sorted[gaps]
    ends = np.empty_like(starts)
    if gaps.size > 0:
        ends[:-1] = frames_sorted[gaps - 1]
    ends[-1] = frames_sorted[-1]
    return np.column_stack((starts, ends)).tolist()


# =====================================================================
# ColumnarSampleStore: O(1) Window Read & Vectorized CSR Batch Patch
# =====================================================================


class ColumnarSampleStore:
    """In-memory NumPy CSR label table + optional O(1) mmap MCAP reader for one sample."""

    def __init__(
        self,
        sample_dir: Path | str,
        *,
        global_yolo_classes: Sequence[str] = (),
        frame_count_override: Optional[int] = None,
        ref_frame_override: Optional[np.ndarray] = None,
        metadata_override: Optional[Dict[str, Any]] = None,
        canonicalize_in_place: bool = False,
        merge_global_classes_fn: Optional[Callable[[Sequence[str]], List[str]]] = None,
        alias_resolver: Optional[Callable[[str], Optional[str]]] = None,
    ) -> None:
        self.sample_dir = Path(sample_dir)
        self.labels_path = self.sample_dir / "labels.pb"
        self.review_path = self.sample_dir / "ai_review.json"
        self._lock = threading.RLock()
        self._file_lock = FileLock(str(self.sample_dir / ".annotator.lock"), timeout=15)
        self._writer_lease = "ui"
        self._verified_proposal: Optional[Tuple[str, str, str, str, Tuple[str, ...]]] = None
        self._commit_marker = self.sample_dir / ".review-accept.pending"
        if self._commit_marker.is_file():
            with self._file_lock:
                self._recover_acceptance()
        self.active_tool: Optional[str] = None
        self._canonicalize_in_place = bool(canonicalize_in_place)
        self._merge_global_classes_fn = merge_global_classes_fn
        self._alias_resolver = alias_resolver

        self._mcap_sample: Optional[McapBattleSample] = None
        mcap_candidates = sorted(self.sample_dir.glob("*_0.mcap")) or sorted(self.sample_dir.glob("*.mcap"))
        if mcap_candidates and frame_count_override is None:
            self._mcap_sample = McapBattleSample(self.sample_dir)
            m = self._mcap_sample.meta
            cd = read_sample_metadata_custom_data(self.sample_dir)
            meta_ov = dict(metadata_override or {})
            self.sample_id = m.sample_id or self.sample_dir.name
            self.frame_count = int(self._mcap_sample.frame_count)
            self.unique_png_count = int(self._mcap_sample.entity_count)
            self.ref_frame = np.asarray(self._mcap_sample.ref_frame, dtype=np.int32)
            self.manual_flags = np.asarray(self._mcap_sample.manual_flags, dtype=np.uint32)
            battle_type = m.battle_type or str(cd.get("baas.battle_type") or meta_ov.get("battle_type") or "unknown")
            scene_tags = list(m.scene_tags) or parse_formation_field(cd.get("baas.scene_tags")) or parse_formation_field(meta_ov.get("scene_tags"))
            enemy_formation = (
                parse_formation_field(getattr(m, "enemy_formation", None))
                or parse_formation_field(cd.get("baas.enemy_formation"))
                or parse_formation_field(meta_ov.get("enemy_formation"))
            )
            has_enemy_students = bool(meta_ov.get("has_enemy_students")) or detect_has_enemy_students(
                battle_type=battle_type,
                scene_tags=scene_tags,
                enemy_formation=enemy_formation,
            )
            self.metadata: Dict[str, Any] = {
                "sample_id": self.sample_id,
                "width": int(m.width or 1280),
                "height": int(m.height or 720),
                "target_fps": round(float(m.target_fps), 3),
                "actual_fps": round(float(m.actual_fps), 3),
                "battle_type": battle_type,
                "slot_count": int(m.slot_count or 3),
                "max_cost": float(m.max_cost or (20.0 if int(m.slot_count or 3) == 5 else 10.0)),
                "boss": m.boss or "",
                "server": m.server or "CN",
                "language": m.language or "zh-cn",
                "formation": list(m.formation),
                "enemy_formation": enemy_formation,
                "has_enemy_students": has_enemy_students,
                "scene_tags": scene_tags,
                "has_local_mcap": True,
                "mcap_filename": self._mcap_sample.mcap_path.name,
            }
        else:
            meta_ov = dict(metadata_override or {})
            cd = read_sample_metadata_custom_data(self.sample_dir)
            self.sample_id = str(meta_ov.get("sample_id") or cd.get("baas.sample_id") or self.sample_dir.name)
            fc = frame_count_override if frame_count_override is not None else int(meta_ov.get("frame_count") or cd.get("baas.frame_count") or 0)
            self.frame_count = int(fc)
            self.unique_png_count = int(meta_ov.get("unique_png_count") or cd.get("baas.unique_png_count") or self.frame_count)
            if ref_frame_override is not None:
                self.ref_frame = np.asarray(ref_frame_override, dtype=np.int32)
            else:
                self.ref_frame = np.arange(self.frame_count, dtype=np.int32)
            self.manual_flags = np.zeros(self.frame_count, dtype=np.uint32)
            formation_raw = (
                parse_formation_field(meta_ov.get("formation"))
                if meta_ov.get("formation") is not None
                else parse_formation_field(cd.get("baas.formation"))
            )
            enemy_formation_raw = (
                parse_formation_field(meta_ov.get("enemy_formation"))
                if meta_ov.get("enemy_formation") is not None
                else parse_formation_field(cd.get("baas.enemy_formation"))
            )
            scene_tags_raw = (
                parse_formation_field(meta_ov.get("scene_tags"))
                if meta_ov.get("scene_tags") is not None
                else parse_formation_field(cd.get("baas.scene_tags"))
            )
            battle_type = str(meta_ov.get("battle_type") or cd.get("baas.battle_type") or "normal")
            has_enemy_students = bool(meta_ov.get("has_enemy_students")) or detect_has_enemy_students(
                battle_type=battle_type,
                scene_tags=scene_tags_raw,
                enemy_formation=enemy_formation_raw,
            )
            slot_count = int(meta_ov.get("slot_count") or cd.get("baas.slot_count") or 3)
            self.metadata = {
                "sample_id": self.sample_id,
                "width": int(meta_ov.get("width") or 1280),
                "height": int(meta_ov.get("height") or 720),
                "target_fps": float(meta_ov.get("target_fps") or cd.get("baas.target_fps") or 30.0),
                "actual_fps": float(meta_ov.get("actual_fps") or cd.get("baas.actual_fps") or 30.0),
                "battle_type": battle_type,
                "slot_count": slot_count,
                "max_cost": float(meta_ov.get("max_cost") or (20.0 if slot_count == 5 else 10.0)),
                "boss": str(meta_ov.get("boss") or cd.get("baas.boss") or ""),
                "server": str(meta_ov.get("server") or cd.get("baas.server") or "CN"),
                "language": str(meta_ov.get("language") or cd.get("baas.language") or "zh-cn"),
                "formation": list(formation_raw),
                "enemy_formation": list(enemy_formation_raw),
                "has_enemy_students": has_enemy_students,
                "scene_tags": list(scene_tags_raw),
                "has_local_mcap": False,
                "mcap_filename": str(meta_ov.get("mcap_filename") or f"{self.sample_id}_0.mcap"),
            }

        # Precompute O(1) duplicate-entity run bounds [run_start[t], run_end[t]] (inclusive) + cached RLE.
        self._precompute_entity_runs()

        self.yolo_class_names: List[str] = list(global_yolo_classes)
        self._header_pb = pb.BattleLabelTable()
        self.labels_sha256: str = ""
        self._labels_mtime_ns: int = -1

        self.label_source = np.zeros(self.frame_count, dtype=np.uint8)
        self.valid_mask = np.zeros(self.frame_count, dtype=np.uint8)
        self.yolo_box_offset = np.zeros(self.frame_count + 1, dtype=np.int32)
        self.yolo_cls = np.empty(0, dtype=np.int32)
        self.yolo_cx = np.empty(0, dtype=np.float32)
        self.yolo_cy = np.empty(0, dtype=np.float32)
        self.yolo_w = np.empty(0, dtype=np.float32)
        self.yolo_h = np.empty(0, dtype=np.float32)
        self.yolo_conf = np.empty(0, dtype=np.float32)

        self.reload_labels_from_disk(
            global_yolo_classes=global_yolo_classes,
            canonicalize_in_place=self._canonicalize_in_place,
        )

    @property
    def writer_lease(self) -> str:
        return self._writer_lease

    @writer_lease.setter
    def writer_lease(self, value: str) -> None:
        with self._lock:
            if value != self._writer_lease:
                self._verified_proposal = None
            self._writer_lease = value

    @contextmanager
    def locked_snapshot(self, *, exclusive: bool = True) -> Iterator["ColumnarSampleStore"]:
        """Serialize commits across UI, MCP and CLI, retaining read-only previews."""
        with self._lock, self._file_lock if exclusive else nullcontext():
            if exclusive and self._commit_marker.is_file():
                self._recover_acceptance()
            self.reload_if_changed_on_disk(global_yolo_classes=self.yolo_class_names)
            yield self

    def _precompute_entity_runs(self) -> None:
        n = self.frame_count
        if n == 0:
            self._run_start = np.empty(0, dtype=np.int32)
            self._run_end = np.empty(0, dtype=np.int32)
            self._ref_frame_rle: List[List[int]] = []
            return
        self._ref_frame_rle = compute_ref_frame_rle(self.ref_frame)
        changes = np.flatnonzero(self.ref_frame[1:] != self.ref_frame[:-1]) + 1
        starts = np.empty(changes.size + 1, dtype=np.int32)
        starts[0] = 0
        if changes.size > 0:
            starts[1:] = changes
        ends = np.empty_like(starts)
        if changes.size > 0:
            ends[:-1] = changes - 1
        ends[-1] = n - 1
        lengths = ends - starts + 1
        self._run_start = np.repeat(starts, lengths)
        self._run_end = np.repeat(ends, lengths)

    def close(self) -> None:
        with self._lock:
            if self._mcap_sample is not None:
                self._mcap_sample.close()
                self._mcap_sample = None

    def __enter__(self) -> "ColumnarSampleStore":
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    # ------------------------------------------------------------------
    # Frame / Entity image access (duck-typed for AssistService)
    # ------------------------------------------------------------------

    @property
    def has_local_mcap(self) -> bool:
        return self._mcap_sample is not None

    @property
    def width(self) -> int:
        return int(self.metadata.get("width", 1280))

    @property
    def height(self) -> int:
        return int(self.metadata.get("height", 720))

    @property
    def slot_count(self) -> int:
        return int(self.metadata.get("slot_count", 3))

    @property
    def formation(self) -> List[str]:
        return list(self.metadata.get("formation", []))

    @property
    def enemy_formation(self) -> List[str]:
        return list(self.metadata.get("enemy_formation", []))

    @property
    def has_enemy_students(self) -> bool:
        return bool(self.metadata.get("has_enemy_students", False))

    @property
    def battle_type(self) -> str:
        return str(self.metadata.get("battle_type", "unknown"))

    @property
    def scene_tags(self) -> List[str]:
        return list(self.metadata.get("scene_tags", []))

    def get_entity_png_bytes(self, entity_id: int) -> bytes:
        if self._mcap_sample is None:
            raise AnnotatorError(
                "MCAP_NOT_CACHED",
                f"Sample {self.sample_id} MCAP is not cached locally; pull it from ModelScope first.",
                status_code=404,
            )
        if entity_id < 0 or entity_id >= self._mcap_sample.entity_count:
            raise AnnotatorError("ENTITY_OUT_OF_RANGE", f"entity_id={entity_id} out of range", status_code=404)
        return self._mcap_sample.get_entity_png_bytes(entity_id)

    def get_frame_png_bytes(self, frame_idx: int) -> Optional[bytes]:
        if self._mcap_sample is None:
            raise AnnotatorError(
                "MCAP_NOT_CACHED",
                f"Sample {self.sample_id} MCAP is not cached locally; pull it from ModelScope first.",
                status_code=404,
            )
        if frame_idx < 0 or frame_idx >= self.frame_count:
            raise AnnotatorError("FRAME_OUT_OF_RANGE", f"frame_idx={frame_idx} out of range", status_code=404)
        return self._mcap_sample.get_frame_png_bytes(frame_idx)

    def read_frame_bgr(self, frame_idx: int) -> Optional[Any]:
        if self._mcap_sample is None:
            raise AnnotatorError(
                "MCAP_NOT_CACHED",
                f"Sample {self.sample_id} MCAP is not cached locally; pull it from ModelScope first.",
                status_code=404,
            )
        return self._mcap_sample.read_frame_bgr(frame_idx)

    # ------------------------------------------------------------------
    # Disk sync & SHA-256 helpers
    # ------------------------------------------------------------------

    def sync_global_classes(self, global_yolo_classes: Sequence[str]) -> None:
        """Reconcile in-memory yolo_class_names and O(N) yolo_cls IDs when global yolo_classes.yaml grows."""
        with self._lock:
            if not global_yolo_classes:
                return
            merged = list(global_yolo_classes)
            seen = set(merged)
            for cname in self.yolo_class_names:
                if cname not in seen:
                    seen.add(cname)
                    merged.append(cname)
            if self.yolo_class_names == merged:
                return
            if self.yolo_class_names and self.yolo_cls.size > 0:
                gid_by_name = {cname: idx for idx, cname in enumerate(merged)}
                lut = np.array([gid_by_name[cname] for cname in self.yolo_class_names], dtype=np.int32)
                if any(int(lut[i]) != i for i in range(len(lut))):
                    self.yolo_cls = lut[self.yolo_cls]
            self.yolo_class_names = merged

    def reload_if_changed_on_disk(self, global_yolo_classes: Sequence[str] = ()) -> bool:
        """Reload labels.pb if an external CLI/process atomically replaced it on disk."""
        with self._lock:
            if not self.labels_path.is_file():
                if self.labels_sha256 != "":
                    self.reload_labels_from_disk(
                        global_yolo_classes=global_yolo_classes,
                        canonicalize_in_place=self._canonicalize_in_place,
                    )
                    return True
                return False
            st = self.labels_path.stat()
            if st.st_mtime_ns == self._labels_mtime_ns:
                return False
            disk_sha = sha256_file(self.labels_path)
            if disk_sha == self.labels_sha256:
                self._labels_mtime_ns = st.st_mtime_ns
                return False
            self.reload_labels_from_disk(
                global_yolo_classes=global_yolo_classes,
                canonicalize_in_place=self._canonicalize_in_place,
            )
            return True

    def reload_labels_from_disk(
        self,
        global_yolo_classes: Sequence[str] = (),
        *,
        canonicalize_in_place: bool = False,
    ) -> None:
        with self._lock:
            if not self.labels_path.is_file():
                self._header_pb = pb.BattleLabelTable()
                self._header_pb.schema_version = 1
                self._header_pb.sample_id = self.sample_id
                self._header_pb.frame_count = self.frame_count
                self.labels_sha256 = ""
                self._labels_mtime_ns = -1
                self.label_source = np.zeros(self.frame_count, dtype=np.uint8)
                self.valid_mask = np.zeros(self.frame_count, dtype=np.uint8)
                self.yolo_box_offset = np.zeros(self.frame_count + 1, dtype=np.int32)
                self.yolo_cls = np.empty(0, dtype=np.int32)
                self.yolo_cx = np.empty(0, dtype=np.float32)
                self.yolo_cy = np.empty(0, dtype=np.float32)
                self.yolo_w = np.empty(0, dtype=np.float32)
                self.yolo_h = np.empty(0, dtype=np.float32)
                self.yolo_conf = np.empty(0, dtype=np.float32)
                if global_yolo_classes:
                    self.yolo_class_names = list(global_yolo_classes)
                return

            raw = self.labels_path.read_bytes()
            st = self.labels_path.stat()
            parsed = parse_battle_label_table_fast(raw, expected_frame_count=self.frame_count or None)
            if self.frame_count == 0 and parsed["frame_count"] > 0:
                self.frame_count = parsed["frame_count"]
                self.ref_frame = np.arange(self.frame_count, dtype=np.int32)
                self.manual_flags = np.zeros(self.frame_count, dtype=np.uint32)
                self._precompute_entity_runs()

            self._header_pb = parsed["header_pb"]
            self.labels_sha256 = sha256_bytes(raw)
            self._labels_mtime_ns = st.st_mtime_ns
            self.label_source = parsed["label_source"]
            self.valid_mask = parsed["valid_mask"]
            self.yolo_box_offset = parsed["yolo_box_offset"]
            self.yolo_cls = parsed["yolo_cls"]
            self.yolo_cx = parsed["yolo_cx"]
            self.yolo_cy = parsed["yolo_cy"]
            self.yolo_w = parsed["yolo_w"]
            self.yolo_h = parsed["yolo_h"]
            self.yolo_conf = parsed["yolo_conf"]

            raw_local_names = list(self._header_pb.yolo_class_names)
            local_names = validate_local_yolo_vocab(
                raw_local_names,
                sample_id=self.sample_id,
                alias_resolver=self._alias_resolver,
            )

            if local_names:
                if self.yolo_cls.size > 0:
                    min_cid = int(self.yolo_cls.min())
                    max_cid = int(self.yolo_cls.max())
                    if min_cid < 0 or max_cid >= len(local_names):
                        raise ValidationFailureError(
                            f"[{self.sample_id}] out-of-range yolo_cls ID in [{min_cid}, {max_cid}] "
                            f"(local vocab length={len(local_names)})",
                            code="OUT_OF_RANGE_CLASS_ID",
                        )

                global_set = set(global_yolo_classes)
                missing_from_global = [cname for cname in local_names if cname not in global_set]
                if missing_from_global and self._merge_global_classes_fn is not None and canonicalize_in_place:
                    merged_classes = list(self._merge_global_classes_fn(local_names))
                else:
                    merged_classes = list(global_yolo_classes)
                    for cname in missing_from_global:
                        merged_classes.append(cname)

                gid_by_name = {cname: idx for idx, cname in enumerate(merged_classes)}
                lut = np.array([gid_by_name[cname] for cname in local_names], dtype=np.int32)
                ids_diverged = any(int(lut[i]) != i for i in range(len(lut)))
                names_normalized = raw_local_names != local_names

                if self.yolo_cls.size > 0 and ids_diverged:
                    self.yolo_cls = lut[self.yolo_cls]
                self.yolo_class_names = merged_classes

                if canonicalize_in_place and (ids_diverged or names_normalized):
                    updated_iso = self._header_pb.updated_at or utc_now_iso()
                    rewritten = serialize_battle_label_table_fast(
                        header_pb=self._header_pb,
                        sample_id=self.sample_id,
                        frame_count=self.frame_count,
                        updated_at=updated_iso,
                        yolo_class_names=self.yolo_class_names,
                        label_source=self.label_source,
                        valid_mask=self.valid_mask,
                        yolo_box_offset=self.yolo_box_offset,
                        yolo_cls=self.yolo_cls,
                        yolo_cx=self.yolo_cx,
                        yolo_cy=self.yolo_cy,
                        yolo_w=self.yolo_w,
                        yolo_h=self.yolo_h,
                        yolo_conf=self.yolo_conf,
                    )
                    atomic_write_bytes(self.labels_path, rewritten)
                    self.labels_sha256 = sha256_bytes(rewritten)
                    self._labels_mtime_ns = self.labels_path.stat().st_mtime_ns
                    del self._header_pb.yolo_class_names[:]
                    self._header_pb.yolo_class_names.extend(self.yolo_class_names)
            else:
                if global_yolo_classes and self.yolo_cls.size > 0:
                    min_cid = int(self.yolo_cls.min())
                    max_cid = int(self.yolo_cls.max())
                    if min_cid < 0 or max_cid >= len(global_yolo_classes):
                        raise ValidationFailureError(
                            f"[{self.sample_id}] out-of-range yolo_cls ID in [{min_cid}, {max_cid}] "
                            f"(global vocab length={len(global_yolo_classes)})",
                            code="OUT_OF_RANGE_CLASS_ID",
                        )
                self.yolo_class_names = list(global_yolo_classes)

    def compute_slice_box_digest(self, start_frame: int, end_frame: int) -> str:
        """Compute deterministic SHA-256 of CSR boxes in [start_frame..end_frame] for ai_review staleness."""
        with self._lock:
            if self.frame_count == 0:
                return ""
            s = max(0, min(self.frame_count - 1, int(start_frame)))
            e = max(s, min(self.frame_count - 1, int(end_frame)))
            b0 = int(self.yolo_box_offset[s])
            b1 = int(self.yolo_box_offset[e + 1])
            h = hashlib.sha256()
            h.update((self.yolo_box_offset[s : e + 2] - b0).astype("<i4").tobytes())
            h.update(self.yolo_cls[b0:b1].astype("<i4").tobytes())
            h.update(np.round(self.yolo_cx[b0:b1], 5).astype("<f4").tobytes())
            h.update(np.round(self.yolo_cy[b0:b1], 5).astype("<f4").tobytes())
            h.update(np.round(self.yolo_w[b0:b1], 5).astype("<f4").tobytes())
            h.update(np.round(self.yolo_h[b0:b1], 5).astype("<f4").tobytes())
            return h.hexdigest()

    # ------------------------------------------------------------------
    # Fast 100k Timeline & O(1) Window Queries
    # ------------------------------------------------------------------

    def build_sample_payload(
        self,
        *,
        formation_roles: Optional[List[Dict[str, Any]]] = None,
        enemy_formation_roles: Optional[List[Dict[str, Any]]] = None,
    ) -> Dict[str, Any]:
        """Build GET /api/v1/samples/{sample_id} response (<5 ms even at T=100,000)."""
        with self._lock:
            box_counts = np.clip(self.yolo_box_offset[1:] - self.yolo_box_offset[:-1], 0, 255).astype(np.uint8)
            ls_b64 = base64.b64encode(self.label_source).decode("ascii")
            bc_b64 = base64.b64encode(box_counts).decode("ascii")
            review_sha = sha256_file(self.review_path)
            yolo_classes_list = [{"id": idx, "name": cname} for idx, cname in enumerate(self.yolo_class_names)]
            cls_lookup = {name: idx for idx, name in enumerate(self.yolo_class_names)}
            if formation_roles is None:
                slot_count = int(self.metadata.get("slot_count", 3))
                main_cap = 6 if slot_count == 5 else 4
                formation_roles = [
                    {
                        "name": sname,
                        "role": "main" if i < main_cap else "support",
                        "cls_id": cls_lookup.get(sname),
                    }
                    for i, sname in enumerate(self.metadata.get("formation", []))
                ]
            if enemy_formation_roles is None:
                enemy_formation_roles = [
                    {
                        "name": sname,
                        "role": "main",
                        "cls_id": cls_lookup.get(sname),
                    }
                    for sname in self.metadata.get("enemy_formation", [])
                ]

            return {
                "sample_id": self.sample_id,
                "frame_count": self.frame_count,
                "unique_png_count": self.unique_png_count,
                "width": self.metadata["width"],
                "height": self.metadata["height"],
                "target_fps": self.metadata["target_fps"],
                "actual_fps": self.metadata["actual_fps"],
                "battle_type": self.metadata["battle_type"],
                "slot_count": self.metadata["slot_count"],
                "max_cost": self.metadata["max_cost"],
                "boss": self.metadata["boss"],
                "server": self.metadata["server"],
                "language": self.metadata.get("language", "zh-cn"),
                "capture_mode": self.metadata.get("capture_mode", "session"),
                "has_local_mcap": self.has_local_mcap,
                "mcap_cached": self.has_local_mcap,
                "formation": self.metadata["formation"],
                "formation_roles": formation_roles,
                "enemy_formation": self.enemy_formation,
                "enemy_formation_roles": enemy_formation_roles,
                "has_enemy_students": self.has_enemy_students,
                "yolo_classes": yolo_classes_list,
                "labels_sha256": self.labels_sha256,
                "review_sha256": review_sha,
                "writer_lease": self.writer_lease,
                "timeline": {
                    "encoding": "u8_b64",
                    "label_source_b64": ls_b64,
                    "box_count_b64": bc_b64,
                    "ref_frame_rle": self._ref_frame_rle,
                },
            }

    def inspect_sample_compact(
        self,
        *,
        formation_roles: Optional[List[Dict[str, Any]]] = None,
        enemy_formation_roles: Optional[List[Dict[str, Any]]] = None,
    ) -> Dict[str, Any]:
        """Build token-bounded (<4 KB) MCP/CLI inspect_sample payload with RLE timeline spans."""
        with self._lock:
            counts = self.yolo_box_offset[1:] - self.yolo_box_offset[:-1]
            verified_mask = (self.label_source == LABEL_SOURCE_HUMAN_VERIFIED) & (
                (self.valid_mask & VALID_MASK_YOLO_BOXES) != 0
            )
            prelabel_mask = (self.label_source == LABEL_SOURCE_AUTO_PRELABEL) & (
                (self.valid_mask & VALID_MASK_YOLO_BOXES) != 0
            )
            skip_mask = self.label_source == LABEL_SOURCE_HUMAN_SKIP

            per_class_boxes: Dict[str, int] = {}
            if self.yolo_cls.size > 0:
                max_bin = max(len(self.yolo_class_names), int(self.yolo_cls.max()) + 1)
                bc = np.bincount(self.yolo_cls, minlength=max_bin)
                for cid in np.flatnonzero(bc > 0):
                    cname = self.yolo_class_names[cid] if cid < len(self.yolo_class_names) else f"class_{cid}"
                    per_class_boxes[cname] = int(bc[cid])

            hbar_cid = next((i for i, n in enumerate(self.yolo_class_names) if n == "stu_h_bar"), -1)
            hp_bar_box_count = int(per_class_boxes.get("stu_h_bar", 0))
            labeled_active = verified_mask | prelabel_mask
            if self.yolo_cls.size > 0 and self.frame_count > 0:
                frame_of_box = np.repeat(np.arange(self.frame_count, dtype=np.int32), counts)
                is_hbar_box = (self.yolo_cls == hbar_cid) if hbar_cid >= 0 else np.zeros(self.yolo_cls.size, dtype=bool)
                hbar_per_frame = (
                    np.bincount(frame_of_box[is_hbar_box], minlength=self.frame_count)
                    if np.any(is_hbar_box)
                    else np.zeros(self.frame_count, dtype=np.int64)
                )
                char_per_frame = counts - hbar_per_frame
                ally_set = set(self.formation)
                enemy_only_names = set(self.enemy_formation) - ally_set
                if enemy_only_names:
                    enemy_only_cids = {
                        i for i, n in enumerate(self.yolo_class_names) if n in enemy_only_names
                    }
                    is_enemy_only_box = np.isin(self.yolo_cls, list(enemy_only_cids)) if enemy_only_cids else np.zeros(self.yolo_cls.size, dtype=bool)
                    enemy_only_per_frame = (
                        np.bincount(frame_of_box[is_enemy_only_box], minlength=self.frame_count)
                        if np.any(is_enemy_only_box)
                        else np.zeros(self.frame_count, dtype=np.int64)
                    )
                    ally_char_per_frame = np.maximum(0, char_per_frame - enemy_only_per_frame)
                else:
                    ally_char_per_frame = char_per_frame
                frames_with_hp_bars = int(((hbar_per_frame > 0) & labeled_active).sum())
                frames_hp_bar_only = int(((hbar_per_frame > 0) & (char_per_frame == 0) & labeled_active).sum())
                frames_missing_hp_bars_with_chars = int(
                    ((ally_char_per_frame > 0) & (hbar_per_frame == 0) & labeled_active).sum()
                )
            else:
                frames_with_hp_bars = 0
                frames_hp_bar_only = 0
                frames_missing_hp_bars_with_chars = 0

            cls_lookup = {name: idx for idx, name in enumerate(self.yolo_class_names)}
            if formation_roles is None:
                slot_count = int(self.metadata.get("slot_count", 3))
                main_cap = 6 if slot_count == 5 else 4
                formation_roles = [
                    {
                        "name": sname,
                        "role": "main" if i < main_cap else "support",
                        "cls_id": cls_lookup.get(sname),
                    }
                    for i, sname in enumerate(self.metadata.get("formation", []))
                ]
            if enemy_formation_roles is None:
                enemy_formation_roles = [
                    {
                        "name": sname,
                        "role": "main",
                        "cls_id": cls_lookup.get(sname),
                    }
                    for sname in self.metadata.get("enemy_formation", [])
                ]

            return {
                "sample_id": self.sample_id,
                "frame_count": self.frame_count,
                "unique_png_count": self.unique_png_count,
                "width": self.metadata["width"],
                "height": self.metadata["height"],
                "target_fps": self.metadata["target_fps"],
                "battle_type": self.metadata["battle_type"],
                "slot_count": self.metadata["slot_count"],
                "max_cost": self.metadata["max_cost"],
                "boss": self.metadata["boss"],
                "server": self.metadata["server"],
                "language": self.metadata.get("language", "zh-cn"),
                "capture_mode": self.metadata.get("capture_mode", "session"),
                "has_local_mcap": self.has_local_mcap,
                "mcap_cached": self.has_local_mcap,
                "formation": self.metadata["formation"],
                "formation_roles": formation_roles,
                "enemy_formation": self.enemy_formation,
                "enemy_formation_roles": enemy_formation_roles,
                "has_enemy_students": self.has_enemy_students,
                "labels_sha256": self.labels_sha256,
                "review_sha256": sha256_file(self.review_path),
                "writer_lease": self.writer_lease,
                "stats": {
                    "verified_frames": int(verified_mask.sum()),
                    "prelabeled_frames": int(prelabel_mask.sum()),
                    "skipped_frames": int(skip_mask.sum()),
                    "unlabeled_frames": int(
                        self.frame_count - verified_mask.sum() - prelabel_mask.sum() - skip_mask.sum()
                    ),
                    "total_boxes": int(self.yolo_cls.size),
                    "hp_bar_box_count": hp_bar_box_count,
                    "frames_with_hp_bars": frames_with_hp_bars,
                    "frames_hp_bar_only": frames_hp_bar_only,
                    "frames_missing_hp_bars_with_chars": frames_missing_hp_bars_with_chars,
                    "per_class_boxes": per_class_boxes,
                },
                "timeline_spans": compute_timeline_spans_rle(self.label_source, counts),
            }

    def get_window(self, start: int = 0, count: int = 256) -> Dict[str, Any]:
        """Slice [start, start+count) CSR boxes in O(count + window_boxes) (<1 ms at T=100,000)."""
        with self._lock:
            s = max(0, min(self.frame_count, int(start)))
            c = max(0, min(1024, int(count)))
            e = min(self.frame_count, s + c)

            if s >= e:
                return {
                    "sample_id": self.sample_id,
                    "start": s,
                    "end": s,
                    "labels_sha256": self.labels_sha256,
                    "frames": [],
                }

            b_base = int(self.yolo_box_offset[s])
            b_end = int(self.yolo_box_offset[e])
            rel_offsets = (self.yolo_box_offset[s : e + 1] - b_base).tolist()
            ls_list = self.label_source[s:e].tolist()
            vm_list = self.valid_mask[s:e].tolist()
            ef_list = self.ref_frame[s:e].tolist()

            cls_list = self.yolo_cls[b_base:b_end].tolist()
            cx_list = self.yolo_cx[b_base:b_end].tolist()
            cy_list = self.yolo_cy[b_base:b_end].tolist()
            w_list = self.yolo_w[b_base:b_end].tolist()
            h_list = self.yolo_h[b_base:b_end].tolist()
            conf_list = self.yolo_conf[b_base:b_end].tolist()

            frames: List[Dict[str, Any]] = []
            for idx in range(e - s):
                r0 = rel_offsets[idx]
                r1 = rel_offsets[idx + 1]
                boxes = [
                    {
                        "id": j - r0,
                        "cls": cls_list[j],
                        "cx": round(cx_list[j], 6),
                        "cy": round(cy_list[j], 6),
                        "w": round(w_list[j], 6),
                        "h": round(h_list[j], 6),
                        "conf": round(conf_list[j], 4),
                    }
                    for j in range(r0, r1)
                ]
                frames.append(
                    {
                        "f": s + idx,
                        "e": ef_list[idx],
                        "s": ls_list[idx],
                        "m": vm_list[idx],
                        "boxes": boxes,
                    }
                )

            return {
                "sample_id": self.sample_id,
                "start": s,
                "end": e,
                "labels_sha256": self.labels_sha256,
                "frames": frames,
            }

    def query_frames(
        self,
        *,
        frame_range: Optional[Sequence[int]] = None,
        stride: int = 1,
        label_sources: Optional[Sequence[int]] = None,
        dedup_entities: bool = True,
        anomaly_rule: Optional[str] = None,
        max_conf_threshold: float = 0.45,
        limit: int = 25,
    ) -> Dict[str, Any]:
        """Token-bounded frame query for MCP/CLI (hard cap limit <= 100)."""
        with self._lock:
            capped_limit = max(1, min(100, int(limit)))
            if self.frame_count == 0:
                return {"sample_id": self.sample_id, "total_matched": 0, "returned": 0, "frames": []}

            s0 = 0
            e0 = self.frame_count - 1
            if frame_range and len(frame_range) >= 2:
                s0 = max(0, min(self.frame_count - 1, int(frame_range[0])))
                e0 = max(s0, min(self.frame_count - 1, int(frame_range[1])))

            step = max(1, int(stride))
            cand = np.arange(s0, e0 + 1, step, dtype=np.int32)
            if dedup_entities and cand.size > 1:
                # Keep only the first frame of each contiguous duplicate entity run
                cand_runs = self._run_start[cand]
                _, unique_idx = np.unique(cand_runs, return_index=True)
                cand = cand[np.sort(unique_idx)]

            if label_sources is not None:
                allowed = np.asarray(list(label_sources), dtype=np.uint8)
                cand = cand[np.isin(self.label_source[cand], allowed)]

            if anomaly_rule and cand.size > 0:
                rule = anomaly_rule.strip().lower()
                if rule == "manual_flags":
                    cand = cand[self.manual_flags[cand] != 0]
                elif rule == "low_conf":
                    matched = []
                    for f in cand.tolist():
                        b0, b1 = int(self.yolo_box_offset[f]), int(self.yolo_box_offset[f + 1])
                        if b1 > b0 and float(self.yolo_conf[b0:b1].min()) < max_conf_threshold:
                            matched.append(f)
                    cand = np.asarray(matched, dtype=np.int32)
                elif rule.startswith("qa-"):
                    # Filter frames overlapping open issues matching rule prefix in ai_review.json
                    doc, _ = load_review_sidecar(
                        self.sample_dir,
                        sample_id=self.sample_id,
                        frame_count=self.frame_count,
                        current_label_sha256=self.labels_sha256,
                    )
                    hit_mask = np.zeros(self.frame_count, dtype=bool)
                    for iss in doc.get("issues", []):
                        if iss.get("status") == "open" and str(iss.get("rule_id", "")).lower().startswith(rule):
                            rs = max(0, int(iss.get("start_frame", 0)))
                            re_ = min(self.frame_count - 1, int(iss.get("end_frame", rs)))
                            hit_mask[rs : re_ + 1] = True
                    cand = cand[hit_mask[cand]]

            total_matched = int(cand.size)
            selected = cand[:capped_limit].tolist()
            results: List[Dict[str, Any]] = []
            for f in selected:
                b0 = int(self.yolo_box_offset[f])
                b1 = int(self.yolo_box_offset[f + 1])
                boxes = []
                for bi in range(b0, b1):
                    cid = int(self.yolo_cls[bi])
                    cname = self.yolo_class_names[cid] if cid < len(self.yolo_class_names) else f"class_{cid}"
                    boxes.append(
                        {
                            "box_idx": bi - b0,
                            "cls_id": cid,
                            "cls_name": cname,
                            "cx": round(float(self.yolo_cx[bi]), 6),
                            "cy": round(float(self.yolo_cy[bi]), 6),
                            "w": round(float(self.yolo_w[bi]), 6),
                            "h": round(float(self.yolo_h[bi]), 6),
                            "conf": round(float(self.yolo_conf[bi]), 4),
                        }
                    )
                results.append(
                    {
                        "frame_idx": f,
                        "dup_run_end": int(self._run_end[f]),
                        "entity_id": int(self.ref_frame[f]),
                        "label_source": int(self.label_source[f]),
                        "valid_mask": int(self.valid_mask[f]),
                        "boxes": boxes,
                    }
                )

            return {
                "sample_id": self.sample_id,
                "total_matched": total_matched,
                "returned": len(results),
                "frames": results,
            }

    # ------------------------------------------------------------------
    # Vectorized Atomic CSR Batch Patch (<60 ms at 100k frames / 400k boxes)
    # ------------------------------------------------------------------

    def apply_operations(
        self,
        operations: Sequence[Dict[str, Any]],
        *,
        expected_labels_sha256: Optional[str] = None,
        actor: Any = "ai_agent",
        target_label_source: Optional[int] = None,
        preview_only: bool = False,
        on_human_verified: str = "reject",
        enforce_lease: bool = True,
        auto_register_class_fn: Optional[Callable[[str], int]] = None,
        checked_frames: Optional[Sequence[int]] = None,
        _accept_review: Optional[Tuple[Dict[str, Any], str]] = None,
    ) -> PatchResult:
        """Apply TypedLabelOperation[] atomically via vectorized NumPy CSR splice."""
        t0 = time.perf_counter()
        role, _actor_name = normalize_actor_role(actor)
        if on_human_verified not in ("reject", "skip_and_propose"):
            raise ValidationFailureError(f"Unsupported on_human_verified={on_human_verified!r}")

        with self.locked_snapshot(exclusive=not preview_only):
            if enforce_lease and not preview_only:
                if role == "ai_agent" and self.writer_lease == "ui":
                    raise LeaseConflictError(
                        "UI_LEASE_ACTIVE",
                        f"Sample {self.sample_id} is currently leased to the human UI. "
                        "Switch to AI MCP lease in UI or stage proposals via manage_review_and_proposals.",
                        details={"sample_id": self.sample_id, "writer_lease": self.writer_lease},
                    )
                if role == "human_ui" and self.writer_lease == "mcp":
                    raise LeaseConflictError(
                        "MCP_LEASE_ACTIVE",
                        f"Sample {self.sample_id} is currently leased to AI MCP mode.",
                        details={"sample_id": self.sample_id, "writer_lease": self.writer_lease},
                    )

            prev_sha = self.labels_sha256
            if expected_labels_sha256 is not None and expected_labels_sha256 != prev_sha:
                raise RevisionConflictError(
                    f"labels.pb SHA-256 conflict on {self.sample_id}: expected {expected_labels_sha256!r}, actual {prev_sha!r}",
                    details={"expected_labels_sha256": expected_labels_sha256, "actual_labels_sha256": prev_sha},
                )

            if not operations:
                return PatchResult(
                    applied=not preview_only,
                    prev_sha256=prev_sha,
                    labels_sha256=prev_sha,
                    mutated_frames=0,
                    mutated_entities=0,
                    diverted_proposal_ids=[],
                    diff_ranges=[],
                    elapsed_ms=(time.perf_counter() - t0) * 1000.0,
                )

            T = self.frame_count
            if T <= 0:
                raise ValidationFailureError(f"Sample {self.sample_id} has frame_count=0")

            # Working copies of scalar columns and CSR box arrays (mutated only after all validations succeed).
            work_source = self.label_source.copy()
            work_mask = self.valid_mask.copy()
            work_offsets = self.yolo_box_offset
            work_cls = self.yolo_cls
            work_cx = self.yolo_cx
            work_cy = self.yolo_cy
            work_w = self.yolo_w
            work_h = self.yolo_h
            work_conf = self.yolo_conf
            work_classes = list(self.yolo_class_names)
            work_header = pb.BattleLabelTable()
            work_header.CopyFrom(self._header_pb)

            # Determine default target label_source for box-writing operations.
            if role == "ai_agent":
                if target_label_source in (LABEL_SOURCE_HUMAN_VERIFIED, LABEL_SOURCE_HUMAN_SKIP):
                    raise ValidationFailureError(
                        "AI agent cannot write HUMAN_VERIFIED (2) or HUMAN_SKIP (3) directly.",
                        code="FORBIDDEN_LABEL_SOURCE",
                    )
                default_write_src = LABEL_SOURCE_AUTO_PRELABEL
            else:
                default_write_src = (
                    int(target_label_source)
                    if target_label_source in (1, 2, 3)
                    else LABEL_SOURCE_HUMAN_VERIFIED
                )

            pending_new_classes: List[str] = []

            def _resolve_cls_in_patch(box_or_op: Dict[str, Any], id_keys: Sequence[str], name_keys: Sequence[str], required: bool = True) -> Optional[int]:
                def _auto_reg(cname: str) -> int:
                    if preview_only:
                        # In preview_only, allocate ephemeral ID in work_classes without touching disk!
                        work_classes.append(cname)
                        return len(work_classes) - 1
                    if auto_register_class_fn is not None:
                        new_cid = auto_register_class_fn(cname)
                        while len(work_classes) <= new_cid:
                            work_classes.append(cname)
                        pending_new_classes.append(cname)
                        return new_cid
                    raise ValidationFailureError(
                        f"Class {cname!r} is not registered in yolo_classes.yaml.",
                        code="UNREGISTERED_CLASS",
                        details={"class_name": cname},
                    )

                return resolve_class_ref(
                    box_or_op,
                    id_keys=id_keys,
                    name_keys=name_keys,
                    class_names=work_classes,
                    allow_auto_register_fn=_auto_reg if auto_register_class_fn is not None or preview_only else None,
                    required=required,
                )

            def _parse_box_tuple(b: Dict[str, Any]) -> Tuple[int, float, float, float, float, float]:
                cid = _resolve_cls_in_patch(b, ("cls_id", "cls"), ("cls_name", "class_name"), required=True)
                assert cid is not None
                cx = float(b["cx"])
                cy = float(b["cy"])
                bw = float(b["w"])
                bh = float(b["h"])
                conf = float(b.get("conf", 1.0))
                for k_name, v in (("cx", cx), ("cy", cy), ("w", bw), ("h", bh), ("conf", conf)):
                    if not (0.0 <= v <= 1.0):
                        raise ValidationFailureError(f"Box {k_name}={v} out of [0, 1]")
                return cid, cx, cy, bw, bh, conf

            # Track per-frame staged box replacements before executing a single vectorized CSR splice!
            # frame_idx -> (cls_arr, cx_arr, cy_arr, w_arr, h_arr, conf_arr)
            staged_frames: Dict[int, Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]] = {}
            mutated_frame_mask = np.zeros(T, dtype=bool)
            generated = np.zeros(T, dtype=bool)
            requires_check = self.label_source == LABEL_SOURCE_AUTO_PRELABEL
            diverted_issues: List[Dict[str, Any]] = []

            def _set_box_source(first: int, last: int, source: int) -> None:
                if source not in (LABEL_SOURCE_AUTO_PRELABEL, LABEL_SOURCE_HUMAN_VERIFIED, LABEL_SOURCE_HUMAN_SKIP):
                    raise ValidationFailureError("Use clear_frames_unlabeled to remove labels.")
                work_source[first:last + 1] = source
                if source == LABEL_SOURCE_AUTO_PRELABEL:
                    generated[first:last + 1] = True

            _EMPTY_I32 = np.empty(0, dtype=np.int32)
            _EMPTY_F32 = np.empty(0, dtype=np.float32)
            _EMPTY_TUPLE = (_EMPTY_I32, _EMPTY_F32, _EMPTY_F32, _EMPTY_F32, _EMPTY_F32, _EMPTY_F32)

            def _flush_staged_csr() -> None:
                """Vectorized O(T + N) CSR splice via np.repeat boolean masking (0 Python 100k loops)."""
                nonlocal work_offsets, work_cls, work_cx, work_cy, work_w, work_h, work_conf
                if not staged_frames:
                    return
                mod_idx = np.array(sorted(staged_frames.keys()), dtype=np.int32)
                ordered_tuples = [staged_frames[int(f)] for f in mod_idx.tolist()]
                mod_counts = np.array([t[0].size for t in ordered_tuples], dtype=np.int32)

                old_counts = work_offsets[1:] - work_offsets[:-1]
                new_counts = old_counts.copy()
                new_counts[mod_idx] = mod_counts

                new_offsets = np.empty(T + 1, dtype=np.int32)
                new_offsets[0] = 0
                np.cumsum(new_counts, dtype=np.int32, out=new_offsets[1:])
                total_new = int(new_offsets[-1])

                frame_mod = np.zeros(T, dtype=bool)
                frame_mod[mod_idx] = True
                old_box_mod = np.repeat(frame_mod, old_counts)
                new_box_mod = np.repeat(frame_mod, new_counts)

                def _splice_col(old_col: np.ndarray, col_pos: int, dtype: Any) -> np.ndarray:
                    out = np.empty(total_new, dtype=dtype)
                    out[~new_box_mod] = old_col[~old_box_mod]
                    non_empty = [t[col_pos] for t in ordered_tuples if t[col_pos].size > 0]
                    if non_empty:
                        out[new_box_mod] = np.concatenate(non_empty) if len(non_empty) > 1 else non_empty[0]
                    return out

                work_cls = _splice_col(work_cls, 0, np.int32)
                work_cx = _splice_col(work_cx, 1, np.float32)
                work_cy = _splice_col(work_cy, 2, np.float32)
                work_w = _splice_col(work_w, 3, np.float32)
                work_h = _splice_col(work_h, 4, np.float32)
                work_conf = _splice_col(work_conf, 5, np.float32)
                work_offsets = new_offsets
                staged_frames.clear()

            def _get_current_frame_boxes(f: int) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
                if f in staged_frames:
                    t = staged_frames[f]
                    return tuple(a.copy() for a in t)  # type: ignore[return-value]
                b0 = int(work_offsets[f])
                b1 = int(work_offsets[f + 1])
                return (
                    work_cls[b0:b1].copy(),
                    work_cx[b0:b1].copy(),
                    work_cy[b0:b1].copy(),
                    work_w[b0:b1].copy(),
                    work_h[b0:b1].copy(),
                    work_conf[b0:b1].copy(),
                )

            def _check_or_divert_range(s: int, e: int, op_dict: Dict[str, Any]) -> List[Tuple[int, int]]:
                """Enforce HUMAN_VERIFIED/HUMAN_SKIP protection for ai_agent; returns allowed [sub_s, sub_e] spans."""
                if role != "ai_agent":
                    return [(s, e)]
                prot = (work_source[s : e + 1] == LABEL_SOURCE_HUMAN_VERIFIED) | (
                    work_source[s : e + 1] == LABEL_SOURCE_HUMAN_SKIP
                )
                if not np.any(prot):
                    return [(s, e)]
                prot_frames = (np.flatnonzero(prot) + s).tolist()
                if on_human_verified == "reject":
                    raise HumanVerifiedProtectedError(prot_frames, sample_id=self.sample_id)

                # skip_and_propose: divert protected sub-ranges into ai_review.json proposals
                for ps, pe in _coalesce_frame_ranges(np.asarray(prot_frames, dtype=np.int32)):
                    sub_patch = dict(op_dict)
                    if "frame_idx" in sub_patch and ps == pe:
                        sub_patch["frame_idx"] = ps
                    else:
                        sub_patch["start_frame"] = ps
                        sub_patch["end_frame"] = pe
                    diverted_issues.append(
                        make_review_issue(
                            rule_id="AI_PROPOSAL_ON_VERIFIED",
                            severity="info",
                            status="open",
                            target_label_source=LABEL_SOURCE_HUMAN_VERIFIED,
                            start_frame=ps,
                            end_frame=pe,
                            anchor_frame=ps,
                            anchor_frame_box_digest=self.compute_slice_box_digest(ps, pe),
                            message=f"AI proposed {op_dict.get('op')} on human-verified frames [{ps}..{pe}]",
                            proposed_patch=sub_patch,
                        )
                    )
                allowed_frames = np.flatnonzero(~prot) + s
                if allowed_frames.size == 0:
                    return []
                return [(int(r[0]), int(r[1])) for r in _coalesce_frame_ranges(allowed_frames.astype(np.int32))]

            def _validate_range(op_dict: Dict[str, Any]) -> Tuple[int, int]:
                s = int(op_dict["start_frame"])
                e = int(op_dict["end_frame"])
                if s < 0 or e < s or e >= T:
                    raise ValidationFailureError(
                        f"Invalid frame range [{s}, {e}] for sample {self.sample_id} (frame_count={T})"
                    )
                if bool(op_dict.get("expand_duplicate_run", True)):
                    s = int(self._run_start[s])
                    e = int(self._run_end[e])
                return s, e

            def _validate_frame(op_dict: Dict[str, Any]) -> Tuple[int, int]:
                f = int(op_dict["frame_idx"])
                if f < 0 or f >= T:
                    raise ValidationFailureError(
                        f"Invalid frame_idx={f} for sample {self.sample_id} (frame_count={T})"
                    )
                if bool(op_dict.get("expand_duplicate_run", True)):
                    return int(self._run_start[f]), int(self._run_end[f])
                return f, f

            for raw_op in operations:
                if not isinstance(raw_op, dict) or "op" not in raw_op:
                    raise ValidationFailureError("Each operation must be an object with an 'op' field.")
                op_type = str(raw_op["op"])
                if op_type not in CLOSED_OPERATION_TYPES:
                    raise ValidationFailureError(f"Unsupported operation op={op_type!r}")
                if op_type == "relabel_track":
                    op_type = "relabel_box_class_range"
                elif op_type == "set_empty_negative_range":
                    op_type = "mark_empty_negative_range"
                elif op_type == "set_label_source_range":
                    if bool(raw_op.get("clear_boxes", False)):
                        op_type = (
                            "clear_frames_unlabeled"
                            if int(raw_op.get("label_source", 0)) == LABEL_SOURCE_UNLABELED
                            else "mark_empty_negative_range"
                        )
                    else:
                        op_type = "set_frame_source_range"

                if op_type == "replace_frame_boxes":
                    s, e = _validate_frame(raw_op)
                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    if not allowed_spans:
                        continue
                    boxes_raw = raw_op.get("boxes")
                    if not isinstance(boxes_raw, list):
                        raise ValidationFailureError("replace_frame_boxes requires a 'boxes' list.")
                    parsed_boxes = [_parse_box_tuple(b) for b in boxes_raw]
                    if parsed_boxes:
                        b_cls = np.array([x[0] for x in parsed_boxes], dtype=np.int32)
                        b_cx = np.array([x[1] for x in parsed_boxes], dtype=np.float32)
                        b_cy = np.array([x[2] for x in parsed_boxes], dtype=np.float32)
                        b_w = np.array([x[3] for x in parsed_boxes], dtype=np.float32)
                        b_h = np.array([x[4] for x in parsed_boxes], dtype=np.float32)
                        b_cf = np.array([x[5] for x in parsed_boxes], dtype=np.float32)
                        tup = (b_cls, b_cx, b_cy, b_w, b_h, b_cf)
                    else:
                        tup = _EMPTY_TUPLE

                    op_src = int(
                        raw_op.get("label_source", raw_op.get("target_label_source", default_write_src))
                    )
                    if role == "ai_agent":
                        op_src = LABEL_SOURCE_AUTO_PRELABEL
                    for as_, ae_ in allowed_spans:
                        for f in range(as_, ae_ + 1):
                            staged_frames[f] = tup
                        _set_box_source(as_, ae_, op_src)
                        work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_YOLO_BOXES)
                        mutated_frame_mask[as_ : ae_ + 1] = True

                elif op_type == "upsert_box":
                    s, e = _validate_frame(raw_op)
                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    if not allowed_spans:
                        continue
                    if not isinstance(raw_op.get("box"), dict):
                        raise ValidationFailureError("upsert_box requires a 'box' object.")
                    cid, cx, cy, bw, bh, conf = _parse_box_tuple(raw_op["box"])
                    match_idx = raw_op.get("match_box_idx")
                    match_iou = float(raw_op.get("match_iou", 0.5))
                    op_src = LABEL_SOURCE_AUTO_PRELABEL if role == "ai_agent" else default_write_src

                    for as_, ae_ in allowed_spans:
                        fc_cls, fc_cx, fc_cy, fc_w, fc_h, fc_cf = _get_current_frame_boxes(as_)
                        target_i: Optional[int] = None
                        if match_idx is not None:
                            if type(match_idx) is not int or not 0 <= match_idx < fc_cls.size:
                                raise ValidationFailureError("Unknown match_box_idx, refresh the frame.")
                            target_i = match_idx
                        elif fc_cls.size > 0:
                            ious = _iou_cxcywh_one_to_many((cx, cy, bw, bh), fc_cx, fc_cy, fc_w, fc_h)
                            # Only an explicit index may change another class.
                            matches = np.flatnonzero((fc_cls == cid) & (ious >= match_iou))
                            if matches.size:
                                target_i = int(matches[np.argmax(ious[matches])])

                        if target_i is not None:
                            fc_cls[target_i] = cid
                            fc_cx[target_i] = cx
                            fc_cy[target_i] = cy
                            fc_w[target_i] = bw
                            fc_h[target_i] = bh
                            fc_cf[target_i] = conf
                            tup = (fc_cls, fc_cx, fc_cy, fc_w, fc_h, fc_cf)
                        else:
                            tup = (
                                np.append(fc_cls, np.int32(cid)),
                                np.append(fc_cx, np.float32(cx)),
                                np.append(fc_cy, np.float32(cy)),
                                np.append(fc_w, np.float32(bw)),
                                np.append(fc_h, np.float32(bh)),
                                np.append(fc_cf, np.float32(conf)),
                            )
                        for f in range(as_, ae_ + 1):
                            staged_frames[f] = tup
                        _set_box_source(as_, ae_, op_src)
                        work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_YOLO_BOXES)
                        mutated_frame_mask[as_ : ae_ + 1] = True

                elif op_type == "mark_empty_negative_range":
                    s, e = _validate_range(raw_op)
                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    if not allowed_spans:
                        continue
                    _flush_staged_csr()
                    op_src = int(
                        raw_op.get("label_source", raw_op.get("target_label_source", default_write_src))
                    )
                    if role == "ai_agent":
                        op_src = LABEL_SOURCE_AUTO_PRELABEL
                    for as_, ae_ in allowed_spans:
                        # Vectorized range clear: zero boxes in [as_..ae_] via direct CSR offset collapse
                        b0 = int(work_offsets[as_])
                        b1 = int(work_offsets[ae_ + 1])
                        removed = b1 - b0
                        if removed > 0:
                            keep = np.ones(work_cls.size, dtype=bool)
                            keep[b0:b1] = False
                            work_cls = work_cls[keep]
                            work_cx = work_cx[keep]
                            work_cy = work_cy[keep]
                            work_w = work_w[keep]
                            work_h = work_h[keep]
                            work_conf = work_conf[keep]
                            work_offsets = work_offsets.copy()
                            work_offsets[as_ + 1 : ae_ + 2] = b0
                            if ae_ + 2 <= T:
                                work_offsets[ae_ + 2 :] -= removed
                        _set_box_source(as_, ae_, op_src)
                        work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_YOLO_BOXES)
                        mutated_frame_mask[as_ : ae_ + 1] = True

                elif op_type == "clear_frames_unlabeled":
                    s, e = _validate_range(raw_op)
                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    if not allowed_spans:
                        continue
                    _flush_staged_csr()
                    for as_, ae_ in allowed_spans:
                        b0 = int(work_offsets[as_])
                        b1 = int(work_offsets[ae_ + 1])
                        removed = b1 - b0
                        if removed > 0:
                            keep = np.ones(work_cls.size, dtype=bool)
                            keep[b0:b1] = False
                            work_cls = work_cls[keep]
                            work_cx = work_cx[keep]
                            work_cy = work_cy[keep]
                            work_w = work_w[keep]
                            work_h = work_h[keep]
                            work_conf = work_conf[keep]
                            work_offsets = work_offsets.copy()
                            work_offsets[as_ + 1 : ae_ + 2] = b0
                            if ae_ + 2 <= T:
                                work_offsets[ae_ + 2 :] -= removed
                        work_source[as_ : ae_ + 1] = LABEL_SOURCE_UNLABELED
                        work_mask[as_ : ae_ + 1] &= np.uint8(~VALID_MASK_YOLO_BOXES & 0xFF)
                        mutated_frame_mask[as_ : ae_ + 1] = True

                elif op_type == "set_frame_source_range":
                    s, e = _validate_range(raw_op)
                    new_src = int(raw_op["label_source"])
                    if new_src not in (0, 1, 2, 3):
                        raise ValidationFailureError(f"Invalid label_source={new_src}")
                    if role == "ai_agent" and new_src in (2, 3):
                        raise ValidationFailureError("AI agent cannot promote frames to HUMAN_VERIFIED or HUMAN_SKIP.")
                    if new_src == LABEL_SOURCE_HUMAN_VERIFIED:
                        # Skip can retain draft boxes. Restoring their status alone must
                        # never turn them into verified labels without another review.
                        requires_check[s:e + 1] |= (
                            (work_source[s:e + 1] != LABEL_SOURCE_HUMAN_VERIFIED)
                            & ((work_mask[s:e + 1] & VALID_MASK_YOLO_BOXES) != 0)
                        )
                    if new_src == LABEL_SOURCE_UNLABELED and np.any(
                        work_source[s:e + 1] == LABEL_SOURCE_AUTO_PRELABEL
                    ):
                        raise ValidationFailureError("Use clear_frames_unlabeled to discard drafts and their boxes.")
                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    for as_, ae_ in allowed_spans:
                        if new_src == LABEL_SOURCE_UNLABELED:
                            work_source[as_ : ae_ + 1] = new_src
                        else:
                            _set_box_source(as_, ae_, new_src)
                        if new_src in (LABEL_SOURCE_AUTO_PRELABEL, LABEL_SOURCE_HUMAN_VERIFIED):
                            work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_YOLO_BOXES)
                        mutated_frame_mask[as_ : ae_ + 1] = True

                elif op_type == "relabel_box_class_range":
                    s, e = _validate_range(raw_op)
                    from_cid = _resolve_cls_in_patch(
                        raw_op, ("from_cls_id", "from_cls"), ("from_cls_name",), required=True
                    )
                    to_cid = _resolve_cls_in_patch(
                        raw_op, ("to_cls_id", "to_cls"), ("to_cls_name", "to_class_name"), required=True
                    )
                    assert from_cid is not None and to_cid is not None
                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    if not allowed_spans:
                        continue
                    _flush_staged_csr()
                    anchors = raw_op.get("track_anchor_boxes")
                    iou_thr = float(raw_op.get("iou_threshold", 0.45))

                    if not anchors:
                        # Pure O(b1 - b0) in-place vectorized NumPy relabel!
                        work_cls = work_cls.copy()
                        for as_, ae_ in allowed_spans:
                            b0 = int(work_offsets[as_])
                            b1 = int(work_offsets[ae_ + 1])
                            if b1 > b0:
                                sub = work_cls[b0:b1]
                                hit = sub == from_cid
                                if np.any(hit):
                                    sub[hit] = to_cid
                                    # Mark only frames in [as_..ae_] that actually had matching boxes
                                    f_ids = np.repeat(
                                        np.arange(as_, ae_ + 1, dtype=np.int32),
                                        work_offsets[as_ + 1 : ae_ + 2] - work_offsets[as_ : ae_ + 1],
                                    )
                                    mutated_frame_mask[f_ids[hit]] = True
                    else:
                        # Interpolate anchor trajectory across [s..e] and relabel matching IoU boxes
                        work_cls = work_cls.copy()
                        anc_sorted = sorted(anchors, key=lambda a: int(a["frame_idx"]))
                        af = np.array([int(a["frame_idx"]) for a in anc_sorted], dtype=np.float32)
                        acx = np.array([float(a["cx"]) for a in anc_sorted], dtype=np.float32)
                        acy = np.array([float(a["cy"]) for a in anc_sorted], dtype=np.float32)
                        aw = np.array([float(a["w"]) for a in anc_sorted], dtype=np.float32)
                        ah = np.array([float(a["h"]) for a in anc_sorted], dtype=np.float32)
                        for as_, ae_ in allowed_spans:
                            for f in range(as_, ae_ + 1):
                                b0 = int(work_offsets[f])
                                b1 = int(work_offsets[f + 1])
                                if b1 <= b0:
                                    continue
                                tcx = float(np.interp(f, af, acx))
                                tcy = float(np.interp(f, af, acy))
                                tw = float(np.interp(f, af, aw))
                                th = float(np.interp(f, af, ah))
                                ious = _iou_cxcywh_one_to_many(
                                    (tcx, tcy, tw, th),
                                    work_cx[b0:b1],
                                    work_cy[b0:b1],
                                    work_w[b0:b1],
                                    work_h[b0:b1],
                                )
                                mask_hit = (work_cls[b0:b1] == from_cid) & (ious >= iou_thr)
                                if np.any(mask_hit):
                                    work_cls[b0:b1][mask_hit] = to_cid
                                    mutated_frame_mask[f] = True

                elif op_type == "interpolate_box_gap":
                    s, e = _validate_range(raw_op)
                    # Interpolation is a script even when initiated from the UI.
                    # Never let it alter protected endpoints or piggyback on a manual edit.
                    if role == "human_ui":
                        protected = np.flatnonzero(
                            (self.label_source[s:e + 1] >= LABEL_SOURCE_HUMAN_VERIFIED)
                            | (work_source[s:e + 1] >= LABEL_SOURCE_HUMAN_VERIFIED)
                        )
                        if protected.size:
                            raise HumanVerifiedProtectedError((protected + s).tolist(), sample_id=self.sample_id)
                    cid = _resolve_cls_in_patch(raw_op, ("cls_id", "cls"), ("cls_name", "class_name"), required=True)
                    assert cid is not None
                    bs = raw_op["box_start"]
                    be = raw_op["box_end"]
                    conf = float(raw_op.get("conf", 0.9))
                    for b_end_obj in (bs, be):
                        for k_name in ("cx", "cy", "w", "h"):
                            v = float(b_end_obj[k_name])
                            if not (0.0 <= v <= 1.0):
                                raise ValidationFailureError(f"interpolate_box_gap {k_name}={v} out of [0, 1]")
                    if not (0.0 <= conf <= 1.0):
                        raise ValidationFailureError(f"interpolate_box_gap conf={conf} out of [0, 1]")

                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    if not allowed_spans:
                        continue
                    denom = max(1, e - s)
                    for as_, ae_ in allowed_spans:
                        _set_box_source(as_, ae_, LABEL_SOURCE_AUTO_PRELABEL)
                        for f in range(as_, ae_ + 1):
                            alpha = (f - s) / denom
                            icx = (1.0 - alpha) * float(bs["cx"]) + alpha * float(be["cx"])
                            icy = (1.0 - alpha) * float(bs["cy"]) + alpha * float(be["cy"])
                            iw = (1.0 - alpha) * float(bs["w"]) + alpha * float(be["w"])
                            ih = (1.0 - alpha) * float(bs["h"]) + alpha * float(be["h"])
                            fc_cls, fc_cx, fc_cy, fc_w, fc_h, fc_cf = _get_current_frame_boxes(f)
                            # Replace existing same-class overlapping box if IoU >= 0.5, else append
                            ious = _iou_cxcywh_one_to_many((icx, icy, iw, ih), fc_cx, fc_cy, fc_w, fc_h)
                            same_cls = np.flatnonzero((fc_cls == cid) & (ious >= 0.5))
                            if same_cls.size > 0:
                                idx0 = int(same_cls[0])
                                fc_cx[idx0] = icx
                                fc_cy[idx0] = icy
                                fc_w[idx0] = iw
                                fc_h[idx0] = ih
                                fc_cf[idx0] = conf
                                staged_frames[f] = (fc_cls, fc_cx, fc_cy, fc_w, fc_h, fc_cf)
                            else:
                                staged_frames[f] = (
                                    np.append(fc_cls, np.int32(cid)),
                                    np.append(fc_cx, np.float32(icx)),
                                    np.append(fc_cy, np.float32(icy)),
                                    np.append(fc_w, np.float32(iw)),
                                    np.append(fc_h, np.float32(ih)),
                                    np.append(fc_cf, np.float32(conf)),
                                )
                            work_mask[f] |= np.uint8(VALID_MASK_YOLO_BOXES)
                            mutated_frame_mask[f] = True

                elif op_type == "delete_boxes_in_range":
                    s, e = _validate_range(raw_op)
                    target_cid = _resolve_cls_in_patch(
                        raw_op, ("cls_id", "cls"), ("cls_name", "class_name"), required=False
                    )
                    max_conf = float(raw_op["max_conf"]) if raw_op.get("max_conf") is not None else None
                    roi = raw_op.get("roi")  # [x1, y1, x2, y2] in [0, 1]
                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    if not allowed_spans:
                        continue
                    _flush_staged_csr()
                    for as_, ae_ in allowed_spans:
                        b0 = int(work_offsets[as_])
                        b1 = int(work_offsets[ae_ + 1])
                        if b1 <= b0:
                            continue
                        drop = np.ones(b1 - b0, dtype=bool)
                        if target_cid is not None:
                            drop &= work_cls[b0:b1] == target_cid
                        if max_conf is not None:
                            drop &= work_conf[b0:b1] <= max_conf
                        if roi is not None and len(roi) == 4:
                            rx1, ry1, rx2, ry2 = (float(roi[0]), float(roi[1]), float(roi[2]), float(roi[3]))
                            drop &= (
                                (work_cx[b0:b1] >= rx1)
                                & (work_cx[b0:b1] <= rx2)
                                & (work_cy[b0:b1] >= ry1)
                                & (work_cy[b0:b1] <= ry2)
                            )
                        if not np.any(drop):
                            continue
                        old_sub_counts = work_offsets[as_ + 1 : ae_ + 2] - work_offsets[as_ : ae_ + 1]
                        sub_frame_ids = np.repeat(np.arange(as_, ae_ + 1, dtype=np.int32), old_sub_counts)
                        dropped_per_frame = np.bincount(
                            sub_frame_ids[drop] - as_, minlength=ae_ - as_ + 1
                        ).astype(np.int32)
                        new_sub_counts = old_sub_counts - dropped_per_frame

                        keep_global = np.ones(work_cls.size, dtype=bool)
                        keep_global[b0:b1] = ~drop
                        work_cls = work_cls[keep_global]
                        work_cx = work_cx[keep_global]
                        work_cy = work_cy[keep_global]
                        work_w = work_w[keep_global]
                        work_h = work_h[keep_global]
                        work_conf = work_conf[keep_global]
                        work_offsets = work_offsets.copy()
                        work_offsets[as_ + 1 : ae_ + 2] = b0 + np.cumsum(new_sub_counts, dtype=np.int32)
                        if ae_ + 2 <= T:
                            work_offsets[ae_ + 2 :] -= int(drop.sum())
                        mutated_frame_mask[as_ + np.flatnonzero(dropped_per_frame > 0)] = True

                elif op_type == "set_hud_fields_range":
                    s, e = _validate_range(raw_op)
                    allowed_spans = _check_or_divert_range(s, e, raw_op)
                    if not allowed_spans:
                        continue

                    def _ensure_pb_col(repeated_field: Any, default_val: Any) -> None:
                        if len(repeated_field) == 0:
                            repeated_field.extend([default_val] * T)

                    for as_, ae_ in allowed_spans:
                        if raw_op.get("cost_tenths") is not None:
                            _ensure_pb_col(work_header.cost_tenths, 0)
                            val = int(raw_op["cost_tenths"])
                            for f in range(as_, ae_ + 1):
                                work_header.cost_tenths[f] = val
                            work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_COST)
                        if raw_op.get("timer_tenths") is not None:
                            _ensure_pb_col(work_header.timer_tenths, 0)
                            val = int(raw_op["timer_tenths"])
                            for f in range(as_, ae_ + 1):
                                work_header.timer_tenths[f] = val
                            work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_TIMER)
                        if raw_op.get("boss_hp_ratio") is not None:
                            _ensure_pb_col(work_header.boss_hp_ratio, 0.0)
                            val_f = float(raw_op["boss_hp_ratio"])
                            for f in range(as_, ae_ + 1):
                                work_header.boss_hp_ratio[f] = val_f
                            work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_BOSS_HP)
                        if raw_op.get("battle_phase") is not None:
                            _ensure_pb_col(work_header.battle_phase, 0)
                            val = int(raw_op["battle_phase"])
                            for f in range(as_, ae_ + 1):
                                work_header.battle_phase[f] = val
                            work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_BATTLE_PHASE)
                        if raw_op.get("skill_slots") is not None:
                            work_mask[as_ : ae_ + 1] |= np.uint8(VALID_MASK_SKILL_SLOTS)
                        op_src = LABEL_SOURCE_AUTO_PRELABEL if role == "ai_agent" else default_write_src
                        unset = work_source[as_ : ae_ + 1] == LABEL_SOURCE_UNLABELED
                        work_source[as_ : ae_ + 1][unset] = op_src
                        mutated_frame_mask[as_ : ae_ + 1] = True

            # Execute one final vectorized CSR splice for all staged per-frame operations!
            _flush_staged_csr()

            mutated_indices = np.flatnonzero(mutated_frame_mask).astype(np.int32)
            mutated_frames = int(mutated_indices.size)
            mutated_entities = int(np.unique(self.ref_frame[mutated_indices]).size) if mutated_frames > 0 else 0
            diff_ranges = _coalesce_frame_ranges(mutated_indices)

            if _accept_review is not None and role != "human_ui":
                raise ValidationFailureError("Only the UI can commit a reviewed proposal.", code="HUMAN_REVIEW_REQUIRED")
            if role == "human_ui" and mutated_frames:
                protected = self.label_source >= LABEL_SOURCE_HUMAN_VERIFIED
                if np.any(protected & generated):
                    raise ValidationFailureError(
                        "Drafts cannot replace verified or skipped labels.", code="HUMAN_VERIFIED_PROTECTED"
                    )
                verified = mutated_frame_mask & (work_source == LABEL_SOURCE_HUMAN_VERIFIED)
                if np.any(verified & generated):
                    raise ValidationFailureError(
                        "Save new drafts separately before reviewing them.", code="FRAME_VERIFICATION_REQUIRED"
                    )
                if np.any(verified):
                    self._require_reviewed_frames(verified, requires_check, checked_frames, expected_labels_sha256)

            if preview_only:
                return PatchResult(
                    applied=False,
                    prev_sha256=prev_sha,
                    labels_sha256=prev_sha,
                    mutated_frames=mutated_frames,
                    mutated_entities=mutated_entities,
                    diverted_proposal_ids=[iss["id"] for iss in diverted_issues],
                    diff_ranges=diff_ranges,
                    elapsed_ms=(time.perf_counter() - t0) * 1000.0,
                )

            new_sha = prev_sha
            if mutated_frames > 0 or prev_sha == "":
                now_iso = utc_now_iso()
                raw_out = serialize_battle_label_table_fast(
                    header_pb=work_header,
                    sample_id=self.sample_id,
                    frame_count=T,
                    updated_at=now_iso,
                    yolo_class_names=work_classes,
                    label_source=work_source,
                    valid_mask=work_mask,
                    yolo_box_offset=work_offsets,
                    yolo_cls=work_cls,
                    yolo_cx=work_cx,
                    yolo_cy=work_cy,
                    yolo_w=work_w,
                    yolo_h=work_h,
                    yolo_conf=work_conf,
                )
                # Final pre-rename CAS check on disk to close any external race window
                disk_sha_now = sha256_file(self.labels_path)
                if expected_labels_sha256 is not None and disk_sha_now != expected_labels_sha256:
                    raise RevisionConflictError(
                        f"Concurrent write detected on {self.labels_path.name} before commit.",
                        details={"expected_labels_sha256": expected_labels_sha256, "actual_labels_sha256": disk_sha_now},
                    )
                if _accept_review is None:
                    atomic_write_bytes(self.labels_path, raw_out)
                else:
                    self._commit_acceptance(raw_out, *_accept_review)
                new_sha = sha256_bytes(raw_out)
                self._labels_mtime_ns = self.labels_path.stat().st_mtime_ns
                self.labels_sha256 = new_sha
                self._header_pb = work_header
                self._header_pb.updated_at = now_iso
                self.yolo_class_names = work_classes
                self.label_source = work_source
                self.valid_mask = work_mask
                self.yolo_box_offset = work_offsets
                self.yolo_cls = work_cls
                self.yolo_cx = work_cx
                self.yolo_cy = work_cy
                self.yolo_w = work_w
                self.yolo_h = work_h
                self.yolo_conf = work_conf

            diverted_ids: List[str] = []
            if diverted_issues:
                doc, _rsha = load_review_sidecar(
                    self.sample_dir,
                    sample_id=self.sample_id,
                    frame_count=T,
                    current_label_sha256=new_sha,
                    slice_digest_fn=self.compute_slice_box_digest,
                )
                doc["issues"].extend(diverted_issues)
                save_review_sidecar_cas(
                    self.sample_dir,
                    doc,
                    current_label_sha256=new_sha,
                )
                diverted_ids = [iss["id"] for iss in diverted_issues]

            return PatchResult(
                applied=True,
                prev_sha256=prev_sha,
                labels_sha256=new_sha,
                mutated_frames=mutated_frames,
                mutated_entities=mutated_entities,
                diverted_proposal_ids=diverted_ids,
                diff_ranges=diff_ranges,
                elapsed_ms=(time.perf_counter() - t0) * 1000.0,
            )

    # ------------------------------------------------------------------
    # Sidecar ai_review.json operations (list / upsert / resolve / clear_stale)
    # ------------------------------------------------------------------

    def _require_reviewed_frames(
        self, verified: np.ndarray, requires_check: np.ndarray,
        checked_frames: Optional[Sequence[int]], expected_sha: Optional[str],
    ) -> None:
        """An ordinary UI save cannot promote drafts or replay pending AI patches."""
        needs_check = verified & requires_check
        if self.review_path.is_file():
            for issue in self.get_review_report()["report"]["issues"]:
                if issue["status"] == "open" and not issue.get("stale") and issue.get("proposed_patch"):
                    start, stop = int(issue["start_frame"]), int(issue["end_frame"]) + 1
                    needs_check[start:stop] |= verified[start:stop]
        if not np.any(needs_check):
            return
        if (expected_sha != self.labels_sha256 or not isinstance(checked_frames, (list, tuple))
                or any(type(f) is not int or not 0 <= f < self.frame_count for f in checked_frames)
                or not set(np.flatnonzero(needs_check)).issubset(checked_frames)):
            raise ValidationFailureError(
                "Explicitly review the current draft on each affected frame before promotion.",
                code="FRAME_VERIFICATION_REQUIRED",
            )

    def _commit_acceptance(self, labels: bytes, doc: Dict[str, Any], review_sha: str) -> None:
        """Publish both revisions under the sample lock, with restart recovery."""
        old = self.labels_path.read_bytes() if self.labels_path.is_file() else None
        if (sha256_bytes(old) if old is not None else "") != self.labels_sha256 or sha256_file(self.review_path) != review_sha:
            raise RevisionConflictError("The sample changed while committing a proposal.")
        new_sha = sha256_bytes(labels)
        atomic_write_json(self._commit_marker, {
            "previous": self.labels_sha256, "next": new_sha, "review_sha256": review_sha, "report": doc,
        })
        try:
            atomic_write_bytes(self.labels_path, labels)
            save_review_sidecar_cas(
                self.sample_dir, doc, expected_review_sha256=review_sha,
                expected_labels_sha256=new_sha, current_label_sha256=new_sha,
            )
        except BaseException:
            # Keep the marker if rollback itself fails. Never replace a third party's newer labels.
            if sha256_file(self.labels_path) == new_sha:
                if old is None:
                    self.labels_path.unlink(missing_ok=True)
                else:
                    atomic_write_bytes(self.labels_path, old)
            self._commit_marker.unlink(missing_ok=True)
            raise
        self._commit_marker.unlink(missing_ok=True)

    def _recover_acceptance(self) -> None:
        """Finish a publication interrupted after replacing labels but before replacing review."""
        if not self._commit_marker.is_file():
            return
        pending = json.loads(self._commit_marker.read_text(encoding="utf-8"))
        current = sha256_file(self.labels_path)
        if current == pending["next"] and sha256_file(self.review_path) == pending["review_sha256"]:
            save_review_sidecar_cas(
                self.sample_dir, pending["report"], expected_review_sha256=pending["review_sha256"],
                expected_labels_sha256=current, current_label_sha256=current,
            )
        elif current not in (pending["previous"], pending["next"]):
            raise RevisionConflictError("Interrupted proposal commit conflicts with newer labels.")
        self._commit_marker.unlink(missing_ok=True)

    def _checked_proposal_patch(self, issue: Dict[str, Any], issues: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
        """Validate the exact one-frame replacement shown in the human review panel."""
        patch = issue.get("proposed_patch")
        f = issue.get("anchor_frame")
        if (type(f) is not int or not 0 <= f < self.frame_count
                or issue.get("start_frame") != f or issue.get("end_frame") != f
                or not isinstance(patch, dict) or patch.get("op") != "replace_frame_boxes"
                or patch.get("frame_idx") != f or not isinstance(patch.get("boxes"), list)
                or (patch.get("expand_duplicate_run", True) and self._run_start[f] != self._run_end[f])):
            raise ValidationFailureError(
                "Review one full-frame proposal at a time, without duplicate expansion.",
                code="SINGLE_FRAME_PROPOSAL_REQUIRED",
            )
        if (issue.get("status") != "open" or issue.get("stale")
                or issue.get("anchor_frame_box_digest") != self.compute_slice_box_digest(f, f)
                or issue.get("base_label_source", int(self.label_source[f])) != int(self.label_source[f])):
            raise RevisionConflictError("Proposal is closed or no longer matches the current frame.")
        if self.label_source[f] == LABEL_SOURCE_HUMAN_SKIP:
            raise HumanVerifiedProtectedError([f], sample_id=self.sample_id)
        if any(x is not issue and x.get("status") == "open" and not x.get("stale")
               and x.get("proposed_patch") and x.get("start_frame", -1) <= f <= x.get("end_frame", -1)
               for x in issues):
            raise RevisionConflictError("Resolve overlapping proposals on this frame before accepting.")
        # A reviewed class ID cannot silently become a different class or register a new one.
        for box in patch["boxes"]:
            if not isinstance(box, dict) or not all(k in box for k in ("cx", "cy", "w", "h")):
                raise ValidationFailureError("Proposal contains an incomplete box.")
            cid = resolve_class_ref(box, id_keys=("cls_id", "cls"), name_keys=("cls_name", "class_name"),
                                    class_names=self.yolo_class_names)
            if (cid is None or cid >= len(self.yolo_class_names)
                    or any(box.get(k) not in (None, cid) for k in ("cls", "cls_id"))
                    or any(box.get(k) not in (None, self.yolo_class_names[cid]) for k in ("cls_name", "class_name"))):
                raise ValidationFailureError("Proposal class references are inconsistent.")
            for center, size in (("cx", "w"), ("cy", "h")):
                c, span = float(box[center]), float(box[size])
                if not (span > 0 and c - span / 2 >= -1e-6 and c + span / 2 <= 1.000001):
                    raise ValidationFailureError("Proposal box extends outside the image or has no area.")
        return {"op": "replace_frame_boxes", "frame_idx": f, "boxes": patch["boxes"], "expand_duplicate_run": False}

    def get_review_report(self) -> Dict[str, Any]:
        with self.locked_snapshot(exclusive=False):
            doc, r_sha = load_review_sidecar(
                self.sample_dir,
                sample_id=self.sample_id,
                frame_count=self.frame_count,
                current_label_sha256=self.labels_sha256,
                slice_digest_fn=self.compute_slice_box_digest,
            )
            for issue in doc["issues"]:
                if issue.get("status") == "open" and "base_label_source" in issue:
                    frame = issue.get("anchor_frame", -1)
                    if not 0 <= frame < self.frame_count or issue["base_label_source"] != int(self.label_source[frame]):
                        issue["stale"] = True
            return {
                "sample_id": self.sample_id,
                "review_sha256": r_sha,
                "labels_sha256": self.labels_sha256,
                "report": doc,
            }

    def manage_review(
        self,
        *,
        op: str,
        issues: Optional[Sequence[Dict[str, Any]]] = None,
        issue_id: Optional[str] = None,
        issue_ids: Optional[Sequence[str]] = None,
        action: Optional[str] = None,
        resolution_note: str = "",
        reviewer: Optional[str] = None,
        decision: Optional[str] = None,
        expected_review_sha256: Optional[str] = None,
        expected_labels_sha256: Optional[str] = None,
        actor: Any = "ai_agent",
        auto_register_class_fn: Optional[Callable[[str], int]] = None,
        body_checked: bool = False,
        hp_checked: bool = False,
        verification_token: Optional[str] = None,
    ) -> Dict[str, Any]:
        role, _ = normalize_actor_role(actor)
        if op == "list":
            return self.get_review_report()
        if role != "human_ui" and op != "upsert_issues":
            raise AnnotatorError("HUMAN_REVIEW_REQUIRED", "Only the human UI can resolve issues.", status_code=403)
        with self.locked_snapshot():
            current = self.get_review_report()
            doc, r_sha = current["report"], current["review_sha256"]
            if expected_review_sha256 is not None and expected_review_sha256 != r_sha:
                raise RevisionConflictError("ai_review.json changed since the last review.")
            if expected_labels_sha256 is not None and expected_labels_sha256 != self.labels_sha256:
                raise RevisionConflictError("labels.pb changed since the last review.")

            if op == "upsert_issues":
                if decision not in (None, "pending") or not isinstance(issues, (tuple, list)):
                    raise ValidationFailureError("Only pending issues can be submitted.", code="HUMAN_REVIEW_REQUIRED")
                ordered = list(doc["issues"])
                by_id = {x["id"]: i for i, x in enumerate(ordered)}
                for raw_iss in issues:
                    if not isinstance(raw_iss, dict) or raw_iss.get("status", "open") != "open":
                        raise ValidationFailureError("New issues must be open.", code="HUMAN_REVIEW_REQUIRED")
                    s = int(raw_iss.get("start_frame", raw_iss.get("anchor_frame", 0)))
                    e = int(raw_iss.get("end_frame", s))
                    anchor = int(raw_iss.get("anchor_frame", s))
                    if not 0 <= s <= anchor <= e < self.frame_count:
                        raise ValidationFailureError("Invalid issue frame or range.")
                    digest = self.compute_slice_box_digest(s, e)
                    if raw_iss.get("anchor_frame_box_digest") and raw_iss["anchor_frame_box_digest"] != digest:
                        raise RevisionConflictError("Provided issue digest is stale.")
                    if raw_iss.get("id") is not None and not isinstance(raw_iss["id"], str):
                        raise ValidationFailureError("Issue id must be a string.")
                    norm = make_review_issue(
                        issue_id=raw_iss.get("id"),
                        rule_id=str(raw_iss.get("rule_id") or "QA_CUSTOM"),
                        severity=str(raw_iss.get("severity") or "warning"),
                        status=str(raw_iss.get("status") or "open"),
                        target_label_source=int(raw_iss.get("target_label_source", LABEL_SOURCE_HUMAN_VERIFIED)),
                        start_frame=s,
                        end_frame=e,
                        anchor_frame=anchor,
                        anchor_frame_box_digest=digest,
                        evidence_view=str(raw_iss.get("evidence_view") or ""),
                        message=str(raw_iss.get("message") or ""),
                        proposed_patch=raw_iss.get("proposed_patch"),
                        proposed_boxes=raw_iss.get("proposed_boxes"),
                        track_id=raw_iss.get("track_id"),
                    )
                    norm["base_label_source"] = int(self.label_source[anchor])
                    if norm["id"] in by_id:
                        idx = by_id[norm["id"]]
                        old_issue = ordered[idx]
                        if (old_issue.get("status") != "open" or old_issue.get("stale")
                                or old_issue.get("rule_id") != norm["rule_id"]
                                or (old_issue["start_frame"], old_issue["end_frame"]) != (s, e)):
                            raise RevisionConflictError("Cannot overwrite a closed, stale or unrelated issue.")
                        ordered[idx] = norm
                    else:
                        by_id[norm["id"]] = len(ordered)
                        ordered.append(norm)
                doc["issues"] = ordered
                if reviewer:
                    doc["reviewer"] = reviewer
                doc["decision"] = "pending"
                saved_doc, new_r_sha = save_review_sidecar_cas(
                    self.sample_dir,
                    doc,
                    expected_review_sha256=expected_review_sha256,
                    expected_labels_sha256=expected_labels_sha256,
                    current_label_sha256=self.labels_sha256,
                )
                return {
                    "sample_id": self.sample_id,
                    "review_sha256": new_r_sha,
                    "labels_sha256": self.labels_sha256,
                    "report": saved_doc,
                }

            if op in ("verify_proposal", "resolve", "resolve_issue", "resolve_batch"):
                target_ids: List[str] = []
                if issue_ids:
                    target_ids.extend(str(x) for x in issue_ids if str(x).strip())
                if issue_id and str(issue_id) not in target_ids:
                    target_ids.append(str(issue_id))
                if not target_ids:
                    raise ValidationFailureError("resolve requires issue_id or issue_ids[].")

                by_id_map = {str(x.get("id")): x for x in doc["issues"] if isinstance(x, dict) and x.get("id")}
                missing = [tid for tid in target_ids if tid not in by_id_map]
                if missing:
                    raise AnnotatorError("ISSUE_NOT_FOUND", f"Issue {missing[0]!r} not found", status_code=404)
                targets = [by_id_map[tid] for tid in target_ids]

                act = (action or "dismiss").strip().lower()
                if op == "verify_proposal" or act == "accept":
                    if self.writer_lease != "ui":
                        raise LeaseConflictError("MCP_LEASE_ACTIVE", "Return the writer lease to the UI before review.")
                    if op not in ("verify_proposal", "resolve") or not issue_id or issue_ids:
                        raise ValidationFailureError(
                            "Review one proposal at a time.", code="SINGLE_FRAME_PROPOSAL_REQUIRED"
                        )
                    if expected_labels_sha256 is None or expected_review_sha256 is None:
                        raise RevisionConflictError("Both review and label revisions are required.")
                    target = targets[0]
                    patch = self._checked_proposal_patch(target, doc["issues"])
                    frame = patch["frame_idx"]
                    binding = (issue_id, self.labels_sha256, r_sha, tuple(self.yolo_class_names))
                    if op == "verify_proposal":
                        if body_checked is not True or hp_checked is not True:
                            raise ValidationFailureError(
                                "Review both students and HP bars.", code="FRAME_VERIFICATION_REQUIRED"
                            )
                        if int(self.ref_frame[frame]) < 0 or self.read_frame_bgr(frame) is None:
                            raise AnnotatorError("FRAME_NOT_AVAILABLE", "Missing review image.", status_code=404)
                        token = secrets.token_urlsafe(32)
                        self._verified_proposal = (token, *binding)
                        return {**current, "verification_token": token}
                    if not verification_token or self._verified_proposal != (verification_token, *binding):
                        raise ValidationFailureError(
                            "Verify the current proposal before accepting.", code="FRAME_VERIFICATION_REQUIRED"
                        )
                    self._verified_proposal = None
                    target["status"] = "accepted"
                    target["resolution_note"] = resolution_note
                    target["verification"] = {
                        "actor": "human_ui", "body_checked": True, "hp_checked": True,
                        "labels_sha256": self.labels_sha256, "review_sha256": r_sha, "verified_at": utc_now_iso(),
                    }
                    result = self.apply_operations(
                        [patch], expected_labels_sha256=self.labels_sha256, actor="human_ui",
                        checked_frames=[frame], _accept_review=(doc, r_sha),
                    )
                    return {**self.get_review_report(), "patch_result": result.to_dict()}

                status_by_action = {
                    "dismiss": "dismissed", "dismissed": "dismissed",
                    "fix": "fixed", "fixed": "fixed", "verify": "verified", "verified": "verified",
                }
                if act not in status_by_action:
                    raise ValidationFailureError(f"Unsupported resolve action={action!r}")
                for target in targets:
                    if target["status"] != "open":
                        raise RevisionConflictError("Issue has already been resolved.")
                    target["status"] = status_by_action[act]
                    if resolution_note:
                        target["resolution_note"] = resolution_note
                saved_doc, new_r_sha = save_review_sidecar_cas(
                    self.sample_dir,
                    doc,
                    expected_review_sha256=r_sha,
                    expected_labels_sha256=expected_labels_sha256,
                    current_label_sha256=self.labels_sha256,
                )
                return {
                    "sample_id": self.sample_id,
                    "review_sha256": new_r_sha,
                    "labels_sha256": self.labels_sha256,
                    "report": saved_doc,
                }

            if op == "clear_stale":
                doc["issues"] = [x for x in doc["issues"] if not x.get("stale")]
                saved_doc, new_r_sha = save_review_sidecar_cas(
                    self.sample_dir,
                    doc,
                    expected_review_sha256=expected_review_sha256,
                    expected_labels_sha256=expected_labels_sha256,
                    current_label_sha256=self.labels_sha256,
                )
                return {
                    "sample_id": self.sample_id,
                    "review_sha256": new_r_sha,
                    "labels_sha256": self.labels_sha256,
                    "report": saved_doc,
                }

            raise ValidationFailureError(f"Unsupported review op={op!r}")


# =====================================================================
# BattleDatasetWorkspace: Multi-Sample Cache, Disk Stats & Class Registry
# =====================================================================


class BattleDatasetWorkspace:
    """Thread-safe workspace manager around <battle_root>."""

    def __init__(self, battle_root: Path | str) -> None:
        self._lock = threading.RLock()
        self.battle_root = Path(battle_root).expanduser().resolve()
        self._stores: Dict[str, ColumnarSampleStore] = {}

    def set_battle_root(self, new_root: Path | str) -> None:
        with self._lock:
            resolved = Path(new_root).expanduser().resolve()
            if resolved == self.battle_root:
                return
            for st in self._stores.values():
                st.close()
            self._stores.clear()
            self.battle_root = resolved

    @property
    def samples_root(self) -> Path:
        return self.battle_root / "samples"

    @property
    def classes_yaml_path(self) -> Path:
        return self.battle_root / "yolo_classes.yaml"

    def get_yolo_classes(self) -> Tuple[List[str], str]:
        return load_yolo_classes_yaml(self.classes_yaml_path)

    def _get_schaledb_alias_resolver(self) -> Optional[Callable[[str], Optional[str]]]:
        try:
            from .assist.schaledb import SchaleDbCatalog

            cat = SchaleDbCatalog(battle_root=self.battle_root)
            if cat.is_loaded:
                return cat.canonicalize_name
        except Exception:
            pass
        return None

    def _get_known_schaledb_names(self) -> Optional[set[str]]:
        try:
            from .assist.schaledb import SchaleDbCatalog

            cat = SchaleDbCatalog(battle_root=self.battle_root)
            if cat.is_loaded:
                return set(cat.by_en_name.keys())
        except Exception:
            pass
        return None

    def _merge_missing_classes_from_sample(self, sample_local_names: Sequence[str]) -> List[str]:
        with self._lock:
            res = merge_yolo_classes_atomic(
                self.classes_yaml_path,
                sample_local_names,
                alias_resolver=self._get_schaledb_alias_resolver(),
            )
            merged: List[str] = list(res["classes"])
            if res["changed"]:
                for existing_store in self._stores.values():
                    existing_store.sync_global_classes(merged)
            return merged

    def get_sample_store(self, sample_id: str, *, canonicalize_in_place: bool = False) -> ColumnarSampleStore:
        with self._lock:
            classes, _ = self.get_yolo_classes()
            if sample_id in self._stores:
                st = self._stores[sample_id]
                st.sync_global_classes(classes)
                st.reload_if_changed_on_disk(global_yolo_classes=classes)
                return st
            sdir = self.samples_root / sample_id
            if not sdir.is_dir():
                raise AnnotatorError("SAMPLE_NOT_FOUND", f"Sample directory not found: {sdir}", status_code=404)
            manifest_row = self._read_manifest_map().get(sample_id)
            st = ColumnarSampleStore(
                sdir,
                global_yolo_classes=classes,
                metadata_override=manifest_row,
                canonicalize_in_place=canonicalize_in_place,
                merge_global_classes_fn=self._merge_missing_classes_from_sample,
                alias_resolver=self._get_schaledb_alias_resolver(),
            )
            self._stores[sample_id] = st
            return st

    def export_yolo(
        self,
        output_dir: Path | str,
        *,
        min_boxes: int = 50,
        min_frames: int = 0,
        val_ratio: float = 0.15,
        stride: int = 1,
        only_verified: bool = True,
        keep_empty_classes: bool = False,
        excluded_box_policy: str = "drop_frame",
        sample_ids: Optional[Sequence[str]] = None,
    ) -> Dict[str, Any]:
        """Export compact 0..K-1 Ultralytics YOLO training dataset following BAAS YOLO Dataset Rules."""
        from export_yolo_split import export_yolo_dataset

        out_path = Path(output_dir).expanduser().resolve()
        try:
            res = export_yolo_dataset(
                self.battle_root,
                out_path,
                min_boxes=int(min_boxes),
                min_frames=int(min_frames),
                val_ratio=float(val_ratio),
                stride=int(stride),
                only_verified=bool(only_verified),
                keep_empty_classes=bool(keep_empty_classes),
                excluded_box_policy=str(excluded_box_policy or "drop_frame"),
                sample_ids=sample_ids,
            )
        except ValueError as exc:
            raise ValidationFailureError(str(exc), code="EXPORT_VALIDATION_ERROR") from exc
        return {"ok": True, **res}

    def invalidate_sample(self, sample_id: str) -> None:
        with self._lock:
            st = self._stores.pop(sample_id, None)
            if st is not None:
                st.close()

    def close_all(self) -> None:
        with self._lock:
            for st in self._stores.values():
                st.close()
            self._stores.clear()

    def _read_manifest_map(self) -> Dict[str, Dict[str, Any]]:
        mp = self.battle_root / "manifest.parquet"
        if not mp.is_file():
            return {}
        try:
            rows = pq.read_table(mp).to_pylist()
            return {str(r["sample_id"]): r for r in rows if r.get("sample_id")}
        except Exception:
            return {}

    def get_all_formation_students(self, *, sample_id: Optional[str] = None) -> set[str]:
        students: set[str] = set()
        for sid, row in self._read_manifest_map().items():
            if sample_id is not None and sid != sample_id:
                continue
            for name in parse_formation_field(row.get("formation")):
                students.add(name)
            for name in parse_formation_field(row.get("enemy_formation")):
                students.add(name)
        if self.samples_root.is_dir():
            md_iter = (
                [self.samples_root / sample_id / "metadata.yaml"]
                if sample_id is not None
                else list(self.samples_root.glob("*/metadata.yaml"))
            )
            for md in md_iter:
                if not md.is_file():
                    continue
                cd = read_sample_metadata_custom_data(md.parent)
                for name in parse_formation_field(cd.get("baas.formation")):
                    students.add(name)
                for name in parse_formation_field(cd.get("baas.enemy_formation")):
                    students.add(name)
        for sid, st in self._stores.items():
            if sample_id is not None and sid != sample_id:
                continue
            students.update(st.formation)
            students.update(st.enemy_formation)
        return students

    def has_unlisted_enemy_student_samples(self, *, sample_id: Optional[str] = None) -> bool:
        """Return True if any scoped sample has has_enemy_students=True without explicit enemy_formation."""
        checked_sids: set[str] = set()
        for sid, st in self._stores.items():
            if sample_id is not None and sid != sample_id:
                continue
            checked_sids.add(sid)
            if st.has_enemy_students and not st.enemy_formation:
                return True
        if self.samples_root.is_dir():
            md_iter = (
                [self.samples_root / sample_id / "metadata.yaml"]
                if sample_id is not None
                else list(self.samples_root.glob("*/metadata.yaml"))
            )
            for md in md_iter:
                if not md.is_file():
                    continue
                sid = md.parent.name
                if sid in checked_sids:
                    continue
                checked_sids.add(sid)
                cd = read_sample_metadata_custom_data(md.parent)
                enemy_f = parse_formation_field(cd.get("baas.enemy_formation"))
                has_enemy = detect_has_enemy_students(
                    battle_type=str(cd.get("baas.battle_type") or ""),
                    scene_tags=parse_formation_field(cd.get("baas.scene_tags")),
                    enemy_formation=enemy_f,
                )
                if has_enemy and not enemy_f:
                    return True
        for sid, row in self._read_manifest_map().items():
            if sample_id is not None and sid != sample_id:
                continue
            if sid in checked_sids:
                continue
            enemy_f = parse_formation_field(row.get("enemy_formation"))
            has_enemy = (
                bool(row["has_enemy_students"])
                if row.get("has_enemy_students") is not None
                else detect_has_enemy_students(
                    battle_type=row.get("battle_type"),
                    scene_tags=row.get("scene_tags"),
                    enemy_formation=enemy_f,
                )
            )
            if has_enemy and not enemy_f:
                return True
        return False

    def register_class(
        self,
        class_name: str,
        *,
        actor: Any = "human_ui",
        expected_classes_sha256: Optional[str] = None,
        known_schaledb_names: Optional[set[str]] = None,
        sample_id: Optional[str] = None,
        allow_any_known_student: Optional[bool] = None,
    ) -> Dict[str, Any]:
        with self._lock:
            role, _ = normalize_actor_role(actor)
            allowed = self.get_all_formation_students() if role == "ai_agent" else None
            if sample_id is not None and role == "ai_agent" and allowed is not None:
                allowed = allowed | self.get_all_formation_students(sample_id=sample_id)
            allow_unlisted = False
            eff_known = known_schaledb_names
            if role == "ai_agent":
                allow_unlisted = (
                    bool(allow_any_known_student)
                    if allow_any_known_student is not None
                    else self.has_unlisted_enemy_student_samples(sample_id=sample_id)
                )
                if allow_unlisted and eff_known is None:
                    eff_known = self._get_known_schaledb_names()
            res = append_yolo_class_atomic(
                self.classes_yaml_path,
                class_name,
                actor_role=role,
                expected_classes_sha256=expected_classes_sha256,
                allowed_formation_students=allowed,
                known_schaledb_names=eff_known,
                allow_any_known_student=allow_unlisted,
            )
            classes, _ = self.get_yolo_classes()
            for st in self._stores.values():
                st.sync_global_classes(classes)
            return res

    def compute_disk_usage(self, synced_label_shas: Optional[Dict[str, str]] = None) -> Dict[str, Any]:
        import shutil

        cache_bytes = 0
        evictable_bytes = 0
        evictable_count = 0
        if self.samples_root.is_dir():
            for sdir in self.samples_root.iterdir():
                if not sdir.is_dir():
                    continue
                sid = sdir.name
                mcaps = list(sdir.glob("*.mcap"))
                if not mcaps:
                    continue
                sz = sum(m.stat().st_size for m in mcaps)
                cache_bytes += sz
                local_lsha = sha256_file(sdir / "labels.pb")
                if synced_label_shas is None or synced_label_shas.get(sid, local_lsha) == local_lsha:
                    evictable_bytes += sz
                    evictable_count += 1
        try:
            usage = shutil.disk_usage(self.battle_root if self.battle_root.exists() else self.battle_root.parent)
            free_bytes = int(usage.free)
        except OSError:
            free_bytes = 0
        return {
            "cache_bytes": cache_bytes,
            "free_bytes": free_bytes,
            "evictable_bytes": evictable_bytes,
            "evictable_count": evictable_count,
        }

    def evict_local_mcaps(
        self,
        sample_ids: Optional[Sequence[str]] = None,
        *,
        require_clean_or_synced: bool = True,
        remote_label_shas: Optional[Dict[str, str]] = None,
    ) -> Dict[str, Any]:
        """Delete local *_0.mcap files to free disk while preserving metadata.yaml + labels.pb."""
        with self._lock:
            targets: List[Path] = []
            if sample_ids:
                for sid in sample_ids:
                    p = self.samples_root / sid
                    if p.is_dir():
                        targets.append(p)
            elif self.samples_root.is_dir():
                targets = sorted(p for p in self.samples_root.iterdir() if p.is_dir())

            manifest_map = self._read_manifest_map()
            evicted: List[str] = []
            skipped_unsynced: List[str] = []
            freed_bytes = 0

            for sdir in targets:
                sid = sdir.name
                mcaps = list(sdir.glob("*.mcap"))
                if not mcaps:
                    continue
                local_lsha = sha256_file(sdir / "labels.pb")
                if require_clean_or_synced and local_lsha:
                    ref_sha = (
                        remote_label_shas.get(sid)
                        if remote_label_shas is not None
                        else (manifest_map.get(sid) or {}).get("label_sha256")
                    )
                    if ref_sha is not None and ref_sha != local_lsha:
                        skipped_unsynced.append(sid)
                        continue

                # Close mmap handle on Windows before unlinking .mcap!
                self.invalidate_sample(sid)
                for mf in mcaps:
                    sz = mf.stat().st_size
                    mf.unlink()
                    freed_bytes += sz
                evicted.append(sid)

            return {
                "evicted_samples": evicted,
                "evicted_count": len(evicted),
                "freed_bytes": freed_bytes,
                "skipped_unsynced": skipped_unsynced,
            }

    def get_overview(self, *, limit: int = 50, offset: int = 0) -> Dict[str, Any]:
        """Build local dataset overview for both Tauri /api/v1/overview and MCP get_dataset_overview."""
        classes, classes_sha = self.get_yolo_classes()
        registered_set = set(classes)

        manifest_rows = list(self._read_manifest_map().values())
        class_stats: List[Dict[str, Any]] = []
        cs_path = self.battle_root / "tables" / "class_stats.parquet"
        if cs_path.is_file():
            try:
                class_stats = pq.read_table(cs_path).to_pylist()
            except Exception:
                class_stats = []

        mode_stats: List[Dict[str, Any]] = []
        ms_path = self.battle_root / "tables" / "mode_stats.parquet"
        if ms_path.is_file():
            try:
                mode_stats = pq.read_table(ms_path).to_pylist()
            except Exception:
                mode_stats = []

        tasks_map: Dict[str, Any] = {}
        tasks_path = self.battle_root / "annotation_tasks.json"
        if tasks_path.is_file():
            try:
                import json

                tasks_map = (json.loads(tasks_path.read_text(encoding="utf-8")) or {}).get("tasks") or {}
            except Exception:
                tasks_map = {}

        # Fallback directory scan if manifest.parquet hasn't been synced yet
        if not manifest_rows and self.samples_root.is_dir():
            for sdir in sorted(p for p in self.samples_root.iterdir() if p.is_dir()):
                if (sdir / "metadata.yaml").is_file() or list(sdir.glob("*.mcap")):
                    st = self.get_sample_store(sdir.name)
                    info = st.inspect_sample_compact()
                    manifest_rows.append(
                        {
                            "sample_id": st.sample_id,
                            "battle_type": st.metadata["battle_type"],
                            "boss": st.metadata["boss"],
                            "server": st.metadata["server"],
                            "slot_count": st.metadata["slot_count"],
                            "frame_count": st.frame_count,
                            "unique_png_count": st.unique_png_count,
                            "mcap_size_mb": 0.0,
                            "formation": st.metadata["formation"],
                            "enemy_formation": st.enemy_formation,
                            "has_enemy_students": st.has_enemy_students,
                            "scene_tags": st.scene_tags,
                            "workflow_state": (tasks_map.get(st.sample_id) or {}).get("workflow_state", "raw"),
                            "split": (tasks_map.get(st.sample_id) or {}).get("split", "unassigned"),
                            "yolo_verified_frames": info["stats"]["verified_frames"],
                            "yolo_prelabeled_frames": info["stats"]["prelabeled_frames"],
                            "yolo_box_count": info["stats"]["total_boxes"],
                            "label_sha256": st.labels_sha256,
                        }
                    )

        samples_out: List[Dict[str, Any]] = []
        for row in manifest_rows:
            sid = str(row["sample_id"])
            sdir = self.samples_root / sid
            has_mcap = sdir.is_dir() and bool(list(sdir.glob("*.mcap")))
            has_open_issues = False
            open_issue_count = 0
            rev_file = sdir / "ai_review.json"
            if rev_file.is_file():
                try:
                    import json

                    rdoc = json.loads(rev_file.read_text(encoding="utf-8"))
                    open_issue_count = sum(1 for x in (rdoc.get("issues") or []) if x.get("status") == "open")
                    has_open_issues = open_issue_count > 0
                except Exception:
                    pass

            # Overlay live in-memory store counters if sample is open
            live = self._stores.get(sid)
            if live is not None:
                counts = live.yolo_box_offset[1:] - live.yolo_box_offset[:-1]
                vf = int(((live.label_source == 2) & ((live.valid_mask & 0x10) != 0)).sum())
                pf = int(((live.label_source == 1) & ((live.valid_mask & 0x10) != 0)).sum())
                bx = int(counts.sum())
                lsha = live.labels_sha256
                wl = live.writer_lease
            else:
                vf = int(row.get("yolo_verified_frames", 0))
                pf = int(row.get("yolo_prelabeled_frames", 0))
                bx = int(row.get("yolo_box_count", 0))
                lsha = sha256_file(sdir / "labels.pb") if (sdir / "labels.pb").is_file() else str(row.get("label_sha256", ""))
                wl = "ui"

            formation = parse_formation_field(row.get("formation"))
            if live is not None:
                enemy_formation = live.enemy_formation
                has_enemy_students = live.has_enemy_students
            else:
                if "enemy_formation" in row and row.get("enemy_formation") is not None:
                    enemy_formation = parse_formation_field(row.get("enemy_formation"))
                else:
                    cd_row = read_sample_metadata_custom_data(sdir)
                    enemy_formation = parse_formation_field(cd_row.get("baas.enemy_formation"))
                has_enemy_students = (
                    bool(row["has_enemy_students"])
                    if row.get("has_enemy_students") is not None
                    else detect_has_enemy_students(
                        battle_type=row.get("battle_type"),
                        scene_tags=row.get("scene_tags"),
                        enemy_formation=enemy_formation,
                    )
                )
            unreg = [name for name in formation if name not in registered_set]
            unreg_enemy = [name for name in enemy_formation if name not in registered_set]
            fc = int(row.get("frame_count", 0))
            samples_out.append(
                {
                    **row,
                    "enemy_formation": enemy_formation,
                    "has_enemy_students": has_enemy_students,
                    "has_local_mcap": has_mcap,
                    "mcap_cached": has_mcap,
                    "has_skeleton": (sdir / "metadata.yaml").is_file(),
                    "has_open_issues": has_open_issues,
                    "open_issue_count": open_issue_count,
                    "open_issues_count": open_issue_count,
                    "unregistered_formation_members": unreg,
                    "unregistered_enemy_formation_members": unreg_enemy,
                    "yolo_verified_frames": vf,
                    "verified_frames": vf,
                    "yolo_prelabeled_frames": pf,
                    "prelabeled_frames": pf,
                    "unlabeled_frames": max(0, fc - vf - pf),
                    "yolo_verified_ratio": round(vf / fc, 4) if fc > 0 else 0.0,
                    "yolo_box_count": bx,
                    "box_count": bx,
                    "label_sha256": lsha,
                    "labels_sha256": lsha,
                    "writer_lease": wl,
                }
            )

        norm_class_stats = [
            {
                **cs,
                "cls_id": int(cs["class_id"]) if int(cs.get("class_id", -1)) >= 0 else None,
                "id": int(cs["class_id"]) if int(cs.get("class_id", -1)) >= 0 else None,
                "name": str(cs.get("class_name", "")),
                "registered": bool(cs.get("is_registered_class", False)),
                "sample_appearances": int(cs.get("sessions_in_formation", 0)),
                "sample_count": int(cs.get("sessions_labeled", 0)),
                "total_boxes": int(cs.get("verified_boxes", 0)) + int(cs.get("prelabeled_boxes", 0)),
            }
            for cs in class_stats
        ]
        norm_mode_stats = [
            {
                **ms,
                "sample_count": int(ms.get("sessions", 0)),
                "frame_count": int(ms.get("total_frames", 0)),
                "verified_frames": int(ms.get("yolo_verified_frames", 0)),
                "total_boxes": int(ms.get("yolo_box_count", 0)),
                "mcap_size_mb": float(
                    ms["total_mb"] if ms.get("total_mb") is not None else round(float(ms.get("total_gib", 0.0)) * 1024.0, 2)
                ),
            }
            for ms in mode_stats
        ]

        manifest_shas = {str(r["sample_id"]): str(r.get("label_sha256", "")) for r in manifest_rows}
        paged_samples = samples_out[offset : offset + limit] if limit > 0 else samples_out
        return {
            "battle_root": str(self.battle_root),
            "disk": self.compute_disk_usage(synced_label_shas=manifest_shas),
            "yolo_classes": [{"id": idx, "name": cname} for idx, cname in enumerate(classes)],
            "classes_sha256": classes_sha,
            "total_samples": len(samples_out),
            "total_frames": sum(int(s.get("frame_count", 0)) for s in samples_out),
            "total_verified_frames": sum(int(s.get("yolo_verified_frames", 0)) for s in samples_out),
            "total_boxes": sum(int(s.get("yolo_box_count", 0)) for s in samples_out),
            "samples": paged_samples,
            "class_stats": norm_class_stats,
            "mode_stats": norm_mode_stats,
        }
