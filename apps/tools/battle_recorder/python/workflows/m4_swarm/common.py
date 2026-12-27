#!/usr/bin/env python3
"""Shared utilities for BAAS M4 + OPT-01..21 high-efficiency multi-agent annotation pipelines.

Strict workspace boundaries:
  - Read-only against `<battle-root>` (never mutates dataset files from pipeline scripts).
  - Writes ONLY under isolated `<work-root>` (`--work-root` / `$BAAS_WORK_ROOT`).
  - Emits UTF-8 (no BOM) + LF JSON / JSONL conforming to `baas.outbox.v1`,
    `baas.verified.v1`, and `baas.shard_telemetry.v1`.
"""

from __future__ import annotations

import hashlib
import json
import math
import os
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, Iterable, List, Mapping, Optional, Sequence, Tuple

# Resolve BAAS battle_recorder/python root dynamically from this file's location
BAAS_PY_ROOT = Path(__file__).resolve().parents[2]
if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

import cv2
import numpy as np

from baas_annotator.assist import (
    classify_combat_frame_bgr,
    detect_high_risk_review_targets,
    render_edge_audit_triplet,
)

DEFAULT_BATTLE_ROOT = Path(os.environ.get("BAAS_BATTLE_ROOT", "").strip() or ".")
DEFAULT_WORK_ROOT = Path(
    os.environ.get("BAAS_WORK_ROOT", "").strip() or str(Path.cwd() / ".baas_m4_work")
)
BATTLE_ROOT = DEFAULT_BATTLE_ROOT
WORK_ROOT = DEFAULT_WORK_ROOT


def resolve_battle_root(
    battle_root: Optional[Path | str] = None,
    *,
    plan_doc: Optional[Mapping[str, Any]] = None,
) -> Path:
    """Resolve battle dataset root with priority: CLI > BAAS_BATTLE_ROOT > plan_doc['battle_root'] > D: default."""
    if battle_root is not None:
        return Path(battle_root)
    env = os.environ.get("BAAS_BATTLE_ROOT", "").strip()
    if env:
        return Path(env)
    if plan_doc is not None and plan_doc.get("battle_root"):
        return Path(str(plan_doc["battle_root"]))
    return DEFAULT_BATTLE_ROOT


def resolve_work_root(work_root: Optional[Path | str] = None) -> Path:
    """Resolve isolated annotation work root with priority: CLI > BAAS_WORK_ROOT > W default."""
    if work_root is not None:
        return Path(work_root)
    env = os.environ.get("BAAS_WORK_ROOT", "").strip()
    if env:
        return Path(env)
    return DEFAULT_WORK_ROOT


