"""Comprehensive tests for `workflows/batch_pipeline_helper.py` and `workflows/batch_annotate_workflow.py`.

Exercises:
  1. Stage 0 `plan`: entity deduplication, `HUMAN_VERIFIED`/`HUMAN_SKIP`/dropped exclusion,
     three-bucket triage (`red`/`yellow`/`green`), contact sheet + full-frame + 3-panel triplet
     PNG rendering, +-2 adjacent context metadata, and `--resume` skipping.
  2. `render-escalated`: dynamic full-frame + triplet rendering for Green-escalated frames and
     protection against escalating `HUMAN_VERIFIED` frames.
  3. `select-verify`: 100% selection of `DEL`, `>6px` shift, added box, class change, `uncertain`,
     deterministic stratified sampling of red `pass` frames, and strict zero-leakage of Stage 1 prose.
  4. `merge`: dry-run vs `--commit` to `ai_review.json`, `labels.pb` zero-mutation invariant,
     `HUMAN_VERIFIED`/`HUMAN_SKIP` double-guard, single-frame proposal deduplication,
     `audit_frames(validate=True)` invalid-frame isolation, Verifier `approve`/`revise`/`uncertain`
     adjudication, post-QA scan, `summary.json`, and Chinese `report.md`.
  5. `batch_annotate_workflow.py`: AST static compliance (stdlib-only imports, `except BudgetExceeded`
     ordering before `except Exception`, no `workflow.json`) + end-to-end top-level `await` execution
     via an in-memory `run_workflow` primitive stub covering `dry_run=True`, full 4-stage pipeline,
     single-shard fault isolation, and `BudgetExceeded` graceful fallback to Stage 3 merge.
"""

from __future__ import annotations

import ast
import asyncio
import json
import struct
import sys
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence

import cv2
import numpy as np
import pytest

import baas_battle_recording_pb2 as pb
from baas_annotator.models import (
    LABEL_SOURCE_AUTO_PRELABEL,
    LABEL_SOURCE_HUMAN_SKIP,
    LABEL_SOURCE_HUMAN_VERIFIED,
    LABEL_SOURCE_UNLABELED,
    VALID_MASK_YOLO_BOXES,
    sha256_file,
)
from tests.test_100k_perf_and_engine import _pack_mcap_str, _write_classes_yaml, _write_sample_skeleton
from tests.test_assist_and_qa import _make_active_combat_frame
from tests.test_high_risk_review_upgrade import _draw_mood_bubble

PY_ROOT = Path(__file__).resolve().parents[1]
WORKFLOWS_DIR = PY_ROOT / "workflows"
HELPER_PATH = WORKFLOWS_DIR / "batch_pipeline_helper.py"
WORKFLOW_SCRIPT_PATH = WORKFLOWS_DIR / "batch_annotate_workflow.py"

# Import helper module directly for fast in-process CLI invocation tests (in addition to subprocess tests).
if str(WORKFLOWS_DIR) not in sys.path:
    sys.path.insert(0, str(WORKFLOWS_DIR))
import batch_pipeline_helper as helper  # noqa: E402


# ---------------------------------------------------------------------------
# Synthetic 1280x720 MCAP + Labels Fixture Helpers
# ---------------------------------------------------------------------------


def _draw_student_and_bar(
    frame: np.ndarray,
    x1: int,
    y1: int,
    x2: int,
    y2: int,
    *,
    body_bgr: tuple[int, int, int] = (150, 125, 195),
    draw_bar: bool = True,
) -> tuple[list[int], Optional[list[int]]]:
    """Draw a synthetic student silhouette with halo + optional overhead full-border HP bar."""
    cv2.rectangle(frame, (x1 + 8, y1 + 14), (x2 - 8, y2 - 4), body_bgr, -1)
    cv2.rectangle(frame, (x1 + 8, y1 + 14), (x2 - 8, y2 - 4), (35, 35, 45), 2)
    # Halo arc near top of box
    hx = (x1 + x2) // 2
    cv2.ellipse(frame, (hx, y1 + 6), (14, 4), 0, 0, 360, (230, 190, 210), 2)
    body_xyxy = [x1, y1, x2, y2]

    bar_xyxy: Optional[list[int]] = None
    if draw_bar:
        bx1 = max(2, hx - 28)
        bx2 = min(frame.shape[1] - 2, bx1 + 56)
        by1 = max(2, y1 - 18)
        by2 = by1 + 8
        cv2.rectangle(frame, (bx1, by1), (bx2 - 1, by2 - 1), (242, 242, 242), 1)
        cv2.rectangle(frame, (bx1 + 1, by1 + 1), (bx2 - 2, by2 - 2), (75, 220, 95), -1)
        bar_xyxy = [bx1, by1, bx2, by2]
    return body_xyxy, bar_xyxy


def _xyxy_to_norm(xyxy: Sequence[int], w: int = 1280, h: int = 720) -> tuple[float, float, float, float]:
    x1, y1, x2, y2 = xyxy
    return (
        (x1 + x2) / (2.0 * w),
        (y1 + y2) / (2.0 * h),
        (x2 - x1) / float(w),
        (y2 - y1) / float(h),
    )


def _write_rich_mcap_sample(
    root: Path,
    sample_id: str,
    *,
    entity_frames_bgr: Sequence[np.ndarray],
    ref_frame: Sequence[int],
    formation: Sequence[str],
    class_names: Sequence[str],
    per_frame_boxes: Dict[int, List[Dict[str, Any]]],
    label_sources: Sequence[int],
) -> Path:
    """Write a spec-valid MCAP with real 1280x720 PNG entities and corresponding `labels.pb`."""
    frame_count = len(ref_frame)
    entity_count = len(entity_frames_bgr)
    sdir = _write_sample_skeleton(
        root,
        sample_id,
        frame_count=frame_count,
        unique_png_count=entity_count,
        formation=list(formation),
    )

    buf = bytearray(b"\x89MCAP0\r\n")
    png_offsets: List[int] = []
    png_lengths: List[int] = []
    for img in entity_frames_bgr:
        ok, enc = cv2.imencode(".png", img)
        assert ok
        raw_png = enc.tobytes()
        png_offsets.append(len(buf))
        buf.extend(raw_png)
        png_lengths.append(len(raw_png))

    meta = pb.SampleMetadata()
    meta.sample_id = sample_id
    meta.capture_mode = "session"
    meta.server = "CN"
    meta.language = "zh-cn"
    meta.screenshot_method = "nemu"
    meta.battle_type = "normal"
    meta.boss = "StageTest"
    meta.slot_count = 3
    meta.max_cost = 10.0
    meta.width = 1280
    meta.height = 720
    meta.target_fps = 30.0
    meta.actual_fps = 30.0
    meta.formation.extend(formation)

    tl = pb.TimelineIndex()
    tl.frame_count = frame_count
    tl.entity_count = entity_count
    tl.ref_frame.extend(int(x) for x in ref_frame)
    tl.manual_flags.extend([0] * frame_count)
    tl.entity_mcap_png_offset.extend(png_offsets)
    tl.entity_mcap_png_length.extend(png_lengths)

    att_records: List[tuple[str, int, int, int]] = []
    for att_name, payload in (
        ("baas/sample_meta.pb", meta.SerializeToString()),
        ("baas/timeline_index.pb", tl.SerializeToString()),
    ):
        att_offset = len(buf)
        body = (
            struct.pack("<QQ", 0, 0)
            + _pack_mcap_str(att_name)
            + _pack_mcap_str("application/x-protobuf")
            + struct.pack("<Q", len(payload))
            + payload
            + struct.pack("<I", 0)
        )
        buf.extend(struct.pack("<BQ", 0x09, len(body)))
        buf.extend(body)
        att_records.append((att_name, att_offset, 9 + len(body), len(payload)))

    summary_start = len(buf)
    for att_name, att_offset, att_total_len, data_sz in att_records:
        idx_body = (
            struct.pack("<QQQQQ", att_offset, att_total_len, 0, 0, data_sz)
            + _pack_mcap_str(att_name)
            + _pack_mcap_str("application/x-protobuf")
        )
        buf.extend(struct.pack("<BQ", 0x0A, len(idx_body)))
        buf.extend(idx_body)

    buf.extend(struct.pack("<BQQQI", 0x02, 20, summary_start, 0, 0))
    buf.extend(b"\x89MCAP0\r\n")
    (sdir / f"{sample_id}_0.mcap").write_bytes(bytes(buf))

    # Build labels.pb
    id_by_name = {n: i for i, n in enumerate(class_names)}
    offsets = [0]
    y_cls: List[int] = []
    y_cx: List[float] = []
    y_cy: List[float] = []
    y_w: List[float] = []
    y_h: List[float] = []
    y_conf: List[float] = []
    valid_mask: List[int] = []

    for f in range(frame_count):
        src_val = int(label_sources[f])
        f_boxes = per_frame_boxes.get(f, [])
        for b in f_boxes:
            cid = id_by_name[b["cls_name"]]
            cx, cy, bw, bh = _xyxy_to_norm(b["xyxy"])
            y_cls.append(cid)
            y_cx.append(cx)
            y_cy.append(cy)
            y_w.append(bw)
            y_h.append(bh)
            y_conf.append(float(b.get("conf", 0.92)))
        offsets.append(len(y_cls))
        valid_mask.append(VALID_MASK_YOLO_BOXES if src_val in (1, 2) else 0)

    tbl = pb.BattleLabelTable(
        schema_version=1,
        sample_id=sample_id,
        frame_count=frame_count,
        label_source=[int(x) for x in label_sources],
        valid_mask=valid_mask,
        yolo_box_offset=offsets,
        yolo_cls=y_cls,
        yolo_cx=y_cx,
        yolo_cy=y_cy,
        yolo_w=y_w,
        yolo_h=y_h,
        yolo_conf=y_conf,
        yolo_class_names=list(class_names),
    )
    (sdir / "labels.pb").write_bytes(tbl.SerializeToString())
    return sdir


