"""O(1) mmap reader for BAAS ROS 2 MCAP + Protobuf battle recordings.

Reads `baas/sample_meta.pb` and `baas/timeline_index.pb` directly via the MCAP
Footer -> Summary -> AttachmentIndex (no linear scan, no external `mcap` pip
package required), and serves arbitrary frames in O(1) via `mmap` byte slices.
"""

from __future__ import annotations

import mmap
import struct
import sys
from pathlib import Path
from typing import Any, Dict, Optional, Tuple

try:
    import numpy as np
except ImportError:  # pragma: no cover
    np = None  # type: ignore[assignment]

# Allow importing generated `baas_battle_recording_pb2` either from the same directory,
# a sibling generated build folder, or PYTHONPATH.
_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

import baas_battle_recording_pb2 as pb  # noqa: E402


_MCAP_MAGIC = b"\x89MCAP0\r\n"
_OP_ATTACHMENT = 0x09
_OP_ATTACHMENT_INDEX = 0x0A
_OP_FOOTER = 0x02
_OP_SUMMARY_OFFSET = 0x0E


def _read_str(buf: memoryview, pos: int) -> Tuple[str, int]:
    (length,) = struct.unpack_from("<I", buf, pos)
    pos += 4
    text = bytes(buf[pos : pos + length]).decode("utf-8")
    return text, pos + length


def read_mcap_attachments_raw(mm: mmap.mmap) -> Dict[str, bytes]:
    """Read all indexed MCAP attachments in O(1) via EOF Footer + AttachmentIndex."""
    size = len(mm)
    # Trailing magic (8B) + Footer record (1B op + 8B len + 8B summary_start + 8B summary_offset_start + 4B crc = 29B).
    if size < 45:
        raise ValueError("File too small to be a valid MCAP.")
    if mm[:8] != _MCAP_MAGIC or mm[size - 8 :] != _MCAP_MAGIC:
        raise ValueError("Invalid MCAP magic header/footer.")

    footer_pos = size - 8 - 29
    op, rec_len, summary_start, summary_offset_start, _crc = struct.unpack_from(
        "<BQQQI", mm, footer_pos
    )
    if op != _OP_FOOTER or rec_len != 20:
        raise ValueError(f"Invalid MCAP footer record at offset {footer_pos}.")
    if summary_start == 0:
        raise ValueError("MCAP file does not contain a Summary section.")

    # Locate AttachmentIndex range via SummaryOffset if available; otherwise scan summary.
    att_idx_start = summary_start
    att_idx_end = summary_offset_start if summary_offset_start > 0 else footer_pos
    if summary_offset_start > 0:
        pos = summary_offset_start
        while pos < footer_pos:
            sop, srec_len = struct.unpack_from("<BQ", mm, pos)
            pos += 9
            if sop == _OP_SUMMARY_OFFSET:
                group_op, group_start, group_len = struct.unpack_from("<BQQ", mm, pos)
                if group_op == _OP_ATTACHMENT_INDEX:
                    att_idx_start = group_start
                    att_idx_end = group_start + group_len
                    break
            pos += srec_len

    # Parse AttachmentIndex records and jump directly to each Attachment payload.
    view = memoryview(mm)
    attachments: Dict[str, bytes] = {}
    pos = att_idx_start
    while pos < att_idx_end:
        rec_op, rlen = struct.unpack_from("<BQ", mm, pos)
        body_start = pos + 9
        pos = body_start + rlen
        if rec_op != _OP_ATTACHMENT_INDEX:
            continue
        att_offset, _att_len, _log_t, _create_t, _data_sz = struct.unpack_from(
            "<QQQQQ", mm, body_start
        )
        name, _ = _read_str(view, body_start + 40)

        a_op, _a_len = struct.unpack_from("<BQ", mm, att_offset)
        if a_op != _OP_ATTACHMENT:
            continue
        ap = att_offset + 9 + 16  # skip log_time (8) + create_time (8)
        att_name, ap = _read_str(view, ap)
        _media_type, ap = _read_str(view, ap)
        (data_len,) = struct.unpack_from("<Q", mm, ap)
        ap += 8
        attachments[att_name or name] = bytes(view[ap : ap + data_len])

    return attachments


