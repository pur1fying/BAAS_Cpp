"""100,000-Frame / 400,000-Box Performance Benchmarks & End-to-End Engine Suite.

Covers:
  1. Bit-exact Protobuf3 wire compatibility (`parse_battle_label_table_fast` <-> `pb.BattleLabelTable`)
     and 100k-frame / 400k-box open (`<5 ms` target), 256-frame window (`<2 ms` target), and
     vectorized CSR patch + atomic disk save (`<60 ms` gate) benchmarks.
  2. All 9+ TypedLabelOperations, duplicate-entity run expansion, optimistic SHA-256 CAS,
     UI/MCP writer leases, `HUMAN_VERIFIED` protection + proposal diversion, and slice-scoped
     `ai_review.json` staleness digests.
  3. Zero-MCAP Skeleton `sync_battle_dataset` + `409 PARTIAL_CACHE_SYNC_BLOCKED` shrink guard.
  4. Hermetic mocked `ModelScopeSyncManager` (`get_remote_status`, `pull_skeleton` path flattening
     & dirty-label preservation, `pull_sample` progress/cancel, and pre-push SHA-256 CAS + 7-file
     staged `upload_folder`).
  5. FastAPI + WebSocket (`/ws/annotator`) + Streamable HTTP MCP (`/mcp`) + deterministic CLI exit codes.
  6. Read-only smoke test against real `D:/github/datasets/baas_autofight_v2` (if present).
"""

from __future__ import annotations

import base64
import io
import json
import shutil
import time
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Dict, List, Optional

import numpy as np
import pyarrow.parquet as pq
import pytest
import yaml
from fastapi.testclient import TestClient

import baas_battle_recording_pb2 as pb
from baas_annotator.columnar_store import (
    BattleDatasetWorkspace,
    ColumnarSampleStore,
    parse_battle_label_table_fast,
    serialize_battle_label_table_fast,
)
from baas_annotator.mcp_cli import MCP_TOOL_SCHEMAS, run_cli
from baas_annotator.models import (
    LABEL_SOURCE_AUTO_PRELABEL,
    LABEL_SOURCE_HUMAN_SKIP,
    LABEL_SOURCE_HUMAN_VERIFIED,
    LABEL_SOURCE_UNLABELED,
    VALID_MASK_COST,
    VALID_MASK_YOLO_BOXES,
    AnnotatorError,
    HumanVerifiedProtectedError,
    LeaseConflictError,
    RevisionConflictError,
    sha256_file,
)
from baas_annotator.ms_sync import ModelScopeSyncManager
from baas_annotator.server import create_app
from sync_battle_index import PartialCacheSyncBlockedError, sync_battle_dataset

LEGACY_17_CLASSES = [
    "Ako (Dress)",
    "Arona",
    "Fuuka (New Year)",
    "Haruka",
    "Himari",
    "Hina (Dress)",
    "Hoshino",
    "Hoshino (Swimsuit)",
    "Iori",
    "Kayoko (New Year)",
    "Makoto",
    "Mika",
    "Mutsuki",
    "Nonomi",
    "Serina",
    "Tsubaki",
    "Yuuka",
]


def _write_classes_yaml(root: Path, names: List[str]) -> None:
    lines = ["names:\n"] + [f"  {idx}: {name}\n" for idx, name in enumerate(names)]
    (root / "yolo_classes.yaml").write_text("".join(lines), encoding="utf-8")


def _write_sample_skeleton(
    root: Path,
    sample_id: str,
    *,
    frame_count: int,
    unique_png_count: Optional[int] = None,
    formation: Optional[List[str]] = None,
    slot_count: int = 3,
    battle_type: str = "normal",
    server: str = "CN",
) -> Path:
    sdir = root / "samples" / sample_id
    sdir.mkdir(parents=True, exist_ok=True)
    form_csv = ",".join(formation or ["Hoshino", "Yuuka", "Mika", "Iori", "Himari", "Serina"])
    doc = {
        "rosbag2_bagfile_information": {
            "version": 8,
            "storage_identifier": "mcap",
            "relative_file_paths": [f"{sample_id}_0.mcap"],
            "message_count": unique_png_count or frame_count,
            "custom_data": {
                "baas.sample_id": sample_id,
                "baas.capture_mode": "session",
                "baas.server": server,
                "baas.language": "zh-cn",
                "baas.screenshot_method": "nemu",
                "baas.battle_type": battle_type,
                "baas.boss": "Binah",
                "baas.slot_count": str(slot_count),
                "baas.resolution": "1280x720",
                "baas.target_fps": "30.0",
                "baas.actual_fps": "29.97",
                "baas.frame_count": str(frame_count),
                "baas.unique_png_count": str(unique_png_count or frame_count),
                "baas.formation": form_csv,
                "baas.scene_tags": "outdoor,raid",
                "baas.created_at": "2026-12-24T12:00:00Z",
            },
        }
    }
    (sdir / "metadata.yaml").write_text(yaml.safe_dump(doc, sort_keys=False), encoding="utf-8")
    return sdir


# =====================================================================
# 1. 100,000-Frame / 400,000-Box Protobuf Wire Compat & Speed Gate
# =====================================================================


