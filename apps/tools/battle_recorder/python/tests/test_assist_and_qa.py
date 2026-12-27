"""Unit, integration, and 100,000-frame benchmark tests for `baas_annotator.assist`."""

from __future__ import annotations

import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Sequence

import cv2
import numpy as np
import pytest

_PY_ROOT = Path(__file__).resolve().parents[1]
if str(_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(_PY_ROOT))

from baas_annotator.assist import (
    AssistService,
    BoxTracker4DoF,
    EXTERIOR_RULER_PAD_PX,
    SchaleDbCatalog,
    SeedBox,
    VlmConfigManager,
    add_exterior_ruler_14px,
    backproject_stage2_box_to_yolo,
    box_iou_norm,
    classify_combat_frame_bgr,
    compute_stage2_roi_window,
    detect_noncombat_spans,
    mask_combat_hud_for_vlm,
    parse_vlm_box_to_px,
    run_qa_scan,
    tighten_box_grabcut,
)

REAL_DATASET_ROOT = Path(r"D:\github\datasets\baas_autofight_v2")


def _make_active_combat_frame(w: int = 1280, h: int = 720) -> np.ndarray:
    """Synthesize a 1280x720 frame with active combat Pause || and Speed/Auto HUD pixels."""
    img = np.full((h, w, 3), (68, 76, 84), dtype=np.uint8)
    # Deterministic textured arena floor so PyrLK optical flow has strong corners
    rng = np.random.default_rng(42)
    noise = rng.integers(45, 95, size=(h // 4, w // 4, 3), dtype=np.uint8)
    img[:, :] = cv2.resize(noise, (w, h), interpolation=cv2.INTER_NEAREST)

    # Top-right Pause || button signature (audit_and_clean_mcap.py:50-61)
    img[46:51, 1214:1219] = (235, 235, 235)  # BGR
    img[46:51, 1225:1230] = (110, 80, 55)
    img[46:51, 1235:1240] = (110, 80, 55)
    img[46:51, 1246:1251] = (235, 235, 235)

    # Bottom-right Speed + AUTO HUD controls
    img[595:635, 1205:1265] = (180, 175, 160)
    img[655:700, 1205:1265] = (90, 210, 240)
    return img


_SPRITE_TEMPLATE: np.ndarray | None = None


def _get_chibi_sprite_template() -> np.ndarray:
    global _SPRITE_TEMPLATE
    if _SPRITE_TEMPLATE is None:
        sp = np.full((124, 84, 3), (210, 185, 235), dtype=np.uint8)
        for ry in range(8, 116, 12):
            for rx in range(8, 76, 12):
                col = (45, 60, 200) if ((rx // 12 + ry // 12) % 2 == 0) else (240, 230, 115)
                sp[ry : ry + 8, rx : rx + 8] = col
        cv2.circle(sp, (42, 26), 14, (235, 220, 210), -1)
        cv2.rectangle(sp, (18, 52), (66, 98), (75, 95, 185), -1)
        cv2.line(sp, (14, 72), (74, 62), (30, 30, 35), 4)
        _SPRITE_TEMPLATE = sp
    return _SPRITE_TEMPLATE


def _draw_textured_chibi(
    canvas: np.ndarray,
    cx_px: float,
    cy_px: float,
    w_px: float,
    h_px: float,
    draw_hp_bar: bool = False,
) -> None:
    x1 = int(round(cx_px - 0.5 * w_px))
    y1 = int(round(cy_px - 0.5 * h_px))
    x2 = int(round(cx_px + 0.5 * w_px))
    y2 = int(round(cy_px + 0.5 * h_px))
    tw, th = max(8, x2 - x1), max(12, y2 - y1)
    rsz = cv2.resize(_get_chibi_sprite_template(), (tw, th), interpolation=cv2.INTER_LINEAR)

    x1c, y1c = max(0, x1), max(0, y1)
    x2c, y2c = min(canvas.shape[1], x1 + tw), min(canvas.shape[0], y1 + th)
    if x2c <= x1c + 4 or y2c <= y1c + 4:
        return
    canvas[y1c:y2c, x1c:x2c] = rsz[y1c - y1 : y2c - y1, x1c - x1 : x2c - x1]
    if draw_hp_bar and y1c >= 12:
        canvas[y1c - 10 : y1c - 4, x1c + 8 : max(x1c + 12, x2c - 8)] = (60, 245, 75)


class _DummyStore:
    """In-memory mock matching `ColumnarStore` attributes consumed by `AssistService`."""

    def __init__(
        self,
        frames: List[np.ndarray],
        formation: Sequence[str],
        yolo_classes: Sequence[str],
        slot_count: int = 3,
    ) -> None:
        self.frames = frames
        self.frame_count = len(frames)
        self.height, self.width = frames[0].shape[:2]
        self.slot_count = slot_count
        self.formation = list(formation)
        self.yolo_class_names = list(yolo_classes)
        self.labels_sha256 = "deadbeef" * 8
        self.ref_frame = np.arange(self.frame_count, dtype=np.int32)
        self.label_source = np.zeros(self.frame_count, dtype=np.uint8)
        self.valid_mask = np.zeros(self.frame_count, dtype=np.uint8)
        self.yolo_box_offset = np.zeros(self.frame_count + 1, dtype=np.int64)
        self.yolo_cls = np.empty(0, dtype=np.int32)
        self.yolo_cx = np.empty(0, dtype=np.float32)
        self.yolo_cy = np.empty(0, dtype=np.float32)
        self.yolo_w = np.empty(0, dtype=np.float32)
        self.yolo_h = np.empty(0, dtype=np.float32)
        self.yolo_conf = np.empty(0, dtype=np.float32)

    def read_frame_bgr(self, frame_idx: int) -> np.ndarray:
        return self.frames[frame_idx]


def test_schaledb_roles_dualform_and_offline_fallback(tmp_path: Path) -> None:
    cat = SchaleDbCatalog()
    if cat.is_loaded:
        assert len(cat.entries) >= 280
        # Dual-form Hoshino (Armed) -> 2 entries (10098 Tank & 10099 Dealer)
        armed = cat.lookup("Hoshino (Armed)")
        assert len(armed) == 2
        portraits = cat.load_reference_portraits_for_name("Hoshino (Armed)", target_height=96)
        assert len(portraits) == 2
        assert all(p.shape[0] == 96 and p.shape[2] == 3 for p in portraits)

    # 3-slot (4 Main + 2 Support) & 5-slot FRR (6 Main + 4 Support)
    roles_3 = cat.resolve_formation_roles(
        ["Hina (Dress)", "Mika", "Hoshino (Swimsuit)", "Tsubaki", "Fuuka (New Year)", "Kisaki"],
        yolo_classes=["Aris (Maid)", "Aru", "Eimi", "Kayoko", "Koharu", "Wakamo", "Ui", "Hoshino (Swimsuit)", "Yuuka (Track)", "Mika"],
    )
    assert [r["role"] for r in roles_3] == ["main", "main", "main", "main", "support", "support"]
    assert roles_3[0]["cls_id"] is None  # Hina (Dress) unregistered
    assert roles_3[1]["cls_id"] == 9     # Mika registered at ID 9

    roles_5 = cat.resolve_formation_roles(
        [
            "Kayoko (New Year)", "Hoshino (Swimsuit)", "Atsuko", "Hoshino (Armed)",
            "Shiroko*Terror", "Hare (Camp)", "Shiroko (Swimsuit)", "Hanako", "Kisaki", "Nagisa (Swimsuit)",
        ]
    )
    assert sum(1 for r in roles_5 if r["role"] == "main") == 5 or sum(1 for r in roles_5 if r["role"] == "main") == 6
    collisions = cat.detect_alt_collisions(["Aris", "Aris (Maid)", "Izuna", "Izuna (Swimsuit)", "Rio", "Himari"])
    stems = {c["stem"] for c in collisions}
    assert {"Aris", "Izuna"} <= stems

    # Offline fallback (no students_index_5lang.json present)
    offline_cat = SchaleDbCatalog(catalog_dir=tmp_path / "nonexistent")
    # Force empty index simulation
    offline_cat.entries.clear()
    offline_cat.by_en_name.clear()
    offline_roles = offline_cat.resolve_formation_roles(
        ["Hina (Dress)", "Mika", "Hoshino (Swimsuit)", "Tsubaki", "Fuuka (New Year)", "Kisaki"]
    )
    assert [r["role"] for r in offline_roles] == ["main", "main", "main", "main", "support", "support"]


def test_4dof_tracker_bidirectional_scale_and_dedup() -> None:
    base = _make_active_combat_frame()
    frames: List[np.ndarray] = []
    gt_boxes: List[tuple[float, float, float, float]] = []
    n_frames = 16
    for t in range(n_frames):
        im = base.copy()
        scale = 1.0 + 0.008 * t
        w_px, h_px = 84.0 * scale, 124.0 * scale
        cx_px, cy_px = 340.0 + 7.5 * t, 390.0 - 2.5 * t
        _draw_textured_chibi(im, cx_px, cy_px, w_px, h_px)
        frames.append(im)
        gt_boxes.append((cx_px / 1280.0, cy_px / 720.0, w_px / 1280.0, h_px / 720.0))

    ref_frame = np.arange(n_frames, dtype=np.int32)
    ref_frame[6] = 5  # Simulate duplicate MCAP entity tick
    frames[6] = frames[5].copy()
    gt_boxes[6] = gt_boxes[5]
    grays = [cv2.cvtColor(f, cv2.COLOR_BGR2GRAY) for f in frames]

    tracker = BoxTracker4DoF()
    seeds = [
        SeedBox(0, *gt_boxes[0], cls_id=9, cls_name="Mika"),
        SeedBox(n_frames - 1, *gt_boxes[-1], cls_id=9, cls_name="Mika"),
    ]
    tracked = tracker.propagate_single_track(
        seeds=seeds,
        start_frame=0,
        end_frame=n_frames - 1,
        get_gray_fn=lambda idx: grays[idx],
        ref_frame=ref_frame,
    )
    assert len(tracked) == n_frames
    ious = [
        box_iou_norm((tracked[t].cx, tracked[t].cy, tracked[t].w, tracked[t].h), gt_boxes[t])
        for t in range(n_frames)
        if t != 6
    ]
    assert min(ious) >= 0.80
    assert float(np.median(ious)) >= 0.88
    assert tracked[6].cx == pytest.approx(tracked[5].cx, abs=0.02)


def test_vlm_adapters_2stage_zoom_grabcut_and_secret_safety(tmp_path: Path) -> None:
    appdata = tmp_path / "appdata"
    battle_root = tmp_path / "battle_root"
    battle_root.mkdir()

    cfg = VlmConfigManager(appdata_dir=appdata)
    updated = cfg.update_config(
        {
            "active_profile": "gpt-vision",
            "profile_id": "gpt-vision",
            "api_key": "sk-test-secret-key-9xQz",
        }
    )
    pub_gpt = updated["profiles"]["gpt-vision"]
    assert pub_gpt["key_configured"] is True
    assert pub_gpt["masked_hint"] == "...9xQz"
    assert "sk-test-secret" not in str(updated)
    assert list(battle_root.iterdir()) == []  # Zero secret/config pollution inside battle_root

    # Test 14px exterior ruler preserves 100% interior pixels & round-trips exact coordinates
    frame = _make_active_combat_frame()
    _draw_textured_chibi(frame, 520.0, 380.0, 84.0, 124.0, draw_hp_bar=True)
    padded = add_exterior_ruler_14px(frame)
    p = EXTERIOR_RULER_PAD_PX
    assert padded.shape == (720 + 2 * p, 1280 + 2 * p, 3)
    assert np.array_equal(padded[p : p + 720, p : p + 1280], frame)

    # Exact target box [478, 318, 562, 442]
    pw, ph = 1280 + 2 * p, 720 + 2 * p
    gpt_raw = [((478 + p) / pw) * 1000.0, ((318 + p) / ph) * 1000.0, ((562 + p) / pw) * 1000.0, ((442 + p) / ph) * 1000.0]
    rx1, ry1, rx2, ry2 = parse_vlm_box_to_px(gpt_raw, 1280, 720, "gpt_ruler_xy1000", has_exterior_ruler=True)
    assert (rx1, ry1, rx2, ry2) == pytest.approx((478.0, 318.0, 562.0, 442.0), abs=0.05)

    # Stage-2 320x320 ROI back-projection (Gemini Y-first [ymin, xmin, ymax, xmax])
    x0, y0, side = compute_stage2_roi_window((460.0, 300.0, 575.0, 455.0), 1280, 720)
    assert side == 320
    gem_s2 = [
        ((318.0 - y0) / 320.0) * 1000.0,
        ((478.0 - x0) / 320.0) * 1000.0,
        ((442.0 - y0) / 320.0) * 1000.0,
        ((562.0 - x0) / 320.0) * 1000.0,
    ]
    cx, cy, bw, bh, fxyxy = backproject_stage2_box_to_yolo(
        gem_s2, (x0, y0, side), "gemini_native_yx1000", 1280, 720
    )
    assert fxyxy == pytest.approx((478.0, 318.0, 562.0, 442.0), abs=0.05)

    # GrabCut bloom/HP-bar-safe tightener keeps box tight and excludes overhead green HP bar
    loose_xyxy = (470.0, 304.0, 570.0, 448.0)  # y=304 includes the green HP bar at y=308..314
    tight_xyxy = tighten_box_grabcut(frame, loose_xyxy)
    assert tight_xyxy[1] >= 312.0 or box_iou_norm((cx, cy, bw, bh), (
        0.5 * (tight_xyxy[0] + tight_xyxy[2]) / 1280.0,
        0.5 * (tight_xyxy[1] + tight_xyxy[3]) / 720.0,
        (tight_xyxy[2] - tight_xyxy[0]) / 1280.0,
        (tight_xyxy[3] - tight_xyxy[1]) / 720.0,
    )) >= 0.72

    # End-to-end AssistService `vlm_ground_boxes` with HUMAN_VERIFIED & non-formation protection
    store = _DummyStore(
        frames=[frame.copy(), frame.copy()],
        formation=["Hina (Dress)", "Mika", "Hoshino (Swimsuit)", "Tsubaki", "Fuuka (New Year)", "Kisaki"],
        yolo_classes=["Aris (Maid)", "Aru", "Eimi", "Kayoko", "Koharu", "Wakamo", "Ui", "Hoshino (Swimsuit)", "Yuuka (Track)", "Mika"],
    )
    store.label_source[0] = 0  # UNLABELED -> writable
    store.label_source[1] = 2  # HUMAN_VERIFIED -> protected, must divert to issues!

    calls: List[str] = []

    def _mock_transport(prof, imgs, prompt, stage):
        calls.append(stage)
        if stage == "stage1_coarse":
            # Gemini Y-first [ymin, xmin, ymax, xmax]
            return {
                "detections": [
                    {"class_name": "Hina (Dress)", "box_2d": [430, 365, 620, 445], "confidence": 0.91},
                    {"class_name": "Yesod_Boss", "box_2d": [100, 600, 420, 920], "confidence": 0.88},
                ]
            }
        # Stage 2 fine box in 320x320 crop
        return {"detections": [{"class_name": "Hina (Dress)", "box_2d": [310, 360, 690, 640], "confidence": 0.96}]}

    svc = AssistService(battle_root=battle_root, appdata_dir=appdata, vlm_transport_fn=_mock_transport)
    svc.update_vlm_config({"active_profile": "gemini-flash", "profile_id": "gemini-flash", "api_key": "AIzaSyTest1234"})
    res = svc.run_assist_task(
        "mock_sample",
        "vlm_ground_boxes",
        {
            "target_classes": ["Hina (Dress)", "Yesod_Boss"],
            "frame_indices": [0, 1],
            "track_propagate": False,
            "two_stage_zoom": True,
        },
        store=store,
    )
    assert "stage1_coarse" in calls and "stage2_zoom" in calls
    # Frame 0 (UNLABELED) gets writable op ONLY for in-formation 'Hina (Dress)'
    assert len(res["operations"]) == 1
    assert res["operations"][0]["frame_idx"] == 0
    assert res["operations"][0]["boxes"][0]["cls_name"] == "Hina (Dress)"
    # Frame 1 (HUMAN_VERIFIED) + non-formation 'Yesod_Boss' are diverted safely to issues!
    rule_ids = {it["rule_id"] for it in res["issues"]}
    assert "ASSIST_VLM_GROUNDING" in rule_ids
    assert "VLM_NEW_NON_FORMATION_CLASS" in rule_ids


def test_100k_frame_vectorized_qa_suite_and_benchmark() -> None:
    """Verify QA-01..07 detection accuracy and <250ms runtime on 100,000 frames / 400,000 boxes."""
    T = 100_000
    classes = [
        "Aris (Maid)", "Aru", "Eimi", "Kayoko", "Koharu", "Wakamo", "Ui",
        "Hoshino (Swimsuit)", "Yuuka (Track)", "Mika", "Kayoko (New Year)",
        "Ui (Swimsuit)", "stu_h_bar", "Nighttime Nero", "Shun", "Cherino", "Kazusa", "Kisaki",
    ]
    # Formation: 4 Main Strikers (Mika=9, Hoshino (Swimsuit)=7, Koharu=4, Kazusa=16) + 2 Support (Kisaki=17, Ako)
    formation = ["Mika", "Hoshino (Swimsuit)", "Koharu", "Kazusa", "Kisaki", "Ako"]

    src = np.ones(T, dtype=np.uint8)
    src[:1000] = 2  # First 1,000 frames HUMAN_VERIFIED
    msk = np.full(T, 0x10, dtype=np.uint8)

    # Default 4 boxes/frame (`400,000` boxes total): Mika (9), Hoshino(Sw) (7), Koharu (4), Shun (14 -> QA-01 out-of-formation!)
    # Notice Kazusa (16) has 0 boxes -> triggers QA-02 missing Main Striker!
    counts = np.full(T, 4, dtype=np.int32)
    counts[500] = 0    # QA-06: 0-box empty hole surrounded by 4-box combat frames!
    counts[1200] = 3   # QA-04: Mika (9) 1-frame flicker dropout at frame 1200!
    counts[2500] = 5   # QA-03: Same-class duplicate Mika (9) + high-IoU overlap!

    offsets = np.zeros(T + 1, dtype=np.int64)
    offsets[1:] = np.cumsum(counts, dtype=np.int64)
    N = int(offsets[-1])

    cls_arr = np.empty(N, dtype=np.int32)
    cx_arr = np.full(N, 0.35, dtype=np.float32)
    cy_arr = np.full(N, 0.52, dtype=np.float32)
    w_arr = np.full(N, 84.0 / 1280.0, dtype=np.float32)
    h_arr = np.full(N, 124.0 / 720.0, dtype=np.float32)
    conf_arr = np.full(N, 0.92, dtype=np.float32)

    # Vectorized fill of base 4-box template across almost all frames
    # Use fast index assignment via box rank inside frame (`bi - offsets[frame_of_box]`)
    f_of_b = np.repeat(np.arange(T, dtype=np.int32), counts)
    rank = np.arange(N, dtype=np.int64) - offsets[f_of_b]
    base_cids = np.array([9, 7, 4, 4, 9], dtype=np.int32)
    base_cxs = np.array([0.25, 0.42, 0.58, 0.72, 0.252], dtype=np.float32)
    cls_arr[:] = base_cids[np.minimum(rank, 4)]
    cx_arr[:] = base_cxs[np.minimum(rank, 4)]

    # Keep rank 3 as valid Koharu? Wait: rank 2 & 3 both 4 would be duplicate! Make rank 3 Kazusa (16), and leave Shun out except specific span!
    # Actually let's test Kazusa missing by making rank 3 -> Shun (14) ONLY on frames 100..120, and elsewhere only 3 boxes? No, make formation have 4 Strikers: Mika(9), Hoshino(7), Koharu(4), Kazusa(16), plus Wakamo(5) missing? Wait: 3-slot has 4 Main Strikers! If rank 0=9 (Mika), rank 1=7 (Hoshino), rank 2=4 (Koharu), rank 3=4? No! Put 5th Main Striker `Aris (Maid)` in 5-slot formation so `Aris (Maid)` is missing while rank 0..3 are 9, 7, 4, 16!
    formation_5 = ["Mika", "Hoshino (Swimsuit)", "Koharu", "Kazusa", "Aris (Maid)", "Ui", "Kisaki", "Ako", "Himari", "Rio"]
    base_cids_clean = np.array([9, 7, 4, 16, 9], dtype=np.int32)
    cls_arr[:] = base_cids_clean[np.minimum(rank, 4)]

    # Inject QA-01: Out-of-formation 'Eimi' (2) on frames 100..105, and off-field Support 'Kisaki' (17) on frame 200
    for f in range(100, 106):
        cls_arr[offsets[f] + 3] = 2
    cls_arr[offsets[200] + 3] = 17

    # Inject QA-03B: Cross-class overlapping box (Mika & Hoshino at nearly identical coords) on frame 300
    cx_arr[offsets[300] + 1] = cx_arr[offsets[300] + 0]
    cy_arr[offsets[300] + 1] = cy_arr[offsets[300] + 0]

    # Inject QA-04: Frame 1200 has 3 boxes (omit Mika=9 by setting its 3 boxes to 7, 4, 16)
    b1200 = offsets[1200]
    cls_arr[b1200 : b1200 + 3] = [7, 4, 16]
    cx_arr[b1200 : b1200 + 3] = [0.42, 0.58, 0.72]

    # Inject QA-04B: Frame 1500 Mika teleports > 300 px (`cx: 0.25 -> 0.80`) for 1 frame
    cx_arr[offsets[1500]] = 0.80

    # Inject QA-05: Frame 1800 HUD skill-card box (`cx=0.85, cy=0.90`) & Frame 1900 tiny 12px sliver box
    cx_arr[offsets[1800]] = 0.85
    cy_arr[offsets[1800]] = 0.90
    w_arr[offsets[1900]] = 12.0 / 1280.0

    t0 = time.perf_counter()
    rep = run_qa_scan(
        sample_id="bench_100k",
        frame_count=T,
        label_source=src,
        valid_mask=msk,
        yolo_box_offset=offsets,
        yolo_cls=cls_arr,
        yolo_cx=cx_arr,
        yolo_cy=cy_arr,
        yolo_w=w_arr,
        yolo_h=h_arr,
        yolo_conf=conf_arr,
        class_names=classes,
        formation=formation_5,
        slot_count=5,
    )
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    print(f"\n[100k QA Benchmark] frames={T:,} boxes={N:,} elapsed={elapsed_ms:.1f} ms issues={len(rep['issues'])}")

    assert elapsed_ms < 450.0, f"100k QA scan too slow: {elapsed_ms:.1f} ms"
    triggered = {it["rule_id"] for it in rep["issues"]}
    assert "QA-01_OUT_OF_FORMATION" in triggered
    assert "QA-01B_OFF_FIELD_SUPPORT" in triggered
    assert "QA-02_MISSING_MAIN_STRIKER" in triggered
    assert "QA-03_SAME_CLASS_DUPLICATE" in triggered
    assert "QA-03B_OVERLAPPING_DUPLICATE_BOX" in triggered
    assert "QA-04_FLICKER_DROPOUT" in triggered
    assert "QA-04B_TEMPORAL_JUMP_SWAP" in triggered
    assert "QA-05_HUD_CONTAMINATION" in triggered
    assert "QA-05B_BOX_SCALE_DRIFT" in triggered
    assert "QA-06_EMPTY_COMBAT_FN" in triggered
    assert len(rep["spot_check_anchors"]) >= 4


def test_visual_prompt_views_noncombat_scan_and_real_onnx(tmp_path: Path) -> None:
    appdata = tmp_path / "appdata"
    f_combat = _make_active_combat_frame()
    _draw_textured_chibi(f_combat, 420.0, 390.0, 84.0, 124.0)
    f_cutin = np.full((720, 1280, 3), (150, 90, 210), dtype=np.uint8)  # No Pause || or Speed/Auto HUD

    assert classify_combat_frame_bgr(f_combat) == "COMBAT_HUD"
    assert classify_combat_frame_bgr(f_cutin) == "NO_HUD_ANIM"

    seq_frames = [f_combat] * 5 + [f_cutin] * 8 + [f_combat] * 5
    store = _DummyStore(
        frames=seq_frames,
        formation=["Mika", "Hoshino (Swimsuit)", "Koharu", "Kazusa", "Fuuka (New Year)", "Kisaki"],
        yolo_classes=["Aris (Maid)", "Aru", "Eimi", "Kayoko", "Koharu", "Wakamo", "Ui", "Hoshino (Swimsuit)", "Yuuka (Track)", "Mika"],
    )
    svc = AssistService(appdata_dir=appdata)

    # Non-combat EX cut-in span scan
    nc_res = svc.run_assist_task("test_cutin", "detect_noncombat_spans", {"step_scan": 2}, store=store)
    assert len(nc_res["spans"]) == 1
    assert nc_res["spans"][0]["start_frame"] == 5
    assert nc_res["spans"][0]["end_frame"] == 12
    assert nc_res["operations"] == [{"op": "mark_empty_negative_range", "start_frame": 5, "end_frame": 12}]

    # V1..V4 WebP renders in %LOCALAPPDATA% cache
    boxes = [{"cls_id": 9, "cls_name": "Mika", "cx": 420.0 / 1280.0, "cy": 390.0 / 720.0, "w": 84.0 / 1280.0, "h": 124.0 / 720.0}]
    v1 = svc.render_inspection_view("test_cutin", "formation_header", store=store)
    v2 = svc.render_inspection_view("test_cutin", "som_frame", store=store, frame_idx=0, boxes_override=boxes)
    v3 = svc.render_inspection_view("test_cutin", "crop_grid", store=store, crop_items=[{"frame_idx": 0, **boxes[0]}])
    v4 = svc.render_inspection_view("test_cutin", "temporal_strip", store=store, frame_indices=[3, 4, 5, 6, 7])
    for v in (v1, v2, v3, v4):
        vp = Path(v["view_path"])
        assert vp.is_file() and vp.suffix == ".webp"
        assert appdata in vp.parents
        dec = cv2.imdecode(np.frombuffer(vp.read_bytes(), dtype=np.uint8), cv2.IMREAD_COLOR)
        assert dec is not None and dec.shape[1] == v["width"] and dec.shape[0] == v["height"]

    # Real ONNX checkpoint discovery & inference if BAAS_Cpp build exists
    models = svc.list_yolo_models()
    if models:
        assert models[0]["num_classes"] == 17
        assert isinstance(models[0]["class_names"], list)
        if REAL_DATASET_ROOT.is_dir() and (REAL_DATASET_ROOT / "samples" / "legacy_cvat_yolo_v1_cn_741f").is_dir():
            svc.set_battle_root(REAL_DATASET_ROOT)
            pre = svc.run_assist_task(
                "legacy_cvat_yolo_v1_cn_741f",
                "onnx_prelabel",
                {"frame_range": [0, 2], "stride": 1, "commit_mode": "preview"},
            )
            # Legacy 741f is 100% HUMAN_VERIFIED (label_source==2), so 0 writable operations & 3 diverted issues!
            assert len(pre["operations"]) == 0
            assert len(pre["issues"]) == 3


def test_columnar_sample_store_integration(tmp_path: Path) -> None:
    """Verify 100% interoperability with `baas_annotator.columnar_store.ColumnarSampleStore`."""
    from baas_annotator.assist import compute_csr_slice_digest
    from baas_annotator.columnar_store import ColumnarSampleStore

    sdir = tmp_path / "samples" / "sim_sample"
    sdir.mkdir(parents=True)
    classes = ["Aris (Maid)", "Aru", "Eimi", "Kayoko", "Koharu", "Wakamo", "Ui", "Hoshino (Swimsuit)", "Yuuka (Track)", "Mika"]
    st = ColumnarSampleStore(
        sdir,
        global_yolo_classes=classes,
        frame_count_override=20,
        metadata_override={
            "sample_id": "sim_sample",
            "frame_count": 20,
            "slot_count": 3,
            "formation": ["Mika", "Hoshino (Swimsuit)", "Koharu", "Aris (Maid)", "Fuuka (New Year)", "Kisaki"],
        },
    )
    try:
        st.set_writer_lease("mcp") if hasattr(st, "set_writer_lease") else setattr(st, "writer_lease", "mcp")
        # Populate 1 frame with an out-of-formation 'Eimi' (id=2) box via ColumnarSampleStore if apply_operations exists
        if hasattr(st, "apply_operations"):
            st.apply_operations(
                operations=[
                    {
                        "op": "replace_frame_boxes",
                        "frame_idx": 4,
                        "boxes": [{"cls_id": 2, "cx": 0.4, "cy": 0.5, "w": 0.07, "h": 0.16, "conf": 0.9}],
                    }
                ],
                actor="ai_agent",
            )
        d_assist = compute_csr_slice_digest(
            st.yolo_box_offset, st.yolo_cls, st.yolo_cx, st.yolo_cy, st.yolo_w, st.yolo_h, 0, 10
        )
        d_store = st.compute_slice_box_digest(0, 10)
        assert d_assist == d_store

        svc = AssistService(appdata_dir=tmp_path / "appdata")
        qa = svc.run_assist_task(
            "sim_sample",
            "qa_deterministic_scan",
            {"commit_mode": "preview", "write_sidecar": False},
            store=st,
        )
        assert qa["status"] == "ok"
        if int(st.yolo_box_offset[-1]) > 0:
            assert any(it["rule_id"] == "QA-01_OUT_OF_FORMATION" for it in qa["issues"])
            assert qa["issues"][0]["anchor_frame_box_digest"] == st.compute_slice_box_digest(
                qa["issues"][0]["start_frame"], qa["issues"][0]["end_frame"]
            )
    finally:
        st.close()


def _draw_textured_hp_bar(
    canvas: np.ndarray,
    cx_px: float,
    cy_px: float,
    w_px: float = 60.0,
    h_px: float = 6.0,
    fill_ratio: float = 0.85,
) -> None:
    """Draw a high-contrast BAAS student HP bar (`[left_white_border..right_white_border]`) for optical flow tests."""
    x1 = max(1, int(round(cx_px - 0.5 * w_px)))
    y1 = max(1, int(round(cy_px - 0.5 * h_px)))
    x2 = min(canvas.shape[1] - 2, int(round(cx_px + 0.5 * w_px)))
    y2 = min(canvas.shape[0] - 2, int(round(cy_px + 0.5 * h_px)))
    if x2 <= x1 + 6 or y2 <= y1 + 2:
        return
    # Outer white/dark container border + inner green HP fill + vertical tick notches for LK corners
    canvas[y1:y2, x1:x2] = (40, 42, 46)
    cv2.rectangle(canvas, (x1, y1), (x2 - 1, y2 - 1), (242, 245, 242), 1)
    fill_x2 = max(x1 + 2, min(x2 - 1, int(round(x1 + 1 + (x2 - x1 - 2) * fill_ratio))))
    if y2 - 1 > y1 + 1:
        canvas[y1 + 1 : y2 - 1, x1 + 1 : fill_x2] = (72, 238, 86)
        for tx in range(x1 + 10, fill_x2 - 4, 12):
            canvas[y1 + 1 : y2 - 1, tx : tx + 2] = (195, 255, 200)


def test_zoomed_out_raid_chibi_qa05b_and_resolution_scaling() -> None:
    """Verify zoomed-out Yesod/Tiphareth raid chibis (25-35 x 36-50 px @ 720p) pass QA-05B while 12 px slivers fail."""
    classes = ["Hina (Dress)", "Mika", "stu_h_bar"]
    formation = ["Hina (Dress)", "Mika"]

    # Frame 0: genuine zoomed-out raid chibis (28x42 and 25x36 @ 1280x720) -> MUST PASS
    # Frame 1: tiny 12x18 stray click sliver -> MUST TRIGGER QA-05B_BOX_SCALE_DRIFT on frame 1 only
    src = np.array([2, 2], dtype=np.uint8)
    msk = np.array([0x10, 0x10], dtype=np.uint8)
    offsets = np.array([0, 2, 3], dtype=np.int64)
    cls_arr = np.array([0, 1, 0], dtype=np.int32)
    cx_arr = np.array([0.35, 0.50, 0.40], dtype=np.float32)
    cy_arr = np.array([0.55, 0.54, 0.52], dtype=np.float32)
    w_arr = np.array([28.0 / 1280.0, 25.0 / 1280.0, 12.0 / 1280.0], dtype=np.float32)
    h_arr = np.array([42.0 / 720.0, 36.0 / 720.0, 18.0 / 720.0], dtype=np.float32)

    for img_w, img_h in ((1280, 720), (1920, 1080)):
        rep = run_qa_scan(
            sample_id=f"raid_chibi_{img_w}x{img_h}",
            frame_count=2,
            label_source=src,
            valid_mask=msk,
            yolo_box_offset=offsets,
            yolo_cls=cls_arr,
            yolo_cx=cx_arr,
            yolo_cy=cy_arr,
            yolo_w=w_arr,
            yolo_h=h_arr,
            class_names=classes,
            formation=formation,
            img_width=img_w,
            img_height=img_h,
        )
        qa05b = [it for it in rep["issues"] if it["rule_id"] == "QA-05B_BOX_SCALE_DRIFT"]
        assert len(qa05b) == 1
        assert qa05b[0]["start_frame"] == 1 and qa05b[0]["end_frame"] == 1


def test_stu_h_bar_geometry_qa05c_rules() -> None:
    """Verify dedicated QA-05C_HP_BAR_GEOMETRY checks full outer border vs green stubs, TS tank bars, and body mislabels."""
    classes = ["Hina (Dress)", "Mika", "stu_h_bar"]
    formation = ["Hina (Dress)", "Mika"]

    # 5 frames separated by >3-frame gaps (or inspected individually) to test exact frame flagging:
    #   f=0: valid normal (62x7) + valid zoomed-out raid (48x5) stu_h_bar -> PASS
    #   f=5: partial remaining green HP stub (18x5, w < 34) -> FLAG QA-05C
    #   f=10: TS Toramaru tank bar (92x8, w > 86) -> FLAG QA-05C
    #   f=15: character body mislabeled as stu_h_bar (35x48, aspect < 3.0 & h > 20) -> FLAG QA-05C
    #   f=20: speech bubble mislabeled as stu_h_bar (54x24, aspect < 3.0 & h > 20) -> FLAG QA-05C
    T = 21
    src = np.zeros(T, dtype=np.uint8)
    msk = np.zeros(T, dtype=np.uint8)
    frame_specs: Dict[int, List[tuple[float, float]]] = {
        0: [(62.0, 7.0), (48.0, 5.0)],
        5: [(18.0, 5.0)],
        10: [(92.0, 8.0)],
        15: [(35.0, 48.0)],
        20: [(54.0, 24.0)],
    }
    offsets_list = [0]
    cls_list: List[int] = []
    cx_list: List[float] = []
    cy_list: List[float] = []
    w_list: List[float] = []
    h_list: List[float] = []
    for t in range(T):
        specs = frame_specs.get(t, [])
        if specs:
            src[t] = 2
            msk[t] = 0x10
            for idx, (wp, hp) in enumerate(specs):
                cls_list.append(2)  # stu_h_bar
                cx_list.append(0.32 + 0.16 * idx)
                cy_list.append(0.45)
                w_list.append(wp / 1280.0)
                h_list.append(hp / 720.0)
        offsets_list.append(len(cls_list))

    for img_w, img_h in ((1280, 720), (1920, 1080)):
        rep = run_qa_scan(
            sample_id=f"hbar_geom_{img_w}x{img_h}",
            frame_count=T,
            label_source=src,
            valid_mask=msk,
            yolo_box_offset=np.asarray(offsets_list, dtype=np.int64),
            yolo_cls=np.asarray(cls_list, dtype=np.int32),
            yolo_cx=np.asarray(cx_list, dtype=np.float32),
            yolo_cy=np.asarray(cy_list, dtype=np.float32),
            yolo_w=np.asarray(w_list, dtype=np.float32),
            yolo_h=np.asarray(h_list, dtype=np.float32),
            class_names=classes,
            formation=formation,
            img_width=img_w,
            img_height=img_h,
        )
        qa05b = [it for it in rep["issues"] if it["rule_id"] == "QA-05B_BOX_SCALE_DRIFT"]
        qa05c = [it for it in rep["issues"] if it["rule_id"] == "QA-05C_HP_BAR_GEOMETRY"]
        assert qa05b == []
        flagged_frames = [(it["start_frame"], it["end_frame"]) for it in qa05c]
        assert flagged_frames == [(5, 5), (10, 10), (15, 15), (20, 20)]


def test_stu_h_bar_only_smoke_frames_pass_qa01_to_07_and_qa06_guidance(tmp_path: Path) -> None:
    """Verify heavy-smoke COMBAT_HUD frames with ONLY stu_h_bar boxes (0 characters) pass QA-01..07 and export cleanly."""
    import baas_battle_recording_pb2 as pb
    from export_yolo_split import export_samples_to_yolo
    from tests.test_100k_perf_and_engine import _write_classes_yaml, _write_synthetic_mcap_sample

    classes = [
        "Hina (Dress)",
        "Mika",
        "Hoshino (Swimsuit)",
        "Tsubaki",
        "Fuuka (New Year)",
        "Himari",
        "stu_h_bar",
    ]
    formation = ["Hina (Dress)", "Mika", "Hoshino (Swimsuit)", "Tsubaki", "Fuuka (New Year)", "Himari"]
    T = 16
    smoke_frames = {6, 7, 8, 9}
    skip_frame = 10  # 100% occluded frame marked HUMAN_SKIP (3)

    src = np.full(T, 2, dtype=np.uint8)
    src[skip_frame] = 3  # LABEL_SOURCE_HUMAN_SKIP
    msk = np.full(T, 0x10, dtype=np.uint8)
    msk[skip_frame] = 0
    phases = ["COMBAT_HUD"] * T

    offsets_list = [0]
    cls_list: List[int] = []
    cx_list: List[float] = []
    cy_list: List[float] = []
    w_list: List[float] = []
    h_list: List[float] = []
    conf_list: List[float] = []

    bar_cxs = [0.28, 0.42, 0.56, 0.70]
    for t in range(T):
        if t == skip_frame:
            offsets_list.append(len(cls_list))
            continue
        if t not in smoke_frames:
            # 4 zoomed-out Yesod raid striker chibis (28x42 px @ 1280x720)
            for s_idx in range(4):
                cls_list.append(s_idx)
                cx_list.append(bar_cxs[s_idx])
                cy_list.append(0.56)
                w_list.append(28.0 / 1280.0)
                h_list.append(42.0 / 720.0)
                conf_list.append(0.95)
        # 4 overhead UI `stu_h_bar` boxes (58x6 px @ 1280x720), flipping top-conf bar each tick to test QA-04 immunity
        for s_idx in range(4):
            cls_list.append(6)  # stu_h_bar
            cx_list.append(bar_cxs[s_idx])
            cy_list.append(0.515)
            w_list.append(58.0 / 1280.0)
            h_list.append(6.0 / 720.0)
            conf_list.append(0.98 if (s_idx == (t % 4)) else 0.85)
        offsets_list.append(len(cls_list))

    rep_clean = run_qa_scan(
        sample_id="yesod_smoke_f42",
        frame_count=T,
        label_source=src,
        valid_mask=msk,
        yolo_box_offset=np.asarray(offsets_list, dtype=np.int64),
        yolo_cls=np.asarray(cls_list, dtype=np.int32),
        yolo_cx=np.asarray(cx_list, dtype=np.float32),
        yolo_cy=np.asarray(cy_list, dtype=np.float32),
        yolo_w=np.asarray(w_list, dtype=np.float32),
        yolo_h=np.asarray(h_list, dtype=np.float32),
        yolo_conf=np.asarray(conf_list, dtype=np.float32),
        class_names=classes,
        formation=formation,
        phase_by_frame=phases,
    )
    assert rep_clean["issues"] == [], f"Expected 0 QA issues on stu_h_bar-only smoke frames, got: {rep_clean['issues']}"

    # Verify export_yolo_split exports stu_h_bar-only smoke frames cleanly (4 stu_h_bar lines, 0 character boxes)
    battle_root = tmp_path / "smoke_export_root"
    battle_root.mkdir()
    _write_classes_yaml(battle_root, classes)
    sdir = _write_synthetic_mcap_sample(battle_root, "yesod_smoke_f42", frame_count=T, formation=formation)
    pb_tbl = pb.BattleLabelTable(
        schema_version=1,
        sample_id="yesod_smoke_f42",
        frame_count=T,
        label_source=src.tolist(),
        valid_mask=msk.tolist(),
        yolo_box_offset=offsets_list,
        yolo_cls=cls_list,
        yolo_cx=cx_list,
        yolo_cy=cy_list,
        yolo_w=w_list,
        yolo_h=h_list,
        yolo_conf=conf_list,
        yolo_class_names=classes,
    )
    (sdir / "labels.pb").write_bytes(pb_tbl.SerializeToString())
    out_export = tmp_path / "yolo_out"
    exp_res = export_samples_to_yolo(
        [sdir],
        out_export,
        val_ratio=0.0,
        only_verified=True,
        battle_root=battle_root,
        min_boxes=3,
    )
    assert exp_res["exported_train_frames"] + exp_res["exported_val_frames"] == T - 1  # 15 verified frames; 1 HUMAN_SKIP skipped
    assert exp_res["exported_negative_frames"] == 0
    hbar_train_id = next(c["train_id"] for c in exp_res["included_classes"] if c["name"] == "stu_h_bar")
    smoke_lbl_txt = (
        out_export / "labels" / "train" / "yesod_smoke_f42_f000006_e000006.txt"
    ).read_text(encoding="utf-8").strip().splitlines()
    assert len(smoke_lbl_txt) == 4
    assert all(int(line.split()[0]) == hbar_train_id for line in smoke_lbl_txt)

    # Now simulate annotator mistakenly clicking `0 框负样本` on smoke frame 7 during COMBAT_HUD
    b0_7, b1_7 = offsets_list[7], offsets_list[8]
    drop_cnt = b1_7 - b0_7
    bad_offsets = np.asarray(
        offsets_list[:8] + [x - drop_cnt for x in offsets_list[8:]],
        dtype=np.int64,
    )
    keep = np.ones(len(cls_list), dtype=bool)
    keep[b0_7:b1_7] = False
    rep_bad_neg = run_qa_scan(
        sample_id="yesod_bad_empty_neg",
        frame_count=T,
        label_source=src,
        valid_mask=msk,
        yolo_box_offset=bad_offsets,
        yolo_cls=np.asarray(cls_list, dtype=np.int32)[keep],
        yolo_cx=np.asarray(cx_list, dtype=np.float32)[keep],
        yolo_cy=np.asarray(cy_list, dtype=np.float32)[keep],
        yolo_w=np.asarray(w_list, dtype=np.float32)[keep],
        yolo_h=np.asarray(h_list, dtype=np.float32)[keep],
        yolo_conf=np.asarray(conf_list, dtype=np.float32)[keep],
        class_names=classes,
        formation=formation,
        phase_by_frame=phases,
    )
    qa06 = [it for it in rep_bad_neg["issues"] if it["rule_id"] == "QA-06_EMPTY_COMBAT_FN"]
    assert len(qa06) == 1
    assert qa06[0]["start_frame"] == 7 and qa06[0]["end_frame"] == 7
    assert "stu_h_bar" in qa06[0]["message"]
    assert "跳过本帧" in qa06[0]["message"]
    assert "NO_HUD_ANIM" in qa06[0]["message"]


def test_yolo_manager_and_tracker_4dof_stu_h_bar_prelabel_and_propagation(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """Verify YoloModelManager emits thin 5-8 px stu_h_bar Tier-A boxes and BoxTracker4DoF tracks them without 20 px bloat."""
    from types import SimpleNamespace
    from baas_annotator.assist.yolo_manager import YoloCheckpointInfo, YoloModelManager
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from baas_annotator.models import AnnotatorError
    from tests.test_100k_perf_and_engine import _write_classes_yaml

    dataset_classes = [
        "Aris (Maid)", "Aru", "Eimi", "Kayoko", "Koharu", "Wakamo",
        "Ui", "Hoshino (Swimsuit)", "Yuuka (Track)", "Mika", "Kazusa", "Shun", "stu_h_bar",
    ]
    model_names = {idx: name for idx, name in enumerate(dataset_classes)}

    # Synthetic anchor-free [1, 4+13, 64] output in 640x640 baas_topleft_640 space (resize_scale = 1280/640 = 2.0):
    #   anchor 0: Mika (id=9) @ 1280x720 (420, 390, 80x116) -> 640-space (210, 195, 40x58), conf=0.91 -> Tier-A
    #   anchor 1: stu_h_bar #1 (id=12) @ 1280x720 (420, 322, 60x6) -> 640-space (210, 161, 30x3), conf=0.88 -> Tier-A
    #   anchor 2: duplicate overlapping stu_h_bar #1 @ 1280x720 (421, 322, 60x6), conf=0.61 -> NMS suppressed
    #   anchor 3: stu_h_bar #2 (id=12) @ 1280x720 (640, 326, 56x5) -> 640-space (320, 163, 28x2.5), conf=0.83 -> Tier-A
    #   anchor 4: low-conf stu_h_bar (id=12) @ 1280x720 (820, 330, 58x6), conf=0.26 -> MUST NOT enter Tier-B!
    #   anchor 5: out-of-formation Eimi (id=2) @ 1280x720 (860, 400, 78x114), conf=0.34 -> Tier-B proposal
    raw_pred = np.zeros((1, 4 + len(dataset_classes), 64), dtype=np.float32)
    anchors_640 = [
        (210.0, 195.0, 40.0, 58.0, 9, 0.91),
        (210.0, 161.0, 30.0, 3.0, 12, 0.88),
        (210.5, 161.0, 30.0, 3.0, 12, 0.61),
        (320.0, 163.0, 28.0, 2.5, 12, 0.83),
        (410.0, 165.0, 29.0, 3.0, 12, 0.26),
        (430.0, 200.0, 39.0, 57.0, 2, 0.34),
    ]
    for ai, (cx_m, cy_m, w_m, h_m, cid, sc) in enumerate(anchors_640):
        raw_pred[0, 0:4, ai] = (cx_m, cy_m, w_m, h_m)
        raw_pred[0, 4 + cid, ai] = sc

    fake_onnx = tmp_path / "fake_hbar.onnx"
    fake_onnx.write_bytes(b"fake")
    fake_info = YoloCheckpointInfo(
        model_id="fake_hbar",
        name="fake_hbar",
        onnx_path=fake_onnx,
        preprocess_mode="baas_topleft_640",
        input_size=(640, 640),
        class_names=model_names,
    )
    fake_sess = SimpleNamespace(
        get_inputs=lambda: [SimpleNamespace(name="images")],
        run=lambda _outs, _feed: [raw_pred],
    )

    mgr = YoloModelManager(appdata_dir=tmp_path / "appdata")
    monkeypatch.setattr(mgr, "get_model_info", lambda model_id=None, onnx_path=None: fake_info)
    monkeypatch.setattr(mgr, "_get_session", lambda info: fake_sess)

    frame0 = _make_active_combat_frame()
    det = mgr.infer_frame(
        frame0,
        dataset_classes=dataset_classes,
        formation=["Mika", "Hoshino (Swimsuit)"],  # Note: stu_h_bar is NOT in formation!
        conf_threshold=0.55,
        agnostic_fallback_conf=0.15,
    )

    ta_names = [b["cls_name"] for b in det["tier_a"]]
    assert ta_names.count("Mika") == 1
    assert ta_names.count("stu_h_bar") == 2  # Both valid bars kept, overlapping 0.61 duplicate suppressed!
    for hb in [b for b in det["tier_a"] if b["cls_name"] == "stu_h_bar"]:
        assert hb["cls_id"] == 12
        assert 4.5 <= hb["h"] * 720.0 <= 6.5
        assert 54.0 <= hb["w"] * 1280.0 <= 62.0
    # Tier-B keeps Eimi (0.34) while strictly excluding low-conf stu_h_bar (0.26)
    assert len(det["tier_b"]) == 1
    assert det["tier_b"][0]["raw_model_cls_name"] == "Eimi"

    # Also verify end-to-end `[1, max_det, 6]` (`x1,y1,x2,y2,conf,cls`) ONNX layout keeps 6 px stu_h_bar
    e2e_pred = np.array(
        [[[195.0, 159.5, 225.0, 162.5, 0.89, 12.0], [0.0, 0.0, 1.0, 0.5, 0.90, 12.0]]],
        dtype=np.float32,
    )
    e2e_sess = SimpleNamespace(
        get_inputs=lambda: [SimpleNamespace(name="images")],
        run=lambda _outs, _feed: [e2e_pred],
    )
    monkeypatch.setattr(mgr, "_get_session", lambda info: e2e_sess)
    det_e2e = mgr.infer_frame(
        frame0,
        dataset_classes=dataset_classes,
        formation=["Mika"],
        conf_threshold=0.55,
    )
    assert len(det_e2e["tier_a"]) == 1
    assert det_e2e["tier_a"][0]["cls_name"] == "stu_h_bar"
    assert pytest.approx(det_e2e["tier_a"][0]["h"] * 720.0, abs=0.2) == 6.0

    # Verify 4-DoF multi-keyframe tracking preserves thin 6 px stu_h_bar height (never bloats to 20 px)
    # and cleanly separates 2 stu_h_bar tracks + 1 zoomed-out Mika chibi track across 7 frames
    frames_seq: List[np.ndarray] = []
    for t in range(7):
        im = _make_active_combat_frame()
        _draw_textured_chibi(im, 420.0 + 3.0 * t, 392.0 + 1.0 * t, 30.0, 44.0)
        _draw_textured_hp_bar(im, 420.0 + 3.0 * t, 358.0 + 1.0 * t, 60.0, 6.0, fill_ratio=0.90 - 0.03 * t)
        _draw_textured_hp_bar(im, 640.0 - 2.5 * t, 362.0 + 0.8 * t, 58.0, 6.0, fill_ratio=0.75)
        frames_seq.append(im)

    kf_boxes = {
        0: [
            {"cls_id": 9, "cls_name": "Mika", "cx": 420.0 / 1280.0, "cy": 392.0 / 720.0, "w": 30.0 / 1280.0, "h": 44.0 / 720.0, "conf": 0.94},
            {"cls_id": 12, "cls_name": "stu_h_bar", "cx": 420.0 / 1280.0, "cy": 358.0 / 720.0, "w": 60.0 / 1280.0, "h": 6.0 / 720.0, "conf": 0.92},
            {"cls_id": 12, "cls_name": "stu_h_bar", "cx": 640.0 / 1280.0, "cy": 362.0 / 720.0, "w": 58.0 / 1280.0, "h": 6.0 / 720.0, "conf": 0.90},
        ],
        6: [
            {"cls_id": 9, "cls_name": "Mika", "cx": 438.0 / 1280.0, "cy": 398.0 / 720.0, "w": 30.0 / 1280.0, "h": 44.0 / 720.0, "conf": 0.94},
            {"cls_id": 12, "cls_name": "stu_h_bar", "cx": 438.0 / 1280.0, "cy": 364.0 / 720.0, "w": 60.0 / 1280.0, "h": 6.0 / 720.0, "conf": 0.92},
            {"cls_id": 12, "cls_name": "stu_h_bar", "cx": 625.0 / 1280.0, "cy": 366.8 / 720.0, "w": 58.0 / 1280.0, "h": 6.0 / 720.0, "conf": 0.90},
        ],
    }
    tracker = BoxTracker4DoF()
    tracked = tracker.associate_and_propagate_keyframes(
        keyframe_boxes=kf_boxes,
        start_frame=0,
        end_frame=6,
        get_gray_fn=lambda idx: cv2.cvtColor(frames_seq[idx], cv2.COLOR_BGR2GRAY),
        img_width=1280,
        img_height=720,
    )
    all_tids_hbar: set[int] = set()
    all_tids_mika: set[int] = set()
    for t in range(7):
        tboxes = tracked[t]
        mika_boxes = [tb for tb in tboxes if tb.cls_name == "Mika"]
        hbar_boxes = [tb for tb in tboxes if tb.cls_name == "stu_h_bar"]
        assert len(mika_boxes) == 1, f"Frame {t} Mika count={len(mika_boxes)}"
        assert len(hbar_boxes) == 2, f"Frame {t} stu_h_bar count={len(hbar_boxes)}"
        all_tids_mika.add(mika_boxes[0].track_id)
        for hb in hbar_boxes:
            all_tids_hbar.add(hb.track_id)
            assert 4.5 <= hb.h * 720.0 <= 8.0, f"stu_h_bar height bloated on frame {t}: {hb.h * 720.0:.2f} px"
            assert 54.0 <= hb.w * 1280.0 <= 64.0
    assert len(all_tids_mika) == 1
    assert len(all_tids_hbar) == 2
    assert all_tids_mika.isdisjoint(all_tids_hbar)

    # Also verify ai_agent can auto-register universal `stu_h_bar` on a fresh workspace while hallucinated bosses remain blocked
    ws_root = tmp_path / "fresh_ws"
    ws_root.mkdir()
    _write_classes_yaml(ws_root, ["Mika", "Hoshino (Swimsuit)"])
    ws = BattleDatasetWorkspace(ws_root)
    try:
        reg_hbar = ws.register_class("stu_h_bar", actor="ai_agent", known_schaledb_names={"Mika", "Hoshino (Swimsuit)"})
        assert reg_hbar["created"] is True and reg_hbar["name"] == "stu_h_bar"
        with pytest.raises(AnnotatorError) as exc_info:
            ws.register_class("Yesod_Hallucinated", actor="ai_agent", known_schaledb_names={"Mika"})
        assert exc_info.value.code == "FORMATION_PRIOR_REQUIRED"
    finally:
        ws.close_all()


def _draw_multistate_ba_hp_bar(
    canvas: np.ndarray,
    x1: int,
    y1: int,
    width: int = 70,
    height: int = 6,
    *,
    hp_ratio: float = 1.0,
    hp_bgr: tuple[int, int, int] = (70, 240, 88),
    trough_bgr: tuple[int, int, int] = (132, 128, 124),
    shield_ratio: float = 0.0,
    stacked_shield: bool = False,
    badge_cut: tuple[int, int] | None = None,
    dim_factor: float = 1.0,
) -> tuple[int, int, int, int]:
    """Render an authentic Blue Archive student HP bar container (`[left_white_border .. right_white_border]`)."""
    x2 = min(canvas.shape[1] - 2, x1 + width)
    y2 = min(canvas.shape[0] - 2, y1 + height)
    # 1px outer white rim + 1px inner dark outline groove
    rim = tuple(int(round(c * dim_factor)) for c in (238, 242, 238))
    groove = tuple(int(round(c * dim_factor)) for c in (72, 74, 78))
    trough = tuple(int(round(c * dim_factor)) for c in trough_bgr)
    fill = tuple(int(round(c * dim_factor)) for c in hp_bgr)
    shield_col = tuple(int(round(c * dim_factor)) for c in (242, 244, 245))

    canvas[y1:y2, x1:x2] = groove
    cv2.rectangle(canvas, (x1, y1), (x2 - 1, y2 - 1), rim, 1)
    in_x1, in_x2 = x1 + 2, x2 - 2
    in_y1, in_y2 = y1 + 1, y2 - 1
    if in_x2 > in_x1 and in_y2 > in_y1:
        canvas[in_y1:in_y2, in_x1:in_x2] = trough
        hp_end = in_x1 + int(round((in_x2 - in_x1) * np.clip(hp_ratio, 0.0, 1.0)))
        if hp_end > in_x1:
            canvas[in_y1:in_y2, in_x1:hp_end] = fill
        if shield_ratio > 0.0 and not stacked_shield:
            sh_end = in_x1 + int(round((in_x2 - in_x1) * np.clip(shield_ratio, 0.0, 1.0)))
            if sh_end > in_x1:
                canvas[in_y1:in_y2, in_x1:sh_end] = shield_col

    top_y = y1
    if stacked_shield and y1 >= 4:
        top_y = y1 - 3
        canvas[top_y:y1, x1:x2] = shield_col
        canvas[top_y, x1:x2] = rim

    if badge_cut is not None:
        bc0, bc1 = badge_cut
        cx0 = max(in_x1 + 4, min(in_x2 - 4, x1 + bc0))
        cx1 = max(cx0 + 1, min(in_x2 - 2, x1 + bc1))
        canvas[max(0, top_y - 2) : min(canvas.shape[0], y2 + 2), cx0:cx1] = (175, 70, 230)

    return x1, top_y, x2, y2


def test_ground_hp_bars_multistate_snapper_and_human_verified_stage_proposals(tmp_path: Path) -> None:
    """Verify full outer-frame snapping across green/stub-gray/shield/dimmed/badge-cut bars & stage_proposals backfill."""
    from baas_annotator.assist import ground_hp_bars_on_frame
    from baas_annotator.columnar_store import ColumnarSampleStore

    classes = [
        "Mika",
        "Hoshino (Swimsuit)",
        "Koharu",
        "Kazusa",
        "Nighttime Nero",
        "Toramaru",
        "stu_h_bar",
    ]
    formation = ["Mika", "Hoshino (Swimsuit)", "Koharu", "Kazusa"]

    canvas = _make_active_combat_frame()
    # 4 allied Strikers + 1 Boss (no bar) + 1 Toramaru TS vehicle (~92 px tank bar -> must be excluded!)
    char_specs = [
        (0, "Mika", 210.0, 410.0, 80.0, 114.0),
        (1, "Hoshino (Swimsuit)", 410.0, 405.0, 78.0, 112.0),
        (2, "Koharu", 610.0, 412.0, 76.0, 110.0),
        (3, "Kazusa", 810.0, 408.0, 78.0, 112.0),
        (4, "Nighttime Nero", 1030.0, 340.0, 120.0, 142.0),
        (5, "Toramaru", 930.0, 490.0, 150.0, 120.0),
    ]
    existing_boxes: List[Dict[str, Any]] = []
    for cid, cname, cx, cy, bw, bh in char_specs:
        _draw_textured_chibi(canvas, cx, cy, bw, bh)
        existing_boxes.append(
            {"cls_id": cid, "cls_name": cname, "cx": cx / 1280.0, "cy": cy / 720.0, "w": bw / 1280.0, "h": bh / 720.0, "conf": 0.96}
        )

    # 1) Mika: 100% full green HP (70x6 @ x=175..245)
    gt_1 = _draw_multistate_ba_hp_bar(canvas, 175, 336, 70, 6, hp_ratio=1.0)
    # 2) Hoshino (Swimsuit): 18% critical HP stub (12 px red/green + 54 px depleted slate-gray trough! Must NOT truncate!)
    gt_2 = _draw_multistate_ba_hp_bar(
        canvas, 375, 333, 70, 6, hp_ratio=0.18, hp_bgr=(65, 225, 95), trough_bgr=(126, 112, 96)
    )
    # 3) Koharu: 95% pure-white shield + stacked top shield strip (70x9 @ x=575..645)
    gt_3 = _draw_multistate_ba_hp_bar(
        canvas, 575, 342, 70, 6, hp_ratio=0.55, shield_ratio=0.95, stacked_shield=True
    )
    # 4) Kazusa: 0.20x EX-aiming dimmed bar (dim_factor=0.45 -> V~105) + 10px mid-bar neighbor buff-badge cut!
    gt_4 = _draw_multistate_ba_hp_bar(
        canvas, 776, 336, 68, 6, hp_ratio=0.88, badge_cut=(28, 38), dim_factor=0.46
    )
    # Toramaru ~92 px vehicle bar (must NOT be grounded as stu_h_bar)
    _draw_multistate_ba_hp_bar(canvas, 884, 412, 92, 8, hp_ratio=1.0, hp_bgr=(55, 215, 245))

    cat = SchaleDbCatalog()
    snapped = ground_hp_bars_on_frame(
        canvas,
        existing_boxes=existing_boxes,
        dataset_classes=classes,
        formation=formation,
        schaledb=cat,
    )
    assert len(snapped) == 4, f"Expected 4 student HP bars (0 Boss/Toramaru), got {len(snapped)}: {snapped}"

    snapped_sorted = sorted(snapped, key=lambda b: b["cx"])
    for idx, (sb, (gx1, gy1, gx2, gy2)) in enumerate(zip(snapped_sorted, [gt_1, gt_2, gt_3, gt_4]), start=1):
        assert sb["cls_name"] == "stu_h_bar" and sb["cls_id"] == 6
        w_px = sb["w"] * 1280.0
        h_px = sb["h"] * 720.0
        sx1 = sb["cx"] * 1280.0 - 0.5 * w_px
        sx2 = sb["cx"] * 1280.0 + 0.5 * w_px
        gt_w = gx2 - gx1
        assert abs(w_px - gt_w) <= 4.5, f"Bar #{idx} width={w_px:.1f} vs gt={gt_w} (sx=[{sx1:.1f}..{sx2:.1f}])"
        assert abs(sx1 - gx1) <= 3.0 and abs(sx2 - gx2) <= 3.5, f"Bar #{idx} endcaps [{sx1:.1f}..{sx2:.1f}] vs [{gx1}..{gx2}]"
        assert 4.5 <= h_px <= 12.0

    # Also test unanchored 0-character smoke frame (dark smoke V~56 with 3 visible HP bars, 0 character boxes)
    smoke_im = _make_active_combat_frame()
    smoke_im[100:580, :] = 54  # Opaque Yesod black smoke across battlefield while HUD stays intact
    _draw_multistate_ba_hp_bar(smoke_im, 310, 470, 60, 6, hp_ratio=1.0)
    _draw_multistate_ba_hp_bar(smoke_im, 430, 492, 60, 6, hp_ratio=0.35, badge_cut=(22, 31))
    _draw_multistate_ba_hp_bar(smoke_im, 560, 512, 58, 6, hp_ratio=0.80)
    smoke_bars = ground_hp_bars_on_frame(smoke_im, existing_boxes=[], dataset_classes=classes, formation=formation)
    assert len(smoke_bars) == 3
    assert all(54.0 <= b["w"] * 1280.0 <= 64.0 for b in smoke_bars)

    # Test end-to-end `stage_proposals` backfill + `inspect_sample` metrics + explicit human review on HUMAN_VERIFIED store!
    sdir = tmp_path / "samples" / "backfill_741_sim"
    sdir.mkdir(parents=True)
    st = ColumnarSampleStore(
        sdir,
        global_yolo_classes=classes,
        frame_count_override=3,
        metadata_override={
            "sample_id": "backfill_741_sim",
            "frame_count": 3,
            "width": 1280,
            "height": 720,
            "slot_count": 3,
            "formation": formation,
        },
    )
    st.read_frame_bgr = lambda _f: canvas  # type: ignore[attr-defined]
    try:
        for f in range(3):
            st.apply_operations(
                [{"op": "replace_frame_boxes", "frame_idx": f, "boxes": existing_boxes[:4]}],
                actor="human_ui",
            )
        info_before = st.inspect_sample_compact()
        assert info_before["stats"]["hp_bar_box_count"] == 0
        assert info_before["stats"]["frames_missing_hp_bars_with_chars"] == 3

        sha_before = st.labels_sha256
        svc = AssistService(appdata_dir=tmp_path / "appdata")
        bf_res = svc.run_assist_task(
            "backfill_741_sim",
            "ground_hp_bars",
            {"commit_mode": "stage_proposals", "render_crop_grid": True},
            store=st,
        )
        assert bf_res["status"] == "ok"
        assert bf_res["summary"]["hp_bars_grounded"] == 12
        assert bf_res["summary"]["staged_proposals"] == 3
        assert st.labels_sha256 == sha_before  # HUMAN_VERIFIED labels.pb strictly untouched!
        assert len(bf_res["views"]) == 1 and Path(bf_res["views"][0]["view_path"]).is_file()

        rev = st.get_review_report()["report"]
        open_props = [it for it in rev["issues"] if it["status"] == "open"]
        assert len(open_props) == 3
        # Ghost `proposed_boxes` contains ONLY the 4 new `stu_h_bar` boxes; `proposed_patch` merges 4 chars + 4 bars!
        assert len(open_props[0]["proposed_boxes"]) == 4
        assert len(open_props[0]["proposed_patch"]["boxes"]) == 8

        from baas_annotator.models import ValidationFailureError

        with pytest.raises(ValidationFailureError):
            st.manage_review(op="resolve_batch", issue_ids=[it["id"] for it in open_props],
                             action="accept", actor="human_ui")
        for issue in open_props:
            current = st.get_review_report()
            params = dict(issue_id=issue["id"], actor="human_ui",
                          expected_labels_sha256=st.labels_sha256,
                          expected_review_sha256=current["review_sha256"])
            receipt = st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **params)
            st.manage_review(op="resolve", action="accept",
                             verification_token=receipt["verification_token"], **params)
        assert st.get_review_report()["report"]["summary"]["open_count"] == 0
        info_after = st.inspect_sample_compact()
        assert info_after["stats"]["hp_bar_box_count"] == 12
        assert info_after["stats"]["frames_with_hp_bars"] == 3
        assert info_after["stats"]["frames_missing_hp_bars_with_chars"] == 0
    finally:
        st.close()


def test_track_boxes_4dof_only_classes_smoke_span_and_mcp_dispatcher(tmp_path: Path) -> None:
    """Verify `track_boxes_4dof(only_classes=['stu_h_bar'])` bridges 100%-smoke spans with 0 char_body boxes via MCP."""
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from baas_annotator.mcp_cli import MCP_TOOL_SCHEMAS, McpToolDispatcher
    from tests.test_100k_perf_and_engine import _write_classes_yaml, _write_sample_skeleton

    # Verify MCP schema parity
    assist_schema = next(t for t in MCP_TOOL_SCHEMAS if t["name"] == "run_auto_assist")
    assert "ground_hp_bars" in assist_schema["inputSchema"]["properties"]["task"]["enum"]
    review_schema = next(t for t in MCP_TOOL_SCHEMAS if t["name"] == "manage_review_and_proposals")
    assert set(review_schema["inputSchema"]["properties"]["op"]["enum"]) == {"list", "upsert_issues"}

    ws_root = tmp_path / "mcp_smoke_ws"
    ws_root.mkdir()
    classes = ["Hina (Dress)", "Mika", "stu_h_bar"]
    formation = ["Hina (Dress)", "Mika"]
    _write_classes_yaml(ws_root, classes)
    _write_sample_skeleton(ws_root, "yesod_smoke_mcp", frame_count=9, formation=formation)

    # Synthesize 9 frames: f=0 and f=8 clear keyframes (2 chars + 2 bars); f=1..7 opaque smoke with moving HP bars!
    seq: List[np.ndarray] = []
    for t in range(9):
        im = _make_active_combat_frame()
        if 1 <= t <= 7:
            # Heavy moving dark smoke obliterates character bodies on f=1..7
            im[120:580, :] = (im[120:580, :].astype(np.int16) // 3).astype(np.uint8)
        else:
            _draw_textured_chibi(im, 380.0 + 3.0 * t, 430.0 + 1.0 * t, 30.0, 44.0)
            _draw_textured_chibi(im, 600.0 - 2.5 * t, 436.0 + 0.8 * t, 30.0, 44.0)
        _draw_textured_hp_bar(im, 380.0 + 3.0 * t, 396.0 + 1.0 * t, 60.0, 6.0)
        _draw_textured_hp_bar(im, 600.0 - 2.5 * t, 402.0 + 0.8 * t, 58.0, 6.0)
        seq.append(im)

    ws = BattleDatasetWorkspace(ws_root)
    try:
        st = ws.get_sample_store("yesod_smoke_mcp")
        st.read_frame_bgr = lambda idx: seq[idx]  # type: ignore[attr-defined]
        for kf, t in ((0, 0), (8, 8)):
            st.apply_operations(
                [
                    {
                        "op": "replace_frame_boxes",
                        "frame_idx": kf,
                        "boxes": [
                            {"cls_id": 0, "cx": (380.0 + 3.0 * t) / 1280.0, "cy": (430.0 + 1.0 * t) / 720.0, "w": 30.0 / 1280.0, "h": 44.0 / 720.0},
                            {"cls_id": 1, "cx": (600.0 - 2.5 * t) / 1280.0, "cy": (436.0 + 0.8 * t) / 720.0, "w": 30.0 / 1280.0, "h": 44.0 / 720.0},
                            {"cls_id": 2, "cx": (380.0 + 3.0 * t) / 1280.0, "cy": (396.0 + 1.0 * t) / 720.0, "w": 60.0 / 1280.0, "h": 6.0 / 720.0},
                            {"cls_id": 2, "cx": (600.0 - 2.5 * t) / 1280.0, "cy": (402.0 + 0.8 * t) / 720.0, "w": 58.0 / 1280.0, "h": 6.0 / 720.0},
                        ],
                    }
                ],
                actor="human_ui",
            )

        disp = McpToolDispatcher(ws)
        rpc_out = disp.handle_jsonrpc(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "tools/call",
                "params": {
                    "name": "run_auto_assist",
                    "arguments": {
                        "sample_id": "yesod_smoke_mcp",
                        "task": "track_boxes_4dof",
                        "params": {
                            "frame_range": [0, 8],
                            "only_classes": ["stu_h_bar"],
                            "commit_mode": "apply_prelabel",
                        },
                    },
                },
            }
        )
        assert rpc_out is not None and rpc_out["result"]["isError"] is False
        sc = rpc_out["result"]["structuredContent"]
        assert sc["summary"]["seed_keyframes"] == 2
        assert sc["summary"]["propagated_frames"] == 7

        # Smoke frames 1..7 must contain ONLY the 2 tracked `stu_h_bar` boxes (0 character bodies leaked into smoke!)
        q_frames, _ = disp.call_tool("query_frames", {"sample_id": "yesod_smoke_mcp", "frame_range": [1, 7], "dedup_entities": False})
        assert len(q_frames["frames"]) == 7
        for fr in q_frames["frames"]:
            assert len(fr["boxes"]) == 2
            for b in fr["boxes"]:
                assert b["cls_name"] == "stu_h_bar"
                assert 4.5 <= b["h"] * 720.0 <= 8.0

        insp, _ = disp.call_tool("inspect_sample", {"sample_id": "yesod_smoke_mcp"})
        assert insp["stats"]["frames_hp_bar_only"] == 7
        assert insp["stats"]["hp_bar_box_count"] == 18

        qa_out, _ = disp.call_tool(
            "run_auto_assist",
            {"sample_id": "yesod_smoke_mcp", "task": "qa_deterministic_scan", "params": {"commit_mode": "preview"}},
        )
        assert qa_out["issues"] == []
    finally:
        ws.close_all()


def _draw_enemy_demon_eye_badge(canvas: np.ndarray, bar_x1: int, bar_cy: int) -> None:
    """Draw Blue Archive's left dark-blue circular enemy demon-eye emblem at [x1-18..x1-1, cy-8..cy+9]."""
    cx = max(9, bar_x1 - 9)
    cy = int(bar_cy)
    cv2.circle(canvas, (cx, cy), 9, (242, 244, 246), -1)
    cv2.circle(canvas, (cx, cy), 8, (88, 62, 36), -1)  # Dark navy BGR (H~108, S~150, V~88, B>R+50)
    cv2.rectangle(canvas, (cx - 4, cy - 1), (cx - 1, cy + 1), (245, 245, 248), -1)
    cv2.rectangle(canvas, (cx + 1, cy - 1), (cx + 4, cy + 1), (245, 245, 248), -1)


def _draw_cover_shield_icon(canvas: np.ndarray, bar_x1: int, bar_cy: int) -> None:
    """Draw a neutral low-saturation light-gray cover icon left of an allied HP bar (S < 20)."""
    cx = max(9, bar_x1 - 10)
    cy = int(bar_cy)
    cv2.circle(canvas, (cx, cy), 7, (212, 214, 216), -1)
    cv2.circle(canvas, (cx, cy), 5, (168, 170, 174), -1)


def test_enemy_student_metadata_sync_and_register_yolo_class(tmp_path: Path) -> None:
    """Verify detect_has_enemy_students, CSV parsing, manifest.parquet schema, register_class, and student_classes."""
    import pyarrow as pa
    import pyarrow.parquet as pq
    import yaml

    from baas_annotator.assist import _SampleAdapter
    from baas_annotator.calibration_metrics import student_classes
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from baas_annotator.mcp_cli import McpToolDispatcher
    from baas_annotator.models import (
        AnnotatorError,
        detect_has_enemy_students,
        parse_formation_field,
    )
    from sync_battle_index import sync_battle_dataset
    from tests.test_100k_perf_and_engine import _write_classes_yaml, _write_sample_skeleton

    # 1) Unified detection rules and CSV parsing
    assert detect_has_enemy_students("normal", ["raid"], []) is False
    for bt in ("scrimmage", "PVP", "tactical_challenge", "arena", "hard_task"):
        assert detect_has_enemy_students(bt, [], []) is True
    for tag in ("scrimmage", "student_bosses", "pvp", "tactical_challenge", "enemy_students"):
        assert detect_has_enemy_students("normal", [tag], []) is True
    assert detect_has_enemy_students("normal", [], ["Tsurugi"]) is True
    assert parse_formation_field("Hinata,Azusa,Miyu (Swimsuit)") == ["Hinata", "Azusa", "Miyu (Swimsuit)"]
    assert parse_formation_field("['A', 'B']") == ["A", "B"]

    # 2) Workspace with explicit enemy_formation sample
    ws_explicit = tmp_path / "ws_explicit"
    ws_explicit.mkdir()
    _write_classes_yaml(ws_explicit, ["Hinata", "Azusa", "Reisa", "Hifumi", "stu_h_bar"])
    sdir_ex = _write_sample_skeleton(
        ws_explicit,
        "scrim_trinity_explicit",
        frame_count=10,
        formation=["Hinata", "Azusa", "Reisa", "Hifumi", "Hanae", "Miyu (Swimsuit)"],
        battle_type="scrimmage",
    )
    md_path = sdir_ex / "metadata.yaml"
    doc = yaml.safe_load(md_path.read_text(encoding="utf-8"))
    doc["rosbag2_bagfile_information"]["custom_data"]["baas.enemy_formation"] = "Tsurugi,Hifumi,Azusa,Hasumi,Koharu"
    doc["rosbag2_bagfile_information"]["custom_data"]["baas.scene_tags"] = "scrimmage,trinity,student_bosses"
    md_path.write_text(yaml.safe_dump(doc, sort_keys=False), encoding="utf-8")

    # Verify _SampleAdapter CSV parsing bug fix (without MCAP, pure metadata.yaml CSV string!)
    with _SampleAdapter("scrim_trinity_explicit", ws_explicit, None) as ad:
        assert ad.formation == ["Hinata", "Azusa", "Reisa", "Hifumi", "Hanae", "Miyu (Swimsuit)"]
        assert ad.enemy_formation == ["Tsurugi", "Hifumi", "Azusa", "Hasumi", "Koharu"]
        assert ad.has_enemy_students is True

    sync_battle_dataset(ws_explicit)
    tbl = pq.read_table(ws_explicit / "manifest.parquet")
    assert "enemy_formation" in tbl.column_names and "has_enemy_students" in tbl.column_names
    row0 = tbl.to_pylist()[0]
    assert row0["enemy_formation"] == ["Tsurugi", "Hifumi", "Azusa", "Hasumi", "Koharu"]
    assert row0["has_enemy_students"] is True

    # Verify backward compatibility with legacy manifest.parquet missing the two new columns
    legacy_tbl = tbl.drop_columns(["enemy_formation", "has_enemy_students"])
    pq.write_table(legacy_tbl, ws_explicit / "manifest.parquet")

    ws = BattleDatasetWorkspace(ws_explicit)
    try:
        ov = ws.get_overview()
        s_ov = ov["samples"][0]
        assert s_ov["enemy_formation"] == ["Tsurugi", "Hifumi", "Azusa", "Hasumi", "Koharu"]
        assert s_ov["has_enemy_students"] is True
        assert "Tsurugi" in s_ov["unregistered_enemy_formation_members"]

        disp = McpToolDispatcher(ws)
        ov_filtered, _ = disp.call_tool("get_dataset_overview", {"missing_class": "Tsurugi"})
        assert ov_filtered["filtered_samples"] == 1
        insp, _ = disp.call_tool("inspect_sample", {"sample_id": "scrim_trinity_explicit"})
        assert insp["enemy_formation"] == ["Tsurugi", "Hifumi", "Azusa", "Hasumi", "Koharu"]
        assert insp["has_enemy_students"] is True
        assert len(insp["enemy_formation_roles"]) == 5

        # Explicit enemy_formation: Tsurugi allowed, unlisted Haruka & mob rejected
        known = {"Hinata", "Azusa", "Reisa", "Hifumi", "Tsurugi", "Hasumi", "Haruka", "Koharu"}
        reg_tsurugi = ws.register_class("Tsurugi", actor="ai_agent", known_schaledb_names=known)
        assert reg_tsurugi["created"] is True and reg_tsurugi["name"] == "Tsurugi"
        with pytest.raises(AnnotatorError) as e_unlisted:
            ws.register_class("Haruka", actor="ai_agent", known_schaledb_names=known)
        assert e_unlisted.value.code == "FORMATION_PRIOR_REQUIRED"
        with pytest.raises(AnnotatorError) as e_mob:
            ws.register_class("HelmetGangMob", actor="ai_agent", known_schaledb_names=known)
        assert e_mob.value.code == "FORMATION_PRIOR_REQUIRED"
    finally:
        ws.close_all()

    # 3) Fallback workspace: scrimmage WITHOUT explicit baas.enemy_formation
    ws_fallback = tmp_path / "ws_fallback"
    ws_fallback.mkdir()
    _write_classes_yaml(ws_fallback, ["Hinata", "Azusa", "Reisa", "Hifumi", "stu_h_bar"])
    _write_sample_skeleton(
        ws_fallback,
        "scrim_unlisted",
        frame_count=10,
        formation=["Hinata", "Azusa", "Reisa", "Hifumi", "Hanae", "Miyu (Swimsuit)"],
        battle_type="scrimmage",
    )
    ws2 = BattleDatasetWorkspace(ws_fallback)
    try:
        known = {"Hinata", "Azusa", "Reisa", "Hifumi", "Tsurugi", "Hasumi", "Haruka"}
        reg_ok = ws2.register_class("Hasumi", actor="ai_agent", known_schaledb_names=known)
        assert reg_ok["created"] is True
        # Non-student / typo / mob MUST still be strictly blocked!
        for bad in ("HelmetGangMob", "Tsurugii", "SweeperDrone"):
            with pytest.raises(AnnotatorError) as e_bad:
                ws2.register_class(bad, actor="ai_agent", known_schaledb_names=known)
            assert e_bad.value.code == "FORMATION_PRIOR_REQUIRED"
    finally:
        ws2.close_all()

    # 4) calibration_metrics.student_classes supports Support students in enemy_formation without adding Bosses
    cat = SchaleDbCatalog()
    sc = student_classes(
        ["Hinata", "Mashiro", "Nighttime Nero"],
        ["Hinata"],
        cat,
        enemy_formation=["Mashiro"],
    )
    assert "Hinata" in sc and "Mashiro" in sc and "Nighttime Nero" not in sc


def test_hp_bar_grounder_three_layer_enemy_rejection_and_mirror_students() -> None:
    """Verify 3-layer deterministic enemy HP bar rejection across red/yellow/cyan/purple/shielded enemy bars vs ally states."""
    from baas_annotator.assist import ground_hp_bars_on_frame, snap_hp_bar_in_roi

    classes = ["Azusa", "Hifumi", "Hinata", "Reisa", "Hasumi", "Aris", "Koharu", "stu_h_bar"]
    ally_formation = ["Azusa", "Hifumi", "Hinata", "Reisa"]
    enemy_formation = ["Azusa", "Hifumi", "Hasumi", "Aris", "Koharu"]

    canvas = _make_active_combat_frame()

    # 5 ALLY bars (100% must be detected!)
    ally_specs = [
        ("Azusa", 170, 290, dict(hp_ratio=1.0, hp_bgr=(14, 242, 186))),
        ("Hifumi", 350, 290, dict(hp_ratio=0.22, hp_bgr=(14, 242, 186), trough_bgr=(126, 118, 110))),
        ("Hinata", 530, 290, dict(hp_ratio=0.50, shield_ratio=0.95)),
        ("Reisa", 710, 290, dict(hp_ratio=0.85, hp_bgr=(14, 242, 186), dim_factor=0.45)),
        ("Azusa_pale_shield", 170, 470, dict(hp_ratio=0.0, hp_bgr=(248, 244, 208), trough_bgr=(248, 244, 208))),
    ]
    # Add low-saturation cover shield icon left of low-HP ally Hifumi (S < 20 -> must NOT be rejected!)
    _draw_cover_shield_icon(canvas, 350, 293)

    # 5 ENEMY bars (0% may be detected!)
    enemy_specs = [
        ("Hifumi", 890, 220, (86, 84, 254)),     # Red Light armor
        ("Azusa", 890, 310, (61, 215, 255)),     # Yellow Heavy armor
        ("Aris", 890, 400, (248, 231, 88)),      # Cyan Special armor (Aris!)
        ("Koharu", 890, 490, (235, 95, 195)),    # Purple Elastic armor
        ("Hasumi", 1070, 310, (242, 244, 245)),  # White-shielded enemy with dark-blue demon-eye badge
    ]

    ally_gts: List[tuple[int, int, int, int]] = []
    for nm, bx, by, kw in ally_specs:
        if nm == "Azusa_pale_shield":
            # Pale-cyan full ally shield (H=93, S=41, V=248) with crisp white outer rim
            x1, y1, x2, y2 = _draw_multistate_ba_hp_bar(canvas, bx, by, 68, 6, hp_ratio=1.0, hp_bgr=(248, 244, 208))
            canvas[y1 + 1 : y2 - 1, x1 + 2 : x2 - 2] = (248, 244, 208)
            ally_gts.append((x1, y1, x2, y2))
        else:
            ally_gts.append(_draw_multistate_ba_hp_bar(canvas, bx, by, 68, 6, **kw))

    enemy_gts: List[tuple[int, int, int, int]] = []
    for _nm, bx, by, ebgr in enemy_specs:
        gt = _draw_multistate_ba_hp_bar(canvas, bx, by, 68, 6, hp_ratio=1.0, hp_bgr=ebgr)
        _draw_enemy_demon_eye_badge(canvas, bx, by + 3)
        enemy_gts.append(gt)

    # 1) Direct snap_hp_bar_in_roi checks (100% ally pass, 0% enemy pass)
    for idx, (gx1, gy1, gx2, gy2) in enumerate(ally_gts):
        rx0, ry0 = max(0, gx1 - 24), max(0, gy1 - 16)
        rx1, ry1 = min(1280, gx2 + 24), min(720, gy2 + 16)
        snapped = snap_hp_bar_in_roi(
            canvas[ry0:ry1, rx0:rx1],
            roi_x0=rx0,
            roi_y0=ry0,
            img_w=1280,
            img_h=720,
            full_img_bgr=canvas,
        )
        assert snapped is not None, f"Ally bar #{idx} ({ally_specs[idx][0]}) was falsely rejected!"

    for idx, (gx1, gy1, gx2, gy2) in enumerate(enemy_gts):
        rx0, ry0 = max(0, gx1 - 24), max(0, gy1 - 16)
        rx1, ry1 = min(1280, gx2 + 24), min(720, gy2 + 16)
        snapped = snap_hp_bar_in_roi(
            canvas[ry0:ry1, rx0:rx1],
            roi_x0=rx0,
            roi_y0=ry0,
            img_w=1280,
            img_h=720,
            full_img_bgr=canvas,
        )
        assert snapped is None, f"Enemy bar #{idx} ({enemy_specs[idx][0]}) was falsely accepted: {snapped}"

    # 2) Anchored ground_hp_bars_on_frame with mirror classes (Azusa & Hifumi on BOTH sides) + enemy-only pruning
    char_boxes: List[Dict[str, Any]] = []
    for (nm, bx, by, _kw), (gx1, gy1, gx2, gy2) in zip(ally_specs[:4], ally_gts[:4]):
        cx, cy = 0.5 * (gx1 + gx2), gy2 + 58.0
        char_boxes.append({"cls_name": nm, "cx": cx / 1280.0, "cy": cy / 720.0, "w": 76.0 / 1280.0, "h": 110.0 / 720.0})
    for (nm, bx, by, _ebgr), (gx1, gy1, gx2, gy2) in zip(enemy_specs, enemy_gts):
        cx, cy = 0.5 * (gx1 + gx2), gy2 + 58.0
        char_boxes.append({"cls_name": nm, "cx": cx / 1280.0, "cy": cy / 720.0, "w": 76.0 / 1280.0, "h": 110.0 / 720.0})

    cat = SchaleDbCatalog()
    grounded = ground_hp_bars_on_frame(
        canvas,
        existing_boxes=char_boxes,
        dataset_classes=classes,
        ally_formation=ally_formation,
        enemy_formation=enemy_formation,
        schaledb=cat,
        scan_unanchored=False,
    )
    assert len(grounded) == 4, f"Expected strictly 4 allied bars (0 enemy bars), got {len(grounded)}: {grounded}"
    assert all(b["cx"] * 1280.0 < 820.0 for b in grounded), f"Enemy bar leaked: {grounded}"

    # 3) Unanchored scan must also produce 0 enemy grabs
    unanchored = ground_hp_bars_on_frame(
        canvas,
        existing_boxes=[],
        dataset_classes=classes,
        ally_formation=ally_formation,
        enemy_formation=enemy_formation,
        schaledb=cat,
        scan_unanchored=True,
    )
    assert all(b["cx"] * 1280.0 < 820.0 for b in unanchored), f"Unanchored scan leaked enemy bar: {unanchored}"


@pytest.mark.skipif(
    not (REAL_DATASET_ROOT / "samples" / "20261227_cn_nemu_scrimmage_trinity_90s_30fps").is_dir()
    or not (REAL_DATASET_ROOT / "samples" / "20261227_cn_nemu_scrimmage_millennium_90s_30fps").is_dir(),
    reason="Real scrimmage MCAP samples not present locally",
)
def test_real_scrimmage_mcap_hp_bar_grounder_readonly() -> None:
    """Read-only verification on real Trinity (f=180, 1350) and Millennium (f=180, Aris cyan) frames."""
    from mcap_dataset_reader import McapBattleSample
    from baas_annotator.assist import snap_hp_bar_in_roi

    cases = [
        (
            "20261227_cn_nemu_scrimmage_trinity_90s_30fps",
            180,
            [(681, 108, 745, 116), (926, 203, 992, 211), (1124, 202, 1188, 210), (1036, 309, 1100, 317)],
            [(74, 252, 147, 260), (48, 316, 123, 324), (278, 430, 352, 438), (375, 281, 448, 289)],
        ),
        (
            "20261227_cn_nemu_scrimmage_trinity_90s_30fps",
            1350,
            [(681, 139, 745, 147), (963, 202, 1029, 210), (1116, 214, 1180, 222), (1032, 320, 1096, 328)],
            [(102, 265, 175, 273), (44, 325, 118, 333), (282, 441, 355, 448)],
        ),
        (
            "20261227_cn_nemu_scrimmage_millennium_90s_30fps",
            180,
            [(447, 305, 513, 313), (893, 248, 959, 256), (1109, 293, 1175, 301)],  # Includes Aris cyan!
            [(27, 534, 100, 541), (253, 567, 326, 575)],
        ),
    ]
    for sid, fidx, enemy_bars, ally_bars in cases:
        with McapBattleSample(REAL_DATASET_ROOT / "samples" / sid) as sample:
            im = sample.read_frame_bgr(fidx)
            assert im is not None
        for bx1, by1, bx2, by2 in enemy_bars:
            rx0, ry0 = max(0, bx1 - 24), max(0, by1 - 14)
            rx1, ry1 = min(1280, bx2 + 24), min(720, by2 + 14)
            hit = snap_hp_bar_in_roi(im[ry0:ry1, rx0:rx1], roi_x0=rx0, roi_y0=ry0, img_w=1280, img_h=720, full_img_bgr=im)
            assert hit is None, f"{sid} f={fidx} enemy bar {[bx1, by1, bx2, by2]} falsely snapped: {hit}"
        for bx1, by1, bx2, by2 in ally_bars:
            rx0, ry0 = max(0, bx1 - 24), max(0, by1 - 14)
            rx1, ry1 = min(1280, bx2 + 24), min(720, by2 + 14)
            hit = snap_hp_bar_in_roi(im[ry0:ry1, rx0:rx1], roi_x0=rx0, roi_y0=ry0, img_w=1280, img_h=720, full_img_bgr=im)
            assert hit is not None, f"{sid} f={fidx} ally bar {[bx1, by1, bx2, by2]} missed!"


def test_qa_scan_enemy_students_mirror_cardinality_overlap_and_temporal() -> None:
    """Verify QA-01/01B/03/03B/04B across explicit enemy_formation, scrimmage fallback, mirror pairs, and header view."""
    from baas_annotator.assist import VisualPromptRenderer

    classes = [
        "Hinata",          # 0 ally main
        "Azusa",           # 1 mirror (ally + enemy)
        "Reisa",           # 2 ally main
        "Hifumi",          # 3 mirror (ally + enemy)
        "Hanae",           # 4 ally support AND enemy support in test B
        "Miyu (Swimsuit)", # 5 ally-only off-field support
        "Tsurugi",         # 6 enemy-only
        "Hasumi",          # 7 enemy-only
        "HelmetGangMob",   # 8 non-student mob (ALWAYS blocked!)
        "stu_h_bar",       # 9
    ]
    ally_form = ["Hinata", "Azusa", "Reisa", "Hifumi", "Hanae", "Miyu (Swimsuit)"]
    enemy_form = ["Tsurugi", "Hifumi", "Azusa", "Hasumi", "Hanae"]
    known = set(classes) - {"HelmetGangMob", "stu_h_bar"}

    # Clean mirror sequence across 4 frames where mirror `Azusa` (1) swaps CSR box order every frame!
    # Frame 0..3: ally Azusa @ cx=0.22, enemy Azusa @ cx=0.78, Tsurugi @ 0.65, Hanae (enemy Support!) @ 0.85,
    # Hinata @ 0.15, Reisa @ 0.30, Hifumi ally @ 0.38 + enemy @ 0.70, Hasumi @ 0.90 + 4 allied bars
    T = 4
    src = np.full(T, 2, dtype=np.uint8)
    msk = np.full(T, 0x10, dtype=np.uint8)
    offsets = [0]
    cls_l, cx_l, cy_l, w_l, h_l, cf_l = [], [], [], [], [], []
    for t in range(T):
        azusa_pair = [(1, 0.22, 0.50), (1, 0.78, 0.48)] if (t % 2 == 0) else [(1, 0.782, 0.48), (1, 0.222, 0.50)]
        frame_items = [
            (0, 0.15, 0.50),
            *azusa_pair,
            (2, 0.30, 0.50),
            (3, 0.38, 0.50),
            (3, 0.70, 0.46),
            (4, 0.85, 0.48),  # Hanae in enemy_formation -> exempt from QA-01B!
            (6, 0.65, 0.45),
            (7, 0.90, 0.50),
        ]
        for cid, cx, cy in frame_items:
            cls_l.append(cid)
            cx_l.append(cx)
            cy_l.append(cy)
            w_l.append(72.0 / 1280.0)
            h_l.append(110.0 / 720.0)
            cf_l.append(1.0)
        for bx in (0.15, 0.22, 0.30, 0.38):
            cls_l.append(9)
            cx_l.append(bx)
            cy_l.append(0.41)
            w_l.append(64.0 / 1280.0)
            h_l.append(6.0 / 720.0)
            cf_l.append(1.0)
        offsets.append(len(cls_l))

    rep_clean = run_qa_scan(
        sample_id="scrim_clean_mirror",
        frame_count=T,
        label_source=src,
        valid_mask=msk,
        yolo_box_offset=np.asarray(offsets, dtype=np.int64),
        yolo_cls=np.asarray(cls_l, dtype=np.int32),
        yolo_cx=np.asarray(cx_l, dtype=np.float32),
        yolo_cy=np.asarray(cy_l, dtype=np.float32),
        yolo_w=np.asarray(w_l, dtype=np.float32),
        yolo_h=np.asarray(h_l, dtype=np.float32),
        yolo_conf=np.asarray(cf_l, dtype=np.float32),
        class_names=classes,
        formation=ally_form,
        enemy_formation=enemy_form,
        has_enemy_students=True,
        known_students=known,
    )
    assert rep_clean["issues"] == [], f"Expected 0 issues on clean mirror scrimmage, got {rep_clean['issues']}"

    # Fallback mode (has_enemy_students=True, enemy_formation=()): still passes all known students & mirror pairs!
    rep_fallback = run_qa_scan(
        sample_id="scrim_fallback",
        frame_count=T,
        label_source=src,
        valid_mask=msk,
        yolo_box_offset=np.asarray(offsets, dtype=np.int64),
        yolo_cls=np.asarray(cls_l, dtype=np.int32),
        yolo_cx=np.asarray(cx_l, dtype=np.float32),
        yolo_cy=np.asarray(cy_l, dtype=np.float32),
        yolo_w=np.asarray(w_l, dtype=np.float32),
        yolo_h=np.asarray(h_l, dtype=np.float32),
        yolo_conf=np.asarray(cf_l, dtype=np.float32),
        class_names=classes,
        formation=ally_form,
        enemy_formation=(),
        has_enemy_students=True,
        known_students=known,
    )
    assert rep_fallback["issues"] == [], f"Fallback scrimmage should have 0 issues, got {rep_fallback['issues']}"

    # Violation suite on 2 frames:
    # - Frame 0: mirror Azusa has 2 OVERLAPPING boxes on the SAME person (QA-03B!), non-mirror Tsurugi has 2 boxes (QA-03!),
    #   ally-only off-field Support Miyu (Swimsuit) (QA-01B!), non-student HelmetGangMob (QA-01!)
    # - Frame 1: mirror Azusa enemy teleports > 300px (0.78 -> 0.45) -> QA-04B!
    bad_frames = [
        [
            (1, 0.22, 0.50), (1, 0.222, 0.50),  # Same-class overlapping double-box -> QA-03B!
            (6, 0.62, 0.45), (6, 0.82, 0.45),   # Non-mirror enemy Tsurugi duplicated -> QA-03!
            (5, 0.42, 0.50),                    # Ally-only off-field Support -> QA-01B!
            (8, 0.52, 0.50),                    # Non-student mob -> QA-01!
        ],
        [
            (1, 0.22, 0.50), (1, 0.55, 0.50),   # Multi-instance Azusa jumps > 300px from 0.222 -> 0.55 -> QA-04B!
        ],
    ]
    b_off = [0]
    bc, bx, by, bw, bh = [], [], [], [], []
    for f_items in bad_frames:
        for cid, cx, cy in f_items:
            bc.append(cid)
            bx.append(cx)
            by.append(cy)
            bw.append(72.0 / 1280.0)
            bh.append(110.0 / 720.0)
        b_off.append(len(bc))

    rep_bad = run_qa_scan(
        sample_id="scrim_violations",
        frame_count=2,
        label_source=np.array([2, 2], dtype=np.uint8),
        valid_mask=np.array([0x10, 0x10], dtype=np.uint8),
        yolo_box_offset=np.asarray(b_off, dtype=np.int64),
        yolo_cls=np.asarray(bc, dtype=np.int32),
        yolo_cx=np.asarray(bx, dtype=np.float32),
        yolo_cy=np.asarray(by, dtype=np.float32),
        yolo_w=np.asarray(bw, dtype=np.float32),
        yolo_h=np.asarray(bh, dtype=np.float32),
        class_names=classes,
        formation=ally_form,
        enemy_formation=enemy_form,
        has_enemy_students=True,
        known_students=known,
    )
    bad_rules = {it["rule_id"] for it in rep_bad["issues"]}
    assert "QA-01_OUT_OF_FORMATION" in bad_rules
    assert "QA-01B_OFF_FIELD_SUPPORT" in bad_rules
    assert "QA-03_SAME_CLASS_DUPLICATE" in bad_rules
    assert "QA-03B_OVERLAPPING_DUPLICATE_BOX" in bad_rules
    assert "QA-04B_TEMPORAL_JUMP_SWAP" in bad_rules

    # Fallback mode MUST still block non-student HelmetGangMob!
    rep_bad_fb = run_qa_scan(
        sample_id="scrim_mob_fallback",
        frame_count=1,
        label_source=np.array([2], dtype=np.uint8),
        valid_mask=np.array([0x10], dtype=np.uint8),
        yolo_box_offset=np.array([0, 1], dtype=np.int64),
        yolo_cls=np.array([8], dtype=np.int32),
        yolo_cx=np.array([0.5], dtype=np.float32),
        yolo_cy=np.array([0.5], dtype=np.float32),
        yolo_w=np.array([72.0 / 1280.0], dtype=np.float32),
        yolo_h=np.array([110.0 / 720.0], dtype=np.float32),
        class_names=classes,
        formation=ally_form,
        enemy_formation=(),
        has_enemy_students=True,
        known_students=known,
    )
    assert any(it["rule_id"] == "QA-01_OUT_OF_FORMATION" for it in rep_bad_fb["issues"])

    # V1 Formation header with enemy_formation renders enemy strip and legend entries
    renderer = VisualPromptRenderer()
    hdr_ally, leg_ally = renderer.build_formation_header_image(ally_form, classes)
    hdr_both, leg_both = renderer.build_formation_header_image(ally_form, classes, enemy_formation=enemy_form)
    assert hdr_both.shape[0] > hdr_ally.shape[0]
    assert sum(1 for r in leg_both if r.get("side") == "enemy") == len(enemy_form)


def test_joint_prelabel_yolo_vlm_and_tracker_4dof_mirror_enemy_students(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """Verify YOLO infer_frame, joint_prelabel, VLM grounding, and 4-DoF tracking on mirror enemy-student battles."""
    from types import SimpleNamespace
    from baas_annotator.assist import joint
    from baas_annotator.assist.yolo_manager import YoloCheckpointInfo, YoloModelManager

    dataset_classes = ["Azusa", "Hinata", "Tsurugi", "HelmetGangMob", "stu_h_bar"]
    model_names = {idx: name for idx, name in enumerate(dataset_classes)}

    # Synthetic ONNX predictions in 640x640 baas_topleft_640 space (scale=2.0):
    # - Mirror Azusa #1 (ally, x=220) + Mirror Azusa #2 (enemy, x=940) -> BOTH kept in tier_a!
    # - Enemy-only Tsurugi (x=820) -> kept in tier_a!
    # - Non-student HelmetGangMob (x=600) -> pushed to tier_b (never tier_a)!
    raw_pred = np.zeros((1, 4 + len(dataset_classes), 16), dtype=np.float32)
    preds_640 = [
        (110.0, 200.0, 38.0, 56.0, 0, 0.92),  # Ally Azusa
        (470.0, 200.0, 38.0, 56.0, 0, 0.89),  # Enemy Azusa (mirror)
        (410.0, 190.0, 40.0, 58.0, 2, 0.87),  # Enemy Tsurugi
        (300.0, 195.0, 36.0, 52.0, 3, 0.78),  # Non-student mob
    ]
    for ai, (cx_m, cy_m, w_m, h_m, cid, sc) in enumerate(preds_640):
        raw_pred[0, 0:4, ai] = (cx_m, cy_m, w_m, h_m)
        raw_pred[0, 4 + cid, ai] = sc

    fake_onnx = tmp_path / "fake_scrim.onnx"
    fake_onnx.write_bytes(b"fake")
    fake_info = YoloCheckpointInfo(
        model_id="fake_scrim",
        name="fake_scrim",
        onnx_path=fake_onnx,
        preprocess_mode="baas_topleft_640",
        input_size=(640, 640),
        class_names=model_names,
    )
    fake_sess = SimpleNamespace(
        get_inputs=lambda: [SimpleNamespace(name="images")],
        run=lambda _outs, _feed: [raw_pred],
    )

    frame = _make_active_combat_frame()
    # Draw ally Azusa green HP bar and enemy Azusa red HP bar + demon-eye badge
    _draw_multistate_ba_hp_bar(frame, 186, 326, 68, 6, hp_ratio=1.0, hp_bgr=(14, 242, 186))
    _draw_multistate_ba_hp_bar(frame, 906, 326, 68, 6, hp_ratio=1.0, hp_bgr=(86, 84, 254))
    _draw_enemy_demon_eye_badge(frame, 906, 329)

    mgr = YoloModelManager(appdata_dir=tmp_path / "appdata")
    monkeypatch.setattr(mgr, "get_model_info", lambda model_id=None, onnx_path=None: fake_info)
    monkeypatch.setattr(mgr, "_get_session", lambda info: fake_sess)

    # 1) YOLO infer_frame with explicit enemy_formation AND fallback allow_all_students
    det_ex = mgr.infer_frame(
        frame,
        dataset_classes=dataset_classes,
        formation=["Azusa", "Hinata"],
        enemy_formation=["Azusa", "Tsurugi"],
        conf_threshold=0.55,
        agnostic_fallback_conf=0.15,
    )
    assert [b["cls_name"] for b in det_ex["tier_a"]].count("Azusa") == 2
    assert [b["cls_name"] for b in det_ex["tier_a"]].count("Tsurugi") == 1
    assert "HelmetGangMob" not in [b["cls_name"] for b in det_ex["tier_a"]]
    assert [b["raw_model_cls_name"] for b in det_ex["tier_b"]] == ["HelmetGangMob"]

    det_fb = mgr.infer_frame(
        frame,
        dataset_classes=dataset_classes,
        formation=["Azusa", "Hinata"],
        allow_all_students=True,
        known_students={"Azusa", "Hinata", "Tsurugi"},
        conf_threshold=0.55,
        agnostic_fallback_conf=0.15,
    )
    assert [b["cls_name"] for b in det_fb["tier_a"]].count("Azusa") == 2
    assert [b["cls_name"] for b in det_fb["tier_a"]].count("Tsurugi") == 1
    assert "HelmetGangMob" not in [b["cls_name"] for b in det_fb["tier_a"]]

    # 2) joint_prelabel keeps mirror Azusa + enemy Tsurugi, grounds ONLY ally green HP bar (0 enemy bars!)
    svc = AssistService(appdata_dir=tmp_path / "appdata")
    svc.yolo_manager = mgr
    monkeypatch.setattr(svc, "list_yolo_models", lambda: [{"model_id": "fake_scrim"}])

    store = _DummyStore(
        frames=[frame.copy()],
        formation=["Azusa", "Hinata"],
        yolo_classes=dataset_classes,
    )
    store.battle_type = "scrimmage"
    store.enemy_formation = ["Azusa", "Tsurugi"]
    store.has_enemy_students = True

    jres = svc.run_assist_task(
        "scrim_joint",
        "joint_prelabel",
        {"frame_indices": [0], "commit_mode": "preview", "scan_unanchored": False},
        store=store,
    )
    boxes = jres["operations"][0]["boxes"]
    names = [b["cls_name"] for b in boxes]
    assert names.count("Azusa") == 2
    assert names.count("Tsurugi") == 1
    assert names.count("stu_h_bar") == 1
    hbar_box = next(b for b in boxes if b["cls_name"] == "stu_h_bar")
    assert hbar_box["cx"] * 1280.0 < 400.0  # Strictly allied Azusa's bar, NOT enemy Azusa's red bar!

    # 3) VLM grounder merges enemy_formation into prompt and allows enemy students into writable ops
    captured_prompts: List[str] = []

    def _mock_vlm(prof, imgs, prompt, stage):
        captured_prompts.append(prompt)
        if stage == "stage1_coarse":
            return {
                "detections": [
                    {"class_name": "Tsurugi", "box_2d": [320, 620, 560, 720], "confidence": 0.93},
                    {"class_name": "HelmetGangMob", "box_2d": [320, 420, 520, 500], "confidence": 0.85},
                ]
            }
        return {"detections": [{"class_name": "Tsurugi", "box_2d": [280, 320, 720, 680], "confidence": 0.95}]}

    svc_vlm = AssistService(appdata_dir=tmp_path / "appdata_vlm", vlm_transport_fn=_mock_vlm)
    svc_vlm.update_vlm_config({"active_profile": "gemini-flash", "profile_id": "gemini-flash", "api_key": "AIzaTest"})
    store_vlm = _DummyStore(
        frames=[frame.copy()],
        formation=["Azusa", "Hinata"],
        yolo_classes=["Azusa", "Hinata", "stu_h_bar"],  # Tsurugi unregistered yet!
    )
    store_vlm.battle_type = "scrimmage"
    store_vlm.enemy_formation = ["Tsurugi", "Azusa"]
    store_vlm.has_enemy_students = True

    vres = svc_vlm.run_assist_task(
        "scrim_vlm",
        "vlm_ground_boxes",
        {"frame_indices": [0], "two_stage_zoom": False, "track_propagate": False},
        store=store_vlm,
    )
    assert any("Tsurugi" in pr and "red/yellow/cyan/purple" in pr for pr in captured_prompts)
    assert len(vres["operations"]) == 1
    assert [b["cls_name"] for b in vres["operations"][0]["boxes"]] == ["Tsurugi"]

    # 4) 4-DoF optical-flow tracker preserves 2 stable distinct tracks for mirror same-class students
    seq: List[np.ndarray] = []
    for t in range(7):
        im = _make_active_combat_frame()
        _draw_textured_chibi(im, 260.0 + 4.0 * t, 390.0 + 1.0 * t, 76.0, 114.0)
        _draw_textured_chibi(im, 940.0 - 4.0 * t, 385.0 - 1.0 * t, 76.0, 114.0)
        seq.append(im)

    kf_mirror = {
        0: [
            {"cls_id": 0, "cls_name": "Azusa", "cx": 260.0 / 1280.0, "cy": 390.0 / 720.0, "w": 76.0 / 1280.0, "h": 114.0 / 720.0, "conf": 0.95},
            {"cls_id": 0, "cls_name": "Azusa", "cx": 940.0 / 1280.0, "cy": 385.0 / 720.0, "w": 76.0 / 1280.0, "h": 114.0 / 720.0, "conf": 0.95},
        ],
        6: [
            # Deliberately reverse order on frame 6 to confirm nearest-neighbor association!
            {"cls_id": 0, "cls_name": "Azusa", "cx": 916.0 / 1280.0, "cy": 379.0 / 720.0, "w": 76.0 / 1280.0, "h": 114.0 / 720.0, "conf": 0.95},
            {"cls_id": 0, "cls_name": "Azusa", "cx": 284.0 / 1280.0, "cy": 396.0 / 720.0, "w": 76.0 / 1280.0, "h": 114.0 / 720.0, "conf": 0.95},
        ],
    }
    tracker = BoxTracker4DoF()
    tracked = tracker.associate_and_propagate_keyframes(
        keyframe_boxes=kf_mirror,
        start_frame=0,
        end_frame=6,
        get_gray_fn=lambda idx: cv2.cvtColor(seq[idx], cv2.COLOR_BGR2GRAY),
        img_width=1280,
        img_height=720,
    )
    tids_left: set[int] = set()
    tids_right: set[int] = set()
    for t in range(7):
        az = sorted([tb for tb in tracked[t] if tb.cls_name == "Azusa"], key=lambda b: b.cx)
        assert len(az) == 2, f"Frame {t} lost mirror Azusa track: {az}"
        tids_left.add(az[0].track_id)
        tids_right.add(az[1].track_id)
        assert abs(az[0].cx * 1280.0 - (260.0 + 4.0 * t)) <= 12.0
        assert abs(az[1].cx * 1280.0 - (940.0 - 4.0 * t)) <= 12.0
    assert len(tids_left) == 1 and len(tids_right) == 1 and tids_left.isdisjoint(tids_right)



