"""Tests for vernier pixel ruler, neighbor isolation, CLAHE triplet, high-risk triggers, and prompt policy."""

from __future__ import annotations

import base64
import json
from pathlib import Path

import cv2
import numpy as np
import pytest
from fastapi.testclient import TestClient

from baas_annotator import calibration
from baas_annotator.assist import (
    AssistService,
    _SampleAdapter,
    detect_high_risk_review_targets,
    detect_ui_distractions,
    enhance_crop_clahe,
    inspect_box,
    render_edge_audit_triplet,
)
from baas_annotator.assist.pixel_review import (
    _RULER_PAD_BOTTOM,
    _RULER_PAD_LEFT,
    _RULER_PAD_RIGHT,
    _RULER_PAD_TOP,
)
from baas_annotator.assist.vlm_grounder import (
    ANTI_ANCHORING_EDGE_PROTOCOL,
    BODY_BOX_INCLUSION_POLICY,
    FLASH_OCCLUSION_RETENTION_POLICY,
    OVERLAP_AND_UI_BUBBLE_POLICY,
)
from baas_annotator.mcp_cli import MCP_TOOL_SCHEMAS
from baas_annotator.server import create_app
from tests.test_100k_perf_and_engine import _write_classes_yaml, _write_synthetic_mcap_sample
from tests.test_assist_and_qa import _make_active_combat_frame

PY_ROOT = Path(__file__).resolve().parents[1]
REAL_DATASET_ROOT = Path(r"D:\github\datasets\baas_autofight_v2")
M3_SAMPLE_ID = "20261224_cn_nemu_normal_ch_m3_40s_30fps"
M3_SAMPLE_DIR = REAL_DATASET_ROOT / "samples" / M3_SAMPLE_ID


def _box_norm(x: int, y: int, w: int, h: int, name: str = "Shiroko*Terror") -> dict:
    return {
        "cls_name": name,
        "cx": (x + w / 2) / 1280.0,
        "cy": (y + h / 2) / 720.0,
        "w": w / 1280.0,
        "h": h / 720.0,
    }


def _decode_png(raw: bytes) -> np.ndarray:
    arr = cv2.imdecode(np.frombuffer(raw, np.uint8), cv2.IMREAD_COLOR)
    assert arr is not None
    return arr


def _draw_mood_bubble(frame: np.ndarray, cx: int, cy: int, color_bgr: tuple[int, int, int]) -> None:
    """Draw a synthetic Blue Archive combat mood speech bubble (dark rim + white shell + colored face)."""
    cv2.circle(frame, (cx, cy), 22, (35, 38, 45), -1)
    cv2.circle(frame, (cx, cy), 20, (250, 250, 252), -1)
    cv2.circle(frame, (cx, cy), 13, (30, 34, 40), -1)
    cv2.circle(frame, (cx, cy), 12, color_bgr, -1)
    # Eyes and mouth dots inside the face circle
    cv2.rectangle(frame, (cx - 5, cy - 4), (cx - 3, cy), (30, 30, 35), -1)
    cv2.rectangle(frame, (cx + 3, cy - 4), (cx + 5, cy), (30, 30, 35), -1)
    cv2.line(frame, (cx - 4, cy + 4), (cx + 4, cy + 4), (30, 30, 35), 2)


def _draw_reload_bubble(frame: np.ndarray, cx: int, cy: int) -> None:
    """Draw a synthetic dark-outlined white reload bubble enclosing a neutral gray magazine icon."""
    cv2.circle(frame, (cx, cy), 21, (35, 38, 45), -1)
    cv2.circle(frame, (cx, cy), 18, (250, 250, 252), -1)
    cv2.rectangle(frame, (cx - 7, cy - 8), (cx + 7, cy + 8), (110, 115, 125), -1)