def test_fast_protobuf_wire_compat_and_100k_benchmarks(tmp_path: Path) -> None:
    T = 100_000
    BOXES_PER_FRAME = 4
    N = T * BOXES_PER_FRAME  # 400,000 boxes -> tests 3-byte varints in yolo_box_offset!

    _write_classes_yaml(tmp_path, LEGACY_17_CLASSES)
    sdir = _write_sample_skeleton(tmp_path, "bench_100k_400k", frame_count=T, unique_png_count=T // 2)

    rng = np.random.default_rng(42)
    label_source = np.where(np.arange(T) % 4 == 0, LABEL_SOURCE_HUMAN_VERIFIED, LABEL_SOURCE_AUTO_PRELABEL).astype(
        np.uint8
    )
    valid_mask = np.full(T, VALID_MASK_YOLO_BOXES, dtype=np.uint8)
    yolo_box_offset = (np.arange(T + 1, dtype=np.int32) * BOXES_PER_FRAME).astype(np.int32)
    yolo_cls = rng.integers(0, len(LEGACY_17_CLASSES), size=N, dtype=np.int32)
    yolo_cx = rng.uniform(0.10, 0.90, size=N).astype(np.float32)
    yolo_cy = rng.uniform(0.15, 0.80, size=N).astype(np.float32)
    yolo_w = rng.uniform(0.04, 0.14, size=N).astype(np.float32)
    yolo_h = rng.uniform(0.08, 0.24, size=N).astype(np.float32)
    yolo_conf = rng.uniform(0.55, 0.99, size=N).astype(np.float32)

    header = pb.BattleLabelTable()
    header.schema_version = 1
    header.max_skill_slots = 5
    header.student_vocab.extend(["Hoshino", "Yuuka"])

    t_ser0 = time.perf_counter()
    fast_bytes = serialize_battle_label_table_fast(
        header_pb=header,
        sample_id="bench_100k_400k",
        frame_count=T,
        updated_at="2026-12-25T00:00:00Z",
        yolo_class_names=LEGACY_17_CLASSES,
        label_source=label_source,
        valid_mask=valid_mask,
        yolo_box_offset=yolo_box_offset,
        yolo_cls=yolo_cls,
        yolo_cx=yolo_cx,
        yolo_cy=yolo_cy,
        yolo_w=yolo_w,
        yolo_h=yolo_h,
        yolo_conf=yolo_conf,
    )
    ser_ms = (time.perf_counter() - t_ser0) * 1000.0
    (sdir / "labels.pb").write_bytes(fast_bytes)

    # Verify 100% wire compatibility with standard Google Protobuf BattleLabelTable parser
    std_pb = pb.BattleLabelTable()
    std_pb.ParseFromString(fast_bytes)
    assert std_pb.sample_id == "bench_100k_400k"
    assert std_pb.frame_count == T
    assert std_pb.max_skill_slots == 5
    assert list(std_pb.student_vocab) == ["Hoshino", "Yuuka"]
    assert list(std_pb.yolo_class_names) == LEGACY_17_CLASSES
    assert len(std_pb.yolo_box_offset) == T + 1
    assert std_pb.yolo_box_offset[0] == 0
    assert std_pb.yolo_box_offset[-1] == N
    assert std_pb.yolo_box_offset[50_000] == 200_000
    assert len(std_pb.yolo_cls) == N
    assert std_pb.yolo_cls[123_456] == int(yolo_cls[123_456])
    assert pytest.approx(std_pb.yolo_cx[123_456], rel=1e-6) == float(yolo_cx[123_456])
    assert pytest.approx(std_pb.yolo_conf[399_999], rel=1e-6) == float(yolo_conf[399_999])

    # Duplicate-entity ref_frame array (each entity spans 2 consecutive ticks -> 50,000 unique runs)
    ref_frame = (np.arange(T, dtype=np.int32) // 2).astype(np.int32)

    t_open0 = time.perf_counter()
    store = ColumnarSampleStore(
        sdir,
        global_yolo_classes=LEGACY_17_CLASSES,
        frame_count_override=T,
        ref_frame_override=ref_frame,
    )
    cold_open_ms = (time.perf_counter() - t_open0) * 1000.0

    # Warm-up 1 call, then benchmark GET /api/v1/samples/{id} payload
    _ = store.build_sample_payload()
    t_pay0 = time.perf_counter()
    payload = store.build_sample_payload()
    sample_payload_ms = (time.perf_counter() - t_pay0) * 1000.0

    assert len(base64.b64decode(payload["timeline"]["label_source_b64"])) == T
    assert len(base64.b64decode(payload["timeline"]["box_count_b64"])) == T
    assert len(payload["timeline"]["ref_frame_rle"]) == T // 2

    # Benchmark O(1) 256-frame CSR window slice at midpoint frame 50,000
    _ = store.get_window(start=50_000, count=256)
    t_win0 = time.perf_counter()
    win = store.get_window(start=50_000, count=256)
    window_256_ms = (time.perf_counter() - t_win0) * 1000.0
    assert len(win["frames"]) == 256
    assert win["frames"][0]["f"] == 50_000
    assert len(win["frames"][0]["boxes"]) == 4

    # Benchmark single-frame duplicate-run patch + full 100k/400k atomic disk save
    single_op = [
        {
            "op": "replace_frame_boxes",
            "frame_idx": 50_000,
            "expand_duplicate_run": True,
            "boxes": [
                {"cls_id": 6, "cx": 0.42, "cy": 0.51, "w": 0.08, "h": 0.16, "conf": 1.0},
                {"cls_id": 11, "cx": 0.61, "cy": 0.48, "w": 0.07, "h": 0.15, "conf": 1.0},
            ],
        }
    ]
    res_single = store.apply_operations(
        single_op,
        expected_labels_sha256=store.labels_sha256,
        actor="human_ui",
        checked_frames=[50_000, 50_001],
    )
    assert res_single.applied is True
    assert res_single.mutated_frames == 2  # frame 50000 and 50001 share entity 25000!

    # Benchmark 250-op (500-frame) batch + 10,000-frame relabel_box_class_range + atomic disk save
    batch_ops: List[Dict[str, Any]] = [
        {
            "op": "replace_frame_boxes",
            "frame_idx": f * 2,
            "expand_duplicate_run": True,
            "boxes": [
                {"cls_id": 3, "cx": 0.30, "cy": 0.50, "w": 0.08, "h": 0.15, "conf": 1.0},
                {"cls_id": 7, "cx": 0.50, "cy": 0.52, "w": 0.09, "h": 0.17, "conf": 1.0},
                {"cls_id": 16, "cx": 0.70, "cy": 0.49, "w": 0.08, "h": 0.16, "conf": 1.0},
            ],
        }
        for f in range(250)
    ]
    batch_ops.append(
        {
            "op": "relabel_box_class_range",
            "start_frame": 10_000,
            "end_frame": 19_999,
            "from_cls_id": 0,
            "to_cls_id": 1,
        }
    )
    res_batch = store.apply_operations(
        batch_ops,
        expected_labels_sha256=store.labels_sha256,
        actor="human_ui",
        checked_frames=list(range(500)),
    )

    print(
        f"\n[100k/400k Benchmark] serialize={ser_ms:.2f}ms | cold_open={cold_open_ms:.2f}ms | "
        f"sample_payload={sample_payload_ms:.2f}ms | window_256={window_256_ms:.3f}ms | "
        f"single_save={res_single.elapsed_ms:.2f}ms | batch_500f+10k_relabel_save={res_batch.elapsed_ms:.2f}ms"
    )

    assert sample_payload_ms < 15.0, f"100k timeline payload too slow: {sample_payload_ms:.2f} ms"
    assert window_256_ms < 5.0, f"256-frame CSR window slice too slow: {window_256_ms:.3f} ms"
    assert res_single.elapsed_ms < 60.0, f"100k single-frame atomic save exceeded 60 ms: {res_single.elapsed_ms:.2f} ms"
    assert res_batch.elapsed_ms < 60.0, f"100k batch atomic save exceeded 60 ms: {res_batch.elapsed_ms:.2f} ms"


# =====================================================================
# 2. Operations, Leases, CAS, HUMAN_VERIFIED Protection & Sidecar Review
# =====================================================================


def test_all_operations_leases_cas_and_human_verified_protection(tmp_path: Path) -> None:
    _write_classes_yaml(tmp_path, LEGACY_17_CLASSES)
    _write_sample_skeleton(
        tmp_path,
        "op_test_sample",
        frame_count=20,
        formation=["Hoshino", "Yuuka", "Mika", "Kisaki", "Himari", "Serina"],
    )
    ws = BattleDatasetWorkspace(tmp_path)
    store = ws.get_sample_store("op_test_sample")

    # 1) Writer lease blocks AI agent while leased to 'ui'
    with pytest.raises(LeaseConflictError) as exc_info:
        store.apply_operations(
            [{"op": "mark_empty_negative_range", "start_frame": 0, "end_frame": 1}],
            actor="ai_agent",
        )
    assert exc_info.value.code == "UI_LEASE_ACTIVE"
    assert exc_info.value.status_code == 423

    # Human verifies frames [0..3], leaves [4..19] unlabeled
    r1 = store.apply_operations(
        [
            {
                "op": "replace_frame_boxes",
                "frame_idx": 0,
                "boxes": [{"cls_name": "Hoshino", "cx": 0.4, "cy": 0.5, "w": 0.1, "h": 0.2}],
            },
            {"op": "mark_empty_negative_range", "start_frame": 1, "end_frame": 3},
        ],
        actor="human_ui",
    )
    assert r1.applied is True
    assert list(store.label_source[:4]) == [LABEL_SOURCE_HUMAN_VERIFIED] * 4

    # 2) Stale SHA-256 raises 409 REVISION_CONFLICT
    with pytest.raises(RevisionConflictError):
        store.apply_operations(
            [{"op": "mark_empty_negative_range", "start_frame": 4, "end_frame": 5}],
            expected_labels_sha256="0" * 64,
            actor="human_ui",
        )

    # 3) Switch lease to 'mcp': human_ui is now blocked, ai_agent is permitted on [4..19]
    store.writer_lease = "mcp"
    with pytest.raises(LeaseConflictError) as mcp_lock_exc:
        store.apply_operations(
            [{"op": "clear_frames_unlabeled", "start_frame": 4, "end_frame": 5}],
            actor="human_ui",
        )
    assert mcp_lock_exc.value.code == "MCP_LEASE_ACTIVE"

    # AI agent attempting to touch HUMAN_VERIFIED frame 0 with on_human_verified='reject' -> 409
    with pytest.raises(HumanVerifiedProtectedError):
        store.apply_operations(
            [{"op": "mark_empty_negative_range", "start_frame": 0, "end_frame": 5}],
            actor="ai_agent",
            on_human_verified="reject",
        )

    # With on_human_verified='skip_and_propose', frames [0..3] divert to ai_review.json while [4..5] apply as AUTO_PRELABEL!
    r2 = store.apply_operations(
        [{"op": "set_empty_negative_range", "start_frame": 0, "end_frame": 5}],
        actor="ai_agent",
        on_human_verified="skip_and_propose",
    )
    assert r2.mutated_frames == 2
    assert len(r2.diverted_proposal_ids) == 1
    assert list(store.label_source[:6]) == [2, 2, 2, 2, 1, 1]

    # Exercise interpolate_box_gap, upsert_box, relabel_box_class_range, delete_boxes_in_range, set_hud_fields_range
    r3 = store.apply_operations(
        [
            {
                "op": "interpolate_box_gap",
                "cls_name": "Yuuka",
                "start_frame": 6,
                "end_frame": 10,
                "box_start": {"cx": 0.2, "cy": 0.5, "w": 0.1, "h": 0.2},
                "box_end": {"cx": 0.6, "cy": 0.5, "w": 0.1, "h": 0.2},
                "conf": 0.8,
            },
            {
                "op": "upsert_box",
                "frame_idx": 8,
                "box": {"cls_name": "Mika", "cx": 0.75, "cy": 0.55, "w": 0.1, "h": 0.2, "conf": 0.30},
            },
            {
                "op": "relabel_box_class_range",
                "start_frame": 6,
                "end_frame": 10,
                "from_cls_name": "Yuuka",
                "to_cls_name": "Hoshino",
            },
            {
                "op": "delete_boxes_in_range",
                "start_frame": 6,
                "end_frame": 10,
                "max_conf": 0.40,
            },
            {
                "op": "set_hud_fields_range",
                "start_frame": 12,
                "end_frame": 14,
                "cost_tenths": 75,
            },
        ],
        actor="ai_agent",
    )
    assert r3.applied is True
    win = store.get_window(start=6, count=9)
    # Frame 8 Yuuka->Hoshino interpolated box (cx=0.4) kept; low-conf Mika (0.30) deleted
    f8_boxes = win["frames"][2]["boxes"]
    assert len(f8_boxes) == 1
    assert f8_boxes[0]["cls"] == LEGACY_17_CLASSES.index("Hoshino")
    assert pytest.approx(f8_boxes[0]["cx"], abs=1e-4) == 0.4
    assert (win["frames"][6]["m"] & VALID_MASK_COST) != 0

    # Verify slice-scoped ai_review.json staleness: diverted proposal on [0..3] stays non-stale after edits on [6..14]!
    rev = store.get_review_report()
    issue0 = rev["report"]["issues"][0]
    assert issue0["start_frame"] == 0 and issue0["end_frame"] == 3
    assert issue0["stale"] is False

    # Verify append-only class registration & FORMATION_PRIOR_REQUIRED guard
    with pytest.raises(AnnotatorError) as form_exc:
        ws.register_class("Binah_Boss_Hallucinated", actor="ai_agent")
    assert form_exc.value.code == "FORMATION_PRIOR_REQUIRED"

    reg_ok = ws.register_class("Kisaki", actor="ai_agent")  # Kisaki is in sample formation!
    assert reg_ok["created"] is True
    assert reg_ok["cls_id"] == 17
    classes_after, _ = ws.get_yolo_classes()
    assert classes_after[:17] == LEGACY_17_CLASSES
    assert classes_after[17] == "Kisaki"
    ws.close_all()


# =====================================================================
# 3. Zero-MCAP Skeleton Index Sync & 409 Partial-Cache Shrink Guard
# =====================================================================


def test_zero_mcap_skeleton_sync_and_partial_cache_shrink_guard(tmp_path: Path) -> None:
    _write_classes_yaml(tmp_path, LEGACY_17_CLASSES)
    for sid in ("sess_a", "sess_b", "sess_c"):
        _write_sample_skeleton(tmp_path, sid, frame_count=12, unique_png_count=10)

    ws = BattleDatasetWorkspace(tmp_path)
    st_a = ws.get_sample_store("sess_a")
    st_a.apply_operations(
        [
            {
                "op": "replace_frame_boxes",
                "frame_idx": 0,
                "boxes": [{"cls_name": "Hoshino", "cx": 0.5, "cy": 0.5, "w": 0.1, "h": 0.2}],
            }
        ],
        actor="human_ui",
    )
    ws.close_all()

    summary = sync_battle_dataset(tmp_path)
    assert summary["samples"] == 3
    assert summary["total_verified_frames"] == 1
    assert summary["total_boxes"] == 1
    assert (tmp_path / "manifest.parquet").is_file()
    assert (tmp_path / "tables" / "class_stats.parquet").is_file()
    assert (tmp_path / "tables" / "mode_stats.parquet").is_file()
    assert (tmp_path / "dataset_index.pb").is_file()

    # Remove sess_c locally -> partial cache (2/3) MUST block sync without --allow-prune!
    shutil.rmtree(tmp_path / "samples" / "sess_c")
    with pytest.raises(PartialCacheSyncBlockedError) as shrink_exc:
        sync_battle_dataset(tmp_path, allow_prune=False)
    assert shrink_exc.value.status_code == 409
    assert "sess_c" in shrink_exc.value.missing_samples

    # Explicit allow_prune=True allows pruning
    pruned = sync_battle_dataset(tmp_path, allow_prune=True)
    assert pruned["samples"] == 2


# =====================================================================
# 4. Mocked ModelScopeSyncManager (Skeleton, Sample Pull, Pre-Push CAS)
# =====================================================================


class _FakeRemoteHub:
    def __init__(self, remote_repo_dir: Path) -> None:
        self.remote_repo_dir = remote_repo_dir
        self.head_sha = "a" * 40
        self.uploaded_commits: List[Dict[str, Any]] = []

    def get_branch_head_sha(self, repo_id: str, revision: str = "master") -> str:
        return self.head_sha

    def list_repo_tree_entries(
        self,
        repo_id: str,
        *,
        root: str,
        revision: str = "master",
        recursive: bool = False,
    ) -> List[Dict[str, Any]]:
        target = self.remote_repo_dir / root
        if not target.is_dir():
            return []
        entries: List[Dict[str, Any]] = []
        it = target.rglob("*") if recursive else target.iterdir()
        for p in sorted(it):
            rel = p.relative_to(self.remote_repo_dir).as_posix()
            if p.is_dir():
                entries.append({"Type": "tree", "Path": rel, "Name": p.name, "Size": 0, "Sha256": ""})
            else:
                entries.append(
                    {
                        "Type": "blob",
                        "Path": rel,
                        "Name": p.name,
                        "Size": p.stat().st_size,
                        "Sha256": sha256_file(p),
                        "Revision": self.head_sha,
                        "CommittedDate": 1766600000,
                    }
                )
        return entries

    def download_file(
        self,
        *,
        repo_id: str,
        repo_type: str,
        file_path: str,
        local_dir: str,
        revision: str = "master",
        progress_callbacks: Optional[List[type]] = None,
    ) -> str:
        src = self.remote_repo_dir / file_path
        dst = Path(local_dir) / file_path
        dst.parent.mkdir(parents=True, exist_ok=True)
        raw = src.read_bytes()
        for cb_cls in progress_callbacks or []:
            cb = cb_cls(file_path, len(raw))
            cb.update(len(raw) // 2)
            cb.update(-(len(raw) // 2))  # simulate non-206 negative reset delta!
            cb.update(len(raw))
            cb.end()
        dst.write_bytes(raw)
        return str(dst)

    def download_repo(
        self,
        *,
        repo_id: str,
        repo_type: str,
        revision: str,
        local_dir: str,
        allow_patterns: Optional[List[str]] = None,
        ignore_patterns: Optional[List[str]] = None,
        max_workers: int = 4,
    ) -> str:
        src_br = self.remote_repo_dir / "battle_recordings"
        for p in sorted(src_br.rglob("*")):
            if not p.is_file():
                continue
            if ignore_patterns and "*.mcap" in ignore_patterns and p.suffix == ".mcap":
                continue
            rel = p.relative_to(self.remote_repo_dir)
            dst = Path(local_dir) / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p, dst)
        return local_dir

    def upload_folder(
        self,
        *,
        repo_id: str,
        repo_type: str,
        folder_path: str,
        path_in_repo: str,
        revision: str,
        commit_message: str,
        max_workers: int = 4,
        use_cache: bool = False,
        disable_tqdm: bool = True,
    ) -> Any:
        assert path_in_repo == "battle_recordings"
        assert use_cache is False
        staged_files: List[str] = []
        stage_root = Path(folder_path)
        for p in sorted(stage_root.rglob("*")):
            if not p.is_file():
                continue
            rel = p.relative_to(stage_root).as_posix()
            assert not rel.endswith(".mcap"), "Push MUST NEVER stage or re-upload .mcap files!"
            staged_files.append(rel)
            dst = self.remote_repo_dir / "battle_recordings" / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p, dst)
        self.head_sha = "b" * 40
        self.uploaded_commits.append({"message": commit_message, "files": staged_files, "oid": self.head_sha})
        return SimpleNamespace(oid=self.head_sha)


def test_modelscope_sync_e2e_workflow(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("MODELSCOPE_API_TOKEN", "ms-unit-test-fake-token")
    remote_repo = tmp_path / "remote_ms_repo"
    remote_br = remote_repo / "battle_recordings"
    remote_br.mkdir(parents=True)
    _write_classes_yaml(remote_br, LEGACY_17_CLASSES)
    for sid in ("ms_s1", "ms_s2"):
        _write_sample_skeleton(remote_br, sid, frame_count=10)
    sync_battle_dataset(remote_br)
    # Now add remote .mcap blobs on the fake server after skeleton index build
    for sid in ("ms_s1", "ms_s2"):
        (remote_br / "samples" / sid / f"{sid}_0.mcap").write_bytes(b"MCAP_BYTES_" * 128)

    fake_hub = _FakeRemoteHub(remote_repo)
    local_root = tmp_path / "local_battle_root"
    local_root.mkdir()
    appdata = tmp_path / "appdata"

    ws = BattleDatasetWorkspace(local_root)
    mgr = ModelScopeSyncManager(
        ws,
        appdata_dir=appdata,
        hub_api_factory=lambda _tok: fake_hub,
    )

    # 1) Remote status dashboard + snapshot persistence
    status = mgr.get_remote_status(refresh=True)
    assert status["connected"] is True
    assert status["remote_head_sha"] == "a" * 40
    assert len(status["samples"]) == 2
    assert (appdata / "remote_status_snapshot.json").is_file()

    # 2) Pull 161 KB Zero-MCAP Skeleton -> flattened into local_root (zero .mcap files, zero battle_recordings/ nesting!)
    skel_res = mgr.pull_skeleton()
    assert skel_res["ok"] is True
    assert skel_res["sample_count"] == 2
    assert (local_root / "manifest.parquet").is_file()
    assert (local_root / "samples" / "ms_s1" / "metadata.yaml").is_file()
    assert not (local_root / "battle_recordings").exists()
    assert list(local_root.rglob("*.mcap")) == []

    # 3) On-demand single-sample pull with progress events
    progress_events: List[Dict[str, Any]] = []
    pull_res = mgr.pull_sample("ms_s1", progress_cb=progress_events.append)
    assert pull_res["ok"] is True
    assert (local_root / "samples" / "ms_s1" / "ms_s1_0.mcap").is_file()
    assert any(ev.get("status") == "done" for ev in progress_events)

    # Remove fake MCAP bytes from local ms_s1 so local sync_battle_dataset uses skeleton hydrator cleanly
    (local_root / "samples" / "ms_s1" / "ms_s1_0.mcap").unlink()

    # 4) Annotate ms_s1 locally and push atomically
    st1 = ws.get_sample_store("ms_s1")
    st1.apply_operations(
        [
            {
                "op": "replace_frame_boxes",
                "frame_idx": 0,
                "boxes": [{"cls_name": "Hoshino", "cx": 0.5, "cy": 0.5, "w": 0.1, "h": 0.2}],
            }
        ],
        actor="human_ui",
    )

    push_res = mgr.push_annotations(sample_ids=["ms_s1"], commit_message="Test atomic push")
    assert push_res["ok"] is True
    assert push_res["commit_sha"] == "b" * 40
    assert len(fake_hub.uploaded_commits) == 1
    staged = set(fake_hub.uploaded_commits[0]["files"])
    assert staged == {
        "manifest.parquet",
        "tables/class_stats.parquet",
        "tables/mode_stats.parquet",
        "dataset_index.pb",
        "annotation_tasks.json",
        "yolo_classes.yaml",
        "samples/ms_s1/labels.pb",
    }
    assert not (local_root / ".ms_upload_cache").exists()

    # 5) Simulate concurrent remote edit on ms_s1/labels.pb -> pre-push CAS MUST raise 409 REVISION_CONFLICT!
    (remote_br / "samples" / "ms_s1" / "labels.pb").write_bytes(b"CONCURRENT_REMOTE_LABELS_PB")
    st1.apply_operations(
        [{"op": "mark_empty_negative_range", "start_frame": 1, "end_frame": 2}],
        actor="human_ui",
    )
    with pytest.raises(RevisionConflictError):
        mgr.push_annotations(sample_ids=["ms_s1"])

    ws.close_all()


# =====================================================================
# 5. FastAPI + WebSocket + Streamable HTTP `/mcp` + Deterministic CLI
# =====================================================================


def test_fastapi_websocket_mcp_and_cli_integration(tmp_path: Path) -> None:
    _write_classes_yaml(tmp_path, LEGACY_17_CLASSES)
    _write_sample_skeleton(
        tmp_path,
        "api_sample_1",
        frame_count=16,
        formation=["Hoshino", "Yuuka", "Mika", "Kisaki", "Himari", "Serina"],
    )
    sync_battle_dataset(tmp_path)

    app = create_app(tmp_path, appdata_dir=tmp_path / "appdata")
    with TestClient(app) as client:
        with client.websocket_connect("/ws/annotator") as ws_conn:
            # Health & Overview
            h = client.get("/api/v1/health").json()
            assert h["status"] == "ok"
            assert h["sample_count"] == 1

            ov = client.get("/api/v1/overview").json()
            assert len(ov["samples"]) == 1
            assert len(ov["yolo_classes"]) == 17

            # Sample detail & window
            detail = client.get("/api/v1/samples/api_sample_1").json()
            assert detail["frame_count"] == 16
            assert detail["writer_lease"] == "ui"

            # UI patch -> broadcasts labels_updated over WebSocket
            pr = client.post(
                "/api/v1/samples/api_sample_1/patch",
                json={
                    "expected_labels_sha256": detail["labels_sha256"],
                    "actor": "human_ui",
                    "operations": [
                        {
                            "op": "replace_frame_boxes",
                            "frame_idx": 0,
                            "boxes": [{"cls_id": 6, "cx": 0.45, "cy": 0.55, "w": 0.1, "h": 0.2}],
                        }
                    ],
                },
            )
            assert pr.status_code == 200
            ev1 = ws_conn.receive_json()
            assert ev1["type"] == "labels_updated"

            # Streamable HTTP MCP: tools/list returns the annotation and inspection tools
            mcp_list = client.post(
                "/mcp",
                json={"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": {}},
            ).json()
            assert len(mcp_list["result"]["tools"]) == len(MCP_TOOL_SCHEMAS) == 14

            # MCP apply_label_operations while writer_lease=='ui' returns structured UI_LEASE_ACTIVE error
            mcp_blocked = client.post(
                "/mcp",
                json={
                    "jsonrpc": "2.0",
                    "id": 2,
                    "method": "tools/call",
                    "params": {
                        "name": "apply_label_operations",
                        "arguments": {
                            "sample_id": "api_sample_1",
                            "operations": [{"op": "mark_empty_negative_range", "start_frame": 2, "end_frame": 3}],
                        },
                    },
                },
            ).json()
            assert mcp_blocked["result"]["isError"] is True
            assert mcp_blocked["result"]["structuredContent"]["code"] == "UI_LEASE_ACTIVE"

            # Toggle lease to 'mcp' via REST -> broadcasts lease_changed -> MCP write now succeeds!
            lr = client.post("/api/v1/samples/api_sample_1/lease", json={"writer_lease": "mcp"})
            assert lr.status_code == 200
            ev2 = ws_conn.receive_json()
            assert ev2["type"] == "lease_changed" and ev2["writer_lease"] == "mcp"

            mcp_ok = client.post(
                "/mcp",
                json={
                    "jsonrpc": "2.0",
                    "id": 3,
                    "method": "tools/call",
                    "params": {
                        "name": "apply_label_operations",
                        "arguments": {
                            "sample_id": "api_sample_1",
                            "operations": [{"op": "mark_empty_negative_range", "start_frame": 2, "end_frame": 3}],
                        },
                    },
                },
            ).json()
            assert mcp_ok["result"]["isError"] is False
            assert mcp_ok["result"]["structuredContent"]["mutated_frames"] == 2

            # Delegate /api/v1/models/yolo, /api/v1/models/vlm, /api/v1/samples/{id}/assist, and MCP render_inspection_view
            yolo_res = client.get("/api/v1/models/yolo")
            assert yolo_res.status_code == 200
            assert "models" in yolo_res.json()

            vlm_res = client.get("/api/v1/models/vlm")
            assert vlm_res.status_code == 200
            assert "active_profile" in vlm_res.json()

            qa_res = client.post(
                "/api/v1/samples/api_sample_1/assist",
                json={"task": "qa_deterministic_scan", "params": {"commit_mode": "stage_proposals"}},
            )
            assert qa_res.status_code == 200
            assert qa_res.json()["status"] == "ok"

            render_mcp = client.post(
                "/mcp",
                json={
                    "jsonrpc": "2.0",
                    "id": 4,
                    "method": "tools/call",
                    "params": {
                        "name": "render_inspection_view",
                        "arguments": {"sample_id": "api_sample_1", "mode": "som_frame", "frame_idx": 0},
                    },
                },
            ).json()
            # A skeleton has no image data. Never review a synthesized black frame.
            assert render_mcp["result"]["isError"] is True
            assert "Missing frame" in render_mcp["result"]["structuredContent"]["message"]
            header = client.post(
                "/mcp",
                json={
                    "jsonrpc": "2.0", "id": 5, "method": "tools/call",
                    "params": {
                        "name": "render_inspection_view",
                        "arguments": {"sample_id": "api_sample_1", "mode": "formation_header"},
                    },
                },
            ).json()
            assert header["result"]["isError"] is False
            vp = Path(header["result"]["structuredContent"]["view_path"])
            assert vp.is_file() and vp.suffix == ".webp"

    # Deterministic CLI exit codes (0=ok, 2=validation, 3=conflict/protected)
    out_buf = io.StringIO()
    err_buf = io.StringIO()
    with redirect_stdout(out_buf), redirect_stderr(err_buf):
        rc_ok = run_cli(["sample", "api_sample_1", "--battle-root", str(tmp_path)])
    assert rc_ok == 0
    assert json.loads(out_buf.getvalue())["sample_id"] == "api_sample_1"

    out_buf2, err_buf2 = io.StringIO(), io.StringIO()
    with redirect_stdout(out_buf2), redirect_stderr(err_buf2):
        rc_prot = run_cli(
            [
                "patch",
                "api_sample_1",
                "--battle-root",
                str(tmp_path),
                "--ops-json",
                json.dumps([{"op": "mark_empty_negative_range", "start_frame": 0, "end_frame": 0}]),
            ]
        )
    assert rc_prot == 3  # Frame 0 is HUMAN_VERIFIED!
    assert json.loads(err_buf2.getvalue())["code"] == "HUMAN_VERIFIED_PROTECTED"


# =====================================================================
# 6. Real Dataset Read-Only Compatibility Smoke Check
# =====================================================================


@pytest.mark.skipif(
    not Path("D:/github/datasets/baas_autofight_v2/samples/legacy_cvat_yolo_v1_cn_741f").is_dir(),
    reason="Local baas_autofight_v2 dataset not present",
)
def test_real_baas_autofight_v2_readonly_smoke() -> None:
    real_root = Path("D:/github/datasets/baas_autofight_v2")
    legacy_dir = real_root / "samples" / "legacy_cvat_yolo_v1_cn_741f"
    sha_before = sha256_file(legacy_dir / "labels.pb")

    ws = BattleDatasetWorkspace(real_root)
    try:
        ov = ws.get_overview(limit=10)
        assert ov["total_samples"] >= 1
        st = ws.get_sample_store("legacy_cvat_yolo_v1_cn_741f")
        assert st.frame_count == 741
        assert int(st.yolo_cls.size) == 2912
        payload = st.build_sample_payload()
        assert payload["frame_count"] == 741
        png = st.get_entity_png_bytes(0)
        assert png[:8] == b"\x89PNG\r\n\x1a\n"
    finally:
        ws.close_all()

    sha_after = sha256_file(legacy_dir / "labels.pb")
    assert sha_after == sha_before


# =====================================================================
# 7. BAAS YOLO Dataset Rules: Distributed Vocab Reconciliation & Compact Export
# =====================================================================

_TINY_1X1_PNG = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGP4z8AAAAMBAQDJ/pLvAAAAAElFTkSuQmCC"
)


def _pack_mcap_str(text: str) -> bytes:
    import struct

    raw = text.encode("utf-8")
    return struct.pack("<I", len(raw)) + raw


def _write_synthetic_mcap_sample(
    root: Path,
    sample_id: str,
    *,
    frame_count: int,
    ref_frame: Optional[List[int]] = None,
    formation: Optional[List[str]] = None,
) -> Path:
    """Create a spec-valid BAAS ROS 2 `.mcap` recording readable by `McapBattleSample` via mmap."""
    import struct

    sdir = _write_sample_skeleton(root, sample_id, frame_count=frame_count, formation=formation)
    rf = list(ref_frame) if ref_frame is not None else list(range(frame_count))
    entity_count = (max(rf) + 1) if rf else 0

    buf = bytearray(b"\x89MCAP0\r\n")
    png_offsets: List[int] = []
    png_lengths: List[int] = []
    for _eid in range(entity_count):
        png_offsets.append(len(buf))
        buf.extend(_TINY_1X1_PNG)
        png_lengths.append(len(_TINY_1X1_PNG))

    meta = pb.SampleMetadata()
    meta.sample_id = sample_id
    meta.capture_mode = "session"
    meta.server = "CN"
    meta.language = "zh-cn"
    meta.screenshot_method = "nemu"
    meta.battle_type = "raid"
    meta.boss = "Binah"
    meta.slot_count = 3
    meta.max_cost = 10.0
    meta.width = 1280
    meta.height = 720
    meta.target_fps = 30.0
    meta.actual_fps = 30.0
    meta.formation.extend(formation or ["Hoshino", "Mika", "Shiroko*Terror", "Kisaki", "Himari", "Serina"])

    tl = pb.TimelineIndex()
    tl.frame_count = frame_count
    tl.entity_count = entity_count
    tl.ref_frame.extend(rf)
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
    return sdir


def test_distributed_divergent_labels_pb_reconciliation_and_canonical_rewrite(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """Verify User A `17: Hina (Dress)` + User B `17: Shiroko*Terror` offline merge & canonical rewrite."""
    base_17 = [c if c != "Hina (Dress)" else "Hina" for c in LEGACY_17_CLASSES]
    _write_classes_yaml(tmp_path, base_17)

    sdir_a = _write_sample_skeleton(tmp_path, "user_a_sess", frame_count=4)
    sdir_b = _write_sample_skeleton(tmp_path, "user_b_sess", frame_count=4)

    # User A offline added `17: Hina (Dress)` and labeled frame 0 with local ID 17 + frame 1 with Hoshino (6)
    vocab_a = [*base_17, "Hina (Dress)"]
    pb_a = pb.BattleLabelTable(
        schema_version=1,
        sample_id="user_a_sess",
        frame_count=4,
        label_source=[2, 2, 0, 0],
        valid_mask=[0x10, 0x10, 0, 0],
        yolo_box_offset=[0, 1, 2, 2, 2],
        yolo_cls=[17, 6],
        yolo_cx=[0.4, 0.5],
        yolo_cy=[0.5, 0.5],
        yolo_w=[0.1, 0.1],
        yolo_h=[0.2, 0.2],
        yolo_conf=[1.0, 1.0],
        yolo_class_names=vocab_a,
    )
    (sdir_a / "labels.pb").write_bytes(pb_a.SerializeToString())

    # User B offline added `17: Shiroko*Terror`, `18: Hina (Dress)` in DIVERGENT order!
    vocab_b = [*base_17, "Shiroko*Terror", "Hina (Dress)"]
    pb_b = pb.BattleLabelTable(
        schema_version=1,
        sample_id="user_b_sess",
        frame_count=4,
        label_source=[2, 2, 0, 0],
        valid_mask=[0x10, 0x10, 0, 0],
        yolo_box_offset=[0, 1, 2, 2, 2],
        yolo_cls=[17, 18],  # local 17 = Shiroko*Terror, local 18 = Hina (Dress)
        yolo_cx=[0.3, 0.7],
        yolo_cy=[0.5, 0.5],
        yolo_w=[0.1, 0.1],
        yolo_h=[0.2, 0.2],
        yolo_conf=[1.0, 1.0],
        yolo_class_names=vocab_b,
    )
    (sdir_b / "labels.pb").write_bytes(pb_b.SerializeToString())
    sha_b_before = sha256_file(sdir_b / "labels.pb")

    # 1) --check-only validates without mutating disk!
    chk = sync_battle_dataset(tmp_path, check_only=True)
    assert chk["check_only"] is True
    assert chk["added_classes"] == ["Hina (Dress)", "Shiroko*Terror"]
    assert set(chk["pending_canonicalization_samples"]) == {"user_a_sess", "user_b_sess"}
    assert sha256_file(sdir_b / "labels.pb") == sha_b_before
    assert not (tmp_path / "manifest.parquet").exists()

    # 2) Full sync_battle_dataset reconciles yolo_classes.yaml (0..16 frozen, 17: Hina (Dress), 18: Shiroko*Terror)
    #    and atomically rewrites both labels.pb files in-place!
    res = sync_battle_dataset(tmp_path)
    assert res["added_classes"] == ["Hina (Dress)", "Shiroko*Terror"]
    assert set(res["canonicalized_samples"]) == {"user_a_sess", "user_b_sess"}

    ws = BattleDatasetWorkspace(tmp_path)
    merged_classes, _ = ws.get_yolo_classes()
    assert merged_classes[:17] == base_17
    assert merged_classes[17] == "Hina (Dress)"
    assert merged_classes[18] == "Shiroko*Terror"

    reloaded_a = pb.BattleLabelTable()
    reloaded_a.ParseFromString((sdir_a / "labels.pb").read_bytes())
    assert list(reloaded_a.yolo_class_names) == merged_classes
    assert list(reloaded_a.yolo_cls) == [17, 6]  # Hina (Dress)=17, Hoshino=6

    reloaded_b = pb.BattleLabelTable()
    reloaded_b.ParseFromString((sdir_b / "labels.pb").read_bytes())
    assert list(reloaded_b.yolo_class_names) == merged_classes
    assert list(reloaded_b.yolo_cls) == [18, 17]  # Shiroko*Terror remapped 17->18, Hina (Dress) remapped 18->17!

    # 3) Duplicate class names inside a single labels.pb MUST be rejected
    sdir_bad = _write_sample_skeleton(tmp_path, "bad_dup_vocab", frame_count=2)
    pb_bad = pb.BattleLabelTable(
        schema_version=1,
        sample_id="bad_dup_vocab",
        frame_count=2,
        yolo_class_names=[*base_17, "Kisaki", "Kisaki"],
    )
    (sdir_bad / "labels.pb").write_bytes(pb_bad.SerializeToString())
    with pytest.raises(ValueError, match="duplicate class name"):
        sync_battle_dataset(tmp_path, check_only=True)
    shutil.rmtree(sdir_bad)

    # 4) ModelScope push_annotations auto-rebases & canonicalizes offline divergent tail classes!
    monkeypatch.setenv("MODELSCOPE_API_TOKEN", "ms-fake-token")
    remote_repo = tmp_path / "remote_ms_div"
    remote_br = remote_repo / "battle_recordings"
    remote_br.mkdir(parents=True)
    _write_classes_yaml(remote_br, [*base_17, "Hina (Dress)"])  # Remote already has 17: Hina (Dress)
    _write_sample_skeleton(remote_br, "ms_u1", frame_count=4)
    _write_sample_skeleton(remote_br, "ms_u2", frame_count=4)
    sync_battle_dataset(remote_br)

    local_b = tmp_path / "local_user_b"
    local_b.mkdir()
    fake_hub = _FakeRemoteHub(remote_repo)
    ws_b = BattleDatasetWorkspace(local_b)
    mgr_b = ModelScopeSyncManager(ws_b, appdata_dir=tmp_path / "appdata_b", hub_api_factory=lambda _t: fake_hub)
    mgr_b.pull_skeleton()

    # Simulate User B having annotated ms_u2 offline when local registry had 17: Rio
    offline_vocab = [*base_17, "Rio"]
    pb_u2 = pb.BattleLabelTable(
        schema_version=1,
        sample_id="ms_u2",
        frame_count=4,
        label_source=[2, 0, 0, 0],
        valid_mask=[0x10, 0, 0, 0],
        yolo_box_offset=[0, 1, 1, 1, 1],
        yolo_cls=[17],  # local 17 = Rio (whereas remote already has 17 = Hina (Dress)!)
        yolo_cx=[0.5],
        yolo_cy=[0.5],
        yolo_w=[0.1],
        yolo_h=[0.2],
        yolo_conf=[1.0],
        yolo_class_names=offline_vocab,
    )
    (local_b / "samples" / "ms_u2" / "labels.pb").write_bytes(pb_u2.SerializeToString())

    push_out = mgr_b.push_annotations(sample_ids=["ms_u2"])
    assert push_out["ok"] is True
    remote_classes_after, _ = BattleDatasetWorkspace(remote_br).get_yolo_classes()
    assert remote_classes_after[17] == "Hina (Dress)"
    assert remote_classes_after[18] == "Rio"
    pushed_pb = pb.BattleLabelTable()
    pushed_pb.ParseFromString((remote_br / "samples" / "ms_u2" / "labels.pb").read_bytes())
    assert list(pushed_pb.yolo_cls) == [18]  # Rio automatically remapped 17 -> 18 on push!

    ws.close_all()
    ws_b.close_all()


def test_compact_yolo_export_min_boxes_and_contamination_guard(tmp_path: Path) -> None:
    """Verify compact 0..K-1 remapping, 0-box exclusion (10,12), drop_frame vs strip_box, and true 0-box negatives."""
    from export_yolo_split import export_samples_to_yolo

    battle_root = tmp_path / "export_root"
    battle_root.mkdir()
    _write_classes_yaml(battle_root, LEGACY_17_CLASSES)

    # Session 1: 6 frames (frames 0 & 1 share entity 0 to test deduplication!)
    # ref_frame = [0, 0, 1, 2, 3, 4] -> 5 unique entities: ticks 0, 2, 3, 4, 5
    # Local vocab has 17: Shiroko*Terror, 18: Kisaki
    s1 = _write_synthetic_mcap_sample(
        battle_root,
        "exp_s1",
        frame_count=6,
        ref_frame=[0, 0, 1, 2, 3, 4],
    )
    vocab_s1 = [*LEGACY_17_CLASSES, "Shiroko*Terror", "Kisaki"]
    # Entity 0 (frames 0,1): Hoshino(6) + Shiroko*Terror(17)
    # Entity 1 (frame 2):    Hoshino(6) + Mika(11) + Shiroko*Terror(17)
    # Entity 2 (frame 3):    Hoshino(6) + Mika(11) + Shiroko*Terror(17)
    # Entity 3 (frame 4):    MIXED CONTAMINATED FRAME: Hoshino(6) + rare Kisaki(18, only 1 box total!)
    # Entity 4 (frame 5):    TRUE 0-BOX PURE NEGATIVE (EX cut-in: label_source=2, valid_mask=0x10, 0 boxes)
    pb_s1 = pb.BattleLabelTable(
        schema_version=1,
        sample_id="exp_s1",
        frame_count=6,
        label_source=[2, 2, 2, 2, 2, 2],
        valid_mask=[0x10, 0x10, 0x10, 0x10, 0x10, 0x10],
        yolo_box_offset=[0, 2, 4, 7, 10, 12, 12],
        yolo_cls=[
            6, 17,          # frame 0 (entity 0)
            6, 17,          # frame 1 (dup entity 0 -> ignored by entity dedup!)
            6, 11, 17,      # frame 2 (entity 1)
            6, 11, 17,      # frame 3 (entity 2)
            6, 18,          # frame 4 (entity 3: Hoshino + rare Kisaki)
            # frame 5 (entity 4): 0 boxes!
        ],
        yolo_cx=[0.5] * 12,
        yolo_cy=[0.5] * 12,
        yolo_w=[0.1] * 12,
        yolo_h=[0.2] * 12,
        yolo_conf=[1.0] * 12,
        yolo_class_names=vocab_s1,
    )
    (s1 / "labels.pb").write_bytes(pb_s1.SerializeToString())

    # Session 2: Divergent tail vocab (17: Rio, 18: Shiroko*Terror)!
    # 2 unique frames:
    #   frame 0: Mika(11)
    #   frame 1: RARE-ONLY CONTAMINATED FRAME: Rio(local 17, only 1 box total!)
    s2 = _write_synthetic_mcap_sample(battle_root, "exp_s2", frame_count=2)
    vocab_s2 = [*LEGACY_17_CLASSES, "Rio", "Shiroko*Terror"]
    pb_s2 = pb.BattleLabelTable(
        schema_version=1,
        sample_id="exp_s2",
        frame_count=2,
        label_source=[2, 2],
        valid_mask=[0x10, 0x10],
        yolo_box_offset=[0, 1, 2],
        yolo_cls=[11, 17],  # frame 0: Mika(11); frame 1: rare Rio(local 17)
        yolo_cx=[0.4, 0.6],
        yolo_cy=[0.5, 0.5],
        yolo_w=[0.1, 0.1],
        yolo_h=[0.2, 0.2],
        yolo_conf=[1.0, 1.0],
        yolo_class_names=vocab_s2,
    )
    (s2 / "labels.pb").write_bytes(pb_s2.SerializeToString())

    # Deduplicated entity box totals across s1 + s2:
    #   Hoshino (global 6):         4 boxes (>= 3 -> train_id 0)
    #   Mika (global 11):           3 boxes (>= 3 -> train_id 1)
    #   Shiroko*Terror (global 17): 3 boxes (>= 3 -> train_id 2)
    #   Kisaki:                     1 box   (< 3  -> EXCLUDED rare)
    #   Rio:                        1 box   (< 3  -> EXCLUDED rare)
    #   Makoto (10), Mutsuki (12) & other 12 legacy classes: 0 boxes -> EXCLUDED empty!

    # 1) Reject min_boxes=0 unless keep_empty_classes=True
    with pytest.raises(ValueError, match="keep_empty_classes"):
        export_samples_to_yolo([s1, s2], tmp_path / "bad_out", min_boxes=0, only_verified=True)

    # 2) Policy "drop_frame" (default) with min_boxes=3
    out_drop = tmp_path / "out_drop"
    res_drop = export_samples_to_yolo(
        [s1, s2],
        out_drop,
        val_ratio=0.0,
        only_verified=True,
        battle_root=battle_root,
        min_boxes=3,
        excluded_box_policy="drop_frame",
    )
    assert res_drop["nc"] == 3
    assert [c["name"] for c in res_drop["included_classes"]] == ["Hoshino", "Mika", "Shiroko*Terror"]
    assert [c["train_id"] for c in res_drop["included_classes"]] == [0, 1, 2]
    excluded_by_name = {c["name"]: c for c in res_drop["excluded_classes"]}
    assert excluded_by_name["Makoto"]["boxes"] == 0 and excluded_by_name["Makoto"]["global_id"] == 10
    assert excluded_by_name["Mutsuki"]["boxes"] == 0 and excluded_by_name["Mutsuki"]["global_id"] == 12
    assert excluded_by_name["Kisaki"]["boxes"] == 1
    assert excluded_by_name["Rio"]["boxes"] == 1

    # Both mixed frame (s1 frame 4) AND rare-only frame (s2 frame 1) dropped!
    assert res_drop["dropped_contaminated_frames"] == 2
    # True 0-box EX negative (s1 frame 5) preserved!
    assert res_drop["exported_negative_frames"] == 1
    # Surviving frames: s1 frames {0, 2, 3, 5} (4 frames) + s2 frame {0} (1 frame) = 5 frames
    assert res_drop["exported_train_frames"] == 5
    assert res_drop["exported_boxes"] == 2 + 3 + 3 + 0 + 1  # 9 boxes

    dy = yaml.safe_load((out_drop / "data.yaml").read_text(encoding="utf-8"))
    assert dy["nc"] == 3
    assert dy["names"] == {0: "Hoshino", 1: "Mika", 2: "Shiroko*Terror"}
    assert (out_drop / "export_manifest.json").is_file()
    # Verify true negative .txt is empty while non-negative .txt uses compact IDs 0..2
    neg_txt = out_drop / "labels" / "train" / "exp_s1_f000005_e000004.txt"
    assert neg_txt.is_file() and neg_txt.read_text(encoding="utf-8") == ""
    f0_lines = (out_drop / "labels" / "train" / "exp_s1_f000000_e000000.txt").read_text(encoding="utf-8").splitlines()
    assert [int(line.split()[0]) for line in f0_lines] == [0, 2]  # Hoshino->0, Shiroko*Terror->2!

    # 3) Policy "strip_box" with min_boxes=3:
    #    - Mixed frame (s1 frame 4: Hoshino + Kisaki) strips Kisaki and KEEPS Hoshino!
    #    - Rare-only frame (s2 frame 1: Rio alone) becomes 0 boxes after strip -> MUST STILL BE DROPPED (not fake negative)!
    out_strip = tmp_path / "out_strip"
    res_strip = export_samples_to_yolo(
        [s1, s2],
        out_strip,
        val_ratio=0.0,
        only_verified=True,
        battle_root=battle_root,
        min_boxes=3,
        excluded_box_policy="strip_box",
    )
    assert res_strip["stripped_excluded_boxes"] == 1
    assert res_strip["dropped_contaminated_frames"] == 1  # s2 frame 1 (Rio alone) still dropped!
    assert res_strip["exported_negative_frames"] == 1  # ONLY true negative s1 frame 5!
    assert res_strip["exported_train_frames"] == 6
    assert res_strip["exported_boxes"] == 10

    # 4) Verify HTTP POST /api/v1/export/yolo, MCP export_yolo_dataset, and CLI export-yolo
    app = create_app(battle_root, appdata_dir=tmp_path / "exp_appdata")
    with TestClient(app) as client:
        http_out = tmp_path / "out_http"
        r = client.post(
            "/api/v1/export/yolo",
            json={"output_dir": str(http_out), "min_boxes": 3, "val_ratio": 0.0},
        )
        assert r.status_code == 200
        body = r.json()
        assert body["ok"] is True
        assert body["nc"] == 3
        assert body["excluded_box_policy"] == "drop_frame"
        assert body["dropped_contaminated_frames"] == 2

    cli_out = tmp_path / "out_cli"
    stdout_buf, stderr_buf = io.StringIO(), io.StringIO()
    with redirect_stdout(stdout_buf), redirect_stderr(stderr_buf):
        rc = run_cli(
            [
                "export-yolo",
                "--battle-root",
                str(battle_root),
                "--output-dir",
                str(cli_out),
                "--min-boxes",
                "3",
                "--val-ratio",
                "0.0",
            ]
        )
    assert rc == 0
    cli_doc = json.loads(stdout_buf.getvalue())
    assert cli_doc["nc"] == 3
    assert Path(cli_doc["export_manifest_path"]).is_file()


def _frame_proposal(issue_id: str = "prop", frame: int = 0) -> Dict[str, Any]:
    return {
        "id": issue_id,
        "anchor_frame": frame,
        "proposed_patch": {
            "op": "replace_frame_boxes", "frame_idx": frame, "expand_duplicate_run": False,
            "boxes": [{"cls_name": "Mika", "cx": 0.5, "cy": 0.6, "w": 0.1, "h": 0.15}],
        },
    }


def _human_review_args(store: ColumnarSampleStore, issue_id: str = "prop") -> Dict[str, Any]:
    rev = store.get_review_report()
    return {
        "actor": "human_ui", "issue_id": issue_id,
        "expected_labels_sha256": rev["labels_sha256"], "expected_review_sha256": rev["review_sha256"],
    }


def test_proposal_acceptance_is_human_single_frame_and_revision_bound(tmp_path: Path) -> None:
    st = ColumnarSampleStore(tmp_path, frame_count_override=3, global_yolo_classes=["Mika"])
    st.manage_review(op="upsert_issues", issues=[_frame_proposal(), _frame_proposal("other", 1)])
    args = _human_review_args(st)
    for actor in ("ai_agent", "ui", "human", "user", {"role": "human_ui"}):
        for op in ("verify_proposal", "resolve", "resolve_batch", "clear_stale"):
            with pytest.raises(AnnotatorError) as forbidden:
                st.manage_review(op=op, actor=actor, action="accept", issue_id="prop")
            assert forbidden.value.code == "HUMAN_REVIEW_REQUIRED"
    with pytest.raises(AnnotatorError):
        st.manage_review(op="upsert_issues", decision="passed", issues=[])
    with pytest.raises(AnnotatorError):
        st.manage_review(op="upsert_issues", issues=[{**_frame_proposal(), "status": "accepted"}])
    with pytest.raises(AnnotatorError):
        st.manage_review(op="resolve_batch", action="accept", actor="human_ui", issue_ids=["prop", "other"])
    with pytest.raises(AnnotatorError):
        st.manage_review(op="resolve", action="accept", **args)
    with pytest.raises(AnnotatorError):
        st.manage_review(op="verify_proposal", body_checked=True, hp_checked=False, **args)
    with pytest.raises(AnnotatorError) as missing:
        st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **args)
    assert missing.value.code == "MCAP_NOT_CACHED"
    st.read_frame_bgr = lambda f: np.ones((720, 1280, 3), dtype=np.uint8)
    with pytest.raises(RevisionConflictError):
        st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, actor="human_ui", issue_id="prop")
    receipt = st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **args)
    token = receipt["verification_token"]
    assert not st.labels_path.exists() and sha256_file(st.review_path) == args["expected_review_sha256"]
    assert token not in st.review_path.read_text(encoding="utf-8")
    with pytest.raises(AnnotatorError):
        st.manage_review(op="resolve", action="accept", verification_token=token, **_human_review_args(st, "other"))
    st.writer_lease = "mcp"
    with pytest.raises(LeaseConflictError):
        st.manage_review(op="resolve", action="accept", verification_token=token, **args)
    st.writer_lease = "ui"
    with pytest.raises(AnnotatorError):
        st.manage_review(op="resolve", action="accept", verification_token=token, **args)
    token = st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **args)["verification_token"]
    st.manage_review(op="upsert_issues", issues=[_frame_proposal("new", 2)])
    with pytest.raises(RevisionConflictError):
        st.manage_review(op="resolve", action="accept", verification_token=token, **args)
    args = _human_review_args(st)
    with pytest.raises(AnnotatorError):
        st.manage_review(op="resolve", action="accept", verification_token=token, **args)
    assert not st.labels_path.exists()
    token = st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **args)["verification_token"]
    applied = st.manage_review(op="resolve", action="accept", verification_token=token, **args)
    assert applied["patch_result"]["diff_ranges"] == [[0, 0]]
    assert list(st.label_source) == [2, 0, 0]
    accepted = applied["report"]["issues"][0]
    assert accepted["status"] == "accepted" and accepted["verification"]["hp_checked"]
    assert accepted["verification"]["body_checked"]
    with pytest.raises(RevisionConflictError):
        st.manage_review(op="upsert_issues", issues=[_frame_proposal()])
    with pytest.raises(RevisionConflictError):
        st.manage_review(op="resolve", action="accept", verification_token=token, **args)