class McapBattleSample:
    """Fast O(1) random-access reader for one `<sample_id>` MCAP directory."""

    def __init__(self, sample_dir: Path | str) -> None:
        self.sample_dir = Path(sample_dir)
        mcap_files = sorted(self.sample_dir.glob("*_0.mcap"))
        if not mcap_files:
            mcap_files = sorted(self.sample_dir.glob("*.mcap"))
        if not mcap_files:
            raise FileNotFoundError(f"No .mcap file found in {self.sample_dir}")
        self.mcap_path = mcap_files[0]
        self.labels_path = self.sample_dir / "labels.pb"

        self._file = self.mcap_path.open("rb")
        self._mmap = mmap.mmap(self._file.fileno(), 0, access=mmap.ACCESS_READ)

        attachments = read_mcap_attachments_raw(self._mmap)
        if "baas/sample_meta.pb" not in attachments:
            raise KeyError("MCAP missing attachment 'baas/sample_meta.pb'.")
        if "baas/timeline_index.pb" not in attachments:
            raise KeyError("MCAP missing attachment 'baas/timeline_index.pb'.")

        self.meta = pb.SampleMetadata()
        self.meta.ParseFromString(attachments["baas/sample_meta.pb"])

        self.timeline = pb.TimelineIndex()
        self.timeline.ParseFromString(attachments["baas/timeline_index.pb"])

        # Materialize compact index views once for instant indexing across 100k frames.
        if np is not None:
            self.ref_frame = np.asarray(self.timeline.ref_frame, dtype=np.int32)
            self.entity_offset = np.asarray(self.timeline.entity_mcap_png_offset, dtype=np.uint64)
            self.entity_length = np.asarray(self.timeline.entity_mcap_png_length, dtype=np.uint32)
            self.manual_flags = np.asarray(self.timeline.manual_flags, dtype=np.uint32)
        else:
            self.ref_frame = list(self.timeline.ref_frame)
            self.entity_offset = list(self.timeline.entity_mcap_png_offset)
            self.entity_length = list(self.timeline.entity_mcap_png_length)
            self.manual_flags = list(self.timeline.manual_flags)

    def __enter__(self) -> "McapBattleSample":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def close(self) -> None:
        if getattr(self, "_mmap", None) is not None:
            self._mmap.close()
            self._mmap = None
        if getattr(self, "_file", None) is not None:
            self._file.close()
            self._file = None

    @property
    def frame_count(self) -> int:
        return int(self.timeline.frame_count)

    @property
    def entity_count(self) -> int:
        return int(self.timeline.entity_count)

    def get_entity_png_bytes(self, entity_id: int) -> bytes:
        off = int(self.entity_offset[entity_id])
        length = int(self.entity_length[entity_id])
        if off == 0 or length == 0:
            raise ValueError(f"Entity {entity_id} has no stored PNG slice.")
        return self._mmap[off : off + length]

    def get_frame_png_bytes(self, frame_idx: int) -> Optional[bytes]:
        eid = int(self.ref_frame[frame_idx])
        if eid < 0:
            return None
        return self.get_entity_png_bytes(eid)

    def read_frame_bgr(self, frame_idx: int) -> Optional[Any]:
        import cv2
        import numpy as _np

        png_bytes = self.get_frame_png_bytes(frame_idx)
        if png_bytes is None:
            return None
        arr = _np.frombuffer(png_bytes, dtype=_np.uint8)
        img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
        if img is None:
            raise ValueError(f"cv2.imdecode failed for frame {frame_idx}.")
        return img

    def load_labels(self) -> Optional[pb.BattleLabelTable]:
        if not self.labels_path.exists():
            return None
        tbl = pb.BattleLabelTable()
        tbl.ParseFromString(self.labels_path.read_bytes())
        return tbl

    def save_labels_atomic(self, labels: pb.BattleLabelTable) -> None:
        tmp_path = self.labels_path.with_suffix(".pb.tmp")
        tmp_path.write_bytes(labels.SerializeToString())
        tmp_path.replace(self.labels_path)


def decode_ros2_compressed_image_cdr(cdr_bytes: bytes) -> Tuple[int, int, str, str, bytes]:
    """Decode OMG CDR1-LE sensor_msgs/msg/CompressedImage (for cross-language verification)."""
    if len(cdr_bytes) < 16 or cdr_bytes[:4] != b"\x00\x01\x00\x00":
        raise ValueError("Invalid CDR1-LE encapsulation header.")
    pos = 4
    sec, nanosec = struct.unpack_from("<iI", cdr_bytes, pos)
    pos += 8

    def read_cdr_str(cur: int) -> Tuple[str, int]:
        rem = (cur - 4) & 3
        if rem:
            cur += 4 - rem
        (slen,) = struct.unpack_from("<I", cdr_bytes, cur)
        cur += 4
        text = cdr_bytes[cur : cur + slen - 1].decode("utf-8")
        return text, cur + slen

    frame_id, pos = read_cdr_str(pos)
    fmt, pos = read_cdr_str(pos)
    rem = (pos - 4) & 3
    if rem:
        pos += 4 - rem
    (data_len,) = struct.unpack_from("<I", cdr_bytes, pos)
    pos += 4
    return sec, nanosec, frame_id, fmt, cdr_bytes[pos : pos + data_len]