def _build_fixture_dataset(tmp_path: Path) -> tuple[Path, str]:
    """Create an isolated synthetic dataset covering all 3 buckets, duplicates, dropped & protected frames."""
    battle_root = tmp_path / "battle_root"
    battle_root.mkdir()
    classes = ["Shiroko*Terror", "Mutsuki (New Year)", "stu_h_bar", "Himari"]
    formation = ["Shiroko*Terror", "Mutsuki (New Year)", "Himari"]
    _write_classes_yaml(battle_root, classes)

    sample_id = "synth_batch_s1"
    # Timeline of 28 frames:
    #   f=0: RED (opening <15 + crowded overlap + mood bubble near edge)
    #   f=1, f=2: duplicate entity (entity 1), RED (opening <15) -> f=2 skipped by dedup
    #   f=3: DROPPED (ref_frame = -1) -> excluded
    #   f=4: HUMAN_VERIFIED (source=2) -> strictly excluded
    #   f=5: HUMAN_SKIP (source=3) -> strictly excluded
    #   f=6..14: HUMAN_VERIFIED (excluded so opening noise doesn't bloat tests)
    #   f=15: YELLOW (non-opening, bars != bodies -> 2 bodies, 1 bar)
    #   f=16: YELLOW (non-opening, low_conf = 0.42 < 0.55)
    #   f=17..20: GREEN (clean mid-battle, 2 separated bodies + 2 bars, conf=0.95)
    #   f=21..27: RED (7 non-opening crowded overlapping frames -> enables stratified pass sampling!)
    frame_count = 28
    entities: List[np.ndarray] = []
    ref_frame: List[int] = []
    label_sources: List[int] = []
    per_frame_boxes: Dict[int, List[Dict[str, Any]]] = {}

    def _add_entity(img: np.ndarray) -> int:
        eid = len(entities)
        entities.append(img)
        return eid

    # f=0: Red (opening + overlap + yellow mood bubble touching right edge of box 0)
    f0 = _make_active_combat_frame()
    b0a, h0a = _draw_student_and_bar(f0, 440, 210, 530, 330)
    b0b, h0b = _draw_student_and_bar(f0, 495, 220, 585, 340, body_bgr=(195, 130, 140))
    _draw_mood_bubble(f0, 535, 270, (95, 235, 250))
    eid0 = _add_entity(f0)

    # f=1, f=2: shared entity 1 (opening red)
    f1 = _make_active_combat_frame()
    b1a, h1a = _draw_student_and_bar(f1, 220, 220, 300, 340)
    b1b, h1b = _draw_student_and_bar(f1, 480, 220, 560, 340, body_bgr=(195, 130, 140))
    eid1 = _add_entity(f1)

    for f in range(frame_count):
        if f == 0:
            ref_frame.append(eid0)
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = [
                {"cls_name": "Shiroko*Terror", "xyxy": b0a, "conf": 0.92},
                {"cls_name": "Mutsuki (New Year)", "xyxy": b0b, "conf": 0.91},
                {"cls_name": "stu_h_bar", "xyxy": h0a, "conf": 0.96},
                {"cls_name": "stu_h_bar", "xyxy": h0b, "conf": 0.95},
            ]
        elif f in (1, 2):
            ref_frame.append(eid1)
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = [
                {"cls_name": "Shiroko*Terror", "xyxy": b1a, "conf": 0.93},
                {"cls_name": "Mutsuki (New Year)", "xyxy": b1b, "conf": 0.92},
                {"cls_name": "stu_h_bar", "xyxy": h1a, "conf": 0.95},
                {"cls_name": "stu_h_bar", "xyxy": h1b, "conf": 0.95},
            ]
        elif f == 3:
            ref_frame.append(-1)  # Dropped frame
            label_sources.append(LABEL_SOURCE_UNLABELED)
        elif f == 4:
            img = _make_active_combat_frame()
            ba, ha = _draw_student_and_bar(img, 240, 220, 320, 340)
            ref_frame.append(_add_entity(img))
            label_sources.append(LABEL_SOURCE_HUMAN_VERIFIED)
            per_frame_boxes[f] = [
                {"cls_name": "Shiroko*Terror", "xyxy": ba, "conf": 1.0},
                {"cls_name": "stu_h_bar", "xyxy": ha, "conf": 1.0},
            ]
        elif f == 5:
            img = _make_active_combat_frame()
            ref_frame.append(_add_entity(img))
            label_sources.append(LABEL_SOURCE_HUMAN_SKIP)
        elif 6 <= f <= 14:
            img = _make_active_combat_frame()
            ba, ha = _draw_student_and_bar(img, 240 + f, 220, 320 + f, 340)
            ref_frame.append(_add_entity(img))
            label_sources.append(LABEL_SOURCE_HUMAN_VERIFIED)
            per_frame_boxes[f] = [
                {"cls_name": "Shiroko*Terror", "xyxy": ba, "conf": 1.0},
                {"cls_name": "stu_h_bar", "xyxy": ha, "conf": 1.0},
            ]
        elif f == 15:
            # Yellow: bars != bodies (2 bodies, only 1 bar)
            img = _make_active_combat_frame()
            ba, ha = _draw_student_and_bar(img, 220, 220, 300, 340, draw_bar=True)
            bb, _hb = _draw_student_and_bar(img, 500, 220, 580, 340, draw_bar=False)
            ref_frame.append(_add_entity(img))
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = [
                {"cls_name": "Shiroko*Terror", "xyxy": ba, "conf": 0.90},
                {"cls_name": "Mutsuki (New Year)", "xyxy": bb, "conf": 0.88},
                {"cls_name": "stu_h_bar", "xyxy": ha, "conf": 0.93},
            ]
        elif f == 16:
            # Yellow: low confidence box (< 0.55)
            img = _make_active_combat_frame()
            ba, ha = _draw_student_and_bar(img, 230, 220, 310, 340)
            bb, hb = _draw_student_and_bar(img, 520, 220, 600, 340)
            ref_frame.append(_add_entity(img))
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = [
                {"cls_name": "Shiroko*Terror", "xyxy": ba, "conf": 0.42},
                {"cls_name": "Mutsuki (New Year)", "xyxy": bb, "conf": 0.91},
                {"cls_name": "stu_h_bar", "xyxy": ha, "conf": 0.94},
                {"cls_name": "stu_h_bar", "xyxy": hb, "conf": 0.94},
            ]
        elif 17 <= f <= 20:
            # Green: clean well-separated balanced bodies & bars (smooth trajectory into f=21)
            img = _make_active_combat_frame()
            step = f - 17
            ba, ha = _draw_student_and_bar(img, 260 + step * 25, 220, 340 + step * 25, 340)
            bb, hb = _draw_student_and_bar(img, 540 - step * 25, 220, 620 - step * 25, 340)
            ref_frame.append(_add_entity(img))
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = [
                {"cls_name": "Shiroko*Terror", "xyxy": ba, "conf": 0.95},
                {"cls_name": "Mutsuki (New Year)", "xyxy": bb, "conf": 0.94},
                {"cls_name": "stu_h_bar", "xyxy": ha, "conf": 0.96},
                {"cls_name": "stu_h_bar", "xyxy": hb, "conf": 0.96},
            ]
        else:
            # f=21..27: Red (crowded overlapping bodies; smooth motion from f=20 avoids QA-04B jump)
            img = _make_active_combat_frame()
            shift = (f - 21) * 4
            ba, ha = _draw_student_and_bar(img, 360 + shift, 220, 450 + shift, 340)
            bb, hb = _draw_student_and_bar(img, 415 + shift, 225, 505 + shift, 345)
            ref_frame.append(_add_entity(img))
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = [
                {"cls_name": "Shiroko*Terror", "xyxy": ba, "conf": 0.91},
                {"cls_name": "Mutsuki (New Year)", "xyxy": bb, "conf": 0.90},
                {"cls_name": "stu_h_bar", "xyxy": ha, "conf": 0.95},
                {"cls_name": "stu_h_bar", "xyxy": hb, "conf": 0.95},
            ]

    _write_rich_mcap_sample(
        battle_root,
        sample_id,
        entity_frames_bgr=entities,
        ref_frame=ref_frame,
        formation=formation,
        class_names=classes,
        per_frame_boxes=per_frame_boxes,
        label_sources=label_sources,
    )
    return battle_root, sample_id


def _run_helper_cli(argv: Sequence[str], capsys: pytest.CaptureFixture[str]) -> tuple[int, Dict[str, Any]]:
    rc = helper.main(list(argv))
    captured = capsys.readouterr()
    payload = json.loads(captured.out if rc == 0 else captured.err)
    return rc, payload


# ---------------------------------------------------------------------------
# 1. Stage 0 `plan` + Three-Bucket Triage + Renders + Resume
# ---------------------------------------------------------------------------