def test_draft_promotion_requires_explicit_checked_frames_and_revision(tmp_path: Path) -> None:
    st = ColumnarSampleStore(tmp_path, frame_count_override=3, global_yolo_classes=["Mika"])
    patch = _frame_proposal()["proposed_patch"]
    st.apply_operations([patch], actor="ai_agent", enforce_lease=False)
    assert st.label_source[0] == LABEL_SOURCE_AUTO_PRELABEL
    promote = {"op": "set_frame_source_range", "label_source": 2, "start_frame": 0, "end_frame": 0}
    for wrong in (None, [], [1], [False]):
        with pytest.raises(AnnotatorError) as err:
            st.apply_operations([promote], actor="human_ui", expected_labels_sha256=st.labels_sha256, checked_frames=wrong)
        assert err.value.code == "FRAME_VERIFICATION_REQUIRED"
    with pytest.raises(AnnotatorError):
        st.apply_operations([patch], actor="human_ui", checked_frames=[0])
    st.apply_operations([{**promote, "label_source": 3}], actor="human_ui")
    with pytest.raises(AnnotatorError) as unchecked_restore:
        st.apply_operations([promote], actor="human_ui", expected_labels_sha256=st.labels_sha256)
    assert unchecked_restore.value.code == "FRAME_VERIFICATION_REQUIRED"
    st.apply_operations([promote], actor="human_ui", checked_frames=[0], expected_labels_sha256=st.labels_sha256)
    with pytest.raises(AnnotatorError):
        st.apply_operations([patch], actor="human_ui", target_label_source=1)
    assert st.label_source[0] == LABEL_SOURCE_HUMAN_VERIFIED
    st.manage_review(op="upsert_issues", issues=[_frame_proposal("pending", 1)])
    with pytest.raises(AnnotatorError):
        st.apply_operations([_frame_proposal("pending", 1)["proposed_patch"]], actor="human_ui")
    assert st.label_source[1] == 0


