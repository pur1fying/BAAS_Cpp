#!/usr/bin/env python3
"""Deterministic offline preprocessing, triage, rendering, verification selection, and single-writer merge CLI.

Executed under `battle_recorder/python/.venv/Scripts/python.exe` by `workflows/batch_annotate_workflow.py`
or standalone operators. Provides 4 JSON subcommands:
  - `plan`: Stage 0 triage (`red`/`yellow`/`green`), offline contact sheets & 3-panel triplets, sharding.
  - `render-escalated`: On-demand full-frame & triplet rendering for frames escalated from Green screening.
  - `select-verify`: Deterministic selection of mandatory & stratified cross-verification shards (zero Stage 1 prose).
  - `merge`: Single-writer adjudication, protection checks, `audit_frames(validate=True)`, optional atomic commit to
             `ai_review.json` (never writes `labels.pb`), post-QA scan, `summary.json`, and Chinese `report.md`.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import random
import sys
import tempfile
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

# Ensure `battle_recorder/python` root is importable when executed directly as a script.
_PY_ROOT = Path(__file__).resolve().parents[1]
if str(_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(_PY_ROOT))

import cv2
import numpy as np

from baas_annotator.assist import (
    AssistService,
    _SampleAdapter,
    classify_combat_frame_bgr,
    detect_high_risk_review_targets,
    render_edge_audit_triplet,
    run_qa_scan,
)
from baas_annotator.assist.inspection import audit_frames
from baas_annotator.calibration_metrics import box_xyxy
from baas_annotator.columnar_store import BattleDatasetWorkspace, ColumnarSampleStore
from baas_annotator.mcp_cli import McpToolDispatcher, _discover_live_daemon_mcp_url
from baas_annotator.models import (
    LABEL_SOURCE_AUTO_PRELABEL,
    LABEL_SOURCE_HUMAN_SKIP,
    LABEL_SOURCE_HUMAN_VERIFIED,
    VALID_MASK_YOLO_BOXES,
    AnnotatorError,
    RevisionConflictError,
    ValidationFailureError,
    detect_has_enemy_students,
    sha256_file,
)

# Protected label sources that AI workflows must never modify or overwrite.
PROTECTED_LABEL_SOURCES = frozenset({LABEL_SOURCE_HUMAN_VERIFIED, LABEL_SOURCE_HUMAN_SKIP})

# QA rule classifications for three-bucket triage.
SEVERE_QA_RULES = frozenset(
    {
        "QA-01_OUT_OF_FORMATION",
        "QA-01B_OFF_FIELD_SUPPORT",
        "QA-03_SAME_CLASS_DUPLICATE",
        "QA-05_HUD_CONTAMINATION",
        "QA-06_EMPTY_COMBAT_FN",
    }
)
SAMPLE_LEVEL_QA_RULES = frozenset({"QA-02_MISSING_MAIN_STRIKER"})

LOW_CONF_THRESHOLD = 0.55
LARGE_SHIFT_PX_THRESHOLD = 6.0
DEFAULT_VERIFY_SEED = 20261226
BATCH_PROPOSAL_RULE_ID = "AI_BATCH_WORKFLOW_PROPOSAL"

_PALETTE_BGR: Tuple[Tuple[int, int, int], ...] = (
    (80, 215, 255),
    (110, 240, 120),
    (255, 175, 75),
    (165, 120, 255),
    (100, 130, 255),
    (235, 235, 90),
    (210, 130, 255),
    (140, 255, 195),
)


# ---------------------------------------------------------------------------
# Atomic File & Serialization Utilities (UTF-8 without BOM + LF)
# ---------------------------------------------------------------------------


def _utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _atomic_write_bytes(path: Path, payload: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_str = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=str(path.parent))
    tmp_path = Path(tmp_str)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(payload)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_path, path)
    except BaseException:
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        raise


def _atomic_write_text(path: Path, text: str) -> None:
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    _atomic_write_bytes(path, normalized.encode("utf-8"))


def _atomic_write_json(path: Path, doc: Any) -> None:
    payload = json.dumps(doc, ensure_ascii=False, indent=2) + "\n"
    _atomic_write_text(path, payload)


def _write_png_atomic(path: Path, img_bgr: np.ndarray) -> None:
    ok, encoded = cv2.imencode(".png", img_bgr)
    if not ok:
        raise RuntimeError(f"Failed to encode PNG for {path}")
    _atomic_write_bytes(path, encoded.tobytes())


def _read_jsonl(path: Path) -> List[Dict[str, Any]]:
    records: List[Dict[str, Any]] = []
    if not path.is_file():
        return records
    for line_no, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        line = raw_line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except ValueError as exc:
            raise ValueError(f"Invalid JSONL at {path}:{line_no}: {exc}") from exc
        if not isinstance(obj, dict):
            raise ValueError(f"Non-object JSONL record at {path}:{line_no}")
        records.append(obj)
    return records


def _is_valid_completed_jsonl(path: Path, expected_frames: Sequence[int]) -> bool:
    """Return True if `path` exists, parses cleanly, and covers all `expected_frames`."""
    if not path.is_file():
        return False
    try:
        records = _read_jsonl(path)
    except ValueError:
        return False
    if not expected_frames:
        return True
    seen: set[int] = set()
    for rec in records:
        if "frame_idx" in rec and isinstance(rec["frame_idx"], int):
            seen.add(int(rec["frame_idx"]))
    return set(int(f) for f in expected_frames).issubset(seen)


def _emit_json(doc: Any, *, stream: Any = None) -> None:
    target = stream if stream is not None else sys.stdout
    text = json.dumps(doc, ensure_ascii=False, indent=2) + "\n"
    buf = getattr(target, "buffer", None)
    if buf is not None:
        buf.write(text.encode("utf-8"))
        buf.flush()
    else:
        target.write(text)
        target.flush()


def _unlink_glob(directory: Path, pattern: str) -> None:
    if not directory.is_dir():
        return
    for p in directory.glob(pattern):
        if p.is_file():
            p.unlink()


def _is_same_or_subpath(child: Path, parent: Path) -> bool:
    """Return True if `child` equals `parent` or resides inside `parent` (Windows case-safe)."""
    c_norm = os.path.normcase(str(child.resolve()))
    p_norm = os.path.normcase(str(parent.resolve()))
    try:
        return os.path.commonpath([c_norm, p_norm]) == p_norm
    except ValueError:
        return False


# ---------------------------------------------------------------------------
# Box Geometry & Normalization Helpers
# ---------------------------------------------------------------------------


def _xyxy_to_norm_box(
    xyxy: Sequence[float],
    width: int,
    height: int,
    *,
    cls_name: str,
    cls_id: Optional[int] = None,
    conf: float = 1.0,
) -> Dict[str, Any]:
    x1, y1, x2, y2 = [float(v) for v in xyxy]
    w_f = float(max(1, width))
    h_f = float(max(1, height))
    out: Dict[str, Any] = {
        "cls_name": cls_name,
        "cx": round((x1 + x2) / (2.0 * w_f), 6),
        "cy": round((y1 + y2) / (2.0 * h_f), 6),
        "w": round((x2 - x1) / w_f, 6),
        "h": round((y2 - y1) / h_f, 6),
        "conf": round(float(conf), 4),
    }
    if cls_id is not None:
        out["cls_id"] = int(cls_id)
    return out


def _box_to_canonical_dict(
    raw: Mapping[str, Any],
    width: int,
    height: int,
    class_names: Sequence[str],
    *,
    strict_bounds: bool = False,
) -> Dict[str, Any]:
    """Convert either normalized `{cx,cy,w,h}` or pixel `{xyxy}` box to canonical normalized dict + `xyxy`."""
    if not isinstance(raw, Mapping):
        raise ValueError("Box entry must be a JSON object.")

    cls_name = raw.get("cls_name") or raw.get("class_name")
    cls_id = raw.get("cls_id", raw.get("cls"))
    if cls_id is not None:
        if isinstance(cls_id, bool) or not isinstance(cls_id, int):
            raise ValueError(f"Invalid cls_id: {cls_id!r}")
        if 0 <= cls_id < len(class_names):
            resolved_name = class_names[cls_id]
            if cls_name and cls_name != resolved_name:
                raise ValueError(f"Class id {cls_id} ({resolved_name}) disagrees with cls_name {cls_name!r}")
            cls_name = resolved_name
        elif strict_bounds:
            raise ValueError(f"Unknown cls_id={cls_id} (registry size={len(class_names)})")
    if not isinstance(cls_name, str) or not cls_name.strip():
        raise ValueError("Missing cls_name in box.")
    cls_name = cls_name.strip()
    if cls_id is None and cls_name in class_names:
        cls_id = class_names.index(cls_name)

    raw_conf = raw.get("conf", 1.0)
    if isinstance(raw_conf, bool) or not isinstance(raw_conf, (int, float)):
        raise ValueError(f"Confidence must be numeric: {raw_conf!r}")
    conf = float(raw_conf)
    if not math.isfinite(conf) or not (0.0 <= conf <= 1.0):
        if strict_bounds:
            raise ValueError(f"Confidence out of [0, 1]: {conf}")
        conf = max(0.0, min(1.0, conf if math.isfinite(conf) else 1.0))

    raw_xyxy = raw.get("xyxy") if raw.get("xyxy") is not None else raw.get("box_xyxy")
    if raw_xyxy is not None:
        if not isinstance(raw_xyxy, (list, tuple)) or len(raw_xyxy) != 4:
            raise ValueError("xyxy must be a 4-element [x1, y1, x2, y2] list.")
        vals: List[float] = []
        for v in raw_xyxy:
            if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(float(v)):
                raise ValueError(f"xyxy coordinates must be finite numbers: {raw_xyxy!r}")
            vals.append(float(v))
        x1, y1, x2, y2 = vals
        if strict_bounds:
            if x1 < 0 or y1 < 0 or x2 > width or y2 > height or x2 <= x1 or y2 <= y1:
                raise ValueError(f"xyxy out of bounds or degenerate: {vals} for {width}x{height}")
        elif x2 <= x1 or y2 <= y1:
            raise ValueError(f"Degenerate xyxy bounds: {vals}")
        norm = _xyxy_to_norm_box([x1, y1, x2, y2], width, height, cls_name=cls_name, cls_id=cls_id, conf=conf)
        norm["xyxy"] = [round(x1), round(y1), round(x2), round(y2)]
        return norm

    # Normalized `{cx, cy, w, h}` path
    for k in ("cx", "cy", "w", "h"):
        if k not in raw:
            raise ValueError(f"Missing coordinate key {k!r} in box.")
        if isinstance(raw[k], bool) or not isinstance(raw[k], (int, float)) or not math.isfinite(float(raw[k])):
            raise ValueError(f"Box {k!r} must be a finite number: {raw[k]!r}")
    cx, cy, bw, bh = float(raw["cx"]), float(raw["cy"]), float(raw["w"]), float(raw["h"])
    if strict_bounds:
        # Delegate strict bounds check to shared calibration helper
        xyxy_int = box_xyxy({"cx": cx, "cy": cy, "w": bw, "h": bh}, width, height)
    else:
        x1 = int(round((cx - 0.5 * bw) * width))
        y1 = int(round((cy - 0.5 * bh) * height))
        x2 = int(round((cx + 0.5 * bw) * width))
        y2 = int(round((cy + 0.5 * bh) * height))
        if x2 <= x1 or y2 <= y1:
            raise ValueError(f"Degenerate box bounds: [{x1}, {y1}, {x2}, {y2}]")
        xyxy_int = [x1, y1, x2, y2]

    out: Dict[str, Any] = {
        "cls_name": cls_name,
        "cx": round(cx, 6),
        "cy": round(cy, 6),
        "w": round(bw, 6),
        "h": round(bh, 6),
        "conf": round(conf, 4),
        "xyxy": xyxy_int,
    }
    if cls_id is not None:
        out["cls_id"] = int(cls_id)
    return out


def _strip_box_for_patch(box: Mapping[str, Any], class_names: Sequence[str]) -> Dict[str, Any]:
    """Produce a clean patch box dict compatible with `audit_frames` and `manage_review`."""
    cname = str(box["cls_name"])
    out: Dict[str, Any] = {
        "cls_name": cname,
        "cx": round(float(box["cx"]), 6),
        "cy": round(float(box["cy"]), 6),
        "w": round(float(box["w"]), 6),
        "h": round(float(box["h"]), 6),
        "conf": round(float(box.get("conf", 1.0)), 4),
    }
    cid = box.get("cls_id")
    if cid is None and cname in class_names:
        cid = class_names.index(cname)
    if cid is not None:
        out["cls_id"] = int(cid)
    return out


def _rect_iou(a: Sequence[float], b: Sequence[float]) -> float:
    ix1, iy1 = max(a[0], b[0]), max(a[1], b[1])
    ix2, iy2 = min(a[2], b[2]), min(a[3], b[3])
    iw, ih = max(0.0, ix2 - ix1), max(0.0, iy2 - iy1)
    inter = iw * ih
    if inter <= 0.0:
        return 0.0
    area_a = max(1e-6, (a[2] - a[0]) * (a[3] - a[1]))
    area_b = max(1e-6, (b[2] - b[0]) * (b[3] - b[1]))
    return float(inter / (area_a + area_b - inter))


def _try_extract_xyxy_px(box: Any, width: int, height: int) -> Optional[List[int]]:
    """Safely extract integer `[x1, y1, x2, y2]` from a box mapping, returning None if malformed."""
    if not isinstance(box, Mapping):
        return None
    raw_xy = box.get("xyxy") if box.get("xyxy") is not None else box.get("box_xyxy")
    if raw_xy is not None:
        if not isinstance(raw_xy, (list, tuple)) or len(raw_xy) != 4:
            return None
        vals: List[int] = []
        for v in raw_xy:
            if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(float(v)):
                return None
            vals.append(int(round(float(v))))
        return vals
    try:
        return box_xyxy(box, width, height)
    except ValueError:
        coords: List[float] = []
        for k in ("cx", "cy", "w", "h"):
            v = box.get(k)
            if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(float(v)):
                return None
            coords.append(float(v))
        cx, cy, bw, bh = coords
        return [
            int(round((cx - 0.5 * bw) * width)),
            int(round((cy - 0.5 * bh) * height)),
            int(round((cx + 0.5 * bw) * width)),
            int(round((cy + 0.5 * bh) * height)),
        ]


def _compare_frame_boxes(
    before_boxes: Sequence[Mapping[str, Any]],
    after_boxes: Sequence[Mapping[str, Any]],
    width: int,
    height: int,
) -> Dict[str, Any]:
    """Compare before vs after boxes in native pixel space without crashing on malformed entries."""

    def _to_xyxy_list(seq: Sequence[Any]) -> Tuple[List[Tuple[str, List[int]]], int]:
        res: List[Tuple[str, List[int]]] = []
        malformed = 0
        for b in seq:
            if not isinstance(b, Mapping):
                malformed += 1
                continue
            xy = _try_extract_xyxy_px(b, width, height)
            if xy is None:
                malformed += 1
                continue
            cname = str(b.get("cls_name") or b.get("class_name") or "")
            res.append((cname, xy))
        return res, malformed

    b_items, _malformed_before = _to_xyxy_list(before_boxes)
    a_items, malformed_after = _to_xyxy_list(after_boxes)

    # Phase 1: Greedy match same-class pairs by highest IoU (>= 0.15)
    used_b: set[int] = set()
    used_a: set[int] = set()
    same_candidates: List[Tuple[float, int, int]] = []
    for ib, (cb, xyb) in enumerate(b_items):
        for ia, (ca, xya) in enumerate(a_items):
            if cb == ca:
                iou = _rect_iou(xyb, xya)
                if iou >= 0.15:
                    same_candidates.append((iou, ib, ia))
    same_candidates.sort(key=lambda t: (-t[0], t[1], t[2]))

    matched_pairs: List[Tuple[int, int, bool]] = []
    for _iou, ib, ia in same_candidates:
        if ib not in used_b and ia not in used_a:
            used_b.add(ib)
            used_a.add(ia)
            matched_pairs.append((ib, ia, False))

    # Phase 2: Greedy match remaining boxes across classes (class relabel detection, IoU >= 0.30)
    cross_candidates: List[Tuple[float, int, int]] = []
    for ib, (_cb, xyb) in enumerate(b_items):
        if ib in used_b:
            continue
        for ia, (_ca, xya) in enumerate(a_items):
            if ia in used_a:
                continue
            iou = _rect_iou(xyb, xya)
            if iou >= 0.30:
                cross_candidates.append((iou, ib, ia))
    cross_candidates.sort(key=lambda t: (-t[0], t[1], t[2]))

    class_changed_count = 0
    for _iou, ib, ia in cross_candidates:
        if ib not in used_b and ia not in used_a:
            used_b.add(ib)
            used_a.add(ia)
            class_changed_count += 1
            matched_pairs.append((ib, ia, True))

    deleted_count = len(b_items) - len(used_b)
    added_count = len(a_items) - len(used_a)
    max_edge_delta_px = 0.0
    for ib, ia, _cls_chg in matched_pairs:
        xyb = b_items[ib][1]
        xya = a_items[ia][1]
        delta = max(abs(xya[k] - xyb[k]) for k in range(4))
        if delta > max_edge_delta_px:
            max_edge_delta_px = float(delta)

    boxes_changed = (
        deleted_count > 0
        or added_count > 0
        or class_changed_count > 0
        or max_edge_delta_px > 0.0
        or malformed_after > 0
    )
    return {
        "before_count": len(b_items),
        "after_count": len(a_items),
        "deleted_count": deleted_count,
        "added_count": added_count,
        "class_changed_count": class_changed_count,
        "malformed_after_count": malformed_after,
        "max_edge_delta_px": round(max_edge_delta_px, 2),
        "boxes_changed": boxes_changed,
    }


# ---------------------------------------------------------------------------
# Offline Static Image Renderers (Green Contact Sheets, Full Overlays, Triplets)
# ---------------------------------------------------------------------------


def _draw_light_boxes_on_tile(
    tile_img: np.ndarray,
    boxes: Sequence[Mapping[str, Any]],
    src_w: int,
    src_h: int,
) -> None:
    """Draw thin non-obscuring proposal outlines onto a resized contact-sheet tile."""
    th, tw = tile_img.shape[:2]
    sx = tw / float(max(1, src_w))
    sy = th / float(max(1, src_h))
    for idx, b in enumerate(boxes):
        xy = _try_extract_xyxy_px(b, src_w, src_h)
        if xy is None:
            continue
        cname = str(b.get("cls_name") or "")
        x1, y1, x2, y2 = xy
        tx1 = int(np.clip(round(x1 * sx), 0, tw - 1))
        ty1 = int(np.clip(round(y1 * sy), 0, th - 1))
        tx2 = int(np.clip(round(x2 * sx), 0, tw - 1))
        ty2 = int(np.clip(round(y2 * sy), 0, th - 1))
        if cname == "stu_h_bar":
            cv2.rectangle(tile_img, (tx1, ty1), (tx2, ty2), (53, 230, 163), 1)
        else:
            col = _PALETTE_BGR[idx % len(_PALETTE_BGR)]
            cv2.rectangle(tile_img, (tx1, ty1), (tx2, ty2), col, 1)


def _render_green_contact_sheet(
    sample_id: str,
    page_idx: int,
    entries: Sequence[Tuple[int, np.ndarray, Sequence[Mapping[str, Any]]]],
    out_path: Path,
    *,
    tile_img_w: int = 320,
    tile_img_h: int = 180,
    header_h: int = 20,
    cols: int = 6,
) -> Dict[str, Any]:
    """Render up to `green_tile_count` clean frames into one compact labeled contact sheet PNG."""
    n = len(entries)
    eff_cols = max(1, min(cols, n))
    rows = max(1, math.ceil(n / float(eff_cols)))
    tile_h = tile_img_h + header_h
    canvas = np.full((rows * tile_h, eff_cols * tile_img_w, 3), (20, 22, 28), dtype=np.uint8)

    for idx, (f_idx, frame_bgr, boxes) in enumerate(entries):
        r, c = divmod(idx, eff_cols)
        x0, y0 = c * tile_img_w, r * tile_h
        src_h, src_w = frame_bgr.shape[:2]
        resized = cv2.resize(frame_bgr, (tile_img_w, tile_img_h), interpolation=cv2.INTER_AREA)
        _draw_light_boxes_on_tile(resized, boxes, src_w, src_h)

        bars = sum(1 for b in boxes if str(b.get("cls_name")) == "stu_h_bar")
        bodies = len(boxes) - bars
        tile = np.full((tile_h, tile_img_w, 3), (28, 32, 40), dtype=np.uint8)
        tile[header_h:, :] = resized
        cv2.putText(
            tile,
            f"f={f_idx} | Body:{bodies} Bar:{bars}",
            (5, 14),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.40,
            (232, 238, 246),
            1,
            cv2.LINE_AA,
        )
        cv2.rectangle(tile, (0, 0), (tile_img_w - 1, tile_h - 1), (66, 72, 86), 1)
        canvas[y0 : y0 + tile_h, x0 : x0 + tile_img_w] = tile

    _write_png_atomic(out_path, canvas)
    return {
        "page_idx": page_idx,
        "path": str(out_path),
        "width": int(canvas.shape[1]),
        "height": int(canvas.shape[0]),
        "frame_count": n,
        "frame_indices": [int(e[0]) for e in entries],
    }


def _render_full_overlay_png(
    frame_bgr: np.ndarray,
    boxes: Sequence[Mapping[str, Any]],
    out_path: Path,
    *,
    banner_text: str,
) -> None:
    """Render full-resolution proposal overlay with exterior pills and non-obscuring HP bar hairlines."""
    canvas = frame_bgr.copy()
    h, w = canvas.shape[:2]
    for idx, b in enumerate(boxes):
        xy = _try_extract_xyxy_px(b, w, h)
        if xy is None:
            continue
        cname = str(b.get("cls_name") or "?")
        x1, y1, x2, y2 = xy
        x1, y1 = int(np.clip(x1, 0, w - 1)), int(np.clip(y1, 0, h - 1))
        x2, y2 = int(np.clip(x2, 0, w - 1)), int(np.clip(y2, 0, h - 1))
        if x2 <= x1 or y2 <= y1:
            continue

        if cname == "stu_h_bar":
            color = (53, 230, 163)
            cv2.rectangle(canvas, (max(0, x1 - 1), max(0, y1 - 1)), (min(w - 1, x2 + 1), min(h - 1, y2 + 1)), color, 1)
            for tx in (x1, x2):
                cv2.line(canvas, (tx, max(0, y1 - 4)), (tx, max(0, y1 - 1)), color, 1)
                cv2.line(canvas, (tx, min(h - 1, y2 + 1)), (tx, min(h - 1, y2 + 4)), color, 1)
            pill = f"b{idx} HP"
            font_scale = 0.35
        else:
            color = _PALETTE_BGR[idx % len(_PALETTE_BGR)]
            cv2.rectangle(canvas, (x1, y1), (x2, y2), (16, 18, 24), 2)
            cv2.rectangle(canvas, (x1, y1), (x2, y2), color, 1)
            pill = f"b{idx} {cname[:14]}"
            font_scale = 0.40

        (tw, th), _ = cv2.getTextSize(pill, cv2.FONT_HERSHEY_SIMPLEX, font_scale, 1)
        pw, ph = tw + 6, th + 6
        px1 = int(np.clip(x1, 1, max(1, w - pw - 1)))
        py1 = max(1, y1 - ph - 2) if y1 >= ph + 3 else min(max(1, h - ph - 1), y2 + 2)
        cv2.rectangle(canvas, (px1, py1), (px1 + pw, py1 + ph), (18, 22, 28), -1)
        cv2.rectangle(canvas, (px1, py1), (px1 + pw, py1 + ph), color, 1)
        cv2.putText(canvas, pill, (px1 + 3, py1 + ph - 4), cv2.FONT_HERSHEY_SIMPLEX, font_scale, color, 1, cv2.LINE_AA)

    banner_h = 28
    banner = np.full((banner_h, w, 3), (20, 24, 30), dtype=np.uint8)
    cv2.putText(banner, banner_text[:150], (10, 19), cv2.FONT_HERSHEY_SIMPLEX, 0.46, (235, 240, 248), 1, cv2.LINE_AA)
    out = np.vstack([banner, canvas])
    _write_png_atomic(out_path, out)


def _find_adjacent_frame_bgr(store: ColumnarSampleStore, frame_idx: int) -> Tuple[Optional[int], Optional[np.ndarray]]:
    """Return the nearest non-dropped adjacent frame within +-2 ticks (preferring f-1, f+1, f-2, f+2)."""
    for delta in (-1, 1, -2, 2):
        nf = frame_idx + delta
        if 0 <= nf < store.frame_count:
            if store.ref_frame is not None and int(store.ref_frame[nf]) < 0:
                continue
            img = store.read_frame_bgr(nf)
            if img is not None:
                return nf, img
    return None, None


def _build_adjacent_context(store: ColumnarSampleStore, frame_idx: int) -> List[Dict[str, Any]]:
    """Build +-2 adjacent frame metadata summaries (frame_idx, entity_id, label_source, box counts)."""
    ctx: List[Dict[str, Any]] = []
    for delta in (-2, -1, 1, 2):
        nf = frame_idx + delta
        if not (0 <= nf < store.frame_count):
            continue
        eid = int(store.ref_frame[nf]) if store.ref_frame is not None and nf < len(store.ref_frame) else nf
        b0, b1 = int(store.yolo_box_offset[nf]), int(store.yolo_box_offset[nf + 1])
        cls_counts: Dict[str, int] = {}
        for bi in range(b0, b1):
            cid = int(store.yolo_cls[bi])
            cname = store.yolo_class_names[cid] if 0 <= cid < len(store.yolo_class_names) else f"class_{cid}"
            cls_counts[cname] = cls_counts.get(cname, 0) + 1
        ctx.append(
            {
                "offset": delta,
                "frame_idx": nf,
                "entity_id": eid,
                "dropped": eid < 0,
                "label_source": int(store.label_source[nf]),
                "box_count": b1 - b0,
                "class_counts": cls_counts,
            }
        )
    return ctx


def _render_precision_frame_assets(
    *,
    sample_id: str,
    frame_idx: int,
    frame_bgr: np.ndarray,
    boxes: Sequence[Mapping[str, Any]],
    bucket: str,
    triggers: Sequence[str],
    triplet_box_indices: Sequence[int],
    hr_report: Mapping[str, Any],
    store: ColumnarSampleStore,
    renders_dir: Path,
    formation_header_path: Optional[str],
) -> Dict[str, Any]:
    """Render lossless raw PNG, proposal overlay PNG, and 3-panel triplets for one frame."""
    full_dir = renders_dir / "full_frames"
    trip_dir = renders_dir / "red_triplets"

    raw_path = full_dir / f"{sample_id}_f{frame_idx:06d}_raw.png"
    overlay_path = full_dir / f"{sample_id}_f{frame_idx:06d}_overlay.png"
    _write_png_atomic(raw_path, frame_bgr)

    trig_str = ",".join(triggers) if triggers else "NONE"
    _render_full_overlay_png(
        frame_bgr,
        boxes,
        overlay_path,
        banner_text=f"{sample_id} | f={frame_idx} | bucket={bucket.upper()} | boxes={len(boxes)} | triggers={trig_str}",
    )

    is_flash = bool((hr_report.get("frame_metrics") or {}).get("is_flash_frame"))
    adj_idx: Optional[int] = None
    adj_bgr: Optional[np.ndarray] = None
    if is_flash:
        adj_idx, adj_bgr = _find_adjacent_frame_bgr(store, frame_idx)

    triplets_meta: List[Dict[str, Any]] = []
    for bi in triplet_box_indices:
        if not (0 <= bi < len(boxes)):
            continue
        target = boxes[bi]
        neighbors = [b for j, b in enumerate(boxes) if j != bi]
        trip = render_edge_audit_triplet(
            frame_bgr,
            target,
            neighbor_boxes=neighbors,
            frame_idx=frame_idx,
            zoom=4,
            padding=24,
            include_ui_alerts=True,
            right_panel_mode="clahe",
            high_risk_report=hr_report,
        )
        t_path = trip_dir / f"{sample_id}_f{frame_idx:06d}_b{bi:02d}.png"
        _atomic_write_bytes(t_path, trip["triplet_png"])

        adj_path_str: Optional[str] = None
        if is_flash and adj_bgr is not None:
            trip_adj = render_edge_audit_triplet(
                frame_bgr,
                target,
                neighbor_boxes=neighbors,
                frame_idx=frame_idx,
                zoom=4,
                padding=24,
                include_ui_alerts=True,
                adjacent_frame_bgr=adj_bgr,
                right_panel_mode="adjacent",
                high_risk_report=hr_report,
            )
            a_path = trip_dir / f"{sample_id}_f{frame_idx:06d}_b{bi:02d}_adj.png"
            _atomic_write_bytes(a_path, trip_adj["triplet_png"])
            adj_path_str = str(a_path)

        triplets_meta.append(
            {
                "box_idx": bi,
                "cls_name": str(target.get("cls_name") or ""),
                "target_xyxy": trip["target_xyxy"],
                "zoom": trip["zoom"],
                "triplet_path": str(t_path),
                "adjacent_triplet_path": adj_path_str,
                "adjacent_frame_idx": adj_idx if adj_path_str else None,
                "high_risk_triggers": trip["high_risk_triggers"],
                "ui_alert_count": len(trip["ui_alerts"]),
                "neighbor_count": trip["neighbor_count"],
            }
        )

    return {
        "raw_path": str(raw_path),
        "overlay_path": str(overlay_path),
        "formation_header_path": formation_header_path,
        "triplets": triplets_meta,
    }


# ---------------------------------------------------------------------------
# Virtual In-Memory CSR Builder for Candidate QA Scan (Zero Disk Mutation)
# ---------------------------------------------------------------------------


def _resolve_store_enemy_context(store: ColumnarSampleStore) -> Tuple[List[str], bool]:
    """Extract canonical `(enemy_formation, has_enemy_students)` from a `ColumnarSampleStore`."""
    enemy_formation = list(getattr(store, "enemy_formation", ()) or ())
    has_enemy_students = bool(
        getattr(store, "has_enemy_students", False)
        or detect_has_enemy_students(
            battle_type=getattr(store, "battle_type", None) or store.metadata.get("battle_type"),
            scene_tags=getattr(store, "scene_tags", None) or store.metadata.get("scene_tags"),
            enemy_formation=enemy_formation,
        )
    )
    return enemy_formation, has_enemy_students


def _run_virtual_qa_scan(
    store: ColumnarSampleStore,
    assist: AssistService,
    candidate_boxes_by_frame: Mapping[int, Sequence[Mapping[str, Any]]],
    phase_by_frame_sparse: Mapping[int, str],
    *,
    enemy_formation: Sequence[str] = (),
    has_enemy_students: Optional[bool] = None,
) -> Dict[str, Any]:
    """Run vectorized `run_qa_scan` over an in-memory copy incorporating candidate boxes."""
    T = store.frame_count
    if T <= 0:
        return {"issues": [], "summary": {}}

    src = store.label_source.copy()
    msk = store.valid_mask.copy()
    class_names = list(store.yolo_class_names)
    id_by_name = {n: i for i, n in enumerate(class_names)}

    # Build per-frame box lists only for overridden frames, splicing into CSR arrays in memory.
    per_frame_cls: List[np.ndarray] = []
    per_frame_cx: List[np.ndarray] = []
    per_frame_cy: List[np.ndarray] = []
    per_frame_w: List[np.ndarray] = []
    per_frame_h: List[np.ndarray] = []
    per_frame_conf: List[np.ndarray] = []
    counts = np.zeros(T, dtype=np.int64)

    for f in range(T):
        if f in candidate_boxes_by_frame:
            c_boxes = candidate_boxes_by_frame[f]
            if int(src[f]) == 0 and (len(c_boxes) > 0 or phase_by_frame_sparse.get(f) == "COMBAT_HUD"):
                src[f] = LABEL_SOURCE_AUTO_PRELABEL
                msk[f] |= np.uint8(VALID_MASK_YOLO_BOXES)
            if c_boxes:
                cids, cxs, cys, ws, hs, cfs = [], [], [], [], [], []
                for b in c_boxes:
                    cname = str(b.get("cls_name") or "")
                    cid = id_by_name.get(cname)
                    if cid is None:
                        cid = len(class_names)
                        class_names.append(cname)
                        id_by_name[cname] = cid
                    cids.append(cid)
                    cxs.append(float(b["cx"]))
                    cys.append(float(b["cy"]))
                    ws.append(float(b["w"]))
                    hs.append(float(b["h"]))
                    cfs.append(float(b.get("conf", 1.0)))
                per_frame_cls.append(np.array(cids, dtype=np.int32))
                per_frame_cx.append(np.array(cxs, dtype=np.float32))
                per_frame_cy.append(np.array(cys, dtype=np.float32))
                per_frame_w.append(np.array(ws, dtype=np.float32))
                per_frame_h.append(np.array(hs, dtype=np.float32))
                per_frame_conf.append(np.array(cfs, dtype=np.float32))
                counts[f] = len(cids)
        else:
            b0, b1 = int(store.yolo_box_offset[f]), int(store.yolo_box_offset[f + 1])
            if b1 > b0:
                per_frame_cls.append(store.yolo_cls[b0:b1])
                per_frame_cx.append(store.yolo_cx[b0:b1])
                per_frame_cy.append(store.yolo_cy[b0:b1])
                per_frame_w.append(store.yolo_w[b0:b1])
                per_frame_h.append(store.yolo_h[b0:b1])
                per_frame_conf.append(store.yolo_conf[b0:b1])
                counts[f] = b1 - b0

    offsets = np.zeros(T + 1, dtype=np.int64)
    np.cumsum(counts, out=offsets[1:])
    if per_frame_cls:
        y_cls = np.concatenate(per_frame_cls)
        y_cx = np.concatenate(per_frame_cx)
        y_cy = np.concatenate(per_frame_cy)
        y_w = np.concatenate(per_frame_w)
        y_h = np.concatenate(per_frame_h)
        y_conf = np.concatenate(per_frame_conf)
    else:
        y_cls = np.empty(0, dtype=np.int32)
        y_cx = np.empty(0, dtype=np.float32)
        y_cy = np.empty(0, dtype=np.float32)
        y_w = np.empty(0, dtype=np.float32)
        y_h = np.empty(0, dtype=np.float32)
        y_conf = np.empty(0, dtype=np.float32)

    phases_arg: Optional[List[str]] = None
    if len(phase_by_frame_sparse) == T:
        phases_arg = [phase_by_frame_sparse[f] for f in range(T)]

    return run_qa_scan(
        sample_id=store.sample_id,
        frame_count=T,
        label_source=src,
        valid_mask=msk,
        yolo_box_offset=offsets,
        yolo_cls=y_cls,
        yolo_cx=y_cx,
        yolo_cy=y_cy,
        yolo_w=y_w,
        yolo_h=y_h,
        yolo_conf=y_conf,
        class_names=class_names,
        formation=store.formation,
        enemy_formation=enemy_formation,
        has_enemy_students=has_enemy_students,
        slot_count=store.slot_count,
        img_width=store.width,
        img_height=store.height,
        ref_frame=store.ref_frame,
        phase_by_frame=phases_arg,
        label_sha256=store.labels_sha256,
        schaledb=assist.schaledb,
    )


def _select_frame_subset(frames: List[int], limit: Optional[int], strategy: str = "uniform") -> List[int]:
    if limit is None or limit <= 0 or len(frames) <= limit:
        return frames
    if strategy == "head" or limit == 1:
        return frames[:limit]
    # Uniformly span the timeline while preserving frame 0 (opening) and mid/late battle diversity.
    indices = sorted({int(round(i * (len(frames) - 1) / float(limit - 1))) for i in range(limit)})
    return [frames[idx] for idx in indices]


def _load_open_proposal_boxes_by_frame(
    store: ColumnarSampleStore,
    review_doc: Mapping[str, Any],
) -> Dict[int, List[Dict[str, Any]]]:
    """Extract non-stale open single-frame `replace_frame_boxes` proposals from `ai_review.json`."""
    out: Dict[int, List[Dict[str, Any]]] = {}
    for iss in review_doc.get("issues") or ():
        if not isinstance(iss, Mapping):
            continue
        if iss.get("status") != "open" or iss.get("stale"):
            continue
        patch = iss.get("proposed_patch")
        if not isinstance(patch, Mapping) or patch.get("op") != "replace_frame_boxes":
            continue
        f_idx = patch.get("frame_idx", iss.get("anchor_frame"))
        raw_boxes = patch.get("boxes")
        if not isinstance(f_idx, int) or not isinstance(raw_boxes, list):
            continue
        parsed: List[Dict[str, Any]] = []
        for rb in raw_boxes:
            try:
                parsed.append(_box_to_canonical_dict(rb, store.width, store.height, store.yolo_class_names))
            except ValueError:
                continue
        out[int(f_idx)] = parsed
    return out


# ---------------------------------------------------------------------------
# Subcommand 1: `plan`
# ---------------------------------------------------------------------------


def cmd_plan(ns: argparse.Namespace) -> Dict[str, Any]:
    battle_root = Path(ns.battle_root).expanduser().resolve()
    work_dir = Path(ns.work_dir).expanduser().resolve()
    if _is_same_or_subpath(work_dir, battle_root):
        raise ValidationFailureError(
            f"work_dir ({work_dir}) must not be equal to or inside battle_root ({battle_root})."
        )
    renders_dir = work_dir / "renders"
    shards_dir = work_dir / "shards"
    outbox_dir = work_dir / "outbox"
    verify_shards_dir = work_dir / "verify_shards"
    verified_dir = work_dir / "verified"
    for d in (work_dir, renders_dir, shards_dir, outbox_dir, verify_shards_dir, verified_dir):
        d.mkdir(parents=True, exist_ok=True)

    shard_max_frames = max(1, int(ns.shard_max_frames))
    precision_shard_max = max(1, min(shard_max_frames, int(ns.precision_shard_max_frames)))
    green_tile_count = max(1, int(ns.green_tile_count))
    frame_limit = int(ns.frame_limit_per_sample) if ns.frame_limit_per_sample is not None else None
    run_prelabel = bool(ns.run_prelabel)
    resume = bool(ns.resume)
    sample_strategy = str(ns.sample_strategy)

    if not resume:
        # Clean stale shards and JSONL outputs so a fresh non-resume run cannot inherit old records.
        _unlink_glob(shards_dir, "*.json")
        _unlink_glob(outbox_dir, "*.jsonl")
        _unlink_glob(verify_shards_dir, "*.json")
        _unlink_glob(verified_dir, "*.jsonl")
        (work_dir / "escalated_frames.json").unlink(missing_ok=True)

    workspace = BattleDatasetWorkspace(battle_root)
    assist = AssistService(battle_root=battle_root)

    try:
        # 1) Discover target samples
        if ns.samples:
            target_samples = [s.strip() for s in str(ns.samples).split(",") if s.strip()]
        else:
            ov = workspace.get_overview(limit=0)
            rows = list(ov["samples"])
            if ns.filter_state:
                want = str(ns.filter_state).strip().lower()
                rows = [r for r in rows if str(r.get("workflow_state", "")).lower() == want]
            target_samples = [str(r["sample_id"]) for r in rows if r.get("has_local_mcap")]

        manifest_samples: Dict[str, Dict[str, Any]] = {}
        skipped_samples: List[Dict[str, str]] = []
        all_shards: List[Dict[str, Any]] = []
        totals = Counter(
            {
                "samples_planned": 0,
                "eligible_frames": 0,
                "dropped_frames_excluded": 0,
                "duplicate_frames_excluded": 0,
                "protected_frames_excluded": 0,
                "green_frames": 0,
                "yellow_frames": 0,
                "red_frames": 0,
                "green_pages": 0,
                "triplets_rendered": 0,
                "green_shards": 0,
                "precision_shards": 0,
                "shards_done_resumed": 0,
                "shards_pending": 0,
            }
        )

        for sid in target_samples:
            try:
                store = workspace.get_sample_store(sid)
            except AnnotatorError as exc:
                skipped_samples.append({"sample_id": sid, "reason": exc.code, "message": exc.message})
                continue
            if not store.has_local_mcap:
                skipped_samples.append({"sample_id": sid, "reason": "NO_LOCAL_MCAP", "message": "MCAP not cached"})
                continue

            rev_info = store.get_review_report()
            labels_sha = store.labels_sha256
            review_sha = rev_info["review_sha256"]
            open_proposals = _load_open_proposal_boxes_by_frame(store, rev_info["report"])

            roles = assist.resolve_formation_roles(store.formation, store.yolo_class_names)
            main_names = [r["name"] for r in roles if r["role"] == "main"]
            support_non_ts = {r["name"] for r in roles if r["role"] == "support" and not r["is_ts_summoner"]}
            support_names = [r["name"] for r in roles if r["role"] == "support"]
            enemy_formation, has_enemy_students = _resolve_store_enemy_context(store)
            enemy_canon_set = {assist.schaledb.canonicalize_name(ef) or ef for ef in enemy_formation}
            ally_canon_set = {assist.schaledb.canonicalize_name(fn) or fn for fn in store.formation}
            ally_main_canon_set = {assist.schaledb.canonicalize_name(m) or m for m in main_names} | set(main_names)

            # Render V1 formation reference header once per sample if ally or enemy formation is present
            formation_header_path: Optional[str] = None
            if store.formation or enemy_formation:
                hdr_img, _legend = assist.renderer.build_formation_header_image(
                    store.formation,
                    store.yolo_class_names,
                    enemy_formation=enemy_formation,
                )
                fh_path = renders_dir / "formation_headers" / f"{sid}_formation.png"
                _write_png_atomic(fh_path, hdr_img)
                formation_header_path = str(fh_path)

            # 2) Entity deduplication & strict exclusion of dropped + protected (2, 3) frames
            seen_entities: set[int] = set()
            eligible_frames: List[int] = []
            dropped_cnt = 0
            dup_cnt = 0
            protected_cnt = 0

            for f in range(store.frame_count):
                eid = int(store.ref_frame[f]) if store.ref_frame is not None and f < len(store.ref_frame) else f
                if eid < 0:
                    dropped_cnt += 1
                    continue
                if eid in seen_entities:
                    dup_cnt += 1
                    continue
                seen_entities.add(eid)
                src_code = int(store.label_source[f])
                if src_code in PROTECTED_LABEL_SOURCES:
                    protected_cnt += 1
                    continue
                eligible_frames.append(f)

            selected_frames = _select_frame_subset(eligible_frames, frame_limit, strategy=sample_strategy)

            # 3) Collect candidate boxes (optionally running read-only `joint_prelabel` preview)
            prelabel_boxes_by_frame: Dict[int, List[Dict[str, Any]]] = {}
            if run_prelabel and selected_frames:
                # Run in batches of 100 frames, strictly preview mode (never mutates labels.pb!)
                for chunk_start in range(0, len(selected_frames), 100):
                    chunk_fs = selected_frames[chunk_start : chunk_start + 100]
                    pre_res = assist.run_assist_task(
                        sid,
                        "joint_prelabel",
                        params={"frame_indices": chunk_fs, "commit_mode": "preview"},
                        store=store,
                    )
                    for op in pre_res.get("operations") or ():
                        if op.get("op") == "replace_frame_boxes":
                            prelabel_boxes_by_frame[int(op["frame_idx"])] = list(op.get("boxes") or ())
                    for iss in pre_res.get("issues") or ():
                        patch = iss.get("proposed_patch")
                        if isinstance(patch, Mapping) and patch.get("op") == "replace_frame_boxes":
                            prelabel_boxes_by_frame[int(patch["frame_idx"])] = list(patch.get("boxes") or ())

            candidate_boxes_by_frame: Dict[int, List[Dict[str, Any]]] = {}
            candidate_source_by_frame: Dict[int, str] = {}
            decoded_frames: Dict[int, np.ndarray] = {}
            hud_phase_by_frame: Dict[int, str] = {}
            valid_selected_frames: List[int] = []

            for f in selected_frames:
                img = store.read_frame_bgr(f)
                if img is None:
                    dropped_cnt += 1
                    continue
                valid_selected_frames.append(f)
                decoded_frames[f] = img
                hud_phase_by_frame[f] = classify_combat_frame_bgr(img)

                if f in prelabel_boxes_by_frame:
                    raw_cands = prelabel_boxes_by_frame[f]
                    c_src = "joint_prelabel_preview"
                else:
                    b0, b1 = int(store.yolo_box_offset[f]), int(store.yolo_box_offset[f + 1])
                    if b1 > b0:
                        raw_cands = []
                        for bi in range(b0, b1):
                            cid = int(store.yolo_cls[bi])
                            cname = (
                                store.yolo_class_names[cid]
                                if 0 <= cid < len(store.yolo_class_names)
                                else f"class_{cid}"
                            )
                            raw_cands.append(
                                {
                                    "cls_id": cid,
                                    "cls_name": cname,
                                    "cx": float(store.yolo_cx[bi]),
                                    "cy": float(store.yolo_cy[bi]),
                                    "w": float(store.yolo_w[bi]),
                                    "h": float(store.yolo_h[bi]),
                                    "conf": float(store.yolo_conf[bi]) if bi < len(store.yolo_conf) else 1.0,
                                }
                            )
                        c_src = "labels_pb"
                    elif f in open_proposals:
                        raw_cands = open_proposals[f]
                        c_src = "ai_review_proposal"
                    else:
                        raw_cands = []
                        c_src = "empty"

                norm_cands: List[Dict[str, Any]] = []
                for rb in raw_cands:
                    try:
                        norm_cands.append(_box_to_canonical_dict(rb, store.width, store.height, store.yolo_class_names))
                    except ValueError:
                        continue
                candidate_boxes_by_frame[f] = norm_cands
                candidate_source_by_frame[f] = c_src

            # 4) Run deterministic QA scan in memory (zero disk mutation)
            qa_report = _run_virtual_qa_scan(
                store,
                assist,
                candidate_boxes_by_frame,
                hud_phase_by_frame,
                enemy_formation=enemy_formation,
                has_enemy_students=has_enemy_students,
            )
            qa_severe_by_frame: Dict[int, List[str]] = {}
            qa_secondary_by_frame: Dict[int, List[str]] = {}
            sample_qa_warnings: List[Dict[str, Any]] = []
            selected_set = set(valid_selected_frames)

            for iss in qa_report.get("issues") or ():
                rid = str(iss.get("rule_id") or "")
                sev = str(iss.get("severity") or "warning")
                if rid in SAMPLE_LEVEL_QA_RULES:
                    sample_qa_warnings.append({"rule_id": rid, "severity": sev, "message": iss.get("message", "")})
                    continue
                s_f = int(iss.get("start_frame", iss.get("anchor_frame", 0)))
                e_f = int(iss.get("end_frame", s_f))
                target_map = qa_severe_by_frame if (sev == "error" or rid in SEVERE_QA_RULES) else qa_secondary_by_frame
                for f in valid_selected_frames:
                    if s_f <= f <= e_f:
                        target_map.setdefault(f, [])
                        if rid not in target_map[f]:
                            target_map[f].append(rid)

            # 5) Three-bucket triage + high-risk detection
            green_frames: List[int] = []
            yellow_frames: List[int] = []
            red_frames: List[int] = []
            frame_catalog: Dict[str, Dict[str, Any]] = {}
            hr_by_frame: Dict[int, Dict[str, Any]] = {}
            triplets_count_sample = 0

            for f in valid_selected_frames:
                img = decoded_frames[f]
                cands = candidate_boxes_by_frame[f]
                hud_phase = hud_phase_by_frame[f]
                hr = detect_high_risk_review_targets(img, cands, frame_idx=f)
                hr_by_frame[f] = hr

                bars = sum(1 for b in cands if b["cls_name"] == "stu_h_bar")
                bodies = len(cands) - bars
                # Treat conf == 0.0 as unset/unscored (e.g. stored manual/joint proposals);
                # flag LOW_CONFIDENCE_BOX only for genuinely low scored detections (0 < conf < 0.55).
                scored_confs = [float(b.get("conf", 1.0)) for b in cands if float(b.get("conf", 1.0)) > 0.0]
                min_conf = min(scored_confs, default=1.0)

                severe_reasons = list(qa_severe_by_frame.get(f, []))
                secondary_reasons = list(qa_secondary_by_frame.get(f, []))

                # Direct deterministic checks on candidate boxes
                if len(cands) == 0 and hud_phase == "COMBAT_HUD":
                    if "EMPTY_COMBAT_FRAME" not in severe_reasons:
                        severe_reasons.append("EMPTY_COMBAT_FRAME")
                for b in cands:
                    cname = b["cls_name"]
                    if cname == "stu_h_bar":
                        continue
                    if cname not in store.yolo_class_names:
                        if "CLASS_ANOMALY" not in severe_reasons:
                            severe_reasons.append("CLASS_ANOMALY")
                        continue
                    canon_c = assist.schaledb.canonicalize_name(cname) or cname
                    if not has_enemy_students:
                        if cname in support_non_ts or canon_c in support_non_ts:
                            if "CLASS_ANOMALY" not in severe_reasons:
                                severe_reasons.append("CLASS_ANOMALY")
                    elif enemy_canon_set:
                        if (cname in support_non_ts or canon_c in support_non_ts) and canon_c not in enemy_canon_set:
                            if "CLASS_ANOMALY" not in severe_reasons:
                                severe_reasons.append("CLASS_ANOMALY")
                    else:
                        # Auto-fallback enemy-student stage without explicit enemy_formation:
                        # allow ally roster and known SchaleDB students; flag non-students/mobs.
                        is_known_stu = assist.schaledb.is_known_student(cname) if assist.schaledb.is_loaded else True
                        if canon_c not in ally_canon_set and not is_known_stu:
                            if "CLASS_ANOMALY" not in severe_reasons:
                                severe_reasons.append("CLASS_ANOMALY")

                if has_enemy_students:
                    ally_bodies = sum(
                        1
                        for b in cands
                        if b["cls_name"] != "stu_h_bar"
                        and (
                            b["cls_name"] in ally_main_canon_set
                            or (assist.schaledb.canonicalize_name(b["cls_name"]) or b["cls_name"])
                            in ally_main_canon_set
                        )
                    )
                    # Suspect mislabeled enemy armor-colored HP bar when bar count exceeds allied frontline mains!
                    if main_names and bars > len(main_names):
                        for tag in ("BAR_BODY_COUNT_MISMATCH", "EXCESS_HP_BARS_SUSPECT_ENEMY"):
                            if tag not in severe_reasons:
                                severe_reasons.append(tag)
                    elif bars > bodies or (bars == 0 and ally_bodies > 0):
                        if "BAR_BODY_COUNT_MISMATCH" not in secondary_reasons:
                            secondary_reasons.append("BAR_BODY_COUNT_MISMATCH")
                else:
                    if bars != bodies:
                        if "BAR_BODY_COUNT_MISMATCH" not in secondary_reasons:
                            secondary_reasons.append("BAR_BODY_COUNT_MISMATCH")

                if hr["is_high_risk"] or severe_reasons:
                    bucket = "red"
                    red_frames.append(f)
                else:
                    if len(cands) > 0 and min_conf < LOW_CONF_THRESHOLD:
                        secondary_reasons.append("LOW_CONFIDENCE_BOX")
                    if hud_phase != "COMBAT_HUD" and len(cands) > 0:
                        secondary_reasons.append("NON_COMBAT_WITH_BOXES")
                    if secondary_reasons:
                        bucket = "yellow"
                        yellow_frames.append(f)
                    else:
                        bucket = "green"
                        green_frames.append(f)

                all_triggers = sorted(set(hr["triggered_rules"]) | set(severe_reasons) | set(secondary_reasons))
                frame_catalog[str(f)] = {
                    "frame_idx": f,
                    "entity_id": int(store.ref_frame[f]) if store.ref_frame is not None else f,
                    "label_source": int(store.label_source[f]),
                    "hud_phase": hud_phase,
                    "bucket": bucket,
                    "candidate_source": candidate_source_by_frame[f],
                    "candidate_boxes": cands,
                    "bars_count": bars,
                    "bodies_count": bodies,
                    "min_conf": round(min_conf, 4),
                    "high_risk_triggers": list(hr["triggered_rules"]),
                    "high_risk_box_indices": list(hr["high_risk_box_indices"]),
                    "qa_severe_rules": severe_reasons,
                    "qa_secondary_rules": secondary_reasons,
                    "triggers": all_triggers,
                    "renders": {},
                }

            # 6) Offline static rendering
            # 6A) Green contact sheets (`green_pages/<sample>_g<n>.png`)
            green_pages_meta: List[Dict[str, Any]] = []
            green_dir = renders_dir / "green_pages"
            for page_i, offset in enumerate(range(0, len(green_frames), green_tile_count)):
                chunk_f = green_frames[offset : offset + green_tile_count]
                page_entries = [(f, decoded_frames[f], candidate_boxes_by_frame[f]) for f in chunk_f]
                p_path = green_dir / f"{sid}_g{page_i:03d}.png"
                p_meta = _render_green_contact_sheet(sid, page_i, page_entries, p_path)
                green_pages_meta.append(p_meta)
                for f in chunk_f:
                    frame_catalog[str(f)]["renders"]["green_page_path"] = str(p_path)

            # 6B) Yellow & Red full frames + 3-panel high-risk triplets
            precision_frames = sorted(red_frames + yellow_frames)
            for f in precision_frames:
                fc = frame_catalog[str(f)]
                cands = candidate_boxes_by_frame[f]
                hr = hr_by_frame[f]
                if fc["bucket"] == "red":
                    if hr["high_risk_box_indices"]:
                        t_indices = list(hr["high_risk_box_indices"])
                    else:
                        # Severe QA red frame (e.g. duplicate / HUD / class anomaly): audit all candidate boxes
                        t_indices = list(range(min(len(cands), 16)))
                else:
                    # Yellow frame: render triplets for low-conf boxes or geometry/overlap warnings
                    low_conf_idxs = [
                        i
                        for i, b in enumerate(cands)
                        if 0.0 < float(b.get("conf", 1.0)) < LOW_CONF_THRESHOLD
                    ]
                    if low_conf_idxs:
                        t_indices = low_conf_idxs
                    elif any(
                        r.startswith(("QA-05B", "QA-05C", "QA-03B")) for r in fc["qa_secondary_rules"]
                    ):
                        t_indices = list(range(min(len(cands), 12)))
                    else:
                        t_indices = []

                r_assets = _render_precision_frame_assets(
                    sample_id=sid,
                    frame_idx=f,
                    frame_bgr=decoded_frames[f],
                    boxes=cands,
                    bucket=fc["bucket"],
                    triggers=fc["triggers"],
                    triplet_box_indices=t_indices,
                    hr_report=hr,
                    store=store,
                    renders_dir=renders_dir,
                    formation_header_path=formation_header_path,
                )
                fc["renders"].update(r_assets)
                triplets_count_sample += len(r_assets["triplets"])

            # 7) Build shards strictly along sample_id boundaries (with +-2 frame context metadata)
            sample_shard_ids: List[str] = []

            # 7A) Green shards
            pages_per_green_shard = max(1, shard_max_frames // green_tile_count)
            for gs_i, p_off in enumerate(range(0, len(green_pages_meta), pages_per_green_shard)):
                sub_pages = green_pages_meta[p_off : p_off + pages_per_green_shard]
                shard_f_list = [f for pm in sub_pages for f in pm["frame_indices"]]
                shard_id = f"green_{sid}_{gs_i:03d}"
                outbox_path = outbox_dir / f"{shard_id}.jsonl"
                status = "done" if (resume and _is_valid_completed_jsonl(outbox_path, shard_f_list)) else "pending"

                shard_doc = {
                    "shard_id": shard_id,
                    "sample_id": sid,
                    "bucket": "green",
                    "width": store.width,
                    "height": store.height,
                    "formation_main": main_names,
                    "formation_support": support_names,
                    "enemy_formation": enemy_formation,
                    "has_enemy_students": has_enemy_students,
                    "formation_header_path": formation_header_path,
                    "yolo_classes": list(store.yolo_class_names),
                    "sample_qa_warnings": sample_qa_warnings,
                    "window_start": min(shard_f_list),
                    "window_end": max(shard_f_list),
                    "context_before_frames": _build_adjacent_context(store, min(shard_f_list)),
                    "context_after_frames": _build_adjacent_context(store, max(shard_f_list)),
                    "frame_indices": shard_f_list,
                    "pages": sub_pages,
                    "frames": [
                        {
                            "frame_idx": f,
                            "hud_phase": frame_catalog[str(f)]["hud_phase"],
                            "candidate_boxes": frame_catalog[str(f)]["candidate_boxes"],
                            "bars_count": frame_catalog[str(f)]["bars_count"],
                            "bodies_count": frame_catalog[str(f)]["bodies_count"],
                        }
                        for f in shard_f_list
                    ],
                }
                shard_path = shards_dir / f"{shard_id}.json"
                _atomic_write_json(shard_path, shard_doc)
                meta_entry = {
                    "shard_id": shard_id,
                    "sample_id": sid,
                    "bucket": "green",
                    "status": status,
                    "frame_count": len(shard_f_list),
                    "page_count": len(sub_pages),
                    "frame_indices": shard_f_list,
                    "shard_path": str(shard_path),
                    "outbox_path": str(outbox_path),
                }
                all_shards.append(meta_entry)
                sample_shard_ids.append(shard_id)
                totals["green_shards"] += 1
                totals["shards_done_resumed" if status == "done" else "shards_pending"] += 1

            # 7B) Precision shards (red + yellow in contiguous frame windows)
            for ps_i, f_off in enumerate(range(0, len(precision_frames), precision_shard_max)):
                chunk_f = precision_frames[f_off : f_off + precision_shard_max]
                shard_id = f"prec_{sid}_{ps_i:03d}"
                outbox_path = outbox_dir / f"{shard_id}.jsonl"
                status = "done" if (resume and _is_valid_completed_jsonl(outbox_path, chunk_f)) else "pending"

                shard_frames_payload = []
                for f in chunk_f:
                    fc = frame_catalog[str(f)]
                    shard_frames_payload.append(
                        {
                            "frame_idx": f,
                            "entity_id": fc["entity_id"],
                            "bucket": fc["bucket"],
                            "hud_phase": fc["hud_phase"],
                            "triggers": fc["triggers"],
                            "high_risk_triggers": fc["high_risk_triggers"],
                            "qa_severe_rules": fc["qa_severe_rules"],
                            "qa_secondary_rules": fc["qa_secondary_rules"],
                            "candidate_boxes": fc["candidate_boxes"],
                            "renders": fc["renders"],
                            "adjacent_context": _build_adjacent_context(store, f),
                        }
                    )

                shard_doc = {
                    "shard_id": shard_id,
                    "sample_id": sid,
                    "bucket": "precision",
                    "width": store.width,
                    "height": store.height,
                    "formation_main": main_names,
                    "formation_support": support_names,
                    "enemy_formation": enemy_formation,
                    "has_enemy_students": has_enemy_students,
                    "formation_header_path": formation_header_path,
                    "yolo_classes": list(store.yolo_class_names),
                    "sample_qa_warnings": sample_qa_warnings,
                    "window_start": min(chunk_f),
                    "window_end": max(chunk_f),
                    "context_before_frames": _build_adjacent_context(store, min(chunk_f)),
                    "context_after_frames": _build_adjacent_context(store, max(chunk_f)),
                    "frame_indices": chunk_f,
                    "frames": shard_frames_payload,
                }
                shard_path = shards_dir / f"{shard_id}.json"
                _atomic_write_json(shard_path, shard_doc)
                meta_entry = {
                    "shard_id": shard_id,
                    "sample_id": sid,
                    "bucket": "precision",
                    "status": status,
                    "frame_count": len(chunk_f),
                    "red_count": sum(1 for f in chunk_f if frame_catalog[str(f)]["bucket"] == "red"),
                    "yellow_count": sum(1 for f in chunk_f if frame_catalog[str(f)]["bucket"] == "yellow"),
                    "frame_indices": chunk_f,
                    "shard_path": str(shard_path),
                    "outbox_path": str(outbox_path),
                }
                all_shards.append(meta_entry)
                sample_shard_ids.append(shard_id)
                totals["precision_shards"] += 1
                totals["shards_done_resumed" if status == "done" else "shards_pending"] += 1

            manifest_samples[sid] = {
                "sample_id": sid,
                "frame_count": store.frame_count,
                "width": store.width,
                "height": store.height,
                "slot_count": store.slot_count,
                "labels_sha256": labels_sha,
                "review_sha256": review_sha,
                "formation": list(store.formation),
                "formation_main": main_names,
                "formation_support": support_names,
                "enemy_formation": enemy_formation,
                "has_enemy_students": has_enemy_students,
                "battle_type": str(getattr(store, "battle_type", None) or store.metadata.get("battle_type") or ""),
                "scene_tags": list(getattr(store, "scene_tags", ()) or store.metadata.get("scene_tags") or ()),
                "formation_header_path": formation_header_path,
                "yolo_classes": list(store.yolo_class_names),
                "sample_qa_warnings": sample_qa_warnings,
                "counts": {
                    "eligible_frames": len(valid_selected_frames),
                    "dropped_frames_excluded": dropped_cnt,
                    "duplicate_frames_excluded": dup_cnt,
                    "protected_frames_excluded": protected_cnt,
                    "green": len(green_frames),
                    "yellow": len(yellow_frames),
                    "red": len(red_frames),
                    "green_pages": len(green_pages_meta),
                    "triplets_rendered": triplets_count_sample,
                },
                "shard_ids": sample_shard_ids,
                "frames": frame_catalog,
            }

            totals["samples_planned"] += 1
            totals["eligible_frames"] += len(valid_selected_frames)
            totals["dropped_frames_excluded"] += dropped_cnt
            totals["duplicate_frames_excluded"] += dup_cnt
            totals["protected_frames_excluded"] += protected_cnt
            totals["green_frames"] += len(green_frames)
            totals["yellow_frames"] += len(yellow_frames)
            totals["red_frames"] += len(red_frames)
            totals["green_pages"] += len(green_pages_meta)
            totals["triplets_rendered"] += triplets_count_sample

        manifest = {
            "schema": "baas.batch_workflow_manifest.v1",
            "created_at": _utc_now_iso(),
            "battle_root": str(battle_root),
            "work_dir": str(work_dir),
            "options": {
                "shard_max_frames": shard_max_frames,
                "precision_shard_max_frames": precision_shard_max,
                "green_tile_count": green_tile_count,
                "frame_limit_per_sample": frame_limit,
                "run_prelabel": run_prelabel,
                "resume": resume,
                "sample_strategy": sample_strategy,
            },
            "totals": dict(totals),
            "skipped_samples": skipped_samples,
            "samples": manifest_samples,
            "shards": all_shards,
            "verify_shards": [],
        }
        manifest_path = work_dir / "manifest.json"
        _atomic_write_json(manifest_path, manifest)

        return {
            "status": "ok",
            "command": "plan",
            "manifest_path": str(manifest_path),
            "battle_root": str(battle_root),
            "work_dir": str(work_dir),
            "totals": dict(totals),
            "skipped_samples": skipped_samples,
            "shards": all_shards,
        }
    finally:
        workspace.close_all()


# ---------------------------------------------------------------------------
# Subcommand 2: `render-escalated`
# ---------------------------------------------------------------------------


def _load_escalated_items(raw_arg: str) -> List[Dict[str, Any]]:
    p = Path(raw_arg)
    if p.is_file():
        loaded = json.loads(p.read_text(encoding="utf-8"))
    else:
        loaded = json.loads(raw_arg)
    if isinstance(loaded, dict):
        items = loaded.get("escalated") or loaded.get("escalated_frames") or loaded.get("items") or []
    elif isinstance(loaded, list):
        items = loaded
    else:
        raise ValueError("escalated-json must be a JSON array or object containing 'escalated'/'items'.")
    out: List[Dict[str, Any]] = []
    for it in items:
        if not isinstance(it, Mapping):
            continue
        sid = str(it.get("sample_id") or "").strip()
        f_idx = it.get("frame_idx")
        if not sid or isinstance(f_idx, bool) or not isinstance(f_idx, int) or f_idx < 0:
            continue
        out.append(
            {
                "sample_id": sid,
                "frame_idx": int(f_idx),
                "reason_code": str(it.get("reason_code") or "green_escalated"),
                "reason": str(it.get("reason") or ""),
            }
        )
    return out


def cmd_render_escalated(ns: argparse.Namespace) -> Dict[str, Any]:
    work_dir = Path(ns.work_dir).expanduser().resolve()
    manifest_path = work_dir / "manifest.json"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"manifest.json not found in {work_dir}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

    battle_root = Path(ns.battle_root or manifest["battle_root"]).expanduser().resolve()
    renders_dir = work_dir / "renders"
    shards_dir = work_dir / "shards"
    outbox_dir = work_dir / "outbox"
    resume = bool(ns.resume)
    precision_cap = max(
        1,
        int(ns.precision_shard_max_frames or manifest.get("options", {}).get("precision_shard_max_frames", 30)),
    )

    items = _load_escalated_items(ns.escalated_json)
    by_sample: Dict[str, Dict[int, Dict[str, Any]]] = {}
    for it in items:
        by_sample.setdefault(it["sample_id"], {})[it["frame_idx"]] = it

    workspace = BattleDatasetWorkspace(battle_root)
    new_shards: List[Dict[str, Any]] = []
    skipped_protected: List[Dict[str, Any]] = []
    rendered_frames_total = 0
    triplets_total = 0

    try:
        # Remove previous escalated shards for deterministic re-runs on the same work_dir
        existing_non_esc = [s for s in manifest.get("shards", []) if not str(s.get("shard_id", "")).startswith("esc_")]

        for sid in sorted(by_sample.keys()):
            if sid not in manifest.get("samples", {}):
                continue
            s_meta = manifest["samples"][sid]
            store = workspace.get_sample_store(sid)
            if not store.has_local_mcap:
                continue

            valid_entries: List[Dict[str, Any]] = []
            for f_idx in sorted(by_sample[sid].keys()):
                if not (0 <= f_idx < store.frame_count):
                    continue
                if store.ref_frame is not None and int(store.ref_frame[f_idx]) < 0:
                    continue
                src_code = int(store.label_source[f_idx])
                if src_code in PROTECTED_LABEL_SOURCES:
                    skipped_protected.append({"sample_id": sid, "frame_idx": f_idx, "label_source": src_code})
                    continue

                img = store.read_frame_bgr(f_idx)
                if img is None:
                    continue

                fc = s_meta.get("frames", {}).get(str(f_idx))
                if fc is not None:
                    cands = list(fc.get("candidate_boxes") or ())
                else:
                    cands = []
                    b0, b1 = int(store.yolo_box_offset[f_idx]), int(store.yolo_box_offset[f_idx + 1])
                    for bi in range(b0, b1):
                        cid = int(store.yolo_cls[bi])
                        cname = (
                            store.yolo_class_names[cid] if 0 <= cid < len(store.yolo_class_names) else f"class_{cid}"
                        )
                        cands.append(
                            _box_to_canonical_dict(
                                {
                                    "cls_id": cid,
                                    "cls_name": cname,
                                    "cx": float(store.yolo_cx[bi]),
                                    "cy": float(store.yolo_cy[bi]),
                                    "w": float(store.yolo_w[bi]),
                                    "h": float(store.yolo_h[bi]),
                                    "conf": float(store.yolo_conf[bi]) if bi < len(store.yolo_conf) else 1.0,
                                },
                                store.width,
                                store.height,
                                store.yolo_class_names,
                            )
                        )

                hr = detect_high_risk_review_targets(img, cands, frame_idx=f_idx)
                esc_info = by_sample[sid][f_idx]
                triggers = sorted(set(hr["triggered_rules"]) | {"GREEN_ESCALATED", esc_info["reason_code"]})
                t_indices = list(range(min(len(cands), 16)))

                r_assets = _render_precision_frame_assets(
                    sample_id=sid,
                    frame_idx=f_idx,
                    frame_bgr=img,
                    boxes=cands,
                    bucket="escalated",
                    triggers=triggers,
                    triplet_box_indices=t_indices,
                    hr_report=hr,
                    store=store,
                    renders_dir=renders_dir,
                    formation_header_path=s_meta.get("formation_header_path"),
                )
                triplets_total += len(r_assets["triplets"])
                rendered_frames_total += 1

                if fc is not None:
                    fc["escalated_from_green"] = True
                    fc["escalation_reason_code"] = esc_info["reason_code"]
                    fc["renders"].update(r_assets)
                else:
                    s_meta.setdefault("frames", {})[str(f_idx)] = {
                        "frame_idx": f_idx,
                        "entity_id": int(store.ref_frame[f_idx]) if store.ref_frame is not None else f_idx,
                        "label_source": src_code,
                        "hud_phase": classify_combat_frame_bgr(img),
                        "bucket": "escalated",
                        "candidate_source": "labels_pb",
                        "candidate_boxes": cands,
                        "triggers": triggers,
                        "high_risk_triggers": list(hr["triggered_rules"]),
                        "renders": r_assets,
                        "escalated_from_green": True,
                    }

                valid_entries.append(
                    {
                        "frame_idx": f_idx,
                        "entity_id": int(store.ref_frame[f_idx]) if store.ref_frame is not None else f_idx,
                        "bucket": "escalated",
                        "hud_phase": classify_combat_frame_bgr(img),
                        "triggers": triggers,
                        "high_risk_triggers": list(hr["triggered_rules"]),
                        "escalation_reason_code": esc_info["reason_code"],
                        "candidate_boxes": cands,
                        "renders": r_assets,
                        "adjacent_context": _build_adjacent_context(store, f_idx),
                    }
                )

            for esc_i, offset in enumerate(range(0, len(valid_entries), precision_cap)):
                chunk_entries = valid_entries[offset : offset + precision_cap]
                chunk_f = [e["frame_idx"] for e in chunk_entries]
                shard_id = f"esc_{sid}_{esc_i:03d}"
                outbox_path = outbox_dir / f"{shard_id}.jsonl"
                status = "done" if (resume and _is_valid_completed_jsonl(outbox_path, chunk_f)) else "pending"

                shard_doc = {
                    "shard_id": shard_id,
                    "sample_id": sid,
                    "bucket": "escalated",
                    "width": store.width,
                    "height": store.height,
                    "formation_main": s_meta.get("formation_main", []),
                    "formation_support": s_meta.get("formation_support", []),
                    "enemy_formation": s_meta.get("enemy_formation", []),
                    "has_enemy_students": bool(s_meta.get("has_enemy_students", False)),
                    "formation_header_path": s_meta.get("formation_header_path"),
                    "yolo_classes": s_meta.get("yolo_classes", list(store.yolo_class_names)),
                    "sample_qa_warnings": s_meta.get("sample_qa_warnings", []),
                    "window_start": min(chunk_f),
                    "window_end": max(chunk_f),
                    "context_before_frames": _build_adjacent_context(store, min(chunk_f)),
                    "context_after_frames": _build_adjacent_context(store, max(chunk_f)),
                    "frame_indices": chunk_f,
                    "frames": chunk_entries,
                }
                shard_path = shards_dir / f"{shard_id}.json"
                _atomic_write_json(shard_path, shard_doc)
                meta_entry = {
                    "shard_id": shard_id,
                    "sample_id": sid,
                    "bucket": "escalated",
                    "status": status,
                    "frame_count": len(chunk_f),
                    "frame_indices": chunk_f,
                    "shard_path": str(shard_path),
                    "outbox_path": str(outbox_path),
                }
                new_shards.append(meta_entry)
                if shard_id not in s_meta.get("shard_ids", []):
                    s_meta.setdefault("shard_ids", []).append(shard_id)

        manifest["shards"] = existing_non_esc + new_shards
        manifest.setdefault("totals", {})["escalated_frames"] = rendered_frames_total
        manifest["totals"]["escalated_shards"] = len(new_shards)
        manifest["totals"]["escalated_triplets_rendered"] = triplets_total
        _atomic_write_json(manifest_path, manifest)

        return {
            "status": "ok",
            "command": "render-escalated",
            "rendered_frames": rendered_frames_total,
            "triplets_rendered": triplets_total,
            "skipped_protected": skipped_protected,
            "escalated_shards": new_shards,
        }
    finally:
        workspace.close_all()


# ---------------------------------------------------------------------------
# Subcommand 3: `select-verify`
# ---------------------------------------------------------------------------


def _load_outbox_index(outbox_dir: Path) -> Dict[Tuple[str, int], Dict[str, Any]]:
    """Load all `outbox/*.jsonl` records; precision/escalated entries supersede green entries."""
    indexed: Dict[Tuple[str, int], Dict[str, Any]] = {}
    if not outbox_dir.is_dir():
        return indexed

    priority_by_bucket = {"green": 1, "precision": 2, "escalated": 3}
    for jsonl_path in sorted(outbox_dir.glob("*.jsonl")):
        try:
            records = _read_jsonl(jsonl_path)
        except ValueError:
            continue
        for rec in records:
            sid = str(rec.get("sample_id") or "").strip()
            f_idx = rec.get("frame_idx")
            if not sid or isinstance(f_idx, bool) or not isinstance(f_idx, int):
                continue
            bucket = str(rec.get("bucket") or ("green" if jsonl_path.stem.startswith("green_") else "precision"))
            prio = priority_by_bucket.get(bucket, 2)
            key = (sid, int(f_idx))
            prev = indexed.get(key)
            if prev is None or prio >= int(prev.get("_priority", 0)):
                copy_rec = dict(rec)
                copy_rec["_priority"] = prio
                copy_rec["_source_file"] = jsonl_path.name
                indexed[key] = copy_rec
    return indexed


def _sanitize_box_for_verify(box: Mapping[str, Any], width: int, height: int, class_names: Sequence[str]) -> Dict[str, Any]:
    """Return strictly geometric + class box representation with zero prose fields."""
    norm = _box_to_canonical_dict(box, width, height, class_names)
    return {
        "cls_name": norm["cls_name"],
        "cx": norm["cx"],
        "cy": norm["cy"],
        "w": norm["w"],
        "h": norm["h"],
        "xyxy": norm["xyxy"],
    }


def cmd_select_verify(ns: argparse.Namespace) -> Dict[str, Any]:
    work_dir = Path(ns.work_dir).expanduser().resolve()
    manifest_path = work_dir / "manifest.json"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"manifest.json not found in {work_dir}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

    sample_rate = float(ns.verify_pass_sample_rate)
    if not (0.0 <= sample_rate <= 1.0):
        raise ValueError(f"verify-pass-sample-rate must be in [0, 1], got {sample_rate}")
    seed = int(ns.seed)
    shard_cap = max(1, min(25, int(ns.verify_shard_max_frames)))
    resume = bool(ns.resume)

    outbox_dir = work_dir / "outbox"
    verify_shards_dir = work_dir / "verify_shards"
    verified_dir = work_dir / "verified"
    verify_overlays_dir = work_dir / "renders" / "verify_overlays"
    for d in (verify_shards_dir, verified_dir):
        d.mkdir(parents=True, exist_ok=True)

    if not resume:
        _unlink_glob(verify_shards_dir, "*.json")
        _unlink_glob(verified_dir, "*.jsonl")

    outbox_index = _load_outbox_index(outbox_dir)

    # Optionally open workspace to render updated proposed-box overlays when Stage 1 edited boxes.
    battle_root = Path(manifest["battle_root"]).expanduser().resolve()
    workspace: Optional[BattleDatasetWorkspace] = None
    if battle_root.is_dir():
        workspace = BattleDatasetWorkspace(battle_root)

    try:
        selected_by_sample: Dict[str, List[Dict[str, Any]]] = {}
        red_pass_pool_by_sample: Dict[str, List[Tuple[int, Dict[str, Any], Dict[str, Any], Dict[str, Any]]]] = {}
        stats = Counter(
            {
                "precision_frames_inspected": 0,
                "selected_total": 0,
                "selected_box_deletion": 0,
                "selected_large_shift_gt_6px": 0,
                "selected_box_added": 0,
                "selected_class_changed": 0,
                "selected_uncertain": 0,
                "selected_red_pass_sample": 0,
                "red_pass_pool_size": 0,
                "verify_shards_total": 0,
                "verify_shards_done_resumed": 0,
                "verify_shards_pending": 0,
            }
        )

        samples_map = manifest.get("samples") or {}
        for (sid, f_idx), rec in sorted(outbox_index.items()):
            # Only precision / escalated outbox records enter Stage 2 selection
            if int(rec.get("_priority", 0)) < 2:
                continue
            s_meta = samples_map.get(sid)
            if not s_meta:
                continue
            fc = (s_meta.get("frames") or {}).get(str(f_idx))
            if not fc:
                continue

            stats["precision_frames_inspected"] += 1
            width = int(s_meta.get("width", 1280))
            height = int(s_meta.get("height", 720))
            class_names = list(s_meta.get("yolo_classes") or ())
            before_boxes = list(fc.get("candidate_boxes") or ())
            raw_after = rec.get("boxes")
            after_boxes = list(raw_after) if isinstance(raw_after, list) else list(before_boxes)
            decision = str(rec.get("decision") or "pass").strip().lower()

            diff = _compare_frame_boxes(before_boxes, after_boxes, width, height)
            reasons: List[str] = []

            if diff["deleted_count"] > 0 or decision == "delete":
                reasons.append("box_deletion")
                stats["selected_box_deletion"] += 1
            if diff["max_edge_delta_px"] > LARGE_SHIFT_PX_THRESHOLD:
                reasons.append("large_shift_gt_6px")
                stats["selected_large_shift_gt_6px"] += 1
            if diff["added_count"] > 0:
                reasons.append("box_added")
                stats["selected_box_added"] += 1
            if diff["class_changed_count"] > 0:
                reasons.append("class_changed")
                stats["selected_class_changed"] += 1
            if diff["malformed_after_count"] > 0:
                reasons.append("malformed_box")
            if decision == "uncertain" or bool(rec.get("uncertain", False)):
                reasons.append("uncertain")
                stats["selected_uncertain"] += 1

            if reasons:
                selected_by_sample.setdefault(sid, []).append(
                    {
                        "frame_idx": f_idx,
                        "select_reasons": reasons,
                        "diff": diff,
                        "before_boxes": before_boxes,
                        "after_boxes": after_boxes,
                        "fc": fc,
                    }
                )
            elif fc.get("bucket") == "red" and decision == "pass":
                stats["red_pass_pool_size"] += 1
                red_pass_pool_by_sample.setdefault(sid, []).append((f_idx, fc, before_boxes, after_boxes, diff))

        # Stratified deterministic sampling of red-bucket `pass` frames (per sample_id, fixed seed)
        rng = random.Random(seed)
        for sid in sorted(red_pass_pool_by_sample.keys()):
            pool = sorted(red_pass_pool_by_sample[sid], key=lambda item: item[0])
            if not pool or sample_rate <= 0.0:
                continue
            k = min(len(pool), max(1, math.ceil(len(pool) * sample_rate)))
            picked = sorted(rng.sample(pool, k), key=lambda item: item[0])
            for f_idx, fc, before_boxes, after_boxes, diff in picked:
                stats["selected_red_pass_sample"] += 1
                selected_by_sample.setdefault(sid, []).append(
                    {
                        "frame_idx": f_idx,
                        "select_reasons": ["red_pass_stratified_sample"],
                        "diff": diff,
                        "before_boxes": before_boxes,
                        "after_boxes": after_boxes,
                        "fc": fc,
                    }
                )

        # Build isolated anti-anchoring verify shards (<= 25 frames per shard, ZERO Stage 1 text reasoning!)
        verify_shards_meta: List[Dict[str, Any]] = []
        for sid in sorted(selected_by_sample.keys()):
            s_meta = samples_map[sid]
            width = int(s_meta.get("width", 1280))
            height = int(s_meta.get("height", 720))
            class_names = list(s_meta.get("yolo_classes") or ())
            entries = sorted(selected_by_sample[sid], key=lambda x: x["frame_idx"])
            stats["selected_total"] += len(entries)

            store: Optional[ColumnarSampleStore] = None
            if workspace is not None:
                try:
                    store = workspace.get_sample_store(sid)
                except AnnotatorError:
                    store = None

            for vs_i, offset in enumerate(range(0, len(entries), shard_cap)):
                chunk = entries[offset : offset + shard_cap]
                chunk_frames_out: List[Dict[str, Any]] = []
                chunk_f_ids: List[int] = []

                for item in chunk:
                    f_idx = int(item["frame_idx"])
                    chunk_f_ids.append(f_idx)
                    fc = item["fc"]
                    renders = fc.get("renders") or {}
                    cand_clean = [_sanitize_box_for_verify(b, width, height, class_names) for b in item["before_boxes"]]
                    prop_clean: List[Dict[str, Any]] = []
                    for b in item["after_boxes"]:
                        try:
                            prop_clean.append(_sanitize_box_for_verify(b, width, height, class_names))
                        except (ValueError, KeyError, TypeError, AttributeError):
                            # Preserve invalid box metadata cleanly without crashing overlay rendering.
                            if isinstance(b, Mapping):
                                prop_clean.append(
                                    {
                                        "cls_name": str(b.get("cls_name") or ""),
                                        "xyxy": b.get("xyxy"),
                                        "cx": b.get("cx"),
                                        "cy": b.get("cy"),
                                        "w": b.get("w"),
                                        "h": b.get("h"),
                                    }
                                )
                            else:
                                prop_clean.append({"cls_name": "", "raw_invalid": repr(b)})

                    # Render proposed-boxes overlay for visual comparison if Stage 1 changed boxes
                    proposed_overlay_path: Optional[str] = None
                    if item["diff"]["boxes_changed"] and store is not None and store.has_local_mcap:
                        frame_bgr = store.read_frame_bgr(f_idx)
                        if frame_bgr is not None:
                            vo_path = verify_overlays_dir / f"{sid}_f{f_idx:06d}_proposed.png"
                            _render_full_overlay_png(
                                frame_bgr,
                                prop_clean,
                                vo_path,
                                banner_text=f"VERIFY {sid} | f={f_idx} | proposed={len(prop_clean)} (before={len(cand_clean)})",
                            )
                            proposed_overlay_path = str(vo_path)

                    # STRICT ANTI-ANCHORING PAYLOAD: ONLY paths, geometry, and deterministic tags.
                    triplet_paths = [
                        {
                            "box_idx": t.get("box_idx"),
                            "cls_name": t.get("cls_name"),
                            "target_xyxy": t.get("target_xyxy"),
                            "triplet_path": t.get("triplet_path"),
                            "adjacent_triplet_path": t.get("adjacent_triplet_path"),
                        }
                        for t in (renders.get("triplets") or ())
                    ]
                    chunk_frames_out.append(
                        {
                            "frame_idx": f_idx,
                            "bucket": fc.get("bucket"),
                            "hud_phase": fc.get("hud_phase"),
                            "select_reasons": list(item["select_reasons"]),
                            "diff_summary": {
                                "before_count": item["diff"]["before_count"],
                                "after_count": item["diff"]["after_count"],
                                "deleted_count": item["diff"]["deleted_count"],
                                "added_count": item["diff"]["added_count"],
                                "class_changed_count": item["diff"]["class_changed_count"],
                                "max_edge_delta_px": item["diff"]["max_edge_delta_px"],
                            },
                            "candidate_boxes": cand_clean,
                            "proposed_boxes": prop_clean,
                            "renders": {
                                "raw_path": renders.get("raw_path"),
                                "candidate_overlay_path": renders.get("overlay_path"),
                                "proposed_overlay_path": proposed_overlay_path,
                                "formation_header_path": renders.get("formation_header_path"),
                                "triplets": triplet_paths,
                            },
                        }
                    )

                v_shard_id = f"verify_{sid}_{vs_i:03d}"
                v_shard_path = verify_shards_dir / f"{v_shard_id}.json"
                v_out_path = verified_dir / f"{v_shard_id}.jsonl"
                status = "done" if (resume and _is_valid_completed_jsonl(v_out_path, chunk_f_ids)) else "pending"

                v_shard_doc = {
                    "verify_shard_id": v_shard_id,
                    "sample_id": sid,
                    "width": width,
                    "height": height,
                    "formation_main": s_meta.get("formation_main", []),
                    "formation_support": s_meta.get("formation_support", []),
                    "enemy_formation": s_meta.get("enemy_formation", []),
                    "has_enemy_students": bool(s_meta.get("has_enemy_students", False)),
                    "formation_header_path": s_meta.get("formation_header_path"),
                    "yolo_classes": class_names,
                    "frame_indices": chunk_f_ids,
                    "frames": chunk_frames_out,
                }
                _atomic_write_json(v_shard_path, v_shard_doc)

                verify_shards_meta.append(
                    {
                        "verify_shard_id": v_shard_id,
                        "sample_id": sid,
                        "status": status,
                        "frame_count": len(chunk_f_ids),
                        "frame_indices": chunk_f_ids,
                        "shard_path": str(v_shard_path),
                        "verified_path": str(v_out_path),
                    }
                )
                stats["verify_shards_total"] += 1
                stats["verify_shards_done_resumed" if status == "done" else "verify_shards_pending"] += 1

        manifest["verify_shards"] = verify_shards_meta
        manifest["verify_selection_stats"] = dict(stats)
        _atomic_write_json(manifest_path, manifest)

        return {
            "status": "ok",
            "command": "select-verify",
            "stats": dict(stats),
            "verify_shards": verify_shards_meta,
        }
    finally:
        if workspace is not None:
            workspace.close_all()


# ---------------------------------------------------------------------------
# Subcommand 4: `merge`
# ---------------------------------------------------------------------------


def _load_verified_index(verified_dir: Path) -> Dict[Tuple[str, int], Dict[str, Any]]:
    indexed: Dict[Tuple[str, int], Dict[str, Any]] = {}
    if not verified_dir.is_dir():
        return indexed
    for jsonl_path in sorted(verified_dir.glob("*.jsonl")):
        try:
            records = _read_jsonl(jsonl_path)
        except ValueError:
            continue
        for rec in records:
            sid = str(rec.get("sample_id") or "").strip()
            f_idx = rec.get("frame_idx")
            if not sid or isinstance(f_idx, bool) or not isinstance(f_idx, int):
                continue
            copy_rec = dict(rec)
            copy_rec["_source_file"] = jsonl_path.name
            indexed[(sid, int(f_idx))] = copy_rec
    return indexed


def _call_mcp_tool_auto_transport(
    battle_root: Path,
    workspace: BattleDatasetWorkspace,
    tool_name: str,
    tool_args: Dict[str, Any],
) -> Tuple[Dict[str, Any], str]:
    """Call MCP tool via live daemon HTTP proxy if active on the same battle_root, else local FileLock."""
    proxy_url = _discover_live_daemon_mcp_url(battle_root)
    if proxy_url is not None:
        import httpx

        rpc_req = {
            "jsonrpc": "2.0",
            "id": "batch-merge-1",
            "method": "tools/call",
            "params": {"name": tool_name, "arguments": tool_args},
        }
        try:
            with httpx.Client(trust_env=False, timeout=180.0) as client:
                r = client.post(proxy_url, json=rpc_req)
                if r.status_code != 200:
                    raise AnnotatorError("DAEMON_HTTP_ERROR", f"Daemon returned HTTP {r.status_code}", exit_code=3)
                body = r.json()
        except AnnotatorError:
            raise
        except (httpx.HTTPError, ValueError) as exc:
            # Never replay a write locally after daemon failure (the daemon may already have committed).
            raise AnnotatorError(
                "DAEMON_UNAVAILABLE",
                f"Annotator daemon request failed ({exc}); reload revisions before retrying.",
                exit_code=3,
            ) from exc

        if not isinstance(body, Mapping):
            raise AnnotatorError("DAEMON_INVALID_RESPONSE", "Daemon returned non-object JSON-RPC payload.", exit_code=3)
        if body.get("error") is not None:
            err = body["error"]
            msg = err.get("message") if isinstance(err, Mapping) else str(err)
            raise AnnotatorError(
                "DAEMON_RPC_ERROR",
                f"Daemon JSON-RPC error: {msg}",
                exit_code=3,
                details=dict(err) if isinstance(err, Mapping) else {"raw_error": err},
            )
        if "result" not in body or not isinstance(body["result"], Mapping):
            raise AnnotatorError("DAEMON_INVALID_RESPONSE", "Daemon JSON-RPC response missing 'result'.", exit_code=3)
        rpc_res = body["result"]
        raw_sc = rpc_res.get("structuredContent")
        sc = dict(raw_sc) if isinstance(raw_sc, Mapping) else {}
        if rpc_res.get("isError"):
            raise AnnotatorError(
                str(sc.get("code") or sc.get("error") or "DAEMON_TOOL_ERROR"),
                str(sc.get("message") or "Daemon tool call failed."),
                exit_code=3,
                details=sc.get("details") if isinstance(sc.get("details"), Mapping) else None,
            )
        return sc, "daemon_http_proxy"

    dispatcher = McpToolDispatcher(workspace, enforce_lease=False, use_filelock=True)
    res, _ = dispatcher.call_tool(tool_name, tool_args)
    return res, "local_filelock"


def _validate_operations_with_isolation(
    ad: _SampleAdapter,
    ops_with_meta: Sequence[Tuple[Dict[str, Any], Dict[str, Any]]],
    mains: Sequence[str],
    catalog: Any,
    *,
    enemy_formation: Optional[Sequence[str]] = None,
    has_enemy_students: Optional[bool] = None,
) -> Tuple[List[Tuple[Dict[str, Any], Dict[str, Any], Dict[str, Any]]], List[Dict[str, Any]]]:
    """Validate operations via `audit_frames(..., validate=True)`, isolating invalid frames cleanly."""
    valid_items: List[Tuple[Dict[str, Any], Dict[str, Any], Dict[str, Any]]] = []
    rejected_items: List[Dict[str, Any]] = []

    def _validate_single(op: Dict[str, Any], meta: Dict[str, Any]) -> None:
        try:
            res = audit_frames(
                ad,
                {"operations": [op]},
                mains,
                validate=True,
                catalog=catalog,
                enemy_formation=enemy_formation,
                has_enemy_students=has_enemy_students,
            )
            row = res["frames"][0]
            flags = list(row.get("flags") or ())
            if "PROTECTED" in flags:
                rejected_items.append(
                    {
                        "sample_id": ad.sample_id,
                        "frame_idx": op["frame_idx"],
                        "reason": "HUMAN_PROTECTED",
                        "flags": flags,
                    }
                )
                return
            if "UNREGISTERED_CLASS" in flags:
                rejected_items.append(
                    {
                        "sample_id": ad.sample_id,
                        "frame_idx": op["frame_idx"],
                        "reason": "UNREGISTERED_CLASS",
                        "flags": flags,
                    }
                )
                return
            valid_items.append((op, meta, row))
        except (ValidationFailureError, AnnotatorError, ValueError) as exc:
            rejected_items.append(
                {
                    "sample_id": ad.sample_id,
                    "frame_idx": op.get("frame_idx"),
                    "reason": str(exc),
                }
            )

    for offset in range(0, len(ops_with_meta), 100):
        chunk = ops_with_meta[offset : offset + 100]
        chunk_ops = [pair[0] for pair in chunk]
        try:
            res = audit_frames(
                ad,
                {"operations": chunk_ops},
                mains,
                validate=True,
                catalog=catalog,
                enemy_formation=enemy_formation,
                has_enemy_students=has_enemy_students,
            )
            for (op, meta), row in zip(chunk, res["frames"]):
                flags = list(row.get("flags") or ())
                if "PROTECTED" in flags:
                    rejected_items.append(
                        {
                            "sample_id": ad.sample_id,
                            "frame_idx": op["frame_idx"],
                            "reason": "HUMAN_PROTECTED",
                            "flags": flags,
                        }
                    )
                elif "UNREGISTERED_CLASS" in flags:
                    rejected_items.append(
                        {
                            "sample_id": ad.sample_id,
                            "frame_idx": op["frame_idx"],
                            "reason": "UNREGISTERED_CLASS",
                            "flags": flags,
                        }
                    )
                else:
                    valid_items.append((op, meta, row))
        except (ValidationFailureError, AnnotatorError, ValueError):
            for op, meta in chunk:
                _validate_single(op, meta)

    return valid_items, rejected_items


def _render_chinese_report(summary: Mapping[str, Any]) -> str:
    """Build concise Chinese execution report (`report.md`) in UTF-8 + LF."""
    mode_label = "正式提交 (`--commit` -> `ai_review.json`)" if summary["committed"] else "只读汇总 (`dry-run`)"
    t = summary["totals"]
    lines: List[str] = [
        "# BAAS 批量多 Agent 标注流水线执行报告",
        "",
        f"- **生成时间 (UTC)**：{summary['generated_at']}",
        f"- **数据集根目录**：`{summary['battle_root']}`",
        f"- **工作目录**：`{summary['work_dir']}`",
        f"- **运行模式**：{mode_label}",
        f"- **提交通道**：`{summary['transport']}`",
        f"- **`labels.pb` 零修改核验**：`{'PASS (全部样本 SHA-256 一致)' if summary['labels_pb_untouched'] else 'WARNING'}`",
        "",
        "## 1. 全局统计",
        "",
        "| 指标 | 数量 |",
        "| --- | ---: |",
        f"| 样本总数 | {t['samples_processed']} |",
        f"| Stage 0 可审去重帧 | {t['eligible_frames']} |",
        f"| 保护帧拦截 (`HUMAN_VERIFIED` / `HUMAN_SKIP`) | {t['skipped_protected']} |",
        f"| Stage 1 已回写 Outbox 帧 | {t['outbox_frames']} |",
        f"| Stage 2 交叉复核帧 | {t['verified_frames']} |",
        f"| 复核采纳 (`approve`) | {t['verdict_approve']} |",
        f"| 复核修正 (`revise`) | {t['verdict_revise']} |",
        f"| 存疑保守保留 (`uncertain` / 删框保护) | {t['verdict_uncertain_conservative']} |",
        f"| 待人工重点关注 (`needs_human_attention`) | {t['needs_human_attention']} |",
        f"| 门禁隔离异常帧 (`rejected_frames`) | {t['rejected_frames']} |",
        f"| 生成单帧合并提案数 | {t['proposals_ready']} |",
        f"| 已原子提交提案数 | {t['proposals_committed']} |",
        "",
        "## 2. 分样本明细",
        "",
        "| 样本 ID | 绿/黄/红 | Outbox | 复核(采纳/修正/保守) | 人工关注 | 拦截保护 | 隔离异常 | 提案(就绪/提交) | 后置 QA(错/警) |",
        "| --- | --- | ---: | --- | ---: | ---: | ---: | --- | --- |",
    ]

    for sid, sm in sorted((summary.get("samples") or {}).items()):
        b = sm["buckets"]
        v = sm["verdicts"]
        qa = sm.get("qa_post_scan") or {}
        lines.append(
            f"| `{sid}` | {b['green']}/{b['yellow']}/{b['red']} | {sm['outbox_frames']} | "
            f"{v['approve']}/{v['revise']}/{v['uncertain_conservative']} | "
            f"{sm['needs_human_attention_count']} | {sm['skipped_protected_count']} | "
            f"{sm['rejected_frames_count']} | {sm['proposals_ready']}/{sm['proposals_committed']} | "
            f"{qa.get('errors', 0)}/{qa.get('warnings', 0)} |"
        )

    attn_list = summary.get("needs_human_attention_frames") or []
    lines.extend(["", "## 3. 待人工重点关注帧 (`needs_human_attention`)", ""])
    if attn_list:
        for item in attn_list[:100]:
            lines.append(
                f"- `{item['sample_id']}` `f={item['frame_idx']}` — 来源: `{item['adjudication_source']}` — {item['reason']}"
            )
        if len(attn_list) > 100:
            lines.append(f"- ... 其余 {len(attn_list) - 100} 帧详见 `summary.json`")
    else:
        lines.append("- 无。")

    rej_list = summary.get("rejected_frames") or []
    lines.extend(["", "## 4. 校验隔离异常帧 (`rejected_frames`)", ""])
    if rej_list:
        for item in rej_list[:100]:
            lines.append(f"- `{item['sample_id']}` `f={item['frame_idx']}` — {item['reason']}")
        if len(rej_list) > 100:
            lines.append(f"- ... 其余 {len(rej_list) - 100} 帧详见 `summary.json`")
    else:
        lines.append("- 无。")

    lines.append("")
    return "\n".join(lines)


def cmd_merge(ns: argparse.Namespace) -> Dict[str, Any]:
    work_dir = Path(ns.work_dir).expanduser().resolve()
    manifest_path = work_dir / "manifest.json"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"manifest.json not found in {work_dir}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

    battle_root = Path(ns.battle_root or manifest["battle_root"]).expanduser().resolve()
    commit = bool(ns.commit)
    reviewer = str(ns.reviewer or "ai-batch-workflow")
    scan_hud_pixels = bool(ns.scan_hud_pixels)

    outbox_index = _load_outbox_index(work_dir / "outbox")
    verified_index = _load_verified_index(work_dir / "verified")

    workspace = BattleDatasetWorkspace(battle_root)
    assist = AssistService(battle_root=battle_root)
    dispatcher = McpToolDispatcher(workspace, enforce_lease=False, use_filelock=True)

    try:
        samples_map = manifest.get("samples") or {}
        # Include any samples present in outbox/verified even if added externally (defensive)
        sample_ids = sorted(
            set(samples_map.keys())
            | {sid for sid, _ in outbox_index.keys()}
            | {sid for sid, _ in verified_index.keys()}
        )

        totals = Counter(
            {
                "samples_processed": 0,
                "eligible_frames": 0,
                "outbox_frames": 0,
                "verified_frames": 0,
                "verdict_approve": 0,
                "verdict_revise": 0,
                "verdict_uncertain_conservative": 0,
                "needs_human_attention": 0,
                "skipped_protected": 0,
                "rejected_frames": 0,
                "proposals_ready": 0,
                "proposals_committed": 0,
            }
        )

        per_sample_summary: Dict[str, Dict[str, Any]] = {}
        all_skipped_protected: List[Dict[str, Any]] = []
        all_rejected: List[Dict[str, Any]] = []
        all_needs_attention: List[Dict[str, Any]] = []
        transports_used: set[str] = set()
        labels_pb_untouched = True

        for sid in sample_ids:
            try:
                store = workspace.get_sample_store(sid)
            except AnnotatorError:
                continue

            # Reload on-disk labels FIRST, then capture the exact pre-merge labels.pb SHA-256
            # bound to both protection checks and optimistic CAS on commit.
            store.reload_if_changed_on_disk(global_yolo_classes=store.yolo_class_names)
            labels_sha_before = store.labels_sha256
            disk_labels_sha_now = sha256_file(store.labels_path)
            if disk_labels_sha_now != labels_sha_before:
                raise RevisionConflictError(
                    f"labels.pb changed concurrently during merge snapshot on {sid}.",
                    details={"expected_labels_sha256": labels_sha_before, "actual_labels_sha256": disk_labels_sha_now},
                )

            s_meta = samples_map.get(sid) or {}
            frames_meta = s_meta.get("frames") or {}
            s_counts = s_meta.get("counts") or {}
            width, height = store.width, store.height
            class_names = list(store.yolo_class_names)
            roles = assist.resolve_formation_roles(store.formation, class_names)
            mains = [r["name"] for r in roles if r["role"] == "main"]
            enemy_formation, has_enemy_students = _resolve_store_enemy_context(store)

            # Gather all frame indices touched in outbox or verified for this sample
            touched_frames = sorted(
                {f for s, f in outbox_index.keys() if s == sid}
                | {f for s, f in verified_index.keys() if s == sid}
            )

            sample_skipped_protected: List[Dict[str, Any]] = []
            sample_rejected: List[Dict[str, Any]] = []
            sample_attention: List[Dict[str, Any]] = []
            verdict_counts = Counter({"approve": 0, "revise": 0, "uncertain_conservative": 0})
            ops_with_meta: List[Tuple[Dict[str, Any], Dict[str, Any]]] = []
            outbox_cnt = 0
            verified_cnt = 0

            for f_idx in touched_frames:
                if not (0 <= f_idx < store.frame_count):
                    sample_rejected.append({"sample_id": sid, "frame_idx": f_idx, "reason": "FRAME_OUT_OF_RANGE"})
                    continue
                if store.ref_frame is not None and int(store.ref_frame[f_idx]) < 0:
                    sample_rejected.append({"sample_id": sid, "frame_idx": f_idx, "reason": "DROPPED_FRAME"})
                    continue

                # ABSOLUTE REDLINE: re-verify on-disk label_source immediately before staging!
                disk_src = int(store.label_source[f_idx])
                if disk_src in PROTECTED_LABEL_SOURCES:
                    entry = {"sample_id": sid, "frame_idx": f_idx, "label_source": disk_src}
                    sample_skipped_protected.append(entry)
                    continue

                s1 = outbox_index.get((sid, f_idx))
                s2 = verified_index.get((sid, f_idx))
                if s1 is not None:
                    outbox_cnt += 1
                if s2 is not None:
                    verified_cnt += 1

                # Reconstruct initial disk boxes & Stage 0 candidate boxes
                disk_boxes: List[Dict[str, Any]] = []
                b0, b1 = int(store.yolo_box_offset[f_idx]), int(store.yolo_box_offset[f_idx + 1])
                for bi in range(b0, b1):
                    cid = int(store.yolo_cls[bi])
                    cname = class_names[cid] if 0 <= cid < len(class_names) else f"class_{cid}"
                    disk_boxes.append(
                        _box_to_canonical_dict(
                            {
                                "cls_id": cid,
                                "cls_name": cname,
                                "cx": float(store.yolo_cx[bi]),
                                "cy": float(store.yolo_cy[bi]),
                                "w": float(store.yolo_w[bi]),
                                "h": float(store.yolo_h[bi]),
                                "conf": float(store.yolo_conf[bi]) if bi < len(store.yolo_conf) else 1.0,
                            },
                            width,
                            height,
                            class_names,
                        )
                    )

                fc = frames_meta.get(str(f_idx)) or {}
                before_boxes = list(fc["candidate_boxes"]) if "candidate_boxes" in fc else list(disk_boxes)

                # Adjudication logic
                s1_decision = str(s1.get("decision") or "pass").strip().lower() if s1 else "pass"
                s1_boxes = s1.get("boxes") if (s1 and isinstance(s1.get("boxes"), list)) else before_boxes
                s1_is_green_only = s1 is not None and int(s1.get("_priority", 2)) == 1 and s2 is None

                # If green-only pass and not escalated, skip creating redundant proposals unless newly prelabeled
                if (
                    s1_is_green_only
                    and s1_decision == "pass"
                    and fc.get("candidate_source") != "joint_prelabel_preview"
                ):
                    continue

                diff_s1 = _compare_frame_boxes(before_boxes, s1_boxes, width, height)
                has_del_s1 = diff_s1["deleted_count"] > 0 or s1_decision == "delete"

                adjudication_source = "stage1_precision"
                needs_human_attention = False
                attention_reason = ""
                chosen_raw_boxes: Sequence[Mapping[str, Any]] = s1_boxes

                if s2 is not None:
                    verdict = str(s2.get("verdict") or "uncertain").strip().lower()
                    del_uncertain = bool(s2.get("del_uncertain", False))
                    if verdict == "uncertain" or del_uncertain:
                        # Conservative retention: never drop boxes when uncertain or DEL is in doubt!
                        chosen_raw_boxes = before_boxes
                        adjudication_source = "conservative_keep_uncertain"
                        needs_human_attention = True
                        attention_reason = (
                            "Verifier flagged deletion doubt; boxes conservatively retained."
                            if del_uncertain
                            else "Verifier marked frame uncertain; original boxes conservatively retained."
                        )
                        verdict_counts["uncertain_conservative"] += 1
                    elif verdict == "revise":
                        v_boxes = s2.get("boxes")
                        if isinstance(v_boxes, list):
                            chosen_raw_boxes = v_boxes
                            adjudication_source = "verifier_revised"
                            needs_human_attention = bool(s2.get("needs_human_attention", False))
                            if needs_human_attention:
                                attention_reason = "Verifier revised boxes and requested human spot-check."
                            verdict_counts["revise"] += 1
                        else:
                            chosen_raw_boxes = before_boxes
                            adjudication_source = "conservative_keep_uncertain"
                            needs_human_attention = True
                            attention_reason = "Verifier revise lacked box list; conservatively retained."
                            verdict_counts["uncertain_conservative"] += 1
                    elif verdict == "approve":
                        if s1_decision == "uncertain":
                            chosen_raw_boxes = before_boxes
                            adjudication_source = "conservative_keep_uncertain"
                            needs_human_attention = True
                            attention_reason = "Stage 1 was uncertain; conservatively retained for human check."
                            verdict_counts["uncertain_conservative"] += 1
                        else:
                            chosen_raw_boxes = s1_boxes
                            adjudication_source = "stage1_verified_approve"
                            needs_human_attention = bool(s2.get("needs_human_attention", False))
                            if needs_human_attention:
                                attention_reason = "Verifier approved with human spot-check flag."
                            verdict_counts["approve"] += 1
                    else:
                        chosen_raw_boxes = before_boxes
                        adjudication_source = "conservative_keep_uncertain"
                        needs_human_attention = True
                        attention_reason = f"Unknown verifier verdict {verdict!r}; conservatively retained."
                        verdict_counts["uncertain_conservative"] += 1
                else:
                    # No Stage 2 verifier record for this frame
                    if s1_decision == "uncertain":
                        chosen_raw_boxes = before_boxes
                        adjudication_source = "stage1_uncertain_keep"
                        needs_human_attention = True
                        attention_reason = "Stage 1 uncertain without verifier override; conservatively retained."
                        verdict_counts["uncertain_conservative"] += 1
                    else:
                        # Validate Stage 1 boxes before applying unverified-DEL fallback so corrupt
                        # coordinates or unregistered classes are quarantined in `rejected_frames`.
                        s1_invalid_reason: Optional[str] = None
                        for raw_b in s1_boxes:
                            try:
                                parsed_b = _box_to_canonical_dict(
                                    raw_b, width, height, class_names, strict_bounds=True
                                )
                                if parsed_b["cls_name"] not in class_names:
                                    s1_invalid_reason = f"UNREGISTERED_CLASS: {parsed_b['cls_name']!r}"
                                    break
                            except (ValueError, KeyError, TypeError) as exc:
                                s1_invalid_reason = f"INVALID_BOX_COORDINATES: {exc}"
                                break
                        if s1_invalid_reason is not None:
                            sample_rejected.append(
                                {
                                    "sample_id": sid,
                                    "frame_idx": f_idx,
                                    "reason": s1_invalid_reason,
                                }
                            )
                            continue
                        if has_del_s1:
                            # Defensive guardrail: never allow unverified DEL (e.g. if BudgetExceeded skipped Stage 2)
                            chosen_raw_boxes = before_boxes
                            adjudication_source = "unverified_del_conservative_keep"
                            needs_human_attention = True
                            attention_reason = "Box deletion lacked Stage 2 verification; conservatively retained."
                            verdict_counts["uncertain_conservative"] += 1
                        else:
                            chosen_raw_boxes = s1_boxes
                            adjudication_source = "stage1_precision"
                            if (
                                diff_s1["max_edge_delta_px"] > LARGE_SHIFT_PX_THRESHOLD
                                or diff_s1["class_changed_count"] > 0
                            ):
                                needs_human_attention = True
                                attention_reason = "Large edit lacked Stage 2 verification (e.g. budget stop)."

                # Parse chosen boxes strictly; isolate malformed/out-of-bounds frames into rejected_frames!
                try:
                    canonical_boxes = [
                        _box_to_canonical_dict(b, width, height, class_names, strict_bounds=True)
                        for b in chosen_raw_boxes
                    ]
                    patch_boxes = [_strip_box_for_patch(b, class_names) for b in canonical_boxes]
                except (ValueError, KeyError, TypeError) as exc:
                    sample_rejected.append(
                        {
                            "sample_id": sid,
                            "frame_idx": f_idx,
                            "reason": f"INVALID_BOX_COORDINATES: {exc}",
                        }
                    )
                    continue

                # Determine whether this frame needs a staged proposal
                diff_vs_disk = _compare_frame_boxes(disk_boxes, canonical_boxes, width, height)
                diff_vs_before = _compare_frame_boxes(before_boxes, canonical_boxes, width, height)
                should_stage = (
                    diff_vs_disk["boxes_changed"]
                    or needs_human_attention
                    or (disk_src == 0 and len(canonical_boxes) > 0)
                    or (fc.get("candidate_source") == "ai_review_proposal" and diff_vs_before["boxes_changed"])
                )
                if not should_stage:
                    continue

                op_obj = {
                    "op": "replace_frame_boxes",
                    "frame_idx": f_idx,
                    "boxes": patch_boxes,
                    "expand_duplicate_run": False,
                }
                meta_obj = {
                    "frame_idx": f_idx,
                    "adjudication_source": adjudication_source,
                    "needs_human_attention": needs_human_attention,
                    "attention_reason": attention_reason,
                    "patch_boxes": patch_boxes,
                }
                ops_with_meta.append((op_obj, meta_obj))

            # Batch-validate via `audit_frames(..., validate=True)` with per-frame isolation
            with _SampleAdapter(sid, battle_root, store.sample_dir, store=store) as ad:
                valid_ops, val_rejected = _validate_operations_with_isolation(
                    ad,
                    ops_with_meta,
                    mains,
                    assist.schaledb,
                    enemy_formation=enemy_formation,
                    has_enemy_students=has_enemy_students,
                )
            sample_rejected.extend(val_rejected)

            for _op, meta_obj, _audit_row in valid_ops:
                if meta_obj["needs_human_attention"]:
                    sample_attention.append(
                        {
                            "sample_id": sid,
                            "frame_idx": meta_obj["frame_idx"],
                            "adjudication_source": meta_obj["adjudication_source"],
                            "reason": meta_obj["attention_reason"],
                        }
                    )

            # Atomic commit into `ai_review.json` (ONLY when `--commit` is True!)
            proposals_ready = len(valid_ops)
            proposals_committed = 0
            sample_transport = "dry_run"
            if commit and valid_ops:
                # Re-fetch fresh review revision while pinning expected_labels_sha256 to labels_sha_before
                # so any concurrent HUMAN_VERIFIED write between T1 validation and T2 commit fails closed!
                rev_list, sample_transport = _call_mcp_tool_auto_transport(
                    battle_root,
                    workspace,
                    "manage_review_and_proposals",
                    {"sample_id": sid, "op": "list"},
                )
                transports_used.add(sample_transport)
                fresh_labels_sha = str(rev_list["labels_sha256"])
                if fresh_labels_sha != labels_sha_before:
                    raise RevisionConflictError(
                        f"labels.pb changed between validation and commit on {sid}; reload and retry merge.",
                        details={
                            "sample_id": sid,
                            "expected_labels_sha256": labels_sha_before,
                            "actual_labels_sha256": fresh_labels_sha,
                        },
                    )
                fresh_review_sha = str(rev_list["review_sha256"])
                existing_issues = (rev_list.get("report") or {}).get("issues") or []

                # Collect ALL historical IDs (open, closed, or stale) to avoid RevisionConflictError ID collisions,
                # and detect any multi-frame or duplicate open proposals overlapping each frame.
                all_existing_ids: set[str] = set()
                open_single_by_frame: Dict[int, List[Dict[str, Any]]] = {}
                multi_frame_overlap_frames: set[int] = set()
                for ex in existing_issues:
                    if not isinstance(ex, Mapping):
                        continue
                    if ex.get("id"):
                        all_existing_ids.add(str(ex["id"]))
                    if ex.get("status") == "open" and not ex.get("stale") and ex.get("proposed_patch"):
                        s_ex = int(ex.get("start_frame", ex.get("anchor_frame", -1)))
                        e_ex = int(ex.get("end_frame", s_ex))
                        if s_ex == e_ex and s_ex >= 0:
                            open_single_by_frame.setdefault(s_ex, []).append(dict(ex))
                        elif s_ex >= 0 and e_ex >= s_ex:
                            multi_frame_overlap_frames.update(range(s_ex, e_ex + 1))

                issues_to_upsert: List[Dict[str, Any]] = []
                for op_obj, meta_obj, _audit_row in valid_ops:
                    f_idx = int(op_obj["frame_idx"])
                    single_matches = open_single_by_frame.get(f_idx, [])
                    if f_idx in multi_frame_overlap_frames or len(single_matches) > 1:
                        sample_rejected.append(
                            {
                                "sample_id": sid,
                                "frame_idx": f_idx,
                                "reason": "OVERLAPPING_OPEN_PROPOSAL",
                            }
                        )
                        continue

                    if len(single_matches) == 1:
                        ex = single_matches[0]
                        iss_id = str(ex["id"])
                        iss_rule = str(ex.get("rule_id") or BATCH_PROPOSAL_RULE_ID)
                    else:
                        base_id = f"batch-wf-{sid}-f{f_idx:06d}"
                        iss_id = base_id
                        rev_n = 2
                        while iss_id in all_existing_ids:
                            iss_id = f"{base_id}-r{rev_n}"
                            rev_n += 1
                        all_existing_ids.add(iss_id)
                        iss_rule = BATCH_PROPOSAL_RULE_ID

                    attn_tag = "[NEEDS_HUMAN_ATTENTION] " if meta_obj["needs_human_attention"] else ""
                    msg = (
                        f"{attn_tag}Batch workflow proposal ({meta_obj['adjudication_source']}): "
                        f"f={f_idx}, {len(meta_obj['patch_boxes'])} box(es)."
                    )
                    if meta_obj["attention_reason"]:
                        msg += f" {meta_obj['attention_reason']}"

                    issues_to_upsert.append(
                        {
                            "id": iss_id,
                            "rule_id": iss_rule,
                            "severity": "warning" if meta_obj["needs_human_attention"] else "info",
                            "status": "open",
                            "target_label_source": LABEL_SOURCE_AUTO_PRELABEL,
                            "start_frame": f_idx,
                            "end_frame": f_idx,
                            "anchor_frame": f_idx,
                            "message": msg,
                            "proposed_patch": op_obj,
                            "proposed_boxes": meta_obj["patch_boxes"],
                        }
                    )

                proposals_ready = len(issues_to_upsert)
                if issues_to_upsert:
                    _commit_res, sample_transport = _call_mcp_tool_auto_transport(
                        battle_root,
                        workspace,
                        "manage_review_and_proposals",
                        {
                            "sample_id": sid,
                            "op": "upsert_issues",
                            "issues": issues_to_upsert,
                            "reviewer": reviewer,
                            "decision": "pending",
                            "expected_labels_sha256": labels_sha_before,
                            "expected_review_sha256": fresh_review_sha,
                        },
                    )
                    transports_used.add(sample_transport)
                    proposals_committed = len(issues_to_upsert)

            # Final read-only QA deterministic scan
            qa_res, _ = dispatcher.call_tool(
                "run_auto_assist",
                {
                    "sample_id": sid,
                    "task": "qa_deterministic_scan",
                    "params": {
                        "commit_mode": "preview",
                        "scan_hud_pixels": bool(scan_hud_pixels and store.has_local_mcap),
                        "step_scan": 3,
                    },
                },
            )
            qa_sum = qa_res.get("summary") or {}

            # Verify labels.pb remained byte-identical!
            labels_sha_after = sha256_file(store.labels_path)
            if labels_sha_after != labels_sha_before:
                labels_pb_untouched = False

            per_sample_summary[sid] = {
                "sample_id": sid,
                "buckets": {
                    "green": int(s_counts.get("green", 0)),
                    "yellow": int(s_counts.get("yellow", 0)),
                    "red": int(s_counts.get("red", 0)),
                },
                "eligible_frames": int(s_counts.get("eligible_frames", 0)),
                "outbox_frames": outbox_cnt,
                "verified_frames": verified_cnt,
                "verdicts": dict(verdict_counts),
                "needs_human_attention_count": len(sample_attention),
                "skipped_protected_count": len(sample_skipped_protected),
                "rejected_frames_count": len(sample_rejected),
                "proposals_ready": proposals_ready,
                "proposals_committed": proposals_committed,
                "transport": sample_transport,
                "labels_pb_untouched": labels_sha_after == labels_sha_before,
                "qa_post_scan": {
                    "decision": qa_res.get("decision"),
                    "errors": int(qa_sum.get("errors", 0)),
                    "warnings": int(qa_sum.get("warnings", 0)),
                    "audited_labeled_frames": int(qa_sum.get("audited_labeled_frames", 0)),
                    "total_boxes": int(qa_sum.get("total_boxes", 0)),
                },
            }

            totals["samples_processed"] += 1
            totals["eligible_frames"] += int(s_counts.get("eligible_frames", 0))
            totals["outbox_frames"] += outbox_cnt
            totals["verified_frames"] += verified_cnt
            totals["verdict_approve"] += verdict_counts["approve"]
            totals["verdict_revise"] += verdict_counts["revise"]
            totals["verdict_uncertain_conservative"] += verdict_counts["uncertain_conservative"]
            totals["needs_human_attention"] += len(sample_attention)
            totals["skipped_protected"] += len(sample_skipped_protected)
            totals["rejected_frames"] += len(sample_rejected)
            totals["proposals_ready"] += proposals_ready
            totals["proposals_committed"] += proposals_committed

            all_skipped_protected.extend(sample_skipped_protected)
            all_rejected.extend(sample_rejected)
            all_needs_attention.extend(sample_attention)

        transport_label = (
            "dry_run"
            if not commit
            else (",".join(sorted(transports_used)) if transports_used else "no_changes")
        )
        summary = {
            "status": "ok",
            "command": "merge",
            "generated_at": _utc_now_iso(),
            "battle_root": str(battle_root),
            "work_dir": str(work_dir),
            "committed": commit,
            "transport": transport_label,
            "labels_pb_untouched": labels_pb_untouched,
            "totals": dict(totals),
            "samples": per_sample_summary,
            "skipped_protected": all_skipped_protected,
            "rejected_frames": all_rejected,
            "needs_human_attention_frames": all_needs_attention,
        }

        summary_path = work_dir / "summary.json"
        report_path = work_dir / "report.md"
        summary["summary_path"] = str(summary_path)
        summary["report_path"] = str(report_path)

        _atomic_write_json(summary_path, summary)
        _atomic_write_text(report_path, _render_chinese_report(summary))
        return summary
    finally:
        workspace.close_all()


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="batch_pipeline_helper.py",
        description="Deterministic Stage 0..3 helper CLI for Antigravity run_workflow batch annotation.",
    )
    sub = p.add_subparsers(dest="command", required=True)

    # plan
    sp_plan = sub.add_parser("plan", help="Stage 0 triage, offline rendering, and sharding (0 LLM).")
    sp_plan.add_argument("--battle-root", type=Path, required=True)
    sp_plan.add_argument("--work-dir", type=Path, required=True)
    sp_plan.add_argument("--samples", default=None, help="Comma-separated sample IDs (omit for auto-discovery).")
    sp_plan.add_argument("--filter-state", default=None, help="Optional workflow_state filter when auto-discovering.")
    sp_plan.add_argument("--frame-limit-per-sample", type=int, default=None)
    sp_plan.add_argument("--sample-strategy", choices=["uniform", "head"], default="uniform")
    sp_plan.add_argument("--shard-max-frames", type=int, default=180)
    sp_plan.add_argument("--precision-shard-max-frames", type=int, default=30)
    sp_plan.add_argument("--green-tile-count", type=int, default=24)
    sp_plan.add_argument("--run-prelabel", action="store_true", default=False)
    sp_plan.add_argument("--resume", action=argparse.BooleanOptionalAction, default=True)

    # render-escalated
    sp_esc = sub.add_parser("render-escalated", help="Render full frames & triplets for Green-escalated frames.")
    sp_esc.add_argument("--work-dir", type=Path, required=True)
    sp_esc.add_argument("--battle-root", type=Path, default=None)
    sp_esc.add_argument("--escalated-json", required=True, help="JSON file path or inline JSON payload.")
    sp_esc.add_argument("--precision-shard-max-frames", type=int, default=None)
    sp_esc.add_argument("--resume", action=argparse.BooleanOptionalAction, default=True)

    # select-verify
    sp_sel = sub.add_parser("select-verify", help="Deterministically build isolated Stage 2 verification shards.")
    sp_sel.add_argument("--work-dir", type=Path, required=True)
    sp_sel.add_argument("--verify-pass-sample-rate", type=float, default=0.15)
    sp_sel.add_argument("--seed", type=int, default=DEFAULT_VERIFY_SEED)
    sp_sel.add_argument("--verify-shard-max-frames", type=int, default=25)
    sp_sel.add_argument("--resume", action=argparse.BooleanOptionalAction, default=True)

    # merge
    sp_mrg = sub.add_parser("merge", help="Single-writer adjudication, validation, optional commit & QA gate.")
    sp_mrg.add_argument("--work-dir", type=Path, required=True)
    sp_mrg.add_argument("--battle-root", type=Path, default=None)
    sp_mrg.add_argument("--commit", action="store_true", default=False)
    sp_mrg.add_argument("--reviewer", default="ai-batch-workflow")
    sp_mrg.add_argument("--scan-hud-pixels", action=argparse.BooleanOptionalAction, default=True)

    return p


def main(argv: Optional[Sequence[str]] = None) -> int:
    for stream in (sys.stdout, sys.stderr):
        reconf = getattr(stream, "reconfigure", None)
        if callable(reconf):
            try:
                reconf(encoding="utf-8", errors="replace")
            except Exception:
                pass
    parser = build_parser()
    ns = parser.parse_args(argv)
    try:
        if ns.command == "plan":
            res = cmd_plan(ns)
        elif ns.command == "render-escalated":
            res = cmd_render_escalated(ns)
        elif ns.command == "select-verify":
            res = cmd_select_verify(ns)
        elif ns.command == "merge":
            res = cmd_merge(ns)
        else:
            raise ValueError(f"Unknown command: {ns.command}")
        _emit_json(res)
        return 0
    except AnnotatorError as exc:
        _emit_json(exc.to_dict(), stream=sys.stderr)
        return int(exc.exit_code or 1)
    except Exception as exc:
        _emit_json({"code": "HELPER_ERROR", "error": "HELPER_ERROR", "message": str(exc)}, stream=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