def test_helper_plan_triage_renders_and_resume(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "work"
    labels_path = battle_root / "samples" / sid / "labels.pb"
    sha_before = sha256_file(labels_path)

    rc, res = _run_helper_cli(
        [
            "plan",
            "--battle-root",
            str(battle_root),
            "--work-dir",
            str(work_dir),
            "--samples",
            sid,
            "--green-tile-count",
            "2",
            "--shard-max-frames",
            "180",
        ],
        capsys,
    )
    assert rc == 0, res
    assert sha256_file(labels_path) == sha_before

    manifest = json.loads((work_dir / "manifest.json").read_text(encoding="utf-8"))
    s_meta = manifest["samples"][sid]
    assert s_meta["labels_sha256"] == sha_before
    assert s_meta["counts"]["dropped_frames_excluded"] == 1  # f=3
    assert s_meta["counts"]["duplicate_frames_excluded"] == 1  # f=2
    assert s_meta["counts"]["protected_frames_excluded"] == 11  # f=4..14

    frames_map = s_meta["frames"]
    # Protected / dropped / duplicate frames MUST NEVER appear in manifest frames!
    for excluded_f in (2, 3, 4, 5, 6, 14):
        assert str(excluded_f) not in frames_map

    # Exact three-bucket triage verification
    assert frames_map["0"]["bucket"] == "red"
    assert {"OPENING_OR_FLASH_FRAME", "OVERLAP_CROWDED", "UI_BUBBLE_NEAR_EDGE"}.issubset(
        set(frames_map["0"]["high_risk_triggers"])
    )
    assert frames_map["1"]["bucket"] == "red"
    assert frames_map["15"]["bucket"] == "yellow"
    assert "BAR_BODY_COUNT_MISMATCH" in frames_map["15"]["triggers"]
    assert frames_map["16"]["bucket"] == "yellow"
    assert "LOW_CONFIDENCE_BOX" in frames_map["16"]["triggers"]
    for gf in ("17", "18", "19", "20"):
        assert frames_map[gf]["bucket"] == "green"
    for rf in ("21", "22", "23", "24", "25", "26", "27"):
        assert frames_map[rf]["bucket"] == "red"

    # Verify green contact sheet PNGs exist & decode cleanly (4 green frames / 2 tiles = 2 pages)
    green_pages = sorted((work_dir / "renders" / "green_pages").glob("*.png"))
    assert len(green_pages) == 2
    for gp in green_pages:
        img = cv2.imread(str(gp))
        assert img is not None and img.shape[0] > 100 and img.shape[1] > 300

    # Verify full raw + overlay PNGs and 3-panel red triplet PNGs exist & decode cleanly
    f0_renders = frames_map["0"]["renders"]
    raw_img = cv2.imread(f0_renders["raw_path"])
    ov_img = cv2.imread(f0_renders["overlay_path"])
    assert raw_img is not None and raw_img.shape[:2] == (720, 1280)
    assert ov_img is not None and ov_img.shape[1] == 1280
    assert len(f0_renders["triplets"]) >= 2
    for trip in f0_renders["triplets"]:
        t_img = cv2.imread(trip["triplet_path"])
        assert t_img is not None and t_img.shape[1] > 800 and t_img.shape[0] > 200

    # Verify +-2 adjacent context metadata in precision shard JSON
    prec_shards = [s for s in manifest["shards"] if s["bucket"] == "precision"]
    assert len(prec_shards) >= 1
    p_doc = json.loads(Path(prec_shards[0]["shard_path"]).read_text(encoding="utf-8"))
    assert "context_before_frames" in p_doc and "context_after_frames" in p_doc
    assert len(p_doc["frames"][0]["adjacent_context"]) >= 1

    # Verify `--resume` skips shards with valid completed outbox JSONL
    green_shards = [s for s in manifest["shards"] if s["bucket"] == "green"]
    assert len(green_shards) == 1
    gs = green_shards[0]
    outbox_lines = [
        json.dumps({"shard_id": gs["shard_id"], "sample_id": sid, "bucket": "green", "frame_idx": f, "decision": "pass"})
        for f in gs["frame_indices"]
    ]
    Path(gs["outbox_path"]).write_text("\n".join(outbox_lines) + "\n", encoding="utf-8")

    rc2, res2 = _run_helper_cli(
        [
            "plan",
            "--battle-root",
            str(battle_root),
            "--work-dir",
            str(work_dir),
            "--samples",
            sid,
            "--green-tile-count",
            "2",
            "--resume",
        ],
        capsys,
    )
    assert rc2 == 0
    gs_resumed = next(s for s in res2["shards"] if s["shard_id"] == gs["shard_id"])
    assert gs_resumed["status"] == "done"
    assert res2["totals"]["shards_done_resumed"] == 1

    # `--no-resume` resets status to pending
    rc3, res3 = _run_helper_cli(
        [
            "plan",
            "--battle-root",
            str(battle_root),
            "--work-dir",
            str(work_dir),
            "--samples",
            sid,
            "--green-tile-count",
            "2",
            "--no-resume",
        ],
        capsys,
    )
    assert rc3 == 0
    gs_fresh = next(s for s in res3["shards"] if s["shard_id"] == gs["shard_id"])
    assert gs_fresh["status"] == "pending"


# ---------------------------------------------------------------------------
# 2. `render-escalated`
# ---------------------------------------------------------------------------


def test_helper_render_escalated_and_protection(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "work"
    rc, _ = _run_helper_cli(
        ["plan", "--battle-root", str(battle_root), "--work-dir", str(work_dir), "--samples", sid],
        capsys,
    )
    assert rc == 0

    esc_file = work_dir / "esc.json"
    esc_file.write_text(
        json.dumps(
            {
                "escalated": [
                    {"sample_id": sid, "frame_idx": 18, "reason_code": "bad_box_edges", "reason": "halo clipped"},
                    {"sample_id": sid, "frame_idx": 4, "reason_code": "other_suspect", "reason": "human verified!"},
                ]
            }
        ),
        encoding="utf-8",
    )
    rc2, esc_res = _run_helper_cli(
        ["render-escalated", "--work-dir", str(work_dir), "--escalated-json", str(esc_file)],
        capsys,
    )
    assert rc2 == 0, esc_res
    assert esc_res["rendered_frames"] == 1
    assert len(esc_res["skipped_protected"]) == 1
    assert esc_res["skipped_protected"][0]["frame_idx"] == 4
    assert len(esc_res["escalated_shards"]) == 1

    esc_shard = esc_res["escalated_shards"][0]
    assert esc_shard["shard_id"] == f"esc_{sid}_000"
    esc_doc = json.loads(Path(esc_shard["shard_path"]).read_text(encoding="utf-8"))
    assert esc_doc["frame_indices"] == [18]
    renders = esc_doc["frames"][0]["renders"]
    assert cv2.imread(renders["raw_path"]) is not None
    assert cv2.imread(renders["overlay_path"]) is not None
    assert len(renders["triplets"]) == 4  # 2 bodies + 2 bars
    assert cv2.imread(renders["triplets"][0]["triplet_path"]) is not None


# ---------------------------------------------------------------------------
# 3. `select-verify` (All Mandatory Triggers + Stratified Pass + Zero Prose)
# ---------------------------------------------------------------------------


def test_helper_select_verify_rules_and_zero_prose_leakage(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "work"
    rc, _ = _run_helper_cli(
        ["plan", "--battle-root", str(battle_root), "--work-dir", str(work_dir), "--samples", sid],
        capsys,
    )
    assert rc == 0

    manifest = json.loads((work_dir / "manifest.json").read_text(encoding="utf-8"))
    frames_meta = manifest["samples"][sid]["frames"]
    sentinel = "SENTINEL_STAGE1_PROSE_DO_NOT_LEAK_XYZ"

    def _cands(f: int) -> List[Dict[str, Any]]:
        return [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in frames_meta[str(f)]["candidate_boxes"]]

    # Construct Stage 1 precision outbox records hitting every trigger type:
    # - f=0 (red): DEL (remove 1 box) -> MUST be selected
    f0_del = _cands(0)[:-1]
    # - f=1 (red): large shift (+10px on right edge of box 0) -> MUST be selected
    f1_shift = _cands(1)
    f1_shift[0]["xyxy"][2] += 10
    # - f=15 (yellow): tiny shift (+2px <= 6px) -> MUST NOT be selected
    f15_tiny = _cands(15)
    f15_tiny[0]["xyxy"][2] += 2
    # - f=16 (yellow): added box -> MUST be selected
    f16_add = _cands(16) + [{"cls_name": "stu_h_bar", "xyxy": [650, 200, 706, 208]}]
    # - f=21 (red): class changed -> MUST be selected
    f21_cls = _cands(21)
    f21_cls[0]["cls_name"] = "Mutsuki (New Year)"
    # - f=22 (red): uncertain -> MUST be selected
    f22_unc = _cands(22)
    # - f=23..27 (5 red frames): pass -> stratified sample ceil(5 * 0.25) = 2 frames deterministically

    outbox_records = [
        {"sample_id": sid, "bucket": "precision", "frame_idx": 0, "decision": "delete", "boxes": f0_del, "notes": sentinel},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 1, "decision": "edit", "boxes": f1_shift, "notes": sentinel},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 15, "decision": "edit", "boxes": f15_tiny, "notes": sentinel},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 16, "decision": "edit", "boxes": f16_add, "notes": sentinel},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 21, "decision": "edit", "boxes": f21_cls, "notes": sentinel},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 22, "decision": "uncertain", "boxes": f22_unc, "notes": sentinel},
    ]
    for rf in (23, 24, 25, 26, 27):
        outbox_records.append(
            {"sample_id": sid, "bucket": "precision", "frame_idx": rf, "decision": "pass", "boxes": _cands(rf), "notes": sentinel}
        )

    outbox_file = work_dir / "outbox" / f"prec_{sid}_000.jsonl"
    outbox_file.write_text("\n".join(json.dumps(r) for r in outbox_records) + "\n", encoding="utf-8")

    rc2, sel1 = _run_helper_cli(
        [
            "select-verify",
            "--work-dir",
            str(work_dir),
            "--verify-pass-sample-rate",
            "0.25",
            "--seed",
            "42",
        ],
        capsys,
    )
    assert rc2 == 0, sel1
    assert sel1["stats"]["selected_box_deletion"] == 1
    assert sel1["stats"]["selected_large_shift_gt_6px"] == 1
    assert sel1["stats"]["selected_box_added"] == 1
    assert sel1["stats"]["selected_class_changed"] == 1
    assert sel1["stats"]["selected_uncertain"] == 1
    assert sel1["stats"]["red_pass_pool_size"] == 5
    assert sel1["stats"]["selected_red_pass_sample"] == 2  # ceil(5 * 0.25) = 2
    assert sel1["stats"]["selected_total"] == 7

    assert len(sel1["verify_shards"]) == 1
    vs_path = Path(sel1["verify_shards"][0]["shard_path"])
    raw_vs_text = vs_path.read_text(encoding="utf-8")

    # ANTI-ANCHORING INVARIANT: ZERO Stage 1 prose leakage!
    assert sentinel not in raw_vs_text
    vs_doc = json.loads(raw_vs_text)
    assert len(vs_doc["frames"]) <= 25
    selected_fs = set(vs_doc["frame_indices"])
    assert {0, 1, 16, 21, 22}.issubset(selected_fs)
    assert 15 not in selected_fs  # small 2px edit on yellow frame not selected
    for fe in vs_doc["frames"]:
        assert "notes" not in fe
        assert "edge_checks" not in fe
        assert "reason" not in fe

    # Reproducibility check with fixed seed
    rc3, sel2 = _run_helper_cli(
        [
            "select-verify",
            "--work-dir",
            str(work_dir),
            "--verify-pass-sample-rate",
            "0.25",
            "--seed",
            "42",
        ],
        capsys,
    )
    assert rc3 == 0
    vs_doc2 = json.loads(Path(sel2["verify_shards"][0]["shard_path"]).read_text(encoding="utf-8"))
    assert vs_doc2["frame_indices"] == vs_doc["frame_indices"]


# ---------------------------------------------------------------------------
# 4. `merge` (Dry-Run, Commit, Protection, Deduplication, Validation, Verdicts)
# ---------------------------------------------------------------------------


def test_helper_merge_dryrun_commit_protection_validation_and_verdicts(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "work"
    labels_path = battle_root / "samples" / sid / "labels.pb"
    review_path = battle_root / "samples" / sid / "ai_review.json"
    labels_sha_before = sha256_file(labels_path)

    rc, _ = _run_helper_cli(
        ["plan", "--battle-root", str(battle_root), "--work-dir", str(work_dir), "--samples", sid],
        capsys,
    )
    assert rc == 0

    manifest = json.loads((work_dir / "manifest.json").read_text(encoding="utf-8"))
    frames_meta = manifest["samples"][sid]["frames"]

    def _cands(f: int) -> List[Dict[str, Any]]:
        return [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in frames_meta[str(f)]["candidate_boxes"]]

    # Prepare outbox & verified records covering all adjudication & safety rules:
    # - f=0: Stage 1 deletes 1 box; Verifier sets `del_uncertain=True` -> MUST conservatively restore original 4 boxes + needs_human_attention=True!
    f0_orig = _cands(0)
    f0_del = f0_orig[:-1]
    # - f=1: Stage 1 shifts box 0 right edge +10px; Verifier approves -> adopt Stage 1 boxes
    f1_edit = _cands(1)
    f1_edit[0]["xyxy"][2] += 10
    # - f=15: Stage 1 adds bar; Verifier revises with custom box -> adopt Verifier boxes!
    f15_s1 = _cands(15)
    f15_revised = _cands(15) + [{"cls_name": "stu_h_bar", "xyxy": [512, 202, 568, 210]}]
    # - f=16: Duplicate outbox entries across two files (precision + escalated) -> must collapse to 1 proposal!
    f16_edit = _cands(16)
    f16_edit[0]["xyxy"][0] -= 3
    # - f=4: HUMAN_VERIFIED frame injected forcibly into outbox -> MUST be blocked into skipped_protected!
    # - f=5: HUMAN_SKIP frame injected forcibly into outbox -> MUST be blocked into skipped_protected!
    # - f=21: Illegal out-of-bounds box [-50, 10, 1400, 800] -> MUST be quarantined in rejected_frames!
    # - f=22: Unregistered class "GhostStudent" -> MUST be quarantined in rejected_frames!

    outbox_1 = [
        {"sample_id": sid, "bucket": "precision", "frame_idx": 0, "decision": "delete", "boxes": f0_del},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 1, "decision": "edit", "boxes": f1_edit},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 15, "decision": "edit", "boxes": f15_s1},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 16, "decision": "edit", "boxes": f16_edit},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 4, "decision": "edit", "boxes": []},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 5, "decision": "edit", "boxes": []},
        {
            "sample_id": sid,
            "bucket": "precision",
            "frame_idx": 21,
            "decision": "edit",
            "boxes": [{"cls_name": "Shiroko*Terror", "xyxy": [-50, 10, 1400, 800]}],
        },
        {
            "sample_id": sid,
            "bucket": "precision",
            "frame_idx": 22,
            "decision": "edit",
            "boxes": [{"cls_name": "GhostStudent", "xyxy": [200, 200, 300, 320]}],
        },
    ]
    # Duplicate higher-priority escalated record for f=16
    outbox_2 = [
        {"sample_id": sid, "bucket": "escalated", "frame_idx": 16, "decision": "edit", "boxes": f16_edit},
    ]
    (work_dir / "outbox" / f"prec_{sid}_000.jsonl").write_text(
        "\n".join(json.dumps(r) for r in outbox_1) + "\n", encoding="utf-8"
    )
    (work_dir / "outbox" / f"esc_{sid}_000.jsonl").write_text(
        "\n".join(json.dumps(r) for r in outbox_2) + "\n", encoding="utf-8"
    )

    verified_recs = [
        {
            "sample_id": sid,
            "frame_idx": 0,
            "verdict": "uncertain",
            "boxes": f0_del,
            "del_uncertain": True,
            "needs_human_attention": True,
        },
        {
            "sample_id": sid,
            "frame_idx": 1,
            "verdict": "approve",
            "boxes": f1_edit,
            "del_uncertain": False,
            "needs_human_attention": False,
        },
        {
            "sample_id": sid,
            "frame_idx": 15,
            "verdict": "revise",
            "boxes": f15_revised,
            "del_uncertain": False,
            "needs_human_attention": False,
        },
    ]
    (work_dir / "verified" / f"verify_{sid}_000.jsonl").write_text(
        "\n".join(json.dumps(r) for r in verified_recs) + "\n", encoding="utf-8"
    )

    # 1) Dry-run merge (no --commit)
    rc_dry, dry_res = _run_helper_cli(["merge", "--work-dir", str(work_dir)], capsys)
    assert rc_dry == 0, dry_res
    assert dry_res["committed"] is False
    assert dry_res["labels_pb_untouched"] is True
    assert not review_path.exists()
    assert sha256_file(labels_path) == labels_sha_before
    assert Path(dry_res["summary_path"]).is_file()
    report_txt = Path(dry_res["report_path"]).read_text(encoding="utf-8")
    assert "BAAS 批量多 Agent 标注流水线执行报告" in report_txt

    # 2) Real commit merge (--commit)
    rc_c, commit_res = _run_helper_cli(["merge", "--work-dir", str(work_dir), "--commit"], capsys)
    assert rc_c == 0, commit_res
    assert commit_res["committed"] is True
    assert commit_res["transport"] == "local_filelock"
    assert commit_res["labels_pb_untouched"] is True
    assert sha256_file(labels_path) == labels_sha_before  # labels.pb NEVER touched!

    # Verify protection & rejection stats
    prot_frames = {x["frame_idx"] for x in commit_res["skipped_protected"]}
    assert prot_frames == {4, 5}
    rej_frames = {x["frame_idx"] for x in commit_res["rejected_frames"]}
    assert rej_frames == {21, 22}
    assert commit_res["totals"]["verdict_approve"] == 1
    assert commit_res["totals"]["verdict_revise"] == 1
    assert commit_res["totals"]["verdict_uncertain_conservative"] == 1
    assert commit_res["totals"]["proposals_committed"] == 4  # f=0, 1, 15, 16

    # Verify ai_review.json contents strictly obey single-frame replacement & adjudication rules
    review_doc = json.loads(review_path.read_text(encoding="utf-8"))
    issues = review_doc["issues"]
    assert len(issues) == 4
    by_frame = {iss["anchor_frame"]: iss for iss in issues}
    assert set(by_frame.keys()) == {0, 1, 15, 16}

    for f_idx, iss in by_frame.items():
        patch = iss["proposed_patch"]
        assert patch["op"] == "replace_frame_boxes"
        assert patch["frame_idx"] == f_idx
        assert patch["expand_duplicate_run"] is False

    # f=0 conservatively retained all 4 boxes despite Stage 1 deletion!
    assert len(by_frame[0]["proposed_patch"]["boxes"]) == 4
    assert "[NEEDS_HUMAN_ATTENTION]" in by_frame[0]["message"]
    assert by_frame[0]["severity"] == "warning"

    # f=15 adopted Verifier's revised 4 boxes (original had 3)!
    assert len(by_frame[15]["proposed_patch"]["boxes"]) == 4
    assert "verifier_revised" in by_frame[15]["message"]

    # f=1 adopted Stage 1's approved +10px edit
    f1_box0 = by_frame[1]["proposed_patch"]["boxes"][0]
    assert round((f1_box0["cx"] + 0.5 * f1_box0["w"]) * 1280) == f1_edit[0]["xyxy"][2]

    # 3) Idempotent re-commit does not duplicate proposals on the same frames
    rc_c2, _ = _run_helper_cli(["merge", "--work-dir", str(work_dir), "--commit"], capsys)
    assert rc_c2 == 0
    review_doc2 = json.loads(review_path.read_text(encoding="utf-8"))
    assert len(review_doc2["issues"]) == 4


