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


def _neighbor_box(raw, ad):
    if not isinstance(raw, dict):
        raise ValidationFailureError("Expected a neighbor box object.")
    names = ad.yolo_classes
    cid = raw.get("cls_id", raw.get("cls"))
    name = raw.get("cls_name") or raw.get("class_name")
    if cid is not None:
        if type(cid) is not int or not 0 <= cid < len(names):
            raise ValidationFailureError("Unknown neighbor class id.")
        if name and name != names[cid]:
            raise ValidationFailureError("Neighbor class id and name disagree.")
        name = names[cid]
    if not isinstance(name, str) or not name or name != name.strip():
        raise ValidationFailureError("Neighbor box requires cls_name or registered cls_id.")
    if raw.get("box_xyxy") is not None or raw.get("xyxy") is not None:
        xyxy = raw.get("box_xyxy") if raw.get("box_xyxy") is not None else raw.get("xyxy")
        return {"cls_name": name, "box_xyxy": list(xyxy)}
    return _box(raw, ad)


def _bool_opt(params, key, default=False):
    val = params.get(key, default)
    if type(val) is not bool:
        raise ValidationFailureError(f"{key} must be a boolean.")
    return val


def inspect_edges(ad, params):
    from .pixel_review import inspect_box

    check_revision(ad, params)
    f = _frame(ad, params.get("frame_idx"))
    raw = params.get("box")
    selected_idx = None
    saved = ad.get_frame_boxes(f)
    if raw is None:
        idx = params.get("box_idx")
        if type(idx) is not int or not 0 <= idx < len(saved):
            raise ValidationFailureError("Supply box or a saved box_idx.")
        raw = saved[idx]
        selected_idx = idx
    box = _box(raw, ad)
    ref = params.get("reference_box")
    if ref is not None:
        ref = _box(ref, ad)
        if ref["cls_name"] != box["cls_name"]:
            raise ValidationFailureError("Reference and candidate must describe the same class.")

    enhanced_view = _bool_opt(params, "enhanced_view", False)
    include_ruler = _bool_opt(params, "include_ruler", enhanced_view)
    include_ui_alerts = _bool_opt(params, "include_ui_alerts", enhanced_view)
    include_clahe = _bool_opt(params, "include_clahe", False)
    include_triplet = _bool_opt(params, "include_triplet", enhanced_view)
    include_neighbors = _bool_opt(params, "include_neighbors", enhanced_view)

    raw_neighbors = params.get("neighbor_boxes")
    neighbors = None
    if raw_neighbors is not None or include_neighbors:
        neighbors = []
        if raw_neighbors is not None:
            if not isinstance(raw_neighbors, list) or len(raw_neighbors) > 128:
                raise ValidationFailureError("neighbor_boxes must be a list of up to 128 boxes.")
            for nb in raw_neighbors:
                neighbors.append(_neighbor_box(nb, ad))
        if include_neighbors:
            target_xyxy = box_xyxy(box, ad.width, ad.height)
            for s_idx, sb in enumerate(saved):
                if selected_idx is not None and s_idx == selected_idx:
                    continue
                if sb["cls_name"] == box["cls_name"] and box_xyxy(sb, ad.width, ad.height) == target_xyxy:
                    continue
                neighbors.append(sb)

    adj_frame = None
    adj_idx = params.get("adjacent_frame_idx")
    if adj_idx is not None:
        af = _frame(ad, adj_idx)
        adj_frame = ad.read_frame_bgr(af)

    image = ad.read_frame_bgr(f)
    if image is None:
        raise ValidationFailureError("Missing original frame. No inspection performed.")
    result = inspect_box(
        image,
        box,
        zoom=params.get("zoom", 6),
        padding=params.get("padding", 12),
        reference_box=ref,
        neighbor_boxes=neighbors,
        include_ruler=include_ruler,
        include_ui_alerts=include_ui_alerts,
        include_clahe=include_clahe,
        include_triplet=include_triplet,
        frame_idx=f,
        adjacent_frame_bgr=adj_frame,
        enhanced_view=enhanced_view,
    )
    for key in ("png", "comparison_png", "clahe_png", "triplet_png"):
        if key in result:
            result[key + "_base64"] = base64.b64encode(result.pop(key)).decode("ascii")
    return dict(sample_id=ad.sample_id, task="inspect_box_edges", status="ok",
                frame_idx=f, entity_id=int(ad.ref_frame[f]) if ad.ref_frame is not None else f,
                labels_sha256=ad.label_sha256, inspection=result, requires_human_review=True)