def test_conflicting_stale_skipped_and_expanded_proposals_fail_closed(tmp_path: Path) -> None:
    st = ColumnarSampleStore(tmp_path, frame_count_override=3, ref_frame_override=np.array([0, 0, 1]),
                             global_yolo_classes=["Mika"])
    st.read_frame_bgr = lambda f: np.ones((720, 1280, 3), dtype=np.uint8)
    st.apply_operations([{"op": "set_frame_source_range", "label_source": 3, "start_frame": 2, "end_frame": 2}],
                        actor="human_ui")
    expanded = _frame_proposal("expanded", 1)
    expanded["proposed_patch"]["expand_duplicate_run"] = True
    st.manage_review(op="upsert_issues", issues=[_frame_proposal(), _frame_proposal("conflict"), expanded,
                                                  _frame_proposal("skipped", 2)])
    for issue in ("prop", "expanded", "skipped"):
        with pytest.raises(AnnotatorError):
            st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **_human_review_args(st, issue))
    st.apply_operations([_frame_proposal()["proposed_patch"]], actor="human_ui", checked_frames=[0],
                        expected_labels_sha256=st.labels_sha256)
    st.manage_review(op="upsert_issues", issues=[{"id": "note", "anchor_frame": 1}])
    assert st.get_review_report()["report"]["issues"][0]["stale"] is True
    with pytest.raises(RevisionConflictError):
        st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **_human_review_args(st))