# ---------------------------------------------------------------------------
# 5. AST Static Compliance Audit of `batch_annotate_workflow.py`
# ---------------------------------------------------------------------------


def test_workflow_script_ast_compliance() -> None:
    assert WORKFLOW_SCRIPT_PATH.is_file()
    # Must NOT ship an unvalidated workflow.json in workflows/
    assert not (WORKFLOWS_DIR / "workflow.json").exists()

    raw_bytes = WORKFLOW_SCRIPT_PATH.read_bytes()
    assert not raw_bytes.startswith(b"\xef\xbb\xbf"), "File must be UTF-8 without BOM"
    assert b"\r\n" not in raw_bytes, "File must use LF line endings"

    source = raw_bytes.decode("utf-8")
    tree = ast.parse(source, filename=str(WORKFLOW_SCRIPT_PATH))

    # 1) Only Python standard library imports allowed (zero local / third-party imports)
    stdlib = set(sys.stdlib_module_names)
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            for alias in node.names:
                top = alias.name.split(".")[0]
                assert top in stdlib, f"Non-stdlib import forbidden in run_workflow script: {alias.name}"
        elif isinstance(node, ast.ImportFrom):
            assert node.level == 0, "Relative imports forbidden in run_workflow script"
            assert node.module is not None
            top = node.module.split(".")[0]
            assert top in stdlib, f"Non-stdlib import forbidden in run_workflow script: {node.module}"

    # 2) Every `try` catching `Exception` must have `except BudgetExceeded: raise` strictly BEFORE it,
    #    and no async orchestration block may swallow `CancelledError`.
    def _exc_name(expr: Optional[ast.expr]) -> str:
        if expr is None:
            return ""
        if isinstance(expr, ast.Name):
            return expr.id
        if isinstance(expr, ast.Attribute):
            return expr.attr
        return ""

    try_with_exception_count = 0
    for node in ast.walk(tree):
        if isinstance(node, ast.Try):
            handler_names = [_exc_name(h.type) for h in node.handlers]
            assert "CancelledError" not in handler_names, "Must never catch asyncio.CancelledError"
            if "BaseException" in handler_names:
                be_idx = handler_names.index("BaseException")
                be_body = node.handlers[be_idx].body
                assert any(isinstance(stmt, ast.Raise) for stmt in be_body), "except BaseException must re-raise"
            if "Exception" in handler_names:
                try_with_exception_count += 1
                assert "BudgetExceeded" in handler_names, "try/except Exception must catch BudgetExceeded first"
                b_idx = handler_names.index("BudgetExceeded")
                e_idx = handler_names.index("Exception")
                assert b_idx < e_idx, "except BudgetExceeded must appear strictly before except Exception"
                # Verify BudgetExceeded handler immediately re-raises
                b_body = node.handlers[b_idx].body
                assert any(isinstance(stmt, ast.Raise) for stmt in b_body)
    assert try_with_exception_count >= 3, "Expected per-shard try/except blocks in Green, Precision, and Verifier"


# ---------------------------------------------------------------------------
# 6. End-to-End `batch_annotate_workflow.py` Execution with In-Memory Stub
# ---------------------------------------------------------------------------


class _StubBudgetExceeded(Exception):
    pass