def lint_direction_sign_contradictions(edits_doc: Mapping[str, Any]) -> List[Dict[str, Any]]:
    """OPT-18 lightweight linter: flag Chinese direction words contradicting `[dl, dt, dr, db]` signs.

    Catches sign-flip typos like writing `dl=+4` (shrink left) when the note says `'左上扩含手提箱'`!
    """
    warnings: List[Dict[str, Any]] = []
    # (trigger_terms, exclude_terms, axis_idx, bad_sign)  axis: 0=dl, 1=dt, 2=dr, 3=db
    rules = (
        (("左扩", "向左扩", "左上扩", "左下扩", "左补", "补左"), ("左缩", "左收", "左裁", "左切"), 0, +1, "expected dl<0"),
        (("右扩", "向右扩", "右上扩", "右下扩", "右补", "补右"), ("右缩", "右收", "右裁", "右切"), 2, -1, "expected dr>0"),
        (("上扩", "向上扩", "左上扩", "右上扩", "顶扩", "补顶", "补光环"), ("上缩", "顶缩", "上收", "顶收", "顶裁", "上裁"), 1, +1, "expected dt<0"),
        (("下扩", "向下扩", "左下扩", "右下扩", "底扩", "补底", "补鞋", "补脚", "补靴"), ("下缩", "底缩", "底收", "下收", "底裁", "下裁"), 3, -1, "expected db>0"),
        (("左缩", "左收", "左裁"), ("左扩", "向左扩"), 0, -1, "expected dl>0"),
        (("右缩", "右收", "右裁"), ("右扩", "向右扩"), 2, +1, "expected dr<0"),
        (("顶缩", "顶收", "顶裁", "上缩", "上裁"), ("上扩", "顶扩"), 1, -1, "expected dt>0"),
        (("底缩", "底收", "底裁", "下缩", "下裁"), ("下扩", "底扩"), 3, +1, "expected db<0"),
    )
    for kind, key in (("body", "body_edits"), ("hp", "hp_edits")):
        for ed in edits_doc.get(key) or ():
            if isinstance(ed, Mapping):
                if str(ed.get("op") or "").strip().lower() in ("drop", "del", "delete"):
                    continue
                n_val = int(ed["n"])
                dxy = [int(v) for v in ed.get("dxyxy", [0, 0, 0, 0])]
                why = str(ed.get("why") or ed.get("reason") or ed.get("note") or "")
            else:
                if len(ed) < 6 or (isinstance(ed[1], str) and ed[1].strip().lower() in ("drop", "del", "delete")):
                    continue
                n_val = int(ed[0])
                dxy = [int(ed[1]), int(ed[2]), int(ed[3]), int(ed[4])]
                why = str(ed[5] or "")
            if not why:
                continue
            for trig, excl, ax, bad_sgn, expect_msg in rules:
                if any(t in why for t in trig) and not any(e in why for e in excl):
                    v = dxy[ax]
                    if (bad_sgn > 0 and v > 0) or (bad_sgn < 0 and v < 0):
                        warnings.append(
                            {
                                "kind": kind,
                                "n": n_val,
                                "dxyxy": dxy,
                                "why": why[:80],
                                "issue": f"SIGN_CONTRADICTION({expect_msg}, got {v:+d})",
                            }
                        )
                        break
    return warnings
def _resolve_optional_onnx(env_var: str, fallback_rel: Optional[str] = None) -> Optional[Path]:
    raw = os.environ.get(env_var, "").strip()
    if raw:
        p = Path(raw)
        return p if p.is_file() else p
    if fallback_rel:
        repo_root = BAAS_PY_ROOT.parents[3] if len(BAAS_PY_ROOT.parents) >= 4 else BAAS_PY_ROOT
        cand = repo_root / fallback_rel
        if cand.is_file():
            return cand
    return None


TRAIN4_ONNX: Optional[Path] = _resolve_optional_onnx("BAAS_COLD_START_ONNX")
BAAS_BEST_ONNX: Optional[Path] = _resolve_optional_onnx(
    "BAAS_BEST_ONNX",
    "build/conan-windows-msvc-release-baas/baas-resources/resource/yolo_models/best.onnx",
)
VENV_PYTHON = Path(sys.executable)
BATCH_HELPER_PATH = BAAS_PY_ROOT / "workflows" / "batch_pipeline_helper.py"

PALETTE_BGR: Tuple[Tuple[int, int, int], ...] = (
    (60, 230, 255),   # A: vivid yellow-gold
    (255, 220, 60),   # B: vivid cyan
    (235, 95, 255),   # C: magenta
    (95, 245, 115),   # D: lime green
    (115, 145, 255),  # E: coral orange-red
    (255, 175, 90),   # F: sky blue
    (220, 220, 220),  # fallback
)


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def atomic_write_bytes(path: Path, payload: bytes, *, fsync: bool = False) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_str = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=str(path.parent))
    tmp_path = Path(tmp_str)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(payload)
            f.flush()
            if fsync:
                os.fsync(f.fileno())
        os.replace(tmp_path, path)
    except BaseException:
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        raise


def atomic_write_text(path: Path, text: str, *, fsync: bool = False) -> None:
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    atomic_write_bytes(path, normalized.encode("utf-8"), fsync=fsync)