def inspect_high_risk_frames(ad, params):
    """Run deterministic high-risk triage (`OVERLAP_CROWDED`, `UI_BUBBLE_NEAR_EDGE`, `OPENING_OR_FLASH_FRAME`)."""
    from .pixel_review import detect_high_risk_review_targets

    check_revision(ad, params)
    frames = params.get("frame_indices")
    if frames is None and params.get("frame_idx") is not None:
        frames = [params["frame_idx"]]
    if not isinstance(frames, list) or not 1 <= len(frames) <= 100:
        raise ValidationFailureError("Supply 1..100 frame_indices (or frame_idx).")

    boxes_override = params.get("boxes_override")
    if boxes_override is not None and not isinstance(boxes_override, (list, dict)):
        raise ValidationFailureError("boxes_override must be a box list or {frame_idx: boxes} mapping.")

    seen = set()
    rows: list[dict[str, Any]] = []
    high_risk_frames = 0
    high_risk_targets = 0
    triggered_rules: set[str] = set()

    for raw_f in frames:
        f = _frame(ad, raw_f)
        if f in seen:
            continue
        seen.add(f)
        image = ad.read_frame_bgr(f)
        if image is None:
            raise ValidationFailureError(f"Missing original frame {f}. Cannot detect high-risk targets.")
        if isinstance(boxes_override, list):
            cand_boxes = [_neighbor_box(b, ad) for b in boxes_override]
        elif isinstance(boxes_override, dict) and (str(f) in boxes_override or f in boxes_override):
            raw_list = boxes_override.get(f, boxes_override.get(str(f)))
            if not isinstance(raw_list, list):
                raise ValidationFailureError("boxes_override frame entry must be a list.")
            cand_boxes = [_neighbor_box(b, ad) for b in raw_list]
        else:
            cand_boxes = ad.get_frame_boxes(f)

        report = detect_high_risk_review_targets(image, cand_boxes, frame_idx=f)
        if report["is_high_risk"]:
            high_risk_frames += 1
        high_risk_targets += len(report["high_risk_box_indices"])
        triggered_rules.update(report["triggered_rules"])
        rows.append(report)

    return dict(
        sample_id=ad.sample_id,
        task="detect_high_risk_review_targets",
        status="ok",
        labels_sha256=ad.label_sha256,
        requires_human_review=True,
        summary={
            "frames_scanned": len(rows),
            "high_risk_frames": high_risk_frames,
            "high_risk_targets": high_risk_targets,
            "triggered_rules": sorted(triggered_rules),
        },
        frames=rows,
    )


def _iou(a, b):
    return box_iou_norm(tuple(a[k] for k in ("cx", "cy", "w", "h")),
                        tuple(b[k] for k in ("cx", "cy", "w", "h")))


def _summary(boxes):
    return dict(Counter(b["cls_name"] for b in boxes))


def audit_frames(
    ad,
    params,
    mains,
    *,
    validate=False,
    catalog=None,
    enemy_formation=None,
    has_enemy_students=None,
    known_students=None,
):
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

    eff_enemy_formation = (
        list(enemy_formation)
        if enemy_formation is not None
        else list(getattr(ad, "enemy_formation", ()) or ())
    )
    eff_has_enemy = (
        bool(has_enemy_students)
        if has_enemy_students is not None
        else (bool(getattr(ad, "has_enemy_students", False)) or bool(eff_enemy_formation))
    )

    ally_main_set = set(mains)
    enemy_set = set(eff_enemy_formation)
    if catalog is not None and getattr(catalog, "is_loaded", False):
        for ef in list(eff_enemy_formation):
            canon = catalog.canonicalize_name(ef)
            if canon:
                enemy_set.add(canon)

    known_set = set(known_students) if known_students is not None else None

    def _is_known_student_body(cname: str) -> bool:
        if known_set is not None:
            return cname in known_set
        if catalog is not None and getattr(catalog, "is_loaded", False):
            return catalog.is_known_student(cname)
        return False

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
        students = student_classes(
            (b["cls_name"] for b in after),
            mains,
            catalog,
            enemy_formation=enemy_set,
            has_enemy_students=eff_has_enemy,
        )
        if eff_has_enemy and known_set is not None:
            students = students | {b["cls_name"] for b in after if b["cls_name"] in known_set}
        bodies = [b for b in after if b["cls_name"] in students]
        if not mains:
            flags.append("MISSING_FORMATION")
        elif not eff_has_enemy:
            if any(b["cls_name"] not in ally_main_set for b in bodies):
                flags.append("OFF_ROSTER_BODY")
        elif enemy_set:
            allowed_bodies = ally_main_set | enemy_set
            if any(b["cls_name"] not in allowed_bodies for b in bodies):
                flags.append("OFF_ROSTER_BODY")
        else:
            if any(b["cls_name"] not in ally_main_set and not _is_known_student_body(b["cls_name"]) for b in bodies):
                flags.append("OFF_ROSTER_BODY")

        if len(bodies) + len(hp) != len(after):
            flags.append("OTHER_OR_UNKNOWN_ENTITY")
        if eff_has_enemy:
            ally_body_count = sum(1 for b in bodies if b["cls_name"] in ally_main_set)
            if (mains and len(hp) > len(mains)) or len(hp) > len(bodies) or (len(hp) == 0 and ally_body_count > 0):
                flags.append("CHECK_OCCLUSION_OR_MISSING_TARGETS")
        elif len(hp) != len(bodies):
            flags.append("CHECK_OCCLUSION_OR_MISSING_TARGETS")
        if any(b["cls_name"] not in ad.yolo_classes for b in after):
            flags.append("UNREGISTERED_CLASS")
        if any(_iou(a, b) >= 0.65 for i, a in enumerate(after) for b in after[i+1:]):
            flags.append("OVERLAP_OR_DUPLICATE")
        if any(abs(b["w"] - a["w"]) > 0.25 * max(b["w"], a["w"])
               for i, a in enumerate(hp) for b in hp[i+1:]):
            flags.append("BAR_WIDTH_OUTLIER")
        # EXCESS_BARS always anchors strictly to allied frontline count, never enemy count.
        if mains and len(hp) > len(mains):
            flags.append("EXCESS_BARS")
        rows.append(dict(frame_idx=f, label_source=source, before=_summary(before),
                         after=_summary(after), bars=len(hp), bodies=len(bodies),
                         unseen_main=sorted(set(mains) - {b["cls_name"] for b in bodies}),
                         flags=flags))
    return dict(sample_id=ad.sample_id, status="ok", labels_sha256=ad.label_sha256,
                requires_human_review=True, frames=rows, applied=False)
