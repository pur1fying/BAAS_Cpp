"""Independent native-pixel matching and coverage contracts."""

import json
from contextlib import nullcontext
from types import SimpleNamespace

import numpy as np
import pytest

from baas_annotator import calibration
from baas_annotator.assist.inspection import audit_frames
from baas_annotator.calibration_metrics import evaluate_frame
from baas_annotator.models import ValidationFailureError


def _box(x, y, name="stu_h_bar", w=60, h=8):
    return dict(cls_name=name, cx=(x + w / 2) / 1280, cy=(y + h / 2) / 720, w=w / 1280, h=h / 720)


def test_body_and_bar_are_independent_and_wrong_ids_are_not_true_positives():
    a, b = _box(100, 100, "Mika", 40, 64), _box(200, 100, "Tsubaki", 52, 75)
    bar = _box(100, 60)
    out = evaluate_frame(
        [a, bar, b], [dict(a, cls_name="Tsubaki"), bar, dict(b, cls_name="Mika")], 1280, 720
    )
    body = out["body"]
    assert body["tp"] == 0 and body["wrong_class"] == body["fp"] == body["fn"] == 2
    assert body["wrong_class_pairs"] == [
        {"reference_index": 0, "candidate_index": 0},
        {"reference_index": 2, "candidate_index": 2},
    ]
    assert body["extra"] == body["missed"] == 0
    assert body["within_1px_rate"] is None and body["detected_within_1px_rate"] == 0
    assert out["hp_bar"]["precision"] == out["hp_bar"]["recall"] == 1
    assert out["hp_bar"]["matches"][0]["candidate_index"] == 1
    json.dumps(out, allow_nan=False)


def test_assignment_prioritizes_coverage_for_overlapping_anonymous_bars():
    # The first prediction can explain either reference, the second only one.
    refs = [_box(100, 100), _box(120, 100)]
    preds = [_box(105, 100), _box(90, 100)]
    m = evaluate_frame(refs, preds, 1280, 720)["hp_bar"]
    assert m["tp"] == 2 and m["fp"] == m["fn"] == 0
    assert [x["candidate_index"] for x in m["matches"]] == [1, 0]
    assert m["edges"]["left"]["median_signed_px"] == -12.5
    assert m["edges"]["right"]["p95_abs_px"] == pytest.approx(14.75)


def test_unmatched_boxes_duplicate_coverage_and_hidden_edges():
    partial = dict(_box(100, 120), visible_edges=[True, True, False, True])
    refs = [_box(100, 100), partial, _box(100, 140)]
    candidates = [_box(100, 101), _box(101, 120, w=57), _box(100, 102), _box(100, 200)]
    m = evaluate_frame(refs, candidates, 1280, 720)["hp_bar"]
    assert m["tp"] == 2 and m["fp"] == 2 and m["fn"] == 1
    assert m["precision"] == 0.5 and m["recall"] == pytest.approx(2 / 3)
    assert m["duplicates"] == m["extra"] == m["missed"] == 1
    assert m["duplicate_candidate_indices"] == [2] and m["unmatched_candidate_indices"] == [2, 3]
    assert m["matches"][1]["delta_xyxy"] == [1, 0, None, 0]
    assert m["edges"]["right"]["count"] == 1 and m["edges"]["bottom"]["count"] == 2
    assert m["within_1px_rate"] == 1 and m["detected_within_1px_rate"] == 0.5


@pytest.mark.parametrize("refs, candidates, precision, recall", [
    ([], [], None, None),
    ([_box(20, 20)], [], None, 0),
    ([], [_box(20, 20)], 0, None),
])
def test_empty_reference_or_candidate_sets(refs, candidates, precision, recall):
    m = evaluate_frame(refs, candidates, 1280, 720)["hp_bar"]
    assert m["precision"] == precision and m["recall"] == recall
    assert m["edges"]["top"]["p95_abs_px"] is None
    assert m["within_1px_rate"] is None
    json.dumps(m, allow_nan=False)