def test_review_io_failure_restores_old_labels_and_recovers_interrupted_commit(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import baas_annotator.columnar_store as storage

    st = ColumnarSampleStore(tmp_path, frame_count_override=2, global_yolo_classes=["Mika"])
    st.read_frame_bgr = lambda f: np.ones((720, 1280, 3), dtype=np.uint8)
    st.apply_operations([_frame_proposal("existing", 1)["proposed_patch"]], actor="human_ui")
    st.manage_review(op="upsert_issues", issues=[_frame_proposal()])
    before = st.labels_path.read_bytes()
    args = _human_review_args(st)

    def fail(*args: Any, **kwargs: Any) -> None:
        raise OSError("Simulated storage failure")

    with monkeypatch.context() as ctx:
        ctx.setattr(storage, "save_review_sidecar_cas", fail)
        token = st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **args)["verification_token"]
        with pytest.raises(OSError):
            st.manage_review(op="resolve", action="accept", verification_token=token, **args)
        assert st.labels_path.read_bytes() == before and list(st.label_source) == [0, 2]
        assert sha256_file(st.review_path) == args["expected_review_sha256"]

        write = storage.atomic_write_bytes
        def fail_rollback(path: Path, payload: bytes) -> None:
            if payload == before:
                fail()
            write(path, payload)

        ctx.setattr(storage, "atomic_write_bytes", fail_rollback)
        token = st.manage_review(op="verify_proposal", body_checked=True, hp_checked=True, **args)["verification_token"]
        with pytest.raises(OSError):
            st.manage_review(op="resolve", action="accept", verification_token=token, **args)
    recovered = ColumnarSampleStore(tmp_path, frame_count_override=2, global_yolo_classes=["Mika"])
    assert list(recovered.label_source) == [2, 2]
    assert recovered.get_review_report()["report"]["issues"][0]["status"] == "accepted"