def test_vernier_ruler_and_neighbor_isolation_rendering() -> None:
    frame = _make_active_combat_frame()
    # Target silhouette + faint pale-blue halo + neighbor silhouette
    frame[220:320, 440:530] = (140, 120, 110)
    frame[205:210, 470:500] = (128, 122, 92)  # Faint low-contrast halo
    frame[170:260, 380:460] = (180, 175, 195)
    before = frame.copy()

    target = _box_norm(440, 200, 90, 120, "Shiroko*Terror")
    nbr_xyxy = {"cls_name": "Mutsuki (New Year)", "box_xyxy": [380, 170, 460, 260]}
    nbr_norm = _box_norm(525, 250, 80, 110, "Mari (Pop Idol)")

    plain = inspect_box(frame, target, zoom=4, padding=16)
    enhanced = inspect_box(
        frame,
        target,
        zoom=4,
        padding=16,
        neighbor_boxes=[nbr_xyxy, nbr_norm, {"cls_name": "Shiroko*Terror", "box_xyxy": [440, 200, 530, 320]}],
        include_ruler=True,
        include_ui_alerts=True,
        include_clahe=True,
        frame_idx=30,
    )

    # Raw lossless PNG must remain 100% byte-identical and unmarked.
    raw_plain = _decode_png(plain.pop("png"))
    raw_enh = _decode_png(enhanced.pop("png"))
    np.testing.assert_array_equal(raw_plain, raw_enh)
    np.testing.assert_array_equal(frame, before)

    # Comparison PNG with vernier ruler adds strictly exterior ruler strips (0 target pixels obscured).
    comp_enh = _decode_png(enhanced.pop("comparison_png"))
    expected_h = raw_enh.shape[0] + _RULER_PAD_TOP + _RULER_PAD_BOTTOM
    expected_w = raw_enh.shape[1] + _RULER_PAD_LEFT + _RULER_PAD_RIGHT
    assert comp_enh.shape[:2] == (expected_h, expected_w)

    # Exterior ruler strips contain non-background tick/label pixels on all 4 sides.
    bg = np.array([20, 22, 28], dtype=np.uint8)
    assert np.any(comp_enh[: _RULER_PAD_TOP - 2, :] != bg)
    assert np.any(comp_enh[expected_h - _RULER_PAD_BOTTOM + 2 :, :] != bg)
    assert np.any(comp_enh[:, : _RULER_PAD_LEFT - 2] != bg)
    assert np.any(comp_enh[:, expected_w - _RULER_PAD_RIGHT + 2 :] != bg)

    # Interior overlay differs from plain overlay because of dashed neighbors and enhanced halo.
    inner_enh = comp_enh[
        _RULER_PAD_TOP : _RULER_PAD_TOP + raw_enh.shape[0],
        _RULER_PAD_LEFT : _RULER_PAD_LEFT + raw_enh.shape[1],
    ]
    comp_plain = _decode_png(plain.pop("comparison_png"))
    assert not np.array_equal(inner_enh, comp_plain)

    clahe_img = _decode_png(enhanced.pop("clahe_png"))
    assert clahe_img.shape == comp_enh.shape

    assert "OVERLAP_CROWDED" in enhanced["high_risk"]["triggers"]
    json.dumps(enhanced, allow_nan=False)


