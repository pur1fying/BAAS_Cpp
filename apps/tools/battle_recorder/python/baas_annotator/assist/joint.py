"""Build one complete, non-destructive frame proposal for visual review."""

from __future__ import annotations

from ..models import LABEL_SOURCE_HUMAN_SKIP, ValidationFailureError
from .hp_bar_grounder import ground_hp_bars_on_frame
from .qa_and_views import classify_combat_frame_bgr
from .tracker_4dof import box_iou_norm


def _coords(box):
    return tuple(box[k] for k in ("cx", "cy", "w", "h"))


def collect_candidates(service, ad, params, start, end):
    independent = params.get("inference_only", False)
    if type(independent) is not bool:
        raise ValidationFailureError("inference_only must be a boolean.")
    model_id = params.get("model_id") or None
    available = service.list_yolo_models()
    if model_id and not any(m["model_id"] == model_id for m in available):
        raise ValidationFailureError("Requested YOLO model is unavailable.")
    model = service.yolo_manager.get_model_info(model_id=model_id) if available else None
    roles = service.resolve_formation_roles(ad.formation, ad.yolo_classes)
    mains = {r["name"] for r in roles if r["role"] == "main"}
    enemy_formation = list(getattr(ad, "enemy_formation", ()) or ())
    enemy_names = {
        (service.schaledb.canonicalize_name(n) or str(n))
        for n in enemy_formation
        if str(n).strip()
    }
    has_enemy_students = bool(getattr(ad, "has_enemy_students", False)) or bool(enemy_names)
    allow_all_students = bool(has_enemy_students and not enemy_names)
    known_students = (
        set(service.schaledb.by_en_name.keys())
        if getattr(getattr(service, "schaledb", None), "is_loaded", False)
        else set()
    )
    allowed_bodies = mains | enemy_names
    model_names = set(model.class_names.values()) if model else set()
    summary = dict(frames_scanned=0, body_candidates=0, hp_bars_grounded=0, unassigned_count=0,
                   skipped_hud=0, no_additions=0, missing_images=0, missing_formation=not mains,
                   missing_main_classes=sorted(mains-model_names), model_id=model.model_id if model else None)
    stride = params.get("stride", 1)
    if type(stride) is not int or stride < 1:
        raise ValidationFailureError("Invalid stride.")
    indices = params.get("frame_indices", range(start, end + 1, stride))
    if not isinstance(indices, (list, range)) or not indices:
        raise ValidationFailureError("Supply a nonempty frame_indices list or frame_range.")
    if independent and len(indices) > 100:
        raise ValidationFailureError("Use up to 100 frames per independent evaluation.")
    merged, additions, uncertain = {}, {}, []
    seen = set()
    for f in indices:
        if type(f) is not int or not start <= f <= end:
            raise ValidationFailureError("Invalid frame index for this range.")
        if not independent and int(ad.label_source[f]) == LABEL_SOURCE_HUMAN_SKIP:
            continue
        entity = int(ad.ref_frame[f]) if ad.ref_frame is not None else f
        if entity < 0:
            summary["missing_images"] += 1
            continue
        if not independent and entity in seen:
            continue
        seen.add(entity)
        image = ad.read_frame_bgr(f)
        if image is None:
            summary["missing_images"] += 1
            continue
        summary["frames_scanned"] += 1
        if independent:
            # Count HUD filtering and empty detections as misses on positive references.
            merged[f] = []
        if params.get("skip_non_combat_hud", True) and classify_combat_frame_bgr(image) != "COMBAT_HUD":
            summary["skipped_hud"] += 1
            continue
        existing = [] if independent else ad.get_frame_boxes(f)
        bodies = []
        if model and (allowed_bodies or allow_all_students):
            detections = service.yolo_manager.infer_frame(
                image,
                model_id=model.model_id,
                dataset_classes=ad.yolo_classes,
                formation=sorted(mains),
                enemy_formation=sorted(enemy_names),
                allow_all_students=allow_all_students,
                known_students=known_students,
                conf_threshold=float(params.get("conf_threshold", 0.55)),
                agnostic_fallback_conf=0.10,
            )
            unknown = list(detections["tier_b"])
            for box in detections["tier_a"]:
                cname = box["cls_name"]
                if cname == "stu_h_bar":
                    continue
                is_allowed = (cname in allowed_bodies) or (allow_all_students and cname in known_students)
                if not is_allowed:
                    continue
                if any(box_iou_norm(_coords(box), _coords(old)) >= 0.5 for old in existing + bodies):
                    continue
                if cname not in ad.yolo_classes:
                    unknown.append(box)
                    continue
                bodies.append(box)
            summary["unassigned_count"] += len(unknown)
            uncertain.extend({"frame_idx": f, **b} for b in unknown[:36-len(uncertain)])
        # Search both above identified allied students and across the visible arena:
        # keep ally_formation and enemy_formation strictly separated for HP bar anchoring.
        bars = ground_hp_bars_on_frame(
            image,
            existing_boxes=existing + bodies,
            dataset_classes=ad.yolo_classes,
            formation=ad.formation,
            ally_formation=ad.formation,
            enemy_formation=enemy_formation,
            slot_count=ad.slot_count,
            schaledb=service.schaledb,
            scan_unanchored=params.get("scan_unanchored", True),
        )
        summary["body_candidates"] += len(bodies)
        summary["hp_bars_grounded"] += len(bars)
        if bodies or bars:
            additions[f] = bodies + bars
            merged[f] = existing + additions[f]
        else:
            summary["no_additions"] += 1
    return merged, additions, summary, uncertain