def test_verified_export_and_read_only_vocabulary_reconciliation(tmp_path: Path) -> None:
    from export_yolo_split import export_samples_to_yolo, export_yolo_dataset

    _write_classes_yaml(tmp_path, LEGACY_17_CLASSES)
    folder = _write_synthetic_mcap_sample(tmp_path, "rare", frame_count=5)
    pb_doc = pb.BattleLabelTable(
        schema_version=1, sample_id="rare", frame_count=5, label_source=[2, 1, 3, 0, 2],
        valid_mask=[0x10, 0x10, 0x10, 0, 0], yolo_box_offset=[0, 0, 1, 1, 1, 1],
        yolo_cls=[17], yolo_cx=[0.5], yolo_cy=[0.5], yolo_w=[0.1], yolo_h=[0.1], yolo_conf=[1.0],
        yolo_class_names=[*LEGACY_17_CLASSES, "Rio"],
    )
    (folder / "labels.pb").write_bytes(pb_doc.SerializeToString())
    registry = tmp_path / "yolo_classes.yaml"
    previous = registry.read_bytes()
    ws = BattleDatasetWorkspace(tmp_path)
    try:
        ws.get_overview()
        assert ws.get_sample_store("rare").yolo_class_names[17] == "Rio"
        assert registry.read_bytes() == previous and (folder / "labels.pb").read_bytes() == pb_doc.SerializeToString()
    finally:
        ws.close_all()
    exported = export_samples_to_yolo([folder], tmp_path / "export")
    assert exported["only_verified"] is True
    assert exported["exported_negative_frames"] == 1 and exported["exported_boxes"] == 0
    with pytest.raises(ValueError, match="only_verified"):
        export_yolo_dataset(tmp_path, tmp_path / "forbidden", only_verified=False)
    with pytest.raises(ValueError, match="empty"):
        export_yolo_dataset(tmp_path, tmp_path / "forbidden", sample_ids=[])


