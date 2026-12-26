"""Read-only pixel inspection and explicit proposal-vs-label audit."""

from __future__ import annotations

import base64
from collections import Counter
from typing import Any

from ..calibration_metrics import box_xyxy, student_classes
from ..models import RevisionConflictError, ValidationFailureError
from .tracker_4dof import box_iou_norm


def check_revision(ad, params):
    expected = params.get("expected_labels_sha256")
    if expected is not None and ad.label_sha256 != expected:
        raise RevisionConflictError("Labels changed. Reload the frame before inspection.")


def _box(raw, ad):
    if not isinstance(raw, dict):
        raise ValidationFailureError("Expected a normalized box.")
    names = ad.yolo_classes
    cid = raw.get("cls_id", raw.get("cls"))
    name = raw.get("cls_name")
    if cid is not None:
        if type(cid) is not int or not 0 <= cid < len(names):
            raise ValidationFailureError("Unknown class id.")
        if name and name != names[cid]:
            raise ValidationFailureError("Class id and name disagree.")
        name = names[cid]
    if not isinstance(name, str) or not name or name != name.strip():
        raise ValidationFailureError("Supply cls_name or a registered cls_id.")
    if raw.get("cls", cid) != cid or raw.get("class_name", name) != name:
        raise ValidationFailureError("Conflicting class references.")
    confidence = raw.get("conf", 1.0)
    if type(confidence) not in (int, float) or not 0 <= confidence <= 1:
        raise ValidationFailureError("Confidence must be a number in [0, 1].")
    try:
        box_xyxy(raw, ad.width, ad.height)
    except ValueError as exc:
        raise ValidationFailureError(str(exc)) from exc
    return {**raw, "cls_name": name}


def _frame(ad, frame):
    if type(frame) is not int or not 0 <= frame < ad.frame_count:
        raise ValidationFailureError("Invalid frame_idx.")
    if ad.ref_frame is not None and ad.ref_frame[frame] < 0:
        raise ValidationFailureError("Dropped frame cannot be inspected.")
    return frame


def inspect_edges(ad, params):
    from .pixel_review import inspect_box

    check_revision(ad, params)
    f = _frame(ad, params.get("frame_idx"))
    raw = params.get("box")
    if raw is None:
        idx = params.get("box_idx")
        saved = ad.get_frame_boxes(f)
        if type(idx) is not int or not 0 <= idx < len(saved):
            raise ValidationFailureError("Supply box or a saved box_idx.")
        raw = saved[idx]
    box = _box(raw, ad)
    ref = params.get("reference_box")
    if ref is not None:
        ref = _box(ref, ad)
        if ref["cls_name"] != box["cls_name"]:
            raise ValidationFailureError("Reference and candidate must describe the same class.")
    image = ad.read_frame_bgr(f)
    if image is None:
        raise ValidationFailureError("Missing original frame. No inspection performed.")
    result = inspect_box(image, box, zoom=params.get("zoom", 6),
                         padding=params.get("padding", 12), reference_box=ref)
    for key in ("png", "comparison_png"):
        result[key + "_base64"] = base64.b64encode(result.pop(key)).decode("ascii")
    return dict(sample_id=ad.sample_id, task="inspect_box_edges", status="ok",
                frame_idx=f, entity_id=int(ad.ref_frame[f]) if ad.ref_frame is not None else f,
                labels_sha256=ad.label_sha256, inspection=result, requires_human_review=True)


def _iou(a, b):
    return box_iou_norm(tuple(a[k] for k in ("cx", "cy", "w", "h")),
                        tuple(b[k] for k in ("cx", "cy", "w", "h")))


def _summary(boxes):
    return dict(Counter(b["cls_name"] for b in boxes))


def audit_frames(ad, params, mains, *, validate=False, catalog=None):
    """Describe structural risks, never infer visibility or approve a change."""
    check_revision(ad, params)
    if validate:
        ops = params.get("operations")
        if not isinstance(ops, list) or not 1 <= len(ops) <= 100:
            raise ValidationFailureError("Supply 1..100 complete frame replacements.")
    else:
        frames = params.get("frame_indices")
        if not isinstance(frames, list) or not 1 <= len(frames) <= 100:
            raise ValidationFailureError("Supply 1..100 frame indices.")
        ops = [{"frame_idx": f} for f in frames]
    seen = set()
    rows: list[dict[str, Any]] = []
    for op in ops:
        if not isinstance(op, dict):
            raise ValidationFailureError("Invalid operation.")
        f = _frame(ad, op.get("frame_idx"))
        if f in seen:
            raise ValidationFailureError("Multiple operations for one frame.")
        seen.add(f)
        before = ad.get_frame_boxes(f)
        if validate:
            if op.get("op") != "replace_frame_boxes" or op.get("expand_duplicate_run") is not False:
                raise ValidationFailureError("Use single-frame replacements with expand_duplicate_run=false.")
            if not isinstance(op.get("boxes"), list) or len(op["boxes"]) > 128:
                raise ValidationFailureError("Supply up to 128 boxes per frame.")
            after = [_box(b, ad) for b in op["boxes"]]
        else:
            after = before
        flags = []
        source = int(ad.label_source[f])
        if validate and source in (2, 3):
            flags.append("PROTECTED")
        if not after:
            flags.append("EMPTY_REQUIRES_VISUAL_CHECK")
        lost = _summary(before)
        for b in after:
            cname = b["cls_name"]
            lost[cname] = lost.get(cname, 0) - 1
        if any(n > 0 for n in lost.values()):
            flags.append("REMOVED_CLASSES_OR_INSTANCES")
        hp = [b for b in after if b["cls_name"] == "stu_h_bar"]
        students = student_classes((b["cls_name"] for b in after), mains, catalog)
        bodies = [b for b in after if b["cls_name"] in students]
        if not mains:
            flags.append("MISSING_FORMATION")
        elif any(b["cls_name"] not in mains for b in bodies):
            flags.append("OFF_ROSTER_BODY")
        if len(bodies) + len(hp) != len(after):
            flags.append("OTHER_OR_UNKNOWN_ENTITY")
        if len(hp) != len(bodies):
            flags.append("CHECK_OCCLUSION_OR_MISSING_TARGETS")
        if any(b["cls_name"] not in ad.yolo_classes for b in after):
            flags.append("UNREGISTERED_CLASS")
        if any(_iou(a, b) >= 0.65 for i, a in enumerate(after) for b in after[i+1:]):
            flags.append("OVERLAP_OR_DUPLICATE")
        if any(abs(b["w"] - a["w"]) > 0.25 * max(b["w"], a["w"])
               for i, a in enumerate(hp) for b in hp[i+1:]):
            flags.append("BAR_WIDTH_OUTLIER")
        if mains and len(hp) > len(mains):
            flags.append("EXCESS_BARS")
        rows.append(dict(frame_idx=f, label_source=source, before=_summary(before),
                         after=_summary(after), bars=len(hp), bodies=len(bodies),
                         unseen_main=sorted(set(mains) - {b["cls_name"] for b in bodies}),
                         flags=flags))
    return dict(sample_id=ad.sample_id, status="ok", labels_sha256=ad.label_sha256,
                requires_human_review=True, frames=rows, applied=False)