@pytest.mark.parametrize("patch", [{"cls_name": ""}, {"visible_edges": [1] * 4}, {"cx": float("inf")}])
def test_malformed_comparisons_are_rejected(patch):
    with pytest.raises(ValueError):
        evaluate_frame([{**_box(20, 20), **patch}], [], 1280, 720)


def _legacy_frame():
    return SimpleNamespace(
        frame_count=1, ref_frame=[0], label_source=[2], sample_id="legacy", formation=[],
        width=1280, height=720, yolo_classes=["Nighttime Nero", "Mika", "stu_h_bar"],
        get_frame_boxes=lambda _: [_box(100, 100, "Nighttime Nero", 100, 90), _box(15, 20, "Mika", 45, 65)],
        label_sha256="revision", labels_sha256="revision", has_local_mcap=True,
        locked_snapshot=lambda **kwargs: nullcontext(), writer_lease="ui",
        compute_slice_box_digest=lambda *_: "stable",
        get_frame_png_bytes=lambda _: b"same pixels",
    )


@pytest.mark.parametrize("extra", [{"conf": 1.2}, {"conf": True}, {"w": 1e-10}, {"cls_id": 0}])
def test_preview_rejects_invalid_boxes_without_waiting_for_calibration(extra):
    op = dict(op="replace_frame_boxes", frame_idx=0, expand_duplicate_run=False,
              boxes=[{**_box(10, 10), **extra}])
    with pytest.raises(ValidationFailureError):
        audit_frames(_legacy_frame(), {"operations": [op]}, [], validate=True)


def test_catalog_and_receipts_bind_metrics_to_the_reviewed_frame(tmp_path, monkeypatch):
    frame = _legacy_frame()
    frame.query_frames = lambda **kw: {
        "frames": [dict(boxes=frame.get_frame_boxes(0), entity_id=0, label_source=2, valid_mask=16)]
    }
    workspace = SimpleNamespace(battle_root=tmp_path, get_sample_store=lambda *a, **kw: frame)
    catalog = SimpleNamespace(is_loaded=True, is_known_student=lambda name: name == "Mika",
                              get_role=lambda _: "main", resolve_formation_roles=lambda _: [])
    monkeypatch.setattr(calibration, "SPLITS", {"regression": [{"sample_id": "legacy", "frame_indices": [0]}]})
    report = audit_frames(frame, {"frame_indices": [0]}, [], catalog=catalog)
    row = report["frames"][0]
    assert row["bodies"] == 1 and row["bars"] == 0
    assert {"MISSING_FORMATION", "OTHER_OR_UNKNOWN_ENTITY"}.issubset(row["flags"])
    body = dict(actor="human_ui", frame_idx=0, body_checked=True, hp_checked=True, expected_labels_sha256="revision")
    frame.read_frame_bgr = lambda _: None
    with pytest.raises(ValidationFailureError):
        calibration.confirm_reference(workspace, tmp_path, frame.sample_id, body)
    frame.read_frame_bgr = lambda _: np.zeros((720, 1280, 3), np.uint8)
    calibration.confirm_reference(workspace, tmp_path, frame.sample_id, body)
    operations = [{"frame_idx": 0, "boxes": frame.get_frame_boxes(0)}]
    calibration.attach_calibration_metrics(workspace, tmp_path, frame, report, operations, catalog=catalog)
    metrics = row["metrics"]["body"]
    assert metrics["tp"] == 1 and metrics["matches"][0]["reference_index"] == 1
    path = calibration._receipt_path(workspace, tmp_path, frame.sample_id, 0)
    receipt = json.loads(path.read_text(encoding="utf-8"))
    for mismatch in [{"sample_id": "other"}, {"frame_idx": 1}]:
        path.write_text(json.dumps({**receipt, **mismatch}), encoding="utf-8")
        assert not calibration._matches(path, frame, 0)