def atomic_write_json(path: Path, doc: Any, *, fsync: bool = False) -> None:
    atomic_write_text(path, json.dumps(doc, ensure_ascii=False, indent=2) + "\n", fsync=fsync)


def write_jsonl_atomic(path: Path, records: Sequence[Mapping[str, Any]], *, fsync: bool = False) -> str:
    lines = "".join(json.dumps(r, ensure_ascii=False) + "\n" for r in records)
    atomic_write_text(path, lines, fsync=fsync)
    return sha256_file(path)


def read_jsonl(path: Path) -> List[Dict[str, Any]]:
    if not path.is_file():
        return []
    out: List[Dict[str, Any]] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        s = line.strip()
        if s:
            out.append(json.loads(s))
    return out


def write_image_fast(path: Path, img_bgr: np.ndarray, *, quality: int = 90) -> int:
    """Fast non-fsync image writer supporting .webp, .jpg, and .png."""
    path.parent.mkdir(parents=True, exist_ok=True)
    ext = path.suffix.lower()
    if ext == ".webp":
        ok, buf = cv2.imencode(".webp", img_bgr, [cv2.IMWRITE_WEBP_QUALITY, int(quality)])
    elif ext in (".jpg", ".jpeg"):
        ok, buf = cv2.imencode(".jpg", img_bgr, [cv2.IMWRITE_JPEG_QUALITY, int(quality)])
    else:
        ok, buf = cv2.imencode(".png", img_bgr, [cv2.IMWRITE_PNG_COMPRESSION, 3])
    if not ok:
        raise RuntimeError(f"Failed to encode image: {path}")
    data = buf.tobytes()
    path.write_bytes(data)
    return len(data)


def write_capped_image(
    path: Path,
    img_bgr: np.ndarray,
    *,
    max_bytes: int = 580_000,
    qualities: Sequence[int] = (92, 86, 80, 72, 64),
) -> Tuple[int, int]:
    """Encode WebP/JPG under a byte budget so multimodal agents stay well under base64 limits."""
    path.parent.mkdir(parents=True, exist_ok=True)
    ext = path.suffix.lower()
    best_data = b""
    used_q = qualities[-1]
    for q in qualities:
        if ext == ".webp":
            ok, buf = cv2.imencode(".webp", img_bgr, [cv2.IMWRITE_WEBP_QUALITY, int(q)])
        else:
            ok, buf = cv2.imencode(".jpg", img_bgr, [cv2.IMWRITE_JPEG_QUALITY, int(q)])
        if not ok:
            continue
        data = buf.tobytes()
        best_data = data
        used_q = int(q)
        if len(data) <= max_bytes:
            break
    path.write_bytes(best_data)
    return used_q, len(best_data)