def test_edge_audit_triplet_clahe_and_adjacent_modes() -> None:
    frame = _make_active_combat_frame()
    # Low-contrast region with subtle halo pixels for CLAHE check
    frame[180:340, 420:580] = (92, 92, 96)
    frame[200:204, 480:512] = (114, 108, 94)  # Subtle pale-cyan halo arc
    frame[215:315, 455:545] = (75, 78, 90)
    _draw_mood_bubble(frame, 555, 280, (95, 235, 250))  # Yellow mood bubble right on right edge

    target = {"cls_name": "Shiroko*Terror", "box_xyxy": [450, 198, 550, 320]}
    nbr = {"cls_name": "Mutsuki (New Year)", "box_xyxy": [390, 150, 472, 270]}

    # CLAHE boosts local luminance contrast on faint halo patch
    crop = frame[180:340, 420:580]
    clahe = enhance_crop_clahe(crop)
    assert clahe.shape == crop.shape
    raw_halo_delta = abs(float(crop[20:24, 60:92].mean()) - float(crop[10:14, 60:92].mean()))
    clahe_halo_delta = abs(float(clahe[20:24, 60:92].mean()) - float(clahe[10:14, 60:92].mean()))
    assert clahe_halo_delta > raw_halo_delta

    trip = render_edge_audit_triplet(
        frame,
        target,
        neighbor_boxes=[nbr],
        frame_idx=0,
        zoom=4,
        padding=20,
        include_ui_alerts=True,
    )
    assert trip["zoom"] >= 3
    assert trip["panel_mode"] == "clahe"
    assert trip["neighbor_count"] == 1
    assert len(trip["ui_alerts"]) == 1
    assert set(trip["high_risk_triggers"]) == {
        "OVERLAP_CROWDED",
        "UI_BUBBLE_NEAR_EDGE",
        "OPENING_OR_FLASH_FRAME",
    }

    # Left raw crop MUST stay 100% lossless & untouched (no UI alerts or boxes painted on raw)
    x1, y1, x2, y2 = trip["roi_xyxy"]
    raw_arr = _decode_png(trip["raw_png"])
    expected_raw = np.repeat(np.repeat(frame[y1:y2, x1:x2], trip["zoom"], axis=0), trip["zoom"], axis=1)
    np.testing.assert_array_equal(raw_arr, expected_raw)

    triplet_arr = _decode_png(trip["triplet_png"])
    assert triplet_arr.shape[:2] == (trip["height"], trip["width"])
    assert trip["width"] > 3 * raw_arr.shape[1]

    # Adjacent frame comparison mode on Panel 3
    adj = frame.copy()
    adj[225:325, 465:555] = (160, 120, 80)
    trip_adj = render_edge_audit_triplet(
        frame,
        target,
        neighbor_boxes=[nbr],
        frame_idx=40,
        zoom=3,
        padding=16,
        adjacent_frame_bgr=adj,
        right_panel_mode="adjacent",
    )
    assert trip_adj["panel_mode"] == "adjacent"
    assert not np.array_equal(_decode_png(trip_adj["right_panel_png"]), _decode_png(trip["right_panel_png"]))


