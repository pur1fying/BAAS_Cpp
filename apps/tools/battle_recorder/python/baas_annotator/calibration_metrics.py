"""Per-frame evaluation against separately reviewed, native-pixel reference boxes."""

from __future__ import annotations

from typing import Any, Mapping, Sequence

import numpy as np


_EDGES = ("left", "top", "right", "bottom")
_IOU_THRESHOLD = 0.5


def student_classes(names, mains, catalog, *, enemy_formation=(), has_enemy_students=False):
    """Include off-roster and enemy students for error reporting, never infer a boss is a body."""
    students = set(mains) | set(enemy_formation)
    if catalog is not None and catalog.is_loaded:
        for name in names:
            if not catalog.is_known_student(name):
                continue
            if has_enemy_students or catalog.get_role(name) == "main" or name in students:
                students.add(name)
    return students


def box_xyxy(box: Mapping[str, Any], width: int, height: int) -> list[int]:
    """Return half-open integer bounds shared by calibration and pixel inspection."""
    if not isinstance(box, Mapping):
        raise ValueError("Expected a normalized box object.")
    values = [box.get(key) for key in ("cx", "cy", "w", "h")]
    for v in values:
        if isinstance(v, bool) or not isinstance(v, (int, float)) or not 0 <= v <= 1:
            raise ValueError("Expected finite normalized cx, cy, w and h in [0, 1].")
    cx, cy, w, h = values
    edges = (cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2)
    # query_frames rounds YOLO coordinates to six decimal places.
    if min(edges) < -1e-6 or max(edges) > 1 + 1e-6:
        raise ValueError("Box extends outside the frame.")
    x1, y1, x2, y2 = [round(v * size) for v, size in zip(edges, (width, height, width, height))]
    if x1 >= x2 or y1 >= y2:
        raise ValueError("Box must contain at least one pixel.")
    return [x1, y1, x2, y2]


def _assign(scores: np.ndarray) -> dict[int, int]:
    """Maximum-cardinality matching with stable, higher-IoU-first paths."""
    choices = {}
    for i, row in enumerate(scores):
        neighbors = np.flatnonzero(row >= _IOU_THRESHOLD).tolist()
        if neighbors:
            choices[i] = sorted(neighbors, key=lambda j: -row[j])
    owner: dict[int, int] = {}

    def augment(i: int, seen: set[int]) -> bool:
        # Preserve the previous choices when a free match is available.
        for j in choices[i]:
            if j not in owner:
                owner[j] = i
                return True
        for j in choices[i]:
            if j not in seen:
                seen.add(j)
                if augment(owner[j], seen):
                    owner[j] = i
                    return True
        return False

    for i in sorted(choices, key=lambda k: (len(choices[k]), -scores[k, choices[k][0]])):
        augment(i, set())
    return dict(sorted((i, j) for j, i in owner.items()))


def _edge_stats(errors: list[int]) -> dict[str, Any]:
    return {
        "count": len(errors),
        "median_signed_px": float(np.median(errors)) if errors else None,
        "median_abs_px": float(np.median(np.abs(errors))) if errors else None,
        "p95_abs_px": float(np.percentile(np.abs(errors), 95)) if errors else None,
    }