async def _exec_workflow_script(
    wf_args: Dict[str, Any],
    agent_handler: Callable[[str, Dict[str, Any], Optional[str], Optional[str]], Any],
    *,
    token_cost_per_agent: int = 1000,
) -> tuple[Dict[str, Any], Dict[str, Any]]:
    """Compile and await `batch_annotate_workflow.py` top-level async code under a faithful stub runtime."""
    source = WORKFLOW_SCRIPT_PATH.read_text(encoding="utf-8")
    code = compile(source, str(WORKFLOW_SCRIPT_PATH), "exec", flags=ast.PyCF_ALLOW_TOP_LEVEL_AWAIT)

    phases: List[str] = []
    logs: List[str] = []
    agent_calls: List[Dict[str, Any]] = []
    budget_state: Dict[str, Any] = {
        "max_tokens": None,
        "max_agents": None,
        "spent_tokens": 0,
        "spent_agents": 0,
        "active": False,
    }

    def _phase(name: str) -> None:
        phases.append(name)

    def _log(*parts: Any) -> None:
        logs.append(" ".join(str(p) for p in parts))

    def _tokens_used(_scope: Any = None) -> Dict[str, int]:
        tot = int(budget_state["spent_tokens"])
        return {
            "input_tokens": tot // 2,
            "output_tokens": tot // 4,
            "cache_read_tokens": tot - (tot // 2) - (tot // 4),
            "total_tokens": tot,
        }

    def _agent(
        prompt: Optional[str] = None,
        schema: Any = None,
        role: Optional[str] = None,
        type_name: str = "self",
        workspace: str = "inherit",
        model: Optional[str] = None,
    ):
        assert schema is not None, "Every agent() call MUST supply a strict JSON schema"

        async def _run() -> Any:
            if budget_state["active"]:
                if budget_state["max_agents"] is not None and budget_state["spent_agents"] >= budget_state["max_agents"]:
                    raise _StubBudgetExceeded(f"max_agents={budget_state['max_agents']} exceeded")
                if budget_state["max_tokens"] is not None and budget_state["spent_tokens"] >= budget_state["max_tokens"]:
                    raise _StubBudgetExceeded(f"max_tokens={budget_state['max_tokens']} exceeded")
            budget_state["spent_agents"] += 1
            agent_calls.append({"role": role, "model": model, "schema": schema, "prompt": prompt or ""})
            result = agent_handler(prompt or "", schema, role, model)
            if asyncio.iscoroutine(result):
                result = await result
            budget_state["spent_tokens"] += token_cost_per_agent
            if budget_state["active"]:
                if budget_state["max_tokens"] is not None and budget_state["spent_tokens"] > budget_state["max_tokens"]:
                    raise _StubBudgetExceeded(f"max_tokens={budget_state['max_tokens']} exceeded")
            return result

        return _run()

    async def _parallel(items: Sequence[Any], fn: Callable[[Any], Any]) -> List[Any]:
        tasks = [asyncio.create_task(fn(it)) for it in items]
        try:
            return list(await asyncio.gather(*tasks))
        except BaseException:
            for t in tasks:
                if not t.done():
                    t.cancel()
            raise

    async def _pipeline(items: Sequence[Any], fn: Callable[[Any], Any]) -> List[Any]:
        out = []
        for it in items:
            out.append(await fn(it))
        return out

    async def _with_budget(
        fn_or_coro: Any,
        max_tokens: Optional[int] = None,
        max_agents: Optional[int] = None,
        max_seconds: Optional[int] = None,
        *,
        timeout: Optional[int] = None,
    ) -> Any:
        assert callable(fn_or_coro), "with_budget should receive a callable to bind created agents"
        budget_state["max_tokens"] = max_tokens
        budget_state["max_agents"] = max_agents
        budget_state["active"] = True
        scope = {"name": "stub_scope"}
        try:
            res = fn_or_coro(scope)
            return await res
        finally:
            budget_state["active"] = False

    env: Dict[str, Any] = {
        "__name__": "__main__",
        "__file__": str(WORKFLOW_SCRIPT_PATH),
        "phase": _phase,
        "log": _log,
        "agent": _agent,
        "parallel": _parallel,
        "pipeline": _pipeline,
        "with_budget": _with_budget,
        "tokens_used": _tokens_used,
        "BudgetExceeded": _StubBudgetExceeded,
        "args": wf_args,
        "CONVERSATION_ID": "test-conv-001",
        "WORKSPACES": (str(PY_ROOT),),
    }
    coro = eval(code, env)
    await coro
    return env["_workflow_output"], {"phases": phases, "logs": logs, "agent_calls": agent_calls}


@pytest.mark.asyncio
async def test_workflow_e2e_dry_run(tmp_path: Path) -> None:
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "wf_dry"
    labels_sha_before = sha256_file(battle_root / "samples" / sid / "labels.pb")

    def _never_called(*_a: Any) -> Any:
        raise AssertionError("No LLM agents should be called in dry_run=True")

    out, trace = await _exec_workflow_script(
        {
            "battle_root": str(battle_root),
            "sample_ids": [sid],
            "work_dir": str(work_dir),
            "annotator_python": sys.executable,
            "helper_path": str(HELPER_PATH),
            "dry_run": True,
        },
        _never_called,
    )
    assert out["status"] == "dry_run_ok"
    assert len(trace["agent_calls"]) == 0
    assert trace["phases"] == ["Stage 0: Triage & Offline Render"]
    assert sha256_file(battle_root / "samples" / sid / "labels.pb") == labels_sha_before
    assert not (battle_root / "samples" / sid / "ai_review.json").exists()


@pytest.mark.asyncio
async def test_workflow_e2e_full_four_stages_with_green_escalation(tmp_path: Path) -> None:
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "wf_full"
    labels_sha_before = sha256_file(battle_root / "samples" / sid / "labels.pb")

    def _stub_agent(prompt: str, _schema: Dict[str, Any], role: Optional[str], model: Optional[str]) -> Dict[str, Any]:
        role_s = role or ""
        if role_s.startswith("Green Screen "):
            assert model == "flash"
            shard_id = role_s.split("Green Screen ", 1)[1]
            s_doc = json.loads((work_dir / "shards" / f"{shard_id}.json").read_text(encoding="utf-8"))
            # Escalate green frame 18!
            return {
                "shard_id": shard_id,
                "sample_id": sid,
                "screened_frames": s_doc["frame_indices"],
                "escalated_frames": [
                    {"frame_idx": 18, "reason_code": "bad_box_edges", "reason": "Halo possibly clipped"}
                ],
                "summary": "Escalated 1 frame",
            }
        if role_s.startswith("Precision Audit "):
            shard_id = role_s.split("Precision Audit ", 1)[1]
            s_doc = json.loads((work_dir / "shards" / f"{shard_id}.json").read_text(encoding="utf-8"))
            frames_out = []
            for fe in s_doc["frames"]:
                f_idx = fe["frame_idx"]
                boxes = [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in fe["candidate_boxes"]]
                if f_idx == 0:
                    # Delete 1 box on f=0 -> triggers mandatory verification!
                    frames_out.append(
                        {
                            "frame_idx": f_idx,
                            "decision": "delete",
                            "boxes": boxes[:-1],
                            "edge_checks": [],
                            "notes": "STAGE1_SECRET_NOTES_ZERO_LEAK",
                        }
                    )
                elif f_idx == 18:
                    # Edit escalated green frame 18 by +8px -> triggers verification!
                    boxes[0]["xyxy"][1] -= 8
                    frames_out.append(
                        {
                            "frame_idx": f_idx,
                            "decision": "edit",
                            "boxes": boxes,
                            "edge_checks": [],
                            "notes": "STAGE1_SECRET_NOTES_ZERO_LEAK",
                        }
                    )
                else:
                    frames_out.append(
                        {
                            "frame_idx": f_idx,
                            "decision": "pass",
                            "boxes": boxes,
                            "edge_checks": [],
                            "notes": "STAGE1_SECRET_NOTES_ZERO_LEAK",
                        }
                    )
            return {"shard_id": shard_id, "sample_id": sid, "frames": frames_out}
        if role_s.startswith("Cross-Verifier "):
            assert "STAGE1_SECRET_NOTES_ZERO_LEAK" not in prompt
            v_id = role_s.split("Cross-Verifier ", 1)[1]
            v_doc = json.loads((work_dir / "verify_shards" / f"{v_id}.json").read_text(encoding="utf-8"))
            verdicts = []
            for fe in v_doc["frames"]:
                f_idx = fe["frame_idx"]
                if f_idx == 0:
                    # Reject deletion conservatively
                    verdicts.append(
                        {
                            "frame_idx": f_idx,
                            "verdict": "uncertain",
                            "boxes": fe["proposed_boxes"],
                            "del_uncertain": True,
                            "needs_human_attention": True,
                            "notes": "Faint silhouette visible in CLAHE",
                        }
                    )
                else:
                    verdicts.append(
                        {
                            "frame_idx": f_idx,
                            "verdict": "approve",
                            "boxes": fe["proposed_boxes"],
                            "del_uncertain": False,
                            "needs_human_attention": False,
                            "notes": "Verified clean",
                        }
                    )
            return {"verify_shard_id": v_id, "sample_id": sid, "verdicts": verdicts}
        raise AssertionError(f"Unexpected role: {role_s}")

    out, trace = await _exec_workflow_script(
        {
            "battle_root": str(battle_root),
            "sample_ids": [sid],
            "work_dir": str(work_dir),
            "annotator_python": sys.executable,
            "helper_path": str(HELPER_PATH),
            "green_model": "flash",
            "precision_model": "inherit",
            "verifier_model": "inherit",
            "verify_pass_sample_rate": 0.15,
            "commit_proposals": True,
        },
        _stub_agent,
    )

    assert out["status"] == "ok"
    assert out["budget_exceeded"] is False
    assert out["failed_shards"] == []
    assert trace["phases"] == [
        "Stage 0: Triage & Offline Render",
        "Stage 1: Tiered Parallel Vision Audit",
        "Stage 2: Independent Cross-Verification",
        "Stage 3: Single-Writer Merge & QA Gate",
    ]
    assert out["stage_stats"]["green_completed"] == 1
    assert out["stage_stats"]["green_escalated_frames"] == 1
    assert out["stage_stats"]["precision_completed"] == 2  # base prec shard + escalated shard
    assert out["stage_stats"]["verifier_completed"] == 1

    # Verify labels.pb untouched & ai_review.json committed properly
    assert sha256_file(battle_root / "samples" / sid / "labels.pb") == labels_sha_before
    review_doc = json.loads((battle_root / "samples" / sid / "ai_review.json").read_text(encoding="utf-8"))
    by_f = {iss["anchor_frame"]: iss for iss in review_doc["issues"]}
    assert 0 in by_f and len(by_f[0]["proposed_patch"]["boxes"]) == 4  # conservative keep!
    assert 18 in by_f  # escalated green frame edited & approved!
    assert Path(out["report_path"]).is_file()
    assert Path(out["summary_path"]).is_file()


@pytest.mark.asyncio
async def test_workflow_e2e_single_shard_fault_isolation_and_budget_exceeded(tmp_path: Path) -> None:
    battle_root, sid = _build_fixture_dataset(tmp_path)

    # --- Case A: Single shard failure does NOT cancel sibling shard in same parallel wave ---
    work_fault = tmp_path / "wf_fault"

    def _faulty_agent(_prompt: str, _schema: Dict[str, Any], role: Optional[str], _model: Optional[str]) -> Dict[str, Any]:
        role_s = role or ""
        if role_s.startswith("Green Screen "):
            shard_id = role_s.split("Green Screen ", 1)[1]
            s_doc = json.loads((work_fault / "shards" / f"{shard_id}.json").read_text(encoding="utf-8"))
            return {
                "shard_id": shard_id,
                "sample_id": sid,
                "screened_frames": s_doc["frame_indices"],
                "escalated_frames": [],
                "summary": "All clean",
            }
        if role_s.startswith("Precision Audit "):
            shard_id = role_s.split("Precision Audit ", 1)[1]
            if shard_id.endswith("_000"):
                raise RuntimeError("Simulated transient shard failure")
            s_doc = json.loads((work_fault / "shards" / f"{shard_id}.json").read_text(encoding="utf-8"))
            frames_out = []
            for fe in s_doc["frames"]:
                boxes = [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in fe["candidate_boxes"]]
                boxes[0]["xyxy"][0] -= 4
                frames_out.append(
                    {"frame_idx": fe["frame_idx"], "decision": "edit", "boxes": boxes, "edge_checks": [], "notes": "ok"}
                )
            return {"shard_id": shard_id, "sample_id": sid, "frames": frames_out}
        if role_s.startswith("Cross-Verifier "):
            v_id = role_s.split("Cross-Verifier ", 1)[1]
            v_doc = json.loads((work_fault / "verify_shards" / f"{v_id}.json").read_text(encoding="utf-8"))
            return {
                "verify_shard_id": v_id,
                "sample_id": sid,
                "verdicts": [
                    {
                        "frame_idx": fe["frame_idx"],
                        "verdict": "approve",
                        "boxes": fe["proposed_boxes"],
                        "del_uncertain": False,
                        "needs_human_attention": False,
                        "notes": "ok",
                    }
                    for fe in v_doc["frames"]
                ],
            }
        raise AssertionError(f"Unexpected role: {role_s}")

    out_fault, _ = await _exec_workflow_script(
        {
            "battle_root": str(battle_root),
            "sample_ids": [sid],
            "work_dir": str(work_fault),
            "annotator_python": sys.executable,
            "helper_path": str(HELPER_PATH),
            "shard_max_frames": 5,  # splits 11 red/yellow frames into 3 precision shards in same wave!
            "max_concurrency": 4,
            "commit_proposals": False,
        },
        _faulty_agent,
    )
    assert out_fault["status"] == "ok"
    assert len(out_fault["failed_shards"]) == 1
    assert out_fault["failed_shards"][0]["shard_id"].endswith("_000")
    assert out_fault["stage_stats"]["precision_completed"] == 2  # Sibling shards survived and wrote outbox!
    assert out_fault["merge"]["totals"]["proposals_ready"] >= 1

    # --- Case B: BudgetExceeded stops LLM stages early, Stage 3 STILL merges completed outboxes ---
    work_budget = tmp_path / "wf_budget"

    def _budget_agent(_prompt: str, _schema: Dict[str, Any], role: Optional[str], _model: Optional[str]) -> Dict[str, Any]:
        role_s = role or ""
        if role_s.startswith("Green Screen "):
            shard_id = role_s.split("Green Screen ", 1)[1]
            s_doc = json.loads((work_budget / "shards" / f"{shard_id}.json").read_text(encoding="utf-8"))
            return {
                "shard_id": shard_id,
                "sample_id": sid,
                "screened_frames": s_doc["frame_indices"],
                "escalated_frames": [],
                "summary": "Clean",
            }
        if role_s.startswith("Precision Audit "):
            shard_id = role_s.split("Precision Audit ", 1)[1]
            s_doc = json.loads((work_budget / "shards" / f"{shard_id}.json").read_text(encoding="utf-8"))
            frames_out = []
            for fe in s_doc["frames"]:
                boxes = [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in fe["candidate_boxes"]]
                boxes[0]["xyxy"][0] -= 3
                frames_out.append(
                    {"frame_idx": fe["frame_idx"], "decision": "edit", "boxes": boxes, "edge_checks": [], "notes": "ok"}
                )
            return {"shard_id": shard_id, "sample_id": sid, "frames": frames_out}
        raise AssertionError(f"Should not reach verifier when max_agents=2: {role_s}")

    out_budget, trace_budget = await _exec_workflow_script(
        {
            "battle_root": str(battle_root),
            "sample_ids": [sid],
            "work_dir": str(work_budget),
            "annotator_python": sys.executable,
            "helper_path": str(HELPER_PATH),
            "shard_max_frames": 5,
            "max_concurrency": 1,  # Wave 1 green (agent 1), wave 1 prec_000 (agent 2), prec_001 hits max_agents=2!
            "max_agents": 2,
            "commit_proposals": False,
        },
        _budget_agent,
    )
    assert out_budget["status"] == "budget_stopped_merged"
    assert out_budget["budget_exceeded"] is True
    assert "Stage 3: Single-Writer Merge & QA Gate" in trace_budget["phases"]
    assert out_budget["stage_stats"]["precision_completed"] == 1
    assert out_budget["merge"]["totals"]["proposals_ready"] >= 1
    assert Path(out_budget["report_path"]).is_file()
    assert out_budget["tokens_used"]["total_tokens"] == 2000


# ---------------------------------------------------------------------------
# 7. Regression Tests for All 8 Security & Edge-Case Fixes
# ---------------------------------------------------------------------------


def test_merge_closed_stale_id_collision_and_overlapping_proposals(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """Fix 1: Historical dismissed/stale IDs auto-suffix (`-r2`), and overlapping open proposals are quarantined."""
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "work_ids"
    rc, _ = _run_helper_cli(
        ["plan", "--battle-root", str(battle_root), "--work-dir", str(work_dir), "--samples", sid],
        capsys,
    )
    assert rc == 0

    manifest = json.loads((work_dir / "manifest.json").read_text(encoding="utf-8"))
    frames_meta = manifest["samples"][sid]["frames"]

    def _cands(f: int) -> List[Dict[str, Any]]:
        return [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in frames_meta[str(f)]["candidate_boxes"]]

    # Seed ai_review.json with:
    # - f=1: dismissed historical issue carrying the exact default ID `batch-wf-{sid}-f000001`
    # - f=15..16: open non-stale multi-frame proposed_patch covering both f=15 and f=16 -> MUST quarantine!
    # - f=17: two duplicate open non-stale single-frame proposed_patches -> MUST quarantine!
    from baas_annotator.columnar_store import BattleDatasetWorkspace

    ws = BattleDatasetWorkspace(battle_root)
    try:
        st = ws.get_sample_store(sid)
        d1 = st.compute_slice_box_digest(1, 1)
        d15_16 = st.compute_slice_box_digest(15, 16)
        d17 = st.compute_slice_box_digest(17, 17)
        seeded_doc = {
            "schema": "baas.ai_review.v1",
            "frame_number_base": 0,
            "range_end_inclusive": True,
            "sample_id": sid,
            "frame_count": st.frame_count,
            "label_sha256": st.labels_sha256,
            "updated_at": "2026-12-26T00:00:00Z",
            "reviewer": "human_ui",
            "decision": "pending",
            "summary": {"errors": 0, "warnings": 0, "infos": 0, "open_count": 3, "audited_frames": st.frame_count},
            "issues": [
                {
                    "id": f"batch-wf-{sid}-f000001",
                    "rule_id": helper.BATCH_PROPOSAL_RULE_ID,
                    "severity": "info",
                    "status": "dismissed",
                    "target_label_source": 1,
                    "start_frame": 1,
                    "end_frame": 1,
                    "anchor_frame": 1,
                    "anchor_frame_box_digest": d1,
                    "message": "Previously dismissed",
                    "proposed_patch": {"op": "replace_frame_boxes", "frame_idx": 1, "boxes": [], "expand_duplicate_run": False},
                    "stale": False,
                    "resolution_note": "old",
                },
                {
                    "id": "multi-range-open-15-16",
                    "rule_id": "QA_MULTI",
                    "severity": "warning",
                    "status": "open",
                    "target_label_source": 1,
                    "start_frame": 15,
                    "end_frame": 16,
                    "anchor_frame": 15,
                    "anchor_frame_box_digest": d15_16,
                    "message": "Multi-frame open patch",
                    "proposed_patch": {"op": "delete_boxes_in_range", "start_frame": 15, "end_frame": 16},
                    "stale": False,
                    "resolution_note": "",
                },
                {
                    "id": "dup-open-17-a",
                    "rule_id": "ASSIST_A",
                    "severity": "info",
                    "status": "open",
                    "target_label_source": 1,
                    "start_frame": 17,
                    "end_frame": 17,
                    "anchor_frame": 17,
                    "anchor_frame_box_digest": d17,
                    "message": "Open proposal A",
                    "proposed_patch": {"op": "replace_frame_boxes", "frame_idx": 17, "boxes": [], "expand_duplicate_run": False},
                    "stale": False,
                    "resolution_note": "",
                },
                {
                    "id": "dup-open-17-b",
                    "rule_id": "ASSIST_B",
                    "severity": "info",
                    "status": "open",
                    "target_label_source": 1,
                    "start_frame": 17,
                    "end_frame": 17,
                    "anchor_frame": 17,
                    "anchor_frame_box_digest": d17,
                    "message": "Open proposal B",
                    "proposed_patch": {"op": "replace_frame_boxes", "frame_idx": 17, "boxes": [], "expand_duplicate_run": False},
                    "stale": False,
                    "resolution_note": "",
                },
            ],
        }
        (battle_root / "samples" / sid / "ai_review.json").write_text(
            json.dumps(seeded_doc, indent=2) + "\n", encoding="utf-8"
        )
    finally:
        ws.close_all()

    outbox_recs = []
    for f in (1, 15, 17):
        b = _cands(f)
        b[0]["xyxy"][0] -= 3
        outbox_recs.append({"sample_id": sid, "bucket": "precision", "frame_idx": f, "decision": "edit", "boxes": b})
    (work_dir / "outbox" / f"prec_{sid}_000.jsonl").write_text(
        "\n".join(json.dumps(r) for r in outbox_recs) + "\n", encoding="utf-8"
    )

    rc_m, m_res = _run_helper_cli(["merge", "--work-dir", str(work_dir), "--commit"], capsys)
    assert rc_m == 0, m_res
    assert m_res["totals"]["proposals_committed"] == 1
    rej_map = {r["frame_idx"]: r["reason"] for r in m_res["rejected_frames"]}
    assert rej_map == {15: "OVERLAPPING_OPEN_PROPOSAL", 17: "OVERLAPPING_OPEN_PROPOSAL"}

    rev_after = json.loads((battle_root / "samples" / sid / "ai_review.json").read_text(encoding="utf-8"))
    new_f1 = [iss for iss in rev_after["issues"] if iss["anchor_frame"] == 1 and iss["status"] == "open"]
    assert len(new_f1) == 1
    assert new_f1[0]["id"] == f"batch-wf-{sid}-f000001-r2"


def test_merge_cas_race_between_validation_and_commit_fails_closed(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    """Fix 2: Concurrent labels.pb change between T1 validation and T2 commit raises RevisionConflictError (exit 3)."""
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "work_cas"
    rc, _ = _run_helper_cli(
        ["plan", "--battle-root", str(battle_root), "--work-dir", str(work_dir), "--samples", sid],
        capsys,
    )
    assert rc == 0

    manifest = json.loads((work_dir / "manifest.json").read_text(encoding="utf-8"))
    f1_boxes = [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in manifest["samples"][sid]["frames"]["1"]["candidate_boxes"]]
    f1_boxes[0]["xyxy"][0] -= 3
    (work_dir / "outbox" / f"prec_{sid}_000.jsonl").write_text(
        json.dumps({"sample_id": sid, "bucket": "precision", "frame_idx": 1, "decision": "edit", "boxes": f1_boxes}) + "\n",
        encoding="utf-8",
    )

    real_call = helper._call_mcp_tool_auto_transport

    def _racy_call(br: Path, ws: Any, tool_name: str, tool_args: Dict[str, Any]):
        res, transport = real_call(br, ws, tool_name, tool_args)
        if tool_name == "manage_review_and_proposals" and tool_args.get("op") == "list":
            # Simulate a concurrent human edit advancing labels_sha256 right before commit!
            res = dict(res)
            res["labels_sha256"] = "0" * 64
        return res, transport

    monkeypatch.setattr(helper, "_call_mcp_tool_auto_transport", _racy_call)
    rc_m, err_payload = _run_helper_cli(["merge", "--work-dir", str(work_dir), "--commit"], capsys)
    assert rc_m == 3
    assert err_payload["code"] == "REVISION_CONFLICT"
    assert not (battle_root / "samples" / sid / "ai_review.json").exists()


def test_merge_clears_existing_ai_review_proposal_to_empty_boxes(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """Fix 3: When labels.pb has 0 boxes (source=0) and ai_review.json has an open proposal, deleting to [] updates it."""
    battle_root = tmp_path / "br_empty_clear"
    battle_root.mkdir()
    classes = ["Shiroko*Terror", "stu_h_bar"]
    _write_classes_yaml(battle_root, classes)
    sid = "empty_clear_s1"

    f0 = _make_active_combat_frame()
    b0, h0 = _draw_student_and_bar(f0, 300, 220, 390, 340)
    _write_rich_mcap_sample(
        battle_root,
        sid,
        entity_frames_bgr=[f0],
        ref_frame=[0],
        formation=["Shiroko*Terror"],
        class_names=classes,
        per_frame_boxes={0: []},
        label_sources=[LABEL_SOURCE_UNLABELED],
    )

    # Seed open ai_review.json proposal with 2 ghost boxes on unlabeled frame 0
    from baas_annotator.columnar_store import BattleDatasetWorkspace

    ws = BattleDatasetWorkspace(battle_root)
    try:
        st = ws.get_sample_store(sid)
        cx, cy, bw, bh = _xyxy_to_norm(b0)
        hcx, hcy, hbw, hbh = _xyxy_to_norm(h0)
        st.manage_review(
            op="upsert_issues",
            issues=[
                {
                    "id": "prop-assist-joint-000000",
                    "rule_id": "ASSIST_JOINT",
                    "severity": "info",
                    "status": "open",
                    "start_frame": 0,
                    "end_frame": 0,
                    "anchor_frame": 0,
                    "message": "Initial ghost proposal",
                    "proposed_patch": {
                        "op": "replace_frame_boxes",
                        "frame_idx": 0,
                        "expand_duplicate_run": False,
                        "boxes": [
                            {"cls_id": 0, "cls_name": "Shiroko*Terror", "cx": cx, "cy": cy, "w": bw, "h": bh, "conf": 0.0},
                            {"cls_id": 1, "cls_name": "stu_h_bar", "cx": hcx, "cy": hcy, "w": hbw, "h": hbh, "conf": 0.0},
                        ],
                    },
                }
            ],
            reviewer="ai-joint",
            decision="pending",
            expected_labels_sha256=st.labels_sha256,
            expected_review_sha256="",
            actor="ai_agent",
        )
    finally:
        ws.close_all()

    work_dir = tmp_path / "work_clear"
    rc_p, _ = _run_helper_cli(["plan", "--battle-root", str(battle_root), "--work-dir", str(work_dir), "--samples", sid], capsys)
    assert rc_p == 0

    # Stage 1 deletes all ghost boxes -> [], Stage 2 Verifier approves -> []
    (work_dir / "outbox" / f"prec_{sid}_000.jsonl").write_text(
        json.dumps({"sample_id": sid, "bucket": "precision", "frame_idx": 0, "decision": "delete", "boxes": []}) + "\n",
        encoding="utf-8",
    )
    (work_dir / "verified" / f"verify_{sid}_000.jsonl").write_text(
        json.dumps(
            {
                "sample_id": sid,
                "frame_idx": 0,
                "verdict": "approve",
                "boxes": [],
                "del_uncertain": False,
                "needs_human_attention": False,
            }
        )
        + "\n",
        encoding="utf-8",
    )

    rc_m, m_res = _run_helper_cli(["merge", "--work-dir", str(work_dir), "--commit"], capsys)
    assert rc_m == 0, m_res
    assert m_res["totals"]["proposals_committed"] == 1
    rev_doc = json.loads((battle_root / "samples" / sid / "ai_review.json").read_text(encoding="utf-8"))
    assert len(rev_doc["issues"]) == 1
    assert rev_doc["issues"][0]["id"] == "prop-assist-joint-000000"
    assert rev_doc["issues"][0]["proposed_patch"]["boxes"] == []


def test_malformed_boxes_isolated_in_select_verify_and_merge_without_crash(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """Fix 5: Malformed boxes (missing keys, non-dict, bad xyxy len, bool coords) never crash select-verify or merge."""
    battle_root, sid = _build_fixture_dataset(tmp_path)
    work_dir = tmp_path / "work_malformed"
    rc, _ = _run_helper_cli(
        ["plan", "--battle-root", str(battle_root), "--work-dir", str(work_dir), "--samples", sid],
        capsys,
    )
    assert rc == 0

    manifest = json.loads((work_dir / "manifest.json").read_text(encoding="utf-8"))
    good_f1 = [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in manifest["samples"][sid]["frames"]["1"]["candidate_boxes"]]
    good_f1[0]["xyxy"][0] -= 3

    outbox_recs = [
        {"sample_id": sid, "bucket": "precision", "frame_idx": 1, "decision": "edit", "boxes": good_f1},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 15, "decision": "edit", "boxes": [{"cls_name": "Shiroko*Terror"}]},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 16, "decision": "edit", "boxes": ["not_a_dict", {"cls_name": "Shiroko*Terror", "xyxy": [1, 2]}]},
        {"sample_id": sid, "bucket": "precision", "frame_idx": 21, "decision": "edit", "boxes": [{"cls_name": "Shiroko*Terror", "xyxy": [True, 10, 200, 200]}]},
    ]
    (work_dir / "outbox" / f"prec_{sid}_000.jsonl").write_text(
        "\n".join(json.dumps(r) for r in outbox_recs) + "\n", encoding="utf-8"
    )

    rc_s, sel_res = _run_helper_cli(["select-verify", "--work-dir", str(work_dir)], capsys)
    assert rc_s == 0, sel_res
    assert sel_res["stats"]["selected_total"] >= 3

    rc_m, m_res = _run_helper_cli(["merge", "--work-dir", str(work_dir), "--commit"], capsys)
    assert rc_m == 0, m_res
    assert m_res["totals"]["proposals_committed"] == 1  # Valid frame f=1 succeeded!
    rej_frames = {r["frame_idx"] for r in m_res["rejected_frames"]}
    assert rej_frames == {15, 16, 21}


def test_no_resume_cleans_stale_artifacts_and_utf8_subprocess_io(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    """Fix 4 & Fix 6: `--no-resume` purges stale shards/outbox/verified; helper emits valid UTF-8 even under PYTHONUTF8=0."""
    import os
    import subprocess

    battle_root, sid = _build_fixture_dataset(tmp_path)
    # Use a directory containing Chinese + non-GBK emoji/unicode characters to exercise UTF-8 stdout!
    work_dir = tmp_path / "工作目录_中文_✓"

    proc = subprocess.run(
        [
            sys.executable,
            str(HELPER_PATH),
            "plan",
            "--battle-root",
            str(battle_root),
            "--work-dir",
            str(work_dir),
            "--samples",
            sid,
            "--no-resume",
        ],
        capture_output=True,
        env={**os.environ, "PYTHONUTF8": "0"},
        check=False,
    )
    assert proc.returncode == 0, proc.stderr.decode("utf-8", errors="replace")
    parsed = json.loads(proc.stdout.decode("utf-8"))
    assert parsed["status"] == "ok"
    assert "工作目录_中文_✓" in parsed["work_dir"]

    # Seed stale outbox/verified/shard/escalated artifacts from a hypothetical earlier run
    stale_files = [
        work_dir / "outbox" / "stale_old_shard.jsonl",
        work_dir / "verified" / "stale_old_verify.jsonl",
        work_dir / "verify_shards" / "stale_old_verify.json",
        work_dir / "escalated_frames.json",
    ]
    for sf in stale_files:
        sf.parent.mkdir(parents=True, exist_ok=True)
        sf.write_text('{"sample_id":"old","frame_idx":0}\n', encoding="utf-8")

    # Running plan with --no-resume must purge all stale artifacts
    rc_p, _ = _run_helper_cli(
        ["plan", "--battle-root", str(battle_root), "--work-dir", str(work_dir), "--samples", sid, "--no-resume"],
        capsys,
    )
    assert rc_p == 0
    for sf in stale_files:
        assert not sf.exists(), f"Stale artifact was not cleaned on --no-resume: {sf}"


def test_daemon_proxy_rpc_error_and_http_error_fail_closed(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Fix 7: JSON-RPC top-level error, missing result, and httpx.HTTPError raise AnnotatorError (exit 3) without local replay."""
    import httpx
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from baas_annotator.models import AnnotatorError

    battle_root, sid = _build_fixture_dataset(tmp_path)
    ws = BattleDatasetWorkspace(battle_root)
    monkeypatch.setattr(helper, "_discover_live_daemon_mcp_url", lambda _br: "http://127.0.0.1:18765/mcp")

    class _FakeResp:
        def __init__(self, status_code: int, payload: Any) -> None:
            self.status_code = status_code
            self._payload = payload

        def json(self) -> Any:
            return self._payload

    try:
        # 1) Top-level JSON-RPC error object
        class _ClientRpcErr:
            def __init__(self, **_kw: Any) -> None:
                pass

            def __enter__(self) -> "_ClientRpcErr":
                return self

            def __exit__(self, *_a: Any) -> None:
                pass

            def post(self, *_a: Any, **_kw: Any) -> _FakeResp:
                return _FakeResp(200, {"jsonrpc": "2.0", "id": "1", "error": {"code": -32000, "message": "Boom"}})

        monkeypatch.setattr(httpx, "Client", _ClientRpcErr)
        with pytest.raises(AnnotatorError) as exc1:
            helper._call_mcp_tool_auto_transport(battle_root, ws, "manage_review_and_proposals", {"sample_id": sid, "op": "list"})
        assert exc1.value.code == "DAEMON_RPC_ERROR" and exc1.value.exit_code == 3

        # 2) Missing result key
        class _ClientMissingRes(_ClientRpcErr):
            def post(self, *_a: Any, **_kw: Any) -> _FakeResp:
                return _FakeResp(200, {"jsonrpc": "2.0", "id": "1"})

        monkeypatch.setattr(httpx, "Client", _ClientMissingRes)
        with pytest.raises(AnnotatorError) as exc2:
            helper._call_mcp_tool_auto_transport(battle_root, ws, "manage_review_and_proposals", {"sample_id": sid, "op": "list"})
        assert exc2.value.code == "DAEMON_INVALID_RESPONSE" and exc2.value.exit_code == 3

        # 3) Transport httpx.HTTPError
        class _ClientHttpErr(_ClientRpcErr):
            def post(self, *_a: Any, **_kw: Any) -> _FakeResp:
                raise httpx.ConnectError("connection reset")

        monkeypatch.setattr(httpx, "Client", _ClientHttpErr)
        with pytest.raises(AnnotatorError) as exc3:
            helper._call_mcp_tool_auto_transport(battle_root, ws, "manage_review_and_proposals", {"sample_id": sid, "op": "list"})
        assert exc3.value.code == "DAEMON_UNAVAILABLE" and exc3.value.exit_code == 3
    finally:
        ws.close_all()


@pytest.mark.asyncio
async def test_workflow_arg_validation_work_dir_guard_and_green_out_of_shard_filter(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """Fix 8: Reject non-dict/bad-type args & work_dir inside battle_root; filter hallucinated out-of-shard green escalations."""
    battle_root, sid = _build_fixture_dataset(tmp_path)

    # 1) Helper CLI rejects work_dir inside battle_root
    rc_bad_dir, err_dir = _run_helper_cli(
        ["plan", "--battle-root", str(battle_root), "--work-dir", str(battle_root / "nested_work"), "--samples", sid],
        capsys,
    )
    assert rc_bad_dir == 2
    assert "must not be equal to or inside battle_root" in err_dir["message"]

    # 2) Workflow rejects bad args types (non-dict, bool work_dir, non-str sample_ids element, work_dir inside battle_root)
    bad_arg_cases: List[Any] = [
        ["not", "a", "dict"],
        {"battle_root": str(battle_root), "work_dir": True, "helper_path": str(HELPER_PATH)},
        {"battle_root": str(battle_root), "sample_ids": [123], "helper_path": str(HELPER_PATH)},
        {"battle_root": str(battle_root), "work_dir": str(battle_root / "sub"), "helper_path": str(HELPER_PATH)},
        {"battle_root": str(battle_root), "green_model": True, "helper_path": str(HELPER_PATH)},
    ]
    for bad_args in bad_arg_cases:
        with pytest.raises(ValueError):
            await _exec_workflow_script(bad_args, lambda *_a: {})  # type: ignore[arg-type]

    # 3) Hallucinated out-of-shard frame_idx in Green screener is filtered so first-run == resume idempotently
    work_dir = tmp_path / "wf_green_filter"

    def _hallucinating_green_agent(
        _prompt: str, _schema: Dict[str, Any], role: Optional[str], _model: Optional[str]
    ) -> Dict[str, Any]:
        role_s = role or ""
        if role_s.startswith("Green Screen "):
            shard_id = role_s.split("Green Screen ", 1)[1]
            s_doc = json.loads((work_dir / "shards" / f"{shard_id}.json").read_text(encoding="utf-8"))
            # Return 1 valid in-shard frame (18) + 2 hallucinated out-of-shard frames (999, 0)!
            return {
                "shard_id": shard_id,
                "sample_id": sid,
                "screened_frames": s_doc["frame_indices"],
                "escalated_frames": [
                    {"frame_idx": 18, "reason_code": "bad_box_edges", "reason": "valid in-shard"},
                    {"frame_idx": 999, "reason_code": "other_suspect", "reason": "hallucinated OOB"},
                    {"frame_idx": 0, "reason_code": "other_suspect", "reason": "belongs to red shard"},
                ],
                "summary": "Done",
            }
        if role_s.startswith("Precision Audit "):
            shard_id = role_s.split("Precision Audit ", 1)[1]
            s_doc = json.loads((work_dir / "shards" / f"{shard_id}.json").read_text(encoding="utf-8"))
            return {
                "shard_id": shard_id,
                "sample_id": sid,
                "frames": [
                    {
                        "frame_idx": fe["frame_idx"],
                        "decision": "pass",
                        "boxes": [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in fe["candidate_boxes"]],
                        "edge_checks": [],
                        "notes": "ok",
                    }
                    for fe in s_doc["frames"]
                ],
            }
        if role_s.startswith("Cross-Verifier "):
            v_id = role_s.split("Cross-Verifier ", 1)[1]
            v_doc = json.loads((work_dir / "verify_shards" / f"{v_id}.json").read_text(encoding="utf-8"))
            return {
                "verify_shard_id": v_id,
                "sample_id": sid,
                "verdicts": [
                    {
                        "frame_idx": fe["frame_idx"],
                        "verdict": "approve",
                        "boxes": fe["proposed_boxes"],
                        "del_uncertain": False,
                        "needs_human_attention": False,
                        "notes": "ok",
                    }
                    for fe in v_doc["frames"]
                ],
            }
        raise AssertionError(f"Unexpected role: {role_s}")

    out, _ = await _exec_workflow_script(
        {
            "battle_root": str(battle_root),
            "sample_ids": [sid],
            "work_dir": str(work_dir),
            "annotator_python": sys.executable,
            "helper_path": str(HELPER_PATH),
            "commit_proposals": False,
        },
        _hallucinating_green_agent,
    )
    assert out["status"] == "ok"
    # Strictly only frame 18 (the 1 valid in-shard frame) was escalated!
    assert out["stage_stats"]["green_escalated_frames"] == 1
    esc_doc = json.loads((work_dir / "escalated_frames.json").read_text(encoding="utf-8"))
    assert [it["frame_idx"] for it in esc_doc["escalated"]] == [18]


@pytest.mark.asyncio
async def test_workflow_run_helper_kills_child_process_on_cancellation(tmp_path: Path) -> None:
    """Fix 4: Cancelling `_run_helper` (e.g. during `with_budget` unwind) terminates and reaps the child process."""
    sleeper = tmp_path / "slow_helper.py"
    sleeper.write_text("import time; time.sleep(30)\n", encoding="utf-8")

    # Load `_run_helper` from workflow script without running top-level `await`.
    source = WORKFLOW_SCRIPT_PATH.read_text(encoding="utf-8")
    prefix = source.split("_workflow_output = await _run_workflow()", 1)[0]
    ns: Dict[str, Any] = {}
    exec(compile(prefix, str(WORKFLOW_SCRIPT_PATH), "exec"), ns)
    run_helper_fn = ns["_run_helper"]

    cfg = {"annotator_python": sys.executable, "helper_path": str(sleeper)}
    task = asyncio.create_task(run_helper_fn(cfg, []))
    await asyncio.sleep(0.25)
    task.cancel()
    with pytest.raises(asyncio.CancelledError):
        await task


# ---------------------------------------------------------------------------
# 8. Enemy Students & Mirror-Match Workflow Adaptation Tests (Scrimmage / PvP)
# ---------------------------------------------------------------------------


def _build_scrimmage_fixture_dataset(
    tmp_path: Path,
    *,
    explicit_enemy_formation: Optional[List[str]] = None,
) -> tuple[Path, str]:
    """Create a synthetic Scrimmage sample with 4 ally mains + 5 enemy students (including 2 mirror pairs)."""
    import yaml

    battle_root = tmp_path / "scrimmage_root"
    battle_root.mkdir(parents=True, exist_ok=True)
    ally_mains = ["Hinata", "Azusa", "Reisa", "Hifumi"]
    ally_supports = ["Hanae", "Miyu (Swimsuit)"]
    enemy_students = ["Tsurugi", "Hifumi", "Azusa", "Hasumi", "Koharu"]
    classes = [
        "Hinata",
        "Azusa",
        "Reisa",
        "Hifumi",
        "Hanae",
        "Miyu (Swimsuit)",
        "Tsurugi",
        "Hasumi",
        "Koharu",
        "stu_h_bar",
    ]
    _write_classes_yaml(battle_root, classes)

    sample_id = "synth_scrimmage_trinity"
    # Build 20 frames (f=0..15 protected HUMAN_VERIFIED so f=16..19 are non-opening combat frames):
    #   f=16: Clean Scrimmage frame -> 4 allied HP bars + 9 well-separated student bodies (4 ally + 5 enemy,
    #         including mirror pairs Hifumi x2 and Azusa x2) -> MUST stay GREEN!
    #   f=17: Suspect enemy HP bar mislabeled -> 5 HP bars (> len(ally_mains)=4) + 9 bodies -> MUST escalate RED!
    #   f=18: Missing all allied bars -> 0 bars + 9 bodies (ally_bodies > 0) -> MUST trigger BAR_BODY_COUNT_MISMATCH!
    #   f=19: Clean Scrimmage frame -> 4 allied HP bars + 9 bodies -> GREEN!
    frame_count = 20
    entities: List[np.ndarray] = []
    ref_frame: List[int] = []
    label_sources: List[int] = []
    per_frame_boxes: Dict[int, List[Dict[str, Any]]] = {}

    # 9 non-overlapping student coordinates (horizontal & vertical gaps >> 4px, well away from HUD)
    ally_coords = [
        (60, 170, 120, 260),   # Hinata
        (180, 170, 240, 260),  # Azusa (ally)
        (300, 170, 360, 260),  # Reisa
        (420, 170, 480, 260),  # Hifumi (ally)
    ]
    enemy_coords = [
        (640, 170, 700, 260),  # Tsurugi
        (760, 170, 820, 260),  # Hifumi (enemy mirror!)
        (880, 170, 940, 260),  # Azusa (enemy mirror!)
        (1000, 170, 1060, 260),  # Hasumi
        (1110, 170, 1170, 260),  # Koharu
    ]

    def _make_9body_frame(*, include_bars: int = 4) -> tuple[np.ndarray, List[Dict[str, Any]]]:
        img = _make_active_combat_frame()
        boxes: List[Dict[str, Any]] = []
        bar_idx = 0
        for name, (x1, y1, x2, y2) in zip(ally_mains, ally_coords):
            draw_b = bar_idx < include_bars
            b_xy, h_xy = _draw_student_and_bar(img, x1, y1, x2, y2, draw_bar=draw_b)
            boxes.append({"cls_name": name, "xyxy": b_xy, "conf": 0.94})
            if h_xy is not None:
                boxes.append({"cls_name": "stu_h_bar", "xyxy": h_xy, "conf": 0.95})
                bar_idx += 1
        for name, (x1, y1, x2, y2) in zip(enemy_students, enemy_coords):
            draw_b = bar_idx < include_bars
            b_xy, h_xy = _draw_student_and_bar(
                img, x1, y1, x2, y2, body_bgr=(190, 115, 130), draw_bar=draw_b
            )
            boxes.append({"cls_name": name, "xyxy": b_xy, "conf": 0.92})
            if h_xy is not None:
                # Simulates a mislabeled 5th HP bar on an enemy student
                boxes.append({"cls_name": "stu_h_bar", "xyxy": h_xy, "conf": 0.90})
                bar_idx += 1
        return img, boxes

    for f in range(frame_count):
        if f < 16:
            img, boxes = _make_9body_frame(include_bars=4)
            ref_frame.append(len(entities))
            entities.append(img)
            label_sources.append(LABEL_SOURCE_HUMAN_VERIFIED)
            per_frame_boxes[f] = boxes
        elif f in (16, 19):
            img, boxes = _make_9body_frame(include_bars=4)
            ref_frame.append(len(entities))
            entities.append(img)
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = boxes
        elif f == 17:
            img, boxes = _make_9body_frame(include_bars=5)
            ref_frame.append(len(entities))
            entities.append(img)
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = boxes
        else:  # f == 18
            img, boxes = _make_9body_frame(include_bars=0)
            ref_frame.append(len(entities))
            entities.append(img)
            label_sources.append(LABEL_SOURCE_AUTO_PRELABEL)
            per_frame_boxes[f] = boxes

    sdir = _write_rich_mcap_sample(
        battle_root,
        sample_id,
        entity_frames_bgr=entities,
        ref_frame=ref_frame,
        formation=[*ally_mains, *ally_supports],
        class_names=classes,
        per_frame_boxes=per_frame_boxes,
        label_sources=label_sources,
    )

    # Patch metadata.yaml with battle_type=scrimmage, scene_tags=scrimmage,student_bosses, and optional enemy_formation
    md_path = sdir / "metadata.yaml"
    doc = yaml.safe_load(md_path.read_text(encoding="utf-8"))
    cd = doc["rosbag2_bagfile_information"]["custom_data"]
    cd["baas.battle_type"] = "scrimmage"
    cd["baas.scene_tags"] = "scrimmage,student_bosses"
    if explicit_enemy_formation is not None:
        cd["baas.enemy_formation"] = ",".join(explicit_enemy_formation)
    md_path.write_text(yaml.safe_dump(doc, sort_keys=False), encoding="utf-8")

    # Also update MCAP SampleMetadata battle_type to scrimmage via rewriting skeleton? No, ColumnarSampleStore reads
    # metadata.yaml for baas.enemy_formation / scene_tags, and let's verify has_enemy_students=True directly!
    return battle_root, sample_id


def test_scrimmage_plan_green_bucket_excess_bar_escalation_and_merge(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """Scrimmage 4-bar+9-body stays GREEN; 5-bar (>4 ally mains) escalates RED; merge & register_yolo_class pass."""
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from baas_annotator.mcp_cli import McpToolDispatcher
    from baas_annotator.models import AnnotatorError

    enemy_list = ["Tsurugi", "Hifumi", "Azusa", "Hasumi", "Koharu"]
    battle_root, sid = _build_scrimmage_fixture_dataset(tmp_path, explicit_enemy_formation=enemy_list)
    work_dir = tmp_path / "work_scrimmage"
    labels_path = battle_root / "samples" / sid / "labels.pb"
    sha_before = sha256_file(labels_path)

    rc, res = _run_helper_cli(
        [
            "plan",
            "--battle-root",
            str(battle_root),
            "--work-dir",
            str(work_dir),
            "--samples",
            sid,
            "--no-resume",
        ],
        capsys,
    )
    assert rc == 0, res
    manifest = json.loads((work_dir / "manifest.json").read_text(encoding="utf-8"))
    s_meta = manifest["samples"][sid]
    assert s_meta["has_enemy_students"] is True
    assert s_meta["enemy_formation"] == enemy_list

    frames_map = s_meta["frames"]
    # f=16 & f=19: 4 allied HP bars + 9 student bodies (incl. mirror Hifumi x2 & Azusa x2) -> GREEN!
    assert frames_map["16"]["bucket"] == "green", frames_map["16"]
    assert frames_map["16"]["bars_count"] == 4
    assert frames_map["16"]["bodies_count"] == 9
    assert frames_map["19"]["bucket"] == "green", frames_map["19"]

    # f=17: 5 HP bars (> len(ally_mains)=4, suspected mislabeled enemy bar) -> escalated RED with triplets!
    assert frames_map["17"]["bucket"] == "red", frames_map["17"]
    assert "BAR_BODY_COUNT_MISMATCH" in frames_map["17"]["triggers"]
    assert "EXCESS_HP_BARS_SUSPECT_ENEMY" in frames_map["17"]["triggers"]
    assert len(frames_map["17"]["renders"]["triplets"]) >= 5

    # f=18: 0 HP bars with allied bodies visible -> YELLOW (BAR_BODY_COUNT_MISMATCH)
    assert frames_map["18"]["bucket"] == "yellow", frames_map["18"]
    assert "BAR_BODY_COUNT_MISMATCH" in frames_map["18"]["triggers"]

    # Shard JSONs carry enemy_formation & has_enemy_students
    green_shard = next(s for s in manifest["shards"] if s["bucket"] == "green")
    g_doc = json.loads(Path(green_shard["shard_path"]).read_text(encoding="utf-8"))
    assert g_doc["has_enemy_students"] is True
    assert g_doc["enemy_formation"] == enemy_list

    # Prompt builders embed enemy_formation, mirror rule, and 4-color enemy HP bar exclusion
    source = WORKFLOW_SCRIPT_PATH.read_text(encoding="utf-8")
    prefix = source.split("_workflow_output = await _run_workflow()", 1)[0]
    ns: Dict[str, Any] = {}
    exec(compile(prefix, str(WORKFLOW_SCRIPT_PATH), "exec"), ns)
    gp = ns["_build_green_prompt"](g_doc, "SKILL.md")
    assert "Has enemy students on battlefield" in gp and "Tsurugi" in gp
    assert "4 armor colors" in gp and "demon-eye" in gp and "2 NON-OVERLAPPING" in gp

    # Stage 1 removes the mislabeled 5th bar on f=17 (leaving 4 allied bars + 9 mirror bodies), Verifier approves,
    # and merge --commit validates cleanly via audit_frames(validate=True, enemy_formation=..., has_enemy_students=True)!
    f17_orig = [{"cls_name": b["cls_name"], "xyxy": list(b["xyxy"])} for b in frames_map["17"]["candidate_boxes"]]
    # Drop the 5th (last) stu_h_bar
    last_bar_idx = max(i for i, b in enumerate(f17_orig) if b["cls_name"] == "stu_h_bar")
    f17_fixed = [b for i, b in enumerate(f17_orig) if i != last_bar_idx]
    assert sum(1 for b in f17_fixed if b["cls_name"] == "stu_h_bar") == 4
    assert sum(1 for b in f17_fixed if b["cls_name"] != "stu_h_bar") == 9

    (work_dir / "outbox" / f"prec_{sid}_000.jsonl").write_text(
        json.dumps({"sample_id": sid, "bucket": "precision", "frame_idx": 17, "decision": "delete", "boxes": f17_fixed})
        + "\n",
        encoding="utf-8",
    )
    rc_s, sel_res = _run_helper_cli(["select-verify", "--work-dir", str(work_dir)], capsys)
    assert rc_s == 0
    vs_doc = json.loads(Path(sel_res["verify_shards"][0]["shard_path"]).read_text(encoding="utf-8"))
    assert vs_doc["has_enemy_students"] is True
    assert vs_doc["enemy_formation"] == enemy_list
    vp = ns["_build_verifier_prompt"](vs_doc, "SKILL.md")
    assert "Tsurugi" in vp and "demon-eye" in vp

    (work_dir / "verified" / f"verify_{sid}_000.jsonl").write_text(
        json.dumps(
            {
                "sample_id": sid,
                "frame_idx": 17,
                "verdict": "approve",
                "boxes": f17_fixed,
                "del_uncertain": False,
                "needs_human_attention": False,
            }
        )
        + "\n",
        encoding="utf-8",
    )
    rc_m, m_res = _run_helper_cli(["merge", "--work-dir", str(work_dir), "--commit"], capsys)
    assert rc_m == 0, m_res
    assert m_res["totals"]["proposals_committed"] == 1
    assert m_res["totals"]["rejected_frames"] == 0
    assert sha256_file(labels_path) == sha_before

    # Verify ai_agent register_yolo_class under unlisted scrimmage auto-fallback allows known SchaleDB enemy students
    # (e.g. Neru / Aris) while still strictly rejecting unknown mob/garbage names!
    br_unlisted, _sid2 = _build_scrimmage_fixture_dataset(tmp_path / "unlisted_scrim", explicit_enemy_formation=None)
    ws = BattleDatasetWorkspace(br_unlisted)
    try:
        disp = McpToolDispatcher(ws, enforce_lease=False, use_filelock=True)
        reg_ok, _ = disp.call_tool("register_yolo_class", {"class_name": "Aris"})
        assert reg_ok["name"] == "Aris" and reg_ok["created"] is True
        with pytest.raises(AnnotatorError) as exc_bad:
            disp.call_tool("register_yolo_class", {"class_name": "InvalidMobDroid999"})
        assert exc_bad.value.code == "FORMATION_PRIOR_REQUIRED"
    finally:
        ws.close_all()