def is_dimmed_ex_aiming_hud(frame_bgr: np.ndarray) -> bool:
    """Detect 0.20x EX-skill aiming dim-screen combat frames that still show the dimmed HUD.

    Standard `is_active_combat_hud()` rejects frames when the top-right Pause || button
    or bottom-right Speed/Auto buttons are darkened during EX aiming bullet-time.
    This guard checks the dimmed Pause || contrast pattern plus bottom-right dimmed dock
    so `0.20x` aiming frames are NEVER falsely classified as 0-box `NO_HUD_ANIM` cut-ins!
    """
    h, w = frame_bgr.shape[:2]
    if w != 1280 or h != 720:
        frame_bgr = cv2.resize(frame_bgr, (1280, 720), interpolation=cv2.INTER_NEAREST)

    # Check top-right Pause || button under 0.35x..0.85x dimming:
    # outer pill pixels (1216,48) & (1248,48) remain brighter than inner bars (1227,48) & (1237,48)
    # and retain cool light-blue-white low saturation.
    p_l = frame_bgr[48, 1216].astype(np.int16)
    p_m1 = frame_bgr[48, 1227].astype(np.int16)
    p_m2 = frame_bgr[48, 1237].astype(np.int16)
    p_r = frame_bgr[48, 1248].astype(np.int16)

    outer_min = min(float(p_l.mean()), float(p_r.mean()))
    inner_max = max(float(p_m1.mean()), float(p_m2.mean()))
    # Dimmed pause pill stays in ~[60..210] and still clearly brighter than inner dark bars
    pause_contrast_ok = (outer_min >= 58.0) and ((outer_min - inner_max) >= 28.0)
    if not pause_contrast_ok:
        return False

    # Outer pause button should be near-neutral/cool (B >= R - 12)
    if (int(p_l[0]) < int(p_l[2]) - 14) or (int(p_r[0]) < int(p_r[2]) - 14):
        return False

    # Bottom-right Speed/Auto icon patches remain visibly structured (non-black, non-solid)
    speed_roi = frame_bgr[595:635, 1205:1265]
    auto_roi = frame_bgr[655:700, 1205:1265]
    if float(speed_roi.mean()) >= 34.0 and float(auto_roi.mean()) >= 32.0:
        if float(speed_roi.std()) >= 12.0 and float(auto_roi.std()) >= 12.0:
            return True
    return False


def classify_combat_frame_safe(frame_bgr: Optional[np.ndarray]) -> str:
    """Combat HUD classifier with explicit `COMBAT_HUD_DIM` preservation for 0.20x EX aiming."""
    base = classify_combat_frame_bgr(frame_bgr)
    if base == "NO_HUD_ANIM" and frame_bgr is not None and is_dimmed_ex_aiming_hud(frame_bgr):
        return "COMBAT_HUD_DIM"
    return base


def is_combat_phase(phase: str) -> bool:
    return phase in ("COMBAT_HUD", "COMBAT_HUD_DIM")


def norm_to_xyxy(box: Mapping[str, Any], width: int = 1280, height: int = 720) -> List[int]:
    raw_xy = box.get("xyxy") if box.get("xyxy") is not None else box.get("box_xyxy")
    if raw_xy is not None and len(raw_xy) == 4:
        x1, y1, x2, y2 = [int(round(float(v))) for v in raw_xy]
    else:
        cx, cy, bw, bh = float(box["cx"]), float(box["cy"]), float(box["w"]), float(box["h"])
        x1 = int(round((cx - 0.5 * bw) * width))
        y1 = int(round((cy - 0.5 * bh) * height))
        x2 = int(round((cx + 0.5 * bw) * width))
        y2 = int(round((cy + 0.5 * bh) * height))
    x1 = max(0, min(width - 1, x1))
    y1 = max(0, min(height - 1, y1))
    x2 = max(x1 + 1, min(width, x2))
    y2 = max(y1 + 1, min(height, y2))
    return [x1, y1, x2, y2]


def xyxy_to_norm_box(
    xyxy: Sequence[float],
    cls_name: str,
    width: int = 1280,
    height: int = 720,
    *,
    cls_id: Optional[int] = None,
    conf: float = 1.0,
) -> Dict[str, Any]:
    x1 = max(0.0, min(float(width - 1), float(xyxy[0])))
    y1 = max(0.0, min(float(height - 1), float(xyxy[1])))
    x2 = max(x1 + 1.0, min(float(width), float(xyxy[2])))
    y2 = max(y1 + 1.0, min(float(height), float(xyxy[3])))
    out: Dict[str, Any] = {
        "cls_name": str(cls_name),
        "xyxy": [int(round(x1)), int(round(y1)), int(round(x2)), int(round(y2))],
        "cx": round((x1 + x2) / (2.0 * width), 6),
        "cy": round((y1 + y2) / (2.0 * height), 6),
        "w": round((x2 - x1) / float(width), 6),
        "h": round((y2 - y1) / float(height), 6),
        "conf": round(float(conf), 4),
    }
    if cls_id is not None and int(cls_id) >= 0:
        out["cls_id"] = int(cls_id)
    return out