def test_high_risk_triggers_synthetic_positive_and_negative() -> None:
    clean_frame = _make_active_combat_frame()
    # 1) Clean frame (f=40, separated characters, 2 adjacent HP bars, no bubbles, normal brightness)
    clean_boxes = [
        {"cls_name": "Shiroko*Terror", "box_xyxy": [200, 200, 290, 320]},
        {"cls_name": "Mutsuki (New Year)", "box_xyxy": [420, 200, 505, 320]},
        {"cls_name": "stu_h_bar", "box_xyxy": [210, 180, 274, 188]},
        {"cls_name": "stu_h_bar", "box_xyxy": [275, 180, 339, 188]},  # Only 1px gap between HP bars -> exempt
    ]
    res_clean = detect_high_risk_review_targets(clean_frame, clean_boxes, frame_idx=40)
    assert res_clean["is_high_risk"] is False
    assert res_clean["triggered_rules"] == []
    assert res_clean["overlap_pairs"] == []
    assert res_clean["ui_bubbles"] == []

    # 2) OVERLAP_CROWDED via IoU > 0.08 AND via near-touching edge gap < 4px (IoU == 0)
    crowded_boxes = [
        {"cls_name": "A", "box_xyxy": [200, 200, 300, 320]},
        {"cls_name": "B", "box_xyxy": [270, 210, 370, 330]},  # IoU > 0.16
        {"cls_name": "C", "box_xyxy": [372, 210, 460, 330]},  # 2px edge gap to B (< 4px), IoU == 0
        {"cls_name": "D", "box_xyxy": [600, 210, 690, 330]},  # Isolated
    ]
    res_crowd = detect_high_risk_review_targets(clean_frame, crowded_boxes, frame_idx=40)
    assert res_crowd["is_high_risk"] is True
    assert res_crowd["triggered_rules"] == ["OVERLAP_CROWDED"]
    assert res_crowd["targets"][0]["triggers"] == ["OVERLAP_CROWDED"]
    assert res_crowd["targets"][1]["triggers"] == ["OVERLAP_CROWDED"]
    assert res_crowd["targets"][2]["triggers"] == ["OVERLAP_CROWDED"]
    assert res_crowd["targets"][3]["triggers"] == []

    # 3) UI_BUBBLE_NEAR_EDGE: green smile bubble + reload bubble near target edges vs distant box
    bubble_frame = _make_active_combat_frame()
    _draw_mood_bubble(bubble_frame, 305, 250, (115, 240, 120))  # Green smile touching right edge of [200..300]
    _draw_reload_bubble(bubble_frame, 520, 250)  # White dark-outlined reload bubble touching left edge of [540..630]
    bubbles = detect_ui_distractions(bubble_frame)
    kinds = {b["kind"] for b in bubbles}
    assert "green_smile" in kinds
    assert "reload_or_ui_bubble" in kinds

    bubble_boxes = [
        {"cls_name": "NearGreen", "box_xyxy": [200, 200, 300, 320]},
        {"cls_name": "NearReload", "box_xyxy": [540, 200, 630, 320]},
        {"cls_name": "FarAway", "box_xyxy": [820, 200, 910, 320]},
    ]
    res_ui = detect_high_risk_review_targets(bubble_frame, bubble_boxes, frame_idx=40)
    assert "UI_BUBBLE_NEAR_EDGE" in res_ui["targets"][0]["triggers"]
    assert "right" in res_ui["targets"][0]["evidence"]["nearby_ui_bubbles"][0]["near_edges"]
    assert "UI_BUBBLE_NEAR_EDGE" in res_ui["targets"][1]["triggers"]
    assert res_ui["targets"][2]["triggers"] == []

    # 4) OPENING_OR_FLASH_FRAME: opening frame (< 15), whiteout flash, and yellow skill flash
    assert "OPENING_OR_FLASH_FRAME" in detect_high_risk_review_targets(clean_frame, clean_boxes, frame_idx=0)["frame_triggers"]
    assert "OPENING_OR_FLASH_FRAME" in detect_high_risk_review_targets(clean_frame, clean_boxes, frame_idx=14)["frame_triggers"]
    assert detect_high_risk_review_targets(clean_frame, clean_boxes, frame_idx=15)["frame_triggers"] == []

    white_flash = np.full((720, 1280, 3), 248, dtype=np.uint8)
    res_wf = detect_high_risk_review_targets(white_flash, clean_boxes, frame_idx=90)
    assert "OPENING_OR_FLASH_FRAME" in res_wf["frame_triggers"]
    assert res_wf["frame_metrics"]["is_flash_frame"] is True

    yellow_flash = np.full((720, 1280, 3), (75, 244, 254), dtype=np.uint8)
    res_yf = detect_high_risk_review_targets(yellow_flash, clean_boxes, frame_idx=90)
    assert "OPENING_OR_FLASH_FRAME" in res_yf["frame_triggers"]
    assert res_yf["frame_metrics"]["is_flash_frame"] is True


@pytest.mark.skipif(not M3_SAMPLE_DIR.is_dir(), reason="Local real dataset #11 normal_ch_m3 not present")
def test_real_sample_m3_f0_high_risk_and_triplet_readonly() -> None:
    """Read-only validation on real #11 normal_ch_m3 f=0 (Shiroko*Terror & Mutsuki (New Year))."""
    with _SampleAdapter(M3_SAMPLE_ID, REAL_DATASET_ROOT, None) as ad:
        frame0 = ad.read_frame_bgr(0)
        assert frame0 is not None
        rev_path = M3_SAMPLE_DIR / "ai_review.json"
        rev = json.loads(rev_path.read_text(encoding="utf-8"))
        f0_boxes = next(
            it["proposed_patch"]["boxes"]
            for it in rev.get("issues", [])
            if it.get("anchor_frame") == 0 and it.get("proposed_patch", {}).get("boxes")
        )

        hr = detect_high_risk_review_targets(frame0, f0_boxes, frame_idx=0)
        assert hr["is_high_risk"] is True
        assert len(hr["ui_bubbles"]) == 4
        by_name = {t["cls_name"]: t for t in hr["targets"] if not t["is_hp_bar"]}
        expected_all3 = {"OVERLAP_CROWDED", "UI_BUBBLE_NEAR_EDGE", "OPENING_OR_FLASH_FRAME"}
        assert set(by_name["Shiroko*Terror"]["triggers"]) == expected_all3
        assert set(by_name["Mutsuki (New Year)"]["triggers"]) == expected_all3

        # Render upgraded 3-panel audit triplets for both targets & verify lossless raw + zoom >= 3
        for cname in ("Shiroko*Terror", "Mutsuki (New Year)"):
            target = next(b for b in f0_boxes if b["cls_name"] == cname)
            neighbors = [b for b in f0_boxes if b is not target]
            trip = render_edge_audit_triplet(
                frame0,
                target,
                neighbor_boxes=neighbors,
                frame_idx=0,
                zoom=4,
                padding=24,
                include_ui_alerts=True,
                high_risk_report=hr,
            )
            assert trip["zoom"] >= 3
            assert trip["neighbor_count"] >= 1
            assert len(trip["ui_alerts"]) >= 1
            assert set(trip["high_risk_triggers"]) == expected_all3
            dec = _decode_png(trip["triplet_png"])
            assert dec.shape[:2] == (trip["height"], trip["width"])

        # Mid-battle clean frame f=100 must not falsely trigger opening/flash or mood bubbles
        frame100 = ad.read_frame_bgr(100)
        assert frame100 is not None
        hr100 = detect_high_risk_review_targets(frame100, [], frame_idx=100)
        assert hr100["frame_triggers"] == []
        assert hr100["ui_bubbles"] == []


