"""End-to-end checks for inspection, calibration, staging, and human-only acceptance."""

import base64

import cv2
import numpy as np
import pytest
from fastapi.testclient import TestClient

from baas_annotator import calibration
from baas_annotator.server import create_app
from tests.test_100k_perf_and_engine import _write_classes_yaml, _write_synthetic_mcap_sample
from tests.test_assist_and_qa import _make_active_combat_frame


@pytest.fixture
def client(tmp_path, monkeypatch):
    _write_classes_yaml(tmp_path, ["Mika", "stu_h_bar"])
    _write_synthetic_mcap_sample(tmp_path, "sample", frame_count=3, formation=["Mika"])
    monkeypatch.setattr(calibration, "SPLITS", {"calibration": [{"sample_id": "sample", "frame_indices": [0]}]})
    app = create_app(tmp_path, appdata_dir=tmp_path / "state")
    store = app.state.container.workspace.get_sample_store("sample")
    im = _make_active_combat_frame()
    monkeypatch.setattr(store, "read_frame_bgr", lambda _: im)
    with TestClient(app) as api:
        yield api


def _rpc(api, name, **args):
    return api.post("/mcp", json={
        "jsonrpc": "2.0", "id": 4, "method": "tools/call",
        "params": {"name": name, "arguments": args},
    }).json()["result"]


BOX = {"cls_name": "Mika", "cx": 0.3, "cy": 0.4, "w": 0.05, "h": 0.1}
BAR = {"cls_name": "stu_h_bar", "cx": 0.3, "cy": 0.34, "w": 0.05, "h": 0.01}
OP = {"op": "replace_frame_boxes", "frame_idx": 0, "boxes": [BOX, BAR], "expand_duplicate_run": False}
SAMPLE = "/api/v1/samples/sample"


def test_pixels_are_real_and_read_only(client):
    for candidate, expected in [(BOX, "body"), (BAR, "hp_bar")]:
        args = dict(sample_id="sample", frame_idx=0, box=candidate, zoom=4)
        res = _rpc(client, "inspect_box_edges", **args)
        assert not res["isError"], res
        assert [b["type"] for b in res["content"]] == ["text", "image", "image"]
        info = res["structuredContent"]["inspection"]
        assert info["kind"] == expected
        assert "png_base64" not in info
        x, y, right, bottom = info["roi_xyxy"]
        raw = base64.b64decode(res["content"][1]["data"])
        arr = cv2.imdecode(np.frombuffer(raw, np.uint8), cv2.IMREAD_COLOR)
        assert np.array_equal(arr[::4, ::4], _make_active_combat_frame()[y:bottom, x:right])
        ui = client.post(SAMPLE + "/assist", json={"task": "inspect_box_edges", "params": args}).json()
        assert base64.b64decode(ui["inspection"]["png_base64"]) == raw
    assert _rpc(client, "inspect_box_edges", sample_id="sample", frame_idx=99, box=BOX)["isError"]
    assert _rpc(client, "inspect_box_edges", sample_id="sample", frame_idx=0, box={**BAR, "h": -1})["isError"]
    assert client.get(SAMPLE).json()["labels_sha256"] == ""


def test_reference_metrics_require_confirmation(client):
    args = dict(sample_id="sample", operations=[OP])
    assert not _rpc(client, "get_calibration_queue")["structuredContent"]["confirmed"]
    initial = _rpc(client, "validate_annotation_batch", **args)["structuredContent"]
    assert "metrics" not in initial["frames"][0]
    assert not initial["applied"]
    assert _rpc(client, "validate_annotation_batch", sample_id="sample", operations=[OP, OP])["isError"]
    saved = client.post(SAMPLE + "/patch", json={"operations": [OP], "actor": "human_ui"}).json()
    checks = dict(op="confirm_calibration", actor="human_ui", frame_idx=0, body_checked=True, hp_checked=True,
                  expected_labels_sha256=saved["labels_sha256"])
    assert client.post(SAMPLE + "/review", json={**checks, "body_checked": False}).status_code == 422
    assert client.post(SAMPLE + "/review", json={**checks, "actor": "ai_agent"}).status_code == 422
    assert client.post(SAMPLE + "/review", json=checks).json()["confirmed"]
    assert client.get("/api/v1/calibration").json()["confirmed"] == 1
    validated = _rpc(client, "validate_annotation_batch", **args)["structuredContent"]
    assert validated["frames"][0]["metrics"]["body"]["tp"] == 1
    assert validated["frames"][0]["metrics"]["hp_bar"]["tp"] == 1
    assert client.post(SAMPLE + "/patch", json={"operations": [{**OP, "boxes": [BOX]}], "actor": "human_ui"}).is_success
    assert client.get("/api/v1/calibration").json()["confirmed"] == 0
    audit = _rpc(client, "audit_annotation_coverage", sample_id="sample", frame_indices=[0])
    assert "CHECK_OCCLUSION_OR_MISSING_TARGETS" in audit["structuredContent"]["frames"][0]["flags"]