def rect_iou_xyxy(a: Sequence[float], b: Sequence[float]) -> float:
    ix1, iy1 = max(a[0], b[0]), max(a[1], b[1])
    ix2, iy2 = min(a[2], b[2]), min(a[3], b[3])
    iw, ih = max(0.0, ix2 - ix1), max(0.0, iy2 - iy1)
    inter = iw * ih
    if inter <= 0.0:
        return 0.0
    area_a = max(1e-6, (a[2] - a[0]) * (a[3] - a[1]))
    area_b = max(1e-6, (b[2] - b[0]) * (b[3] - b[1]))
    return float(inter / (area_a + area_b - inter))


def is_valid_hp_bar_geometry(xyxy: Sequence[float], width: int = 1280, height: int = 720) -> bool:
    """Enforce QA-05C_HP_BAR_GEOMETRY (34..86 x 2.5..20 px @ 720p, w/h >= 3.0)."""
    sx = width / 1280.0
    sy = height / 720.0
    bw = (float(xyxy[2]) - float(xyxy[0])) / max(sx, 1e-6)
    bh = (float(xyxy[3]) - float(xyxy[1])) / max(sy, 1e-6)
    return (34.0 <= bw <= 86.0) and (2.5 <= bh <= 20.0) and (bw / max(bh, 0.5) >= 3.0)