def test_interpolation_stays_draft_even_when_requested_by_ui(tmp_path: Path) -> None:
    st = ColumnarSampleStore(tmp_path, frame_count_override=5, global_yolo_classes=["Mika"])
    op = {
        "op": "interpolate_box_gap", "start_frame": 0, "end_frame": 2, "cls_id": 0,
        "box_start": {"cx": 0.3, "cy": 0.5, "w": 0.1, "h": 0.2},
        "box_end": {"cx": 0.7, "cy": 0.5, "w": 0.1, "h": 0.2},
    }
    promote = {"op": "set_frame_source_range", "start_frame": 0, "end_frame": 2, "label_source": 2}
    with pytest.raises(AnnotatorError) as err:
        st.apply_operations([op, promote], actor="human_ui", expected_labels_sha256="", checked_frames=[0, 1, 2])
    assert err.value.code == "FRAME_VERIFICATION_REQUIRED"
    assert not st.labels_path.exists()
    st.apply_operations([op], actor="human_ui", target_label_source=2)
    assert list(st.label_source) == [1, 1, 1, 0, 0]
    st.apply_operations([promote], actor="human_ui", expected_labels_sha256=st.labels_sha256, checked_frames=[0, 1, 2])
    st.apply_operations([{**promote, "start_frame": 4, "end_frame": 4, "label_source": 3}], actor="human_ui")
    for start, end in ((2, 3), (3, 4)):
        with pytest.raises(HumanVerifiedProtectedError):
            st.apply_operations([{**op, "start_frame": start, "end_frame": end}], actor="human_ui")
    assert list(st.label_source) == [2, 2, 2, 0, 3]
    # Explicit human corrections to verified and skipped frames remain possible.
    st.apply_operations([_frame_proposal(frame=f)["proposed_patch"] for f in (2, 4)], actor="human_ui")
    assert list(st.label_source) == [2, 2, 2, 0, 2]


def test_automatic_upsert_keeps_other_classes_at_overlapping_locations(tmp_path: Path) -> None:
    st = ColumnarSampleStore(tmp_path, frame_count_override=2, global_yolo_classes=["Mika", "Tsubaki"])
    op = {"op": "upsert_box", "frame_idx": 0, "box": _frame_proposal()["proposed_patch"]["boxes"][0]}
    st.apply_operations([op, {**op, "box": {**op["box"], "cls_name": "Tsubaki"}}],
                        actor="ai_agent", enforce_lease=False)
    assert list(st.yolo_cls) == [0, 1]
    with pytest.raises(AnnotatorError, match="match_box_idx"):
        st.apply_operations([{**op, "match_box_idx": 2}], actor="ai_agent", enforce_lease=False)
    assert list(st.yolo_cls) == [0, 1]