def _measure(refs, candidates) -> dict[str, Any]:
    n, m = len(refs), len(candidates)
    ref = np.array([r[2] for r in refs], dtype=np.int64).reshape(n, 4)
    cand = np.array([c[2] for c in candidates], dtype=np.int64).reshape(m, 4)
    lo = np.maximum(ref[:, None, :2], cand[None, :, :2])
    hi = np.minimum(ref[:, None, 2:], cand[None, :, 2:])
    intersection = np.maximum(0, hi - lo).prod(axis=2)
    area_r = (ref[:, 2:] - ref[:, :2]).prod(axis=1)
    area_c = (cand[:, 2:] - cand[:, :2]).prod(axis=1)
    iou = intersection / (area_r[:, None] + area_c - intersection)
    same = np.equal.outer(np.array([r[1] for r in refs], dtype=str),
                          np.array([c[1] for c in candidates], dtype=str))
    pairs = _assign(iou * same)
    missing = sorted(set(range(n)) - pairs.keys())
    unused = sorted(set(range(m)) - set(pairs.values()))
    duplicates = [j for j in unused if np.any((iou[:, j] >= _IOU_THRESHOLD) & same[:, j])]
    # A wrong identity counts as both FP and FN. Diagnose it only after the
    # same-class assignment; one candidate cannot account for two students.
    remaining = sorted(set(unused) - set(duplicates))
    wrong = _assign(iou[np.ix_(missing, remaining)])
    errors = {edge: [] for edge in _EDGES}
    full_matches = within = 0
    matches = []
    for i, j in pairs.items():
        idx, name, _, visible = refs[i]
        delta = (cand[j] - ref[i]).tolist()
        for k, edge in enumerate(_EDGES):
            if visible[k]:
                errors[edge].append(delta[k])
            else:
                delta[k] = None
        if all(visible):
            full_matches += 1
            within += int(max(map(abs, delta)) <= 1)
        matches.append({
            "reference_index": idx, "candidate_index": candidates[j][0], "cls_name": name,
            "iou": round(float(iou[i, j]), 6), "delta_xyxy": delta,
        })
    full_refs = sum(all(r[3]) for r in refs)
    tp = len(matches)
    return {
        "reference_count": n, "candidate_count": m, "tp": tp, "fp": m - tp, "fn": n - tp,
        "precision": tp / m if m else None, "recall": tp / n if n else None,
        "duplicates": len(duplicates), "wrong_class": len(wrong),
        "missed": len(missing) - len(wrong), "extra": len(remaining) - len(wrong),
        "matches": matches,
        "wrong_class_pairs": [
            {"reference_index": refs[missing[a]][0], "candidate_index": candidates[remaining[b]][0]}
            for a, b in wrong.items()
        ],
        "duplicate_candidate_indices": [candidates[j][0] for j in duplicates],
        "unmatched_reference_indices": [refs[i][0] for i in missing],
        "unmatched_candidate_indices": [candidates[j][0] for j in unused],
        "edges": {edge: _edge_stats(values) for edge, values in errors.items()},
        "fully_visible_references": full_refs, "fully_visible_matches": full_matches,
        "within_1px_count": within,
        "within_1px_rate": within / full_matches if full_matches else None,
        "detected_within_1px_rate": within / full_refs if full_refs else None,
    }


def evaluate_frame(
    reference_boxes: Sequence[Mapping[str, Any]],
    candidate_boxes: Sequence[Mapping[str, Any]],
    width: int,
    height: int,
    *,
    body_names: set[str] | None = None,
) -> dict[str, Any]:
    """Measure a single frame. Supply body_names for mixed entity datasets.

    Match at IoU >= 0.5 by canonical name. Edge errors are candidate minus
    reference in pixels. Optional reference visible_edges follows XYXY order.
    Hidden edges are absent from statistics; undefined rates remain null.
    """
    if any(type(size) is not int or size <= 0 for size in (width, height)):
        raise ValueError("Expected positive integer frame dimensions.")

    def prepare(boxes):
        if not isinstance(boxes, (list, tuple)) or len(boxes) > 128:
            raise ValueError("Expected an array of at most 128 boxes.")
        groups = {"body": [], "hp_bar": []}
        for i, box in enumerate(boxes):
            xyxy = box_xyxy(box, width, height)
            name = box.get("cls_name")
            if not isinstance(name, str) or not name or name != name.strip():
                raise ValueError("Expected a canonical cls_name.")
            if body_names is not None and name != "stu_h_bar" and name not in body_names:
                continue
            mask = box.get("visible_edges", (True,) * 4)
            if not isinstance(mask, (list, tuple)) or len(mask) != 4 or not all(type(v) is bool for v in mask):
                raise ValueError("visible_edges must contain four booleans.")
            groups["hp_bar" if name == "stu_h_bar" else "body"].append((i, name, xyxy, mask))
        return groups

    ref, cand = prepare(reference_boxes), prepare(candidate_boxes)
    return {"iou_threshold": _IOU_THRESHOLD, **{k: _measure(ref[k], cand[k]) for k in ref}}