def is_enemy_red_hp_bar(frame_bgr: np.ndarray, xyxy: Sequence[float]) -> bool:
    """Return True if an HP bar ROI is an enemy armor HP bar (red/yellow/blue — MUST NEVER be `stu_h_bar`).

    Real Scrimmage footage confirms enemy student/mob HP bars are color-coded by armor type:
      - Light armor: crimson-red (`H <= 12 or H >= 166`, `S >= 120`, `R - G >= 45`)
      - Heavy armor: bright gold-yellow (`14 <= H <= 30`, `S >= 135`, `V >= 130`)
      - Special armor: vivid blue (`98 <= H <= 132`, `S >= 125`, `V >= 110`, `B - R >= 45`)
    Allied student `stu_h_bar` uses green fill, pure white shield, slate-gray depleted trough,
    or (only when <25% critical HP) a short left-side orange/red stub with >70% gray right trough.
    """
    h, w = frame_bgr.shape[:2]
    x1 = max(0, min(w - 1, int(round(float(xyxy[0])))))
    y1 = max(0, min(h - 1, int(round(float(xyxy[1])))))
    x2 = max(x1 + 1, min(w, int(round(float(xyxy[2])))))
    y2 = max(y1 + 1, min(h, int(round(float(xyxy[3])))))
    roi = frame_bgr[y1:y2, x1:x2]
    if roi.size == 0:
        return False
    iy1 = min(roi.shape[0] - 1, 1) if roi.shape[0] >= 4 else 0
    iy2 = max(iy1 + 1, roi.shape[0] - 1) if roi.shape[0] >= 4 else roi.shape[0]
    ix1 = min(roi.shape[1] - 1, 2) if roi.shape[1] >= 8 else 0
    ix2 = max(ix1 + 1, roi.shape[1] - 2) if roi.shape[1] >= 8 else roi.shape[1]
    inner = roi[iy1:iy2, ix1:ix2]
    if inner.size == 0:
        return False

    hsv = cv2.cvtColor(inner, cv2.COLOR_BGR2HSV)
    H, S, V = hsv[:, :, 0], hsv[:, :, 1], hsv[:, :, 2]
    B = inner[:, :, 0].astype(np.int16)
    G = inner[:, :, 1].astype(np.int16)
    R = inner[:, :, 2].astype(np.int16)

    green_mask = (H >= 32) & (H <= 96) & (S >= 110) & (V >= 65)
    if float(green_mask.mean()) >= 0.06:
        return False

    crimson_mask = ((H <= 12) | (H >= 166)) & (S >= 120) & (V >= 70) & ((R - G) >= 45) & ((R - B) >= 32)
    yellow_mask = (H >= 14) & (H <= 30) & (S >= 135) & (V >= 125) & ((R - B) >= 55) & ((G - B) >= 40)
    blue_mask = (H >= 98) & (H <= 132) & (S >= 125) & (V >= 105) & ((B - R) >= 45)
    purple_mask = (H >= 133) & (H <= 165) & (S >= 85) & (V >= 90) & ((R - G) >= 28) & ((B - G) >= 22)

    enemy_color_mask = crimson_mask | yellow_mask | blue_mask | purple_mask
    enemy_ratio = float(enemy_color_mask.mean())
    right_half = enemy_color_mask[:, enemy_color_mask.shape[1] // 2 :]
    right_enemy = float(right_half.mean()) if right_half.size > 0 else 0.0
    if enemy_ratio >= 0.22 or right_enemy >= 0.12:
        return True
    return False


def is_valid_body_geometry(xyxy: Sequence[float], width: int = 1280, height: int = 720) -> bool:
    """Enforce QA-05B_BOX_SCALE_DRIFT (20..205 x 30..245 px @ 720p, aspect 0.36..1.38)."""
    sx = width / 1280.0
    sy = height / 720.0
    bw = (float(xyxy[2]) - float(xyxy[0])) / max(sx, 1e-6)
    bh = (float(xyxy[3]) - float(xyxy[1])) / max(sy, 1e-6)
    return (20.0 <= bw <= 205.0) and (30.0 <= bh <= 245.0) and (0.36 <= (bw / max(bh, 1.0)) <= 1.38)


def is_in_static_hud(xyxy: Sequence[float], slot_count: int = 3, width: int = 1280, height: int = 720) -> bool:
    sx = width / 1280.0
    sy = height / 720.0
    cx = 0.5 * (float(xyxy[0]) + float(xyxy[2])) / max(sx, 1e-6)
    cy = 0.5 * (float(xyxy[1]) + float(xyxy[3])) / max(sy, 1e-6)
    if cy < 84.0:
        return True
    if slot_count >= 5:
        # Real 1280x720 5-slot FRR HUD: skill cards x>=752 & y>=594, COST badge x>=705 & y>=652.
        # Avoids falsely rejecting open-floor bottom-center students (e.g. Iori at cx~715, cy~610).
        if (cy > 592.0 and cx > 750.0) or (cy > 650.0 and cx > 702.0):
            return True
    else:
        # Real 1280x720 3-slot HUD: skill cards x>=820 & y>=572, COST badge x>=768 & y>=645.
        if (cy > 572.0 and cx > 818.0) or (cy > 645.0 and cx > 765.0):
            return True
    if cy > 650.0 and cx < 255.0:
        return True
    return False


def emit_shard_meta(
    meta_path: Path,
    *,
    method_id: str,
    sample_id: str,
    shard_id: str,
    source_stage: str,
    agent_id: str,
    model_name: str,
    started_at_utc: str,
    finished_at_utc: str,
    wall_elapsed_sec: float,
    net_frames_covered: int,
    visually_inspected_frames: int,
    propagated_frames: int,
    stage_timings_sec: Mapping[str, float],
    outbox_path: Optional[Path] = None,
    outbox_sha256: Optional[str] = None,
    extra: Optional[Mapping[str, Any]] = None,
) -> Dict[str, Any]:
    """Write `baas.shard_telemetry.v1` sidecar for `@supervisor` frames/hour accounting."""
    fph = round(net_frames_covered / (wall_elapsed_sec / 3600.0), 2) if wall_elapsed_sec > 0 else 0.0
    doc: Dict[str, Any] = {
        "schema_version": "baas.shard_telemetry.v1",
        "method_id": method_id,
        "sample_id": sample_id,
        "shard_id": shard_id,
        "source_stage": source_stage,
        "agent_id": agent_id,
        "model_name": model_name,
        "started_at_utc": started_at_utc,
        "finished_at_utc": finished_at_utc,
        "wall_elapsed_sec": round(float(wall_elapsed_sec), 3),
        "net_frames_covered": int(net_frames_covered),
        "visually_inspected_frames": int(visually_inspected_frames),
        "propagated_frames": int(propagated_frames),
        "frames_per_hour": fph,
        "stage_timings_sec": {k: round(float(v), 3) for k, v in stage_timings_sec.items()},
        "outbox_path": str(outbox_path) if outbox_path is not None else None,
        "outbox_sha256": outbox_sha256,
    }
    if extra:
        doc["extra"] = dict(extra)
    atomic_write_json(meta_path, doc)
    return doc


def draw_full_overlay(
    frame_bgr: np.ndarray,
    boxes: Sequence[Mapping[str, Any]],
    *,
    main_names: Sequence[str] = (),
    banner_text: str = "",
) -> np.ndarray:
    """Render clean full-resolution overlay with non-obscuring exterior labels."""
    canvas = frame_bgr.copy()
    h, w = canvas.shape[:2]
    letter_by_name = {name: chr(65 + i) for i, name in enumerate(main_names)}
    for idx, b in enumerate(boxes):
        cname = str(b.get("cls_name") or "?")
        x1, y1, x2, y2 = norm_to_xyxy(b, w, h)
        if cname == "stu_h_bar":
            color = (53, 230, 163)
            cv2.rectangle(canvas, (max(0, x1 - 1), max(0, y1 - 1)), (min(w - 1, x2 + 1), min(h - 1, y2 + 1)), color, 1)
            for tx in (x1, x2):
                cv2.line(canvas, (tx, max(0, y1 - 4)), (tx, max(0, y1 - 1)), color, 1)
                cv2.line(canvas, (tx, min(h - 1, y2 + 1)), (tx, min(h - 1, y2 + 4)), color, 1)
            pill = f"b{idx} HP"
            fs = 0.34
        else:
            is_enemy = b.get("side") == "enemy"
            if is_enemy:
                color = (165, 85, 255)
                tag = "E"
            else:
                li = main_names.index(cname) if cname in main_names else idx
                color = PALETTE_BGR[li % len(PALETTE_BGR)]
                tag = letter_by_name.get(cname, "?")
            cv2.rectangle(canvas, (x1, y1), (x2, y2), (16, 18, 24), 2)
            cv2.rectangle(canvas, (x1, y1), (x2, y2), color, 1)
            pill = f"b{idx}[{tag}] {cname[:12]}"
            fs = 0.38
        (tw, th), _ = cv2.getTextSize(pill, cv2.FONT_HERSHEY_SIMPLEX, fs, 1)
        pw, ph = tw + 6, th + 6
        px1 = int(np.clip(x1, 1, max(1, w - pw - 1)))
        py1 = max(1, y1 - ph - 2) if y1 >= ph + 3 else min(max(1, h - ph - 1), y2 + 2)
        cv2.rectangle(canvas, (px1, py1), (px1 + pw, py1 + ph), (18, 22, 28), -1)
        cv2.rectangle(canvas, (px1, py1), (px1 + pw, py1 + ph), color, 1)
        cv2.putText(canvas, pill, (px1 + 3, py1 + ph - 4), cv2.FONT_HERSHEY_SIMPLEX, fs, color, 1, cv2.LINE_AA)

    if banner_text:
        banner_h = 26
        banner = np.full((banner_h, w, 3), (20, 24, 30), dtype=np.uint8)
        cv2.putText(banner, banner_text[:155], (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (235, 240, 248), 1, cv2.LINE_AA)
        return np.vstack([banner, canvas])
    return canvas


def build_supervisor_audit_pack(
    store: Any,
    sample_id: str,
    method_id: str,
    boxes_by_frame: Mapping[int, Sequence[Mapping[str, Any]]],
    audit_frames_spec: Sequence[Tuple[int, str]],
    out_dir: Path,
    *,
    main_names: Sequence[str] = (),
    max_triplets_per_frame: int = 6,
) -> Dict[str, Any]:
    """Export full-frame overlays + 4x vernier/CLAHE triplets for `@supervisor` high-res visual audit."""
    out_dir.mkdir(parents=True, exist_ok=True)
    # Remove any stale PNGs from previous runs for this sample so audit directories stay 100% clean
    for old_png in out_dir.glob(f"{sample_id}_f*.png"):
        try:
            old_png.unlink()
        except OSError:
            pass
    items: List[Dict[str, Any]] = []
    for f_idx, reason in audit_frames_spec:
        img = store.read_frame_bgr(int(f_idx))
        if img is None:
            continue
        boxes = list(boxes_by_frame.get(int(f_idx), ()))
        hr = detect_high_risk_review_targets(img, boxes, frame_idx=int(f_idx))

        raw_path = out_dir / f"{sample_id}_f{f_idx:06d}_raw.png"
        ov_path = out_dir / f"{sample_id}_f{f_idx:06d}_overlay.png"
        write_image_fast(raw_path, img)
        ov = draw_full_overlay(
            img,
            boxes,
            main_names=main_names,
            banner_text=f"{method_id} | {sample_id} | f={f_idx} | reason={reason} | boxes={len(boxes)}",
        )
        write_image_fast(ov_path, ov)

        # Render 4x vernier + CLAHE triplets for bodies (prioritize high-risk, then all bodies up to cap)
        body_idxs = [i for i, b in enumerate(boxes) if str(b.get("cls_name")) != "stu_h_bar"]
        hr_set = set(hr.get("high_risk_box_indices") or ())
        ordered_idxs = sorted(body_idxs, key=lambda i: (0 if i in hr_set else 1, i))[:max_triplets_per_frame]
        # Also include up to 2 HP bars if present
        bar_idxs = [i for i, b in enumerate(boxes) if str(b.get("cls_name")) == "stu_h_bar"][:2]
        selected_idxs = ordered_idxs + bar_idxs

        triplets: List[Dict[str, Any]] = []
        for bi in selected_idxs:
            target = boxes[bi]
            neighbors = [b for j, b in enumerate(boxes) if j != bi]
            trip = render_edge_audit_triplet(
                img,
                target,
                neighbor_boxes=neighbors,
                frame_idx=int(f_idx),
                zoom=4,
                padding=24,
                include_ui_alerts=True,
                right_panel_mode="clahe",
                high_risk_report=hr,
            )
            t_path = out_dir / f"{sample_id}_f{f_idx:06d}_b{bi:02d}_triplet.png"
            t_path.write_bytes(trip["triplet_png"])
            triplets.append(
                {
                    "box_idx": bi,
                    "cls_name": str(target.get("cls_name") or ""),
                    "xyxy": trip["target_xyxy"],
                    "triggers": trip["high_risk_triggers"],
                    "triplet_path": str(t_path),
                }
            )
        items.append(
            {
                "frame_idx": int(f_idx),
                "reason": reason,
                "box_count": len(boxes),
                "high_risk_triggers": list(hr.get("triggered_rules") or ()),
                "raw_path": str(raw_path),
                "overlay_path": str(ov_path),
                "triplets": triplets,
            }
        )
    manifest = {
        "schema_version": "baas.supervisor_audit_pack.v1",
        "method_id": method_id,
        "sample_id": sample_id,
        "created_at_utc": utc_now_iso(),
        "audited_frames_count": len(items),
        "items": items,
    }
    manifest_path = out_dir / f"{sample_id}_audit_pack.json"
    atomic_write_json(manifest_path, manifest)
    return {"manifest_path": str(manifest_path), "items": items}
