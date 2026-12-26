"""Contract tests for lossless pixel review, geometry and abstention."""

import json

import cv2
import numpy as np
import pytest

from baas_annotator.assist.pixel_review import inspect_box


def _box(x, y, w, h, name="stu_h_bar"):
    return dict(cls_name=name, cx=(x + w / 2) / 1280, cy=(y + h / 2) / 720, w=w / 1280, h=h / 720)


def _bar():
    image = np.full((720, 1280, 3), 35, np.uint8)
    image[100:108, 180:242] = 218
    image[101:107, 181:241] = (20, 230, 180)
    return image


def _decode(data):
    return cv2.imdecode(np.frombuffer(data, np.uint8), cv2.IMREAD_COLOR)


@pytest.mark.parametrize("offset", [(-1, -1), (2, 1), (0, 0)])
def test_paired_rim_alignment_uses_half_open_bounds(offset):
    frame = _bar()
    # A mid-slot badge and a gray depleted section must not shrink the box.
    frame[101:107, 215:241] = (120, 95, 79)
    frame[98:110, 203:211] = (54, 78, 245)
    dx, dy = offset
    original = _box(180 + dx, 100 + dy, 62, 7)
    out = inspect_box(frame, original)
    assert out["status"] == "suggested"
    assert out["estimated_xyxy"] == [180, 100, 242, 108]
    assert out["estimated_box"] == _box(180, 100, 62, 8)
    assert out["evidence"]["delta_xyxy"] == [-dx, -dy, -dx, 1 - dy]
    assert 0.8 < out["evidence"]["top_support"] < 1
    assert not any(k in out["estimated_box"] for k in ("label_source", "conf"))


def test_reference_is_only_for_display_and_raw_png_is_exact():
    image = _bar()
    before = image.copy()
    target = _box(180, 99, 62, 7)
    wrong = _box(160, 97, 58, 7)
    out = inspect_box(image, target, zoom=5, padding=2, reference_box=wrong)
    assert out["reference_xyxy"] == [160, 97, 218, 104]
    assert out["estimated_xyxy"] == [180, 100, 242, 108]
    assert out["roi_xyxy"] == [158, 95, 244, 110]
    raw = _decode(out.pop("png"))
    comparison = _decode(out.pop("comparison_png"))
    np.testing.assert_array_equal(raw, np.repeat(np.repeat(before[95:110, 158:244], 5, axis=0), 5, axis=1))
    assert raw.shape == comparison.shape and not np.array_equal(raw, comparison)
    np.testing.assert_array_equal(image, before)
    json.dumps(out, allow_nan=False)


def test_occluded_endcap_or_wrong_target_is_never_invented():
    frame = _bar()
    frame[98:110, 232:250] = (50, 90, 220)
    for target in (_box(180, 100, 62, 8), _box(220, 100, 62, 8), _box(180, 108, 62, 8)):
        out = inspect_box(frame, target)
        assert out["status"] == "uncertain" and out["kind"] == "hp_bar"
        assert out["estimated_box"] is None and out["estimated_xyxy"] is None


def test_dimmed_bar_and_unresolved_shield_are_distinguished():
    frame = _bar()
    out = inspect_box(frame // 2, _box(181, 101, 62, 7))
    assert out["estimated_xyxy"] == [180, 100, 242, 108]
    frame[101:107, 181:241] = 246
    assert inspect_box(frame, _box(180, 100, 62, 8))["status"] == "uncertain"


def test_multiple_equally_plausible_rims_require_a_decision():
    frame = _bar()
    frame[103, 180:242] = 218
    out = inspect_box(frame, _box(180, 100, 62, 8))
    assert out["status"] == "uncertain" and out["reason"] == "bar_ambiguous_rims"


def test_body_estimate_is_independent_of_hp_bar_or_class_guessing():
    frame = _bar()
    frame[128:202, 187:236] = (190, 80, 60)
    box = dict(_box(186, 127, 51, 76, name="Mika"), cls_id=9, conf=0.999)
    out = inspect_box(frame, box)
    assert out["kind"] == "body" and out["status"] == "suggested"
    assert out["estimated_xyxy"] == [187, 128, 236, 202]
    assert out["estimated_box"] == dict(_box(187, 128, 49, 74, name="Mika"), cls_id=9)
    assert out["evidence"]["left_support"] == 0
    assert inspect_box(frame, out["estimated_box"])["evidence"]["left_support"] == 1
    frame[160:167, 187:236] = 35
    assert inspect_box(frame, box)["status"] == "uncertain"
    assert inspect_box(_bar(), box)["estimated_box"] is None


def test_body_contour_keeps_detached_halo_only_with_stable_edges():
    frame = _bar()
    frame[145:206, 185:237] = (245, 190, 230)
    frame[130:134, 202:220] = (255, 255, 180)
    box = _box(183, 128, 56, 80, name="Mika")
    result = inspect_box(frame, box)
    assert result["reason"] == "body_stable_edges"
    left, top, right, bottom = result["estimated_xyxy"]
    assert left <= 185 and top <= 130 and right >= 237 and bottom >= 206
    # The candidate now intersects a much larger silhouette leaving the crop.
    frame[158:189, 100:380] = (245, 190, 230)
    assert inspect_box(frame, box)["estimated_box"] is None


def test_image_budget_and_clipping_keep_integer_scale_without_padding_pixels():
    out = inspect_box(_bar(), _box(0, 0, 1280, 720, "Mika"), zoom=16)
    assert out["status"] == "uncertain"
    assert out["roi_xyxy"] == [0, 0, 1280, 720]
    assert out["zoom"] == 1


@pytest.mark.parametrize("patch", [{"cx": 0}, {"cy": -1}, {"h": 0}, {"w": float("nan")}, {"h": True}])
def test_invalid_normalized_geometry_is_rejected(patch):
    with pytest.raises(ValueError):
        inspect_box(_bar(), {**_box(10, 10, 60, 8), **patch})


@pytest.mark.parametrize("options", [{"zoom": 1.5}, {"zoom": 0}, {"padding": -1}, {"padding": 129}])
def test_bad_view_options_are_rejected(options):
    with pytest.raises(ValueError):
        inspect_box(_bar(), _box(10, 10, 60, 8), **options)