def test_mcp_and_http_enhanced_inspect_and_high_risk_task(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    _write_classes_yaml(tmp_path, ["Shiroko*Terror", "Mutsuki (New Year)", "stu_h_bar"])
    _write_synthetic_mcap_sample(tmp_path, "sample", frame_count=5, formation=["Shiroko*Terror", "Mutsuki (New Year)"])
    monkeypatch.setattr(calibration, "SPLITS", {"calibration": [{"sample_id": "sample", "frame_indices": [0]}]})

    app = create_app(tmp_path, appdata_dir=tmp_path / "state")
    store = app.state.container.workspace.get_sample_store("sample")
    frame = _make_active_combat_frame()
    _draw_mood_bubble(frame, 550, 280, (95, 235, 250))
    monkeypatch.setattr(store, "read_frame_bgr", lambda _: frame)

    box_a = _box_norm(448, 198, 110, 136, "Shiroko*Terror")
    box_b = _box_norm(387, 138, 85, 136, "Mutsuki (New Year)")

    with TestClient(app) as api:
        # 1) Tool count remains backward-compatible at 14 tools
        tools_list = api.post("/mcp", json={"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": {}}).json()
        assert len(tools_list["result"]["tools"]) == len(MCP_TOOL_SCHEMAS) == 14

        # 2) Default inspect_box_edges stays strictly 2 images (raw + comparison)
        r_default = api.post("/mcp", json={
            "jsonrpc": "2.0", "id": 2, "method": "tools/call",
            "params": {"name": "inspect_box_edges", "arguments": {
                "sample_id": "sample", "frame_idx": 0, "box": box_a, "zoom": 4,
            }},
        }).json()["result"]
        assert not r_default["isError"]
        assert [c["type"] for c in r_default["content"]] == ["text", "image", "image"]

        # 3) Enhanced inspect_box_edges returns 3 inline PNGs (raw + vernier overlay + 3-panel triplet)
        r_enh = api.post("/mcp", json={
            "jsonrpc": "2.0", "id": 3, "method": "tools/call",
            "params": {"name": "inspect_box_edges", "arguments": {
                "sample_id": "sample",
                "frame_idx": 0,
                "box": box_a,
                "neighbor_boxes": [box_b],
                "enhanced_view": True,
                "zoom": 4,
                "padding": 16,
            }},
        }).json()["result"]
        assert not r_enh["isError"], r_enh
        assert [c["type"] for c in r_enh["content"]] == ["text", "image", "image", "image"]
        info = r_enh["structuredContent"]["inspection"]
        assert "triplet_png_base64" not in info
        assert set(info["high_risk"]["triggers"]) == {
            "OVERLAP_CROWDED",
            "UI_BUBBLE_NEAR_EDGE",
            "OPENING_OR_FLASH_FRAME",
        }
        triplet_bytes = base64.b64decode(r_enh["content"][3]["data"])
        assert _decode_png(triplet_bytes).shape[1] > 1000

        # 4) Read-only `detect_high_risk_review_targets` task via MCP and HTTP
        r_hr = api.post("/mcp", json={
            "jsonrpc": "2.0", "id": 4, "method": "tools/call",
            "params": {"name": "run_auto_assist", "arguments": {
                "sample_id": "sample",
                "task": "detect_high_risk_review_targets",
                "params": {"frame_indices": [0], "boxes_override": [box_a, box_b], "commit_mode": "preview"},
            }},
        }).json()["result"]
        assert not r_hr["isError"], r_hr
        sc = r_hr["structuredContent"]
        assert sc["summary"]["high_risk_frames"] == 1
        assert set(sc["summary"]["triggered_rules"]) == {
            "OVERLAP_CROWDED",
            "UI_BUBBLE_NEAR_EDGE",
            "OPENING_OR_FLASH_FRAME",
        }

        # Non-preview commit_mode is rejected (strictly read-only)
        r_bad = api.post("/mcp", json={
            "jsonrpc": "2.0", "id": 5, "method": "tools/call",
            "params": {"name": "run_auto_assist", "arguments": {
                "sample_id": "sample",
                "task": "detect_high_risk_review_targets",
                "params": {"frame_indices": [0], "commit_mode": "stage_proposals"},
            }},
        }).json()["result"]
        assert r_bad["isError"] is True
        assert api.get("/api/v1/samples/sample").json()["labels_sha256"] == ""


def test_prompt_and_skill_policy_consistency(tmp_path: Path) -> None:
    skill_text = (PY_ROOT / "skill" / "baas-battle-annotator" / "SKILL.md").read_text(encoding="utf-8")
    skill_lower = skill_text.lower()

    # Zero stale "excluding gun barrels" contradictions anywhere in SKILL.md or vlm_grounder.py
    vlm_src = (PY_ROOT / "baas_annotator" / "assist" / "vlm_grounder.py").read_text(encoding="utf-8")
    for text in (skill_lower, vlm_src.lower()):
        assert "excluding long gun barrel" not in text
        assert "exclude long gun barrel" not in text
        assert "不含长枪管" not in text
        assert "不含枪管" not in text

    # SKILL.md contains all 4 required policy pillars
    assert "protruding gun barrels" in skill_lower
    assert "pale-purple" in skill_lower and "pale-pink" in skill_lower and "pale-blue" in skill_lower
    assert "anti-anchoring" in skill_lower
    assert "passive overlap" in skill_lower and "active expansion" in skill_lower
    assert "100% overexposed" in skill_lower or "100% covered" in skill_lower
    assert "OVERLAP_CROWDED" in skill_text
    assert "UI_BUBBLE_NEAR_EDGE" in skill_text
    assert "OPENING_OR_FLASH_FRAME" in skill_text

    # Runtime VLM Stage-1 & Stage-2 prompts embed unified canonical rules
    captured: dict[str, str] = {}

    def _capture_transport(prof, imgs, prompt, stage):
        captured[stage] = prompt
        if stage == "stage1_coarse":
            return {"detections": [{"class_name": "Mika", "box_2d": [300, 350, 520, 440], "confidence": 0.92}]}
        return {"detections": [{"class_name": "Mika", "box_2d": [200, 220, 800, 760], "confidence": 0.95}]}

    svc = AssistService(appdata_dir=tmp_path / "appdata", vlm_transport_fn=_capture_transport)
    svc.update_vlm_config({"active_profile": "gemini-flash", "profile_id": "gemini-flash", "api_key": "AIzaTest"})
    frame = _make_active_combat_frame()
    svc.vlm_grounder.ground_frame_2stage(
        frame,
        target_classes=["Mika"],
        formation=["Mika"],
        dataset_classes=["Mika", "stu_h_bar"],
        two_stage_zoom=True,
    )

    assert "stage1_coarse" in captured and "stage2_zoom" in captured
    for policy in (BODY_BOX_INCLUSION_POLICY, OVERLAP_AND_UI_BUBBLE_POLICY, FLASH_OCCLUSION_RETENTION_POLICY):
        assert policy in captured["stage1_coarse"]
        assert policy in captured["stage2_zoom"]
    assert ANTI_ANCHORING_EDGE_PROTOCOL in captured["stage2_zoom"]
    assert "protruding gun barrels" in captured["stage1_coarse"].lower()
    assert "t, b, l, and r" in captured["stage2_zoom"].lower()