def test_preview_and_qa_keep_pending_reviews(client):
    entry = {"id": "p", "anchor_frame": 0, "proposed_patch": OP}
    staged = _rpc(client, "manage_review_and_proposals", sample_id="sample", op="upsert_issues", issues=[entry])
    sha = staged["structuredContent"]["review_sha256"]
    for op in ["resolve", "resolve_batch", "verify_proposal", "confirm_calibration"]:
        assert _rpc(client, "manage_review_and_proposals", sample_id="sample", op=op, issue_id="p",
                    action="accept", actor="human_ui")["isError"]
    payload = dict(task="qa_deterministic_scan", params={"commit_mode": "stage_proposals", "write_sidecar": True})
    scan = client.post(SAMPLE + "/assist", json=payload).json()
    assert scan["sidecar_path"] is None and scan["decision"] == "pending"
    params = dict(only_classes=["stu_h_bar"], seed_frames=[], commit_mode="apply_prelabel")
    result = _rpc(client, "run_auto_assist", sample_id="sample", task="track_boxes_4dof", params=params)
    assert result["structuredContent"]["operations"] == []
    assert client.get(SAMPLE + "/review").json()["review_sha256"] == sha
    check = dict(actor="human_ui", issue_id="p", expected_review_sha256=sha, expected_labels_sha256="")
    action = dict(check, op="resolve", action="accept")
    assert client.post(SAMPLE + "/review", json=action).status_code == 422
    token = client.post(SAMPLE + "/review", json=dict(check, op="verify_proposal", body_checked=True,
                                                     hp_checked=True)).json()["verification_token"]
    accepted = client.post(SAMPLE + "/review", json=dict(action, verification_token=token))
    assert accepted.is_success, accepted.text
    assert client.get(SAMPLE + "/window").json()["frames"][0]["s"] == 2
    assert client.post(SAMPLE + "/review", json=dict(action, verification_token=token)).status_code == 409


def test_joint_review_uses_one_suggestion_and_never_overwrites(client, monkeypatch):
    from types import SimpleNamespace
    from baas_annotator.assist import joint

    service = client.app.state.container.get_assist()
    monkeypatch.setattr(service, "list_yolo_models", lambda: [{"model_id": "local"}])
    monkeypatch.setattr(service.yolo_manager, "get_model_info",
                        lambda **_: SimpleNamespace(model_id="local", class_names={0: "Mika"}))
    monkeypatch.setattr(service.yolo_manager, "infer_frame",
                        lambda *a, **kw: {"tier_a": [BOX], "tier_b": []})
    monkeypatch.setattr(joint, "ground_hp_bars_on_frame", lambda *a, **kw: [BAR])
    request = dict(sample_id="sample", task="joint_prelabel")
    for mode in ("preview", "stage_proposals"):
        result = _rpc(client, "run_auto_assist", **request, params={"frame_indices": [0], "commit_mode": mode})
        assert not result["isError"], result
        report = result["structuredContent"]
        if mode == "preview":
            assert len(report["operations"][0]["boxes"]) == 2
            assert not report["sidecar_path"]
        else:
            assert len(report["issues"]) == 1
            proposal = report["issues"][0]["proposed_patch"]
            assert not proposal["expand_duplicate_run"] and len(proposal["boxes"]) == 2
    assert _rpc(client, "run_auto_assist", **request, params={"commit_mode": "apply_prelabel"})["isError"]
    assert client.get(SAMPLE).json()["labels_sha256"] == ""
    # A stale client cannot silently convert a staged proposal to a verified frame.
    old_batch = client.post(SAMPLE + "/patch", json=dict(operations=[OP], actor="human_ui"))
    assert old_batch.status_code == 422
    assert not client.post(SAMPLE + "/patch", json=dict(operations=[OP])).is_success

    first_issue = report["issues"][0]
    assert first_issue["proposed_patch"]["boxes"][0]["cls_name"] == "Mika"
    closed = client.post(SAMPLE + "/review", json={"op": "resolve", "actor": "human_ui",
                         "action": "dismiss", "issue_id": first_issue["id"]})
    assert closed.is_success
    rerun = _rpc(client, "run_auto_assist", **request,
                 params={"frame_indices": [0, 1], "commit_mode": "stage_proposals"})
    assert not rerun["isError"]
    assert [i["anchor_frame"] for i in rerun["structuredContent"]["issues"]] == [1]
    assert client.get(SAMPLE + "/review").json()["issues"][0]["status"] == "dismissed"


def test_independent_inference_counts_empty_predictions(client, monkeypatch):
    from baas_annotator.assist import joint

    service = client.app.state.container.get_assist()
    monkeypatch.setattr(service, "list_yolo_models", lambda: [])
    saved = client.post(SAMPLE + "/patch", json={"actor": "human_ui", "operations": [OP]}).json()
    assert client.post(SAMPLE + "/review", json=dict(
        op="confirm_calibration", actor="human_ui", frame_idx=0, body_checked=True,
        hp_checked=True, expected_labels_sha256=saved["labels_sha256"],
    )).is_success

    def no_detections(image, **kwargs):
        assert kwargs["existing_boxes"] == []
        return []

    monkeypatch.setattr(joint, "ground_hp_bars_on_frame", no_detections)
    params = {"inference_only": True, "frame_indices": [0]}
    res = _rpc(client, "run_auto_assist", sample_id="sample", task="joint_prelabel", params=params)
    result = res["structuredContent"]
    assert result["operations"] == result["issues"] == []
    assert result["independent_predictions"] == [{"frame_idx": 0, "boxes": []}]
    diff = _rpc(client, "validate_annotation_batch", sample_id="sample",
                operations=[{**OP, **result["independent_predictions"][0]}])
    scores = diff["structuredContent"]["frames"][0]["metrics"]
    assert scores["body"]["fn"] == scores["hp_bar"]["fn"] == 1
    assert _rpc(client, "run_auto_assist", sample_id="sample", task="joint_prelabel",
                params={**params, "commit_mode":"stage_proposals"})["isError"]
    assert client.get(SAMPLE).json()["labels_sha256"] == saved["labels_sha256"]
