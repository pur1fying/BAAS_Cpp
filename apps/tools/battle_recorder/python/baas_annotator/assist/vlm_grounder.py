"""Pluggable Multimodal VLM Coordinate Grounding (Gemini `box_2d`, GPT 14px-Ruler, Qwen-VL).

Implements:
1. Secure VLM Provider Configuration (`%LOCALAPPDATA%/baas-battle-annotator/config.toml`
   + env vars `GEMINI_API_KEY`, `OPENAI_API_KEY`, `BAAS_VLM_API_KEY` — secrets are
   never stored inside `<battle_root>` and never returned raw by `get_public_config()`).
2. Coordinate Profile Adapters:
   - `gemini_native_yx1000`: Gemini native `box_2d: [ymin, xmin, ymax, xmax]` in `0..1000`
     with `responseMimeType="application/json"` + `responseSchema`.
   - `gpt_ruler_xy1000`: OpenAI Vision `/chat/completions` with `14 px` exterior tick
     ruler (`0..1000` border outside the frame so `0` combat pixels are covered) and
     strict `json_schema` `[xmin, ymin, xmax, ymax]` `0..1000`.
   - `qwen_native_xy1000`: OpenAI-compatible Qwen2.5/3-VL native `[xmin, ymin, xmax, ymax]` `0..1000`.
3. Slot-Aware Combat HUD Masking (`y >= 545` skill cards + top-right Pause button + locked SoM masks).
4. Coarse-to-Fine 2-Stage `320x320` Single-Tile ROI Zoom Grounding (`0.32 px`/unit) +
   optional HSV-masked `cv2.grabCut` silhouette tightening (`IoU >= 0.72` bloom-safe gate).
"""

from __future__ import annotations

import base64
import json
import os
import re
import threading
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import httpx
import numpy as np

try:
    import tomllib  # Python 3.11+
except ImportError:  # pragma: no cover
    tomllib = None  # type: ignore[assignment]

from .schaledb import SchaleDbCatalog, get_default_schaledb
from .tracker_4dof import box_iou_norm
from .yolo_manager import default_appdata_dir

EXTERIOR_RULER_PAD_PX = 14

# Canonical student body box & review policy shared across Stage-1 and Stage-2 VLM prompts.
BODY_BOX_INCLUSION_POLICY = (
    "Canonical student body box scope: include the full visible floating Halo "
    "(including low-contrast pale-purple, pale-pink, or pale-blue halo dots and thin arcs), "
    "hair/headgear, torso/outfit/shoe soles, AND visible held weapons with protruding gun barrels. "
    "Strictly exclude stu_h_bar overhead HP bars, combat UI mood/expression speech bubbles "
    "(green/yellow/red smiley/neutral/angry face bubbles and reload magazine bubbles), "
    "damage numbers, buff/debuff icons, dark ground shadows/cast shadows, "
    "muzzle flashes/bullet tracers/skill VFX particles, and neighboring teammates."
)

OVERLAP_AND_UI_BUBBLE_POLICY = (
    "Overlap & UI bubble rule: passive box-corner overlap over a neighboring teammate or nearby "
    "speech bubble is legal ONLY when objectively required by this target's own hair, halo, or "
    "protruding gun barrel; NEVER actively expand any edge outward to trace a speech bubble's "
    "white border/tail or a neighboring teammate's silhouette."
)

FLASH_OCCLUSION_RETENTION_POLICY = (
    "Strong-flash & occlusion retention rule: keep the student box whenever any recognizable "
    "humanoid silhouette, hair, outfit, or limb contour remains visible under strong yellow/white "
    "skill flashes or glow tinting; omit/delete ONLY when 100% overexposed whiteout or 100% covered "
    "by an opaque occluder leaves zero discernible contour."
)

ANTI_ANCHORING_EDGE_PROTOCOL = (
    "Anti-anchoring 4-edge protocol: inspect unmarked raw pixels FIRST to locate the target's true "
    "4 visual extrema (Top = floating halo incl. faint pale-purple/pink/blue halo points or hair; "
    "Bottom = shoe soles excluding ground shadow; Left & Right = body, hair, and visible held "
    "weapon / protruding gun barrel), then verify T, B, L, and R independently one edge at a time "
    "against pixel ruler ticks without rubber-stamping."
)


@dataclass
class VlmProfile:
    profile_id: str
    driver: str  # "gemini" | "openai_compat" | "agent_mcp_passthrough"
    base_url: str
    model: str
    coord_profile: str  # "gemini_native_yx1000" | "gpt_ruler_xy1000" | "qwen_native_xy1000"
    api_key_env: str = ""
    api_key_local: str = ""
    timeout_s: float = 45.0
    max_concurrency: int = 4

    def resolve_api_key(self) -> str:
        if self.api_key_env:
            env_val = os.environ.get(self.api_key_env, "").strip()
            if env_val:
                return env_val
        for fallback_env in ("BAAS_VLM_API_KEY", "GEMINI_API_KEY", "OPENAI_API_KEY"):
            if self.driver == "gemini" and fallback_env == "OPENAI_API_KEY":
                continue
            if self.driver == "openai_compat" and fallback_env == "GEMINI_API_KEY":
                continue
            val = os.environ.get(fallback_env, "").strip()
            if val:
                return val
        return self.api_key_local.strip()

    def to_public_dict(self) -> Dict[str, Any]:
        key = self.resolve_api_key()
        if not key:
            hint = ""
        elif len(key) >= 8:
            hint = f"...{key[-4:]}"
        else:
            hint = "****"
        return {
            "profile_id": self.profile_id,
            "driver": self.driver,
            "base_url": self.base_url,
            "model": self.model,
            "coord_profile": self.coord_profile,
            "api_key_env": self.api_key_env,
            "key_configured": bool(key) or self.driver == "agent_mcp_passthrough",
            "masked_hint": hint,
            "timeout_s": float(self.timeout_s),
            "max_concurrency": int(self.max_concurrency),
        }


def _default_profiles() -> Dict[str, VlmProfile]:
    return {
        "gemini-flash": VlmProfile(
            profile_id="gemini-flash",
            driver="gemini",
            base_url="https://generativelanguage.googleapis.com/v1beta",
            model="gemini-2.5-flash",
            coord_profile="gemini_native_yx1000",
            api_key_env="GEMINI_API_KEY",
        ),
        "gpt-vision": VlmProfile(
            profile_id="gpt-vision",
            driver="openai_compat",
            base_url="https://api.openai.com/v1",
            model="gpt-4o",
            coord_profile="gpt_ruler_xy1000",
            api_key_env="OPENAI_API_KEY",
        ),
        "qwen-vl": VlmProfile(
            profile_id="qwen-vl",
            driver="openai_compat",
            base_url="https://dashscope.aliyuncs.com/compatible-mode/v1",
            model="qwen2.5-vl-72b-instruct",
            coord_profile="qwen_native_xy1000",
            api_key_env="BAAS_VLM_API_KEY",
        ),
    }


def _toml_escape(s: str) -> str:
    return s.replace("\\", "\\\\").replace('"', '\\"')


def _parse_simple_toml_fallback(text: str) -> Dict[str, Any]:
    """Minimal TOML reader fallback for Python 3.10 when `tomllib` is absent."""
    root: Dict[str, Any] = {}
    cur: Dict[str, Any] = root
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("[") and line.endswith("]"):
            sec = line[1:-1].strip()
            parts = [p.strip().strip('"') for p in sec.split(".")]
            cur = root
            for p in parts:
                cur = cur.setdefault(p, {})
            continue
        if "=" in line:
            k, v = line.split("=", 1)
            key = k.strip().strip('"')
            val_s = v.strip()
            if val_s.startswith('"') and val_s.endswith('"'):
                val: Any = val_s[1:-1].replace('\\"', '"').replace("\\\\", "\\")
            elif val_s.lower() in ("true", "false"):
                val = val_s.lower() == "true"
            else:
                try:
                    val = int(val_s) if "." not in val_s else float(val_s)
                except ValueError:
                    val = val_s
            cur[key] = val
    return root


class VlmConfigManager:
    """Thread-safe local VLM configuration manager backed by `config.toml`."""

    def __init__(self, appdata_dir: Path | str | None = None) -> None:
        self.appdata_dir = default_appdata_dir(appdata_dir)
        self.config_path = self.appdata_dir / "config.toml"
        self._lock = threading.Lock()
        self.active_profile: str = "gemini-flash"
        self.profiles: Dict[str, VlmProfile] = _default_profiles()
        self._load_from_disk()

    def _load_from_disk(self) -> None:
        if not self.config_path.is_file():
            return
        try:
            text = self.config_path.read_text(encoding="utf-8")
            doc = tomllib.loads(text) if tomllib is not None else _parse_simple_toml_fallback(text)
            vlm_sec = doc.get("vlm", {})
            if isinstance(vlm_sec.get("active_profile"), str) and vlm_sec["active_profile"]:
                self.active_profile = str(vlm_sec["active_profile"])
            prof_map = vlm_sec.get("profiles", {})
            if isinstance(prof_map, Mapping):
                for pid, pdata in prof_map.items():
                    if not isinstance(pdata, Mapping):
                        continue
                    base = self.profiles.get(
                        str(pid),
                        VlmProfile(
                            profile_id=str(pid),
                            driver="openai_compat",
                            base_url="https://api.openai.com/v1",
                            model="gpt-4o",
                            coord_profile="gpt_ruler_xy1000",
                        ),
                    )
                    self.profiles[str(pid)] = VlmProfile(
                        profile_id=str(pid),
                        driver=str(pdata.get("driver", base.driver)),
                        base_url=str(pdata.get("base_url", base.base_url)),
                        model=str(pdata.get("model", base.model)),
                        coord_profile=str(pdata.get("coord_profile", base.coord_profile)),
                        api_key_env=str(pdata.get("api_key_env", base.api_key_env)),
                        api_key_local=str(pdata.get("api_key_local", base.api_key_local)),
                        timeout_s=float(pdata.get("timeout_s", base.timeout_s)),
                        max_concurrency=int(pdata.get("max_concurrency", base.max_concurrency)),
                    )
        except Exception:
            pass

    def _save_to_disk_locked(self) -> None:
        self.appdata_dir.mkdir(parents=True, exist_ok=True)
        lines = [
            "# BAAS Battle Annotator Local Configuration (DO NOT COMMIT)",
            "[vlm]",
            f'active_profile = "{_toml_escape(self.active_profile)}"',
            "",
        ]
        for pid, p in sorted(self.profiles.items()):
            lines.extend(
                [
                    f'[vlm.profiles."{_toml_escape(pid)}"]',
                    f'driver = "{_toml_escape(p.driver)}"',
                    f'base_url = "{_toml_escape(p.base_url)}"',
                    f'model = "{_toml_escape(p.model)}"',
                    f'coord_profile = "{_toml_escape(p.coord_profile)}"',
                    f'api_key_env = "{_toml_escape(p.api_key_env)}"',
                    f'api_key_local = "{_toml_escape(p.api_key_local)}"',
                    f"timeout_s = {float(p.timeout_s)}",
                    f"max_concurrency = {int(p.max_concurrency)}",
                    "",
                ]
            )
        tmp = self.config_path.with_suffix(".toml.tmp")
        tmp.write_text("\n".join(lines), encoding="utf-8")
        try:
            os.chmod(tmp, 0o600)
        except OSError:
            pass
        os.replace(tmp, self.config_path)

    def get_public_config(self) -> Dict[str, Any]:
        with self._lock:
            return {
                "active_profile": self.active_profile,
                "config_path": str(self.config_path),
                "profiles": {pid: p.to_public_dict() for pid, p in sorted(self.profiles.items())},
            }

    def update_config(self, payload: Mapping[str, Any]) -> Dict[str, Any]:
        with self._lock:
            if "active_profile" in payload and payload["active_profile"]:
                self.active_profile = str(payload["active_profile"])

            # Support either `{profiles: {id: {...}}}` or flat single-profile update `{profile_id, ...}`
            updates_map: Dict[str, Mapping[str, Any]] = {}
            if isinstance(payload.get("profiles"), Mapping):
                for k, v in payload["profiles"].items():
                    if isinstance(v, Mapping):
                        updates_map[str(k)] = v
            elif any(k in payload for k in ("profile_id", "driver", "base_url", "model", "api_key", "coord_profile")):
                pid = str(payload.get("profile_id") or self.active_profile)
                updates_map[pid] = payload

            for pid, pdata in updates_map.items():
                cur = self.profiles.get(
                    pid,
                    VlmProfile(
                        profile_id=pid,
                        driver="openai_compat",
                        base_url="https://api.openai.com/v1",
                        model="gpt-4o",
                        coord_profile="gpt_ruler_xy1000",
                    ),
                )
                new_key = cur.api_key_local
                if "api_key" in pdata and pdata["api_key"] is not None:
                    new_key = str(pdata["api_key"]).strip()
                elif "clear_api_key" in pdata and pdata["clear_api_key"]:
                    new_key = ""

                driver = str(pdata.get("driver", cur.driver))
                default_coord = (
                    "gemini_native_yx1000" if driver == "gemini" else cur.coord_profile
                )
                self.profiles[pid] = VlmProfile(
                    profile_id=pid,
                    driver=driver,
                    base_url=str(pdata.get("base_url", cur.base_url)).rstrip("/"),
                    model=str(pdata.get("model", cur.model)),
                    coord_profile=str(pdata.get("coord_profile", default_coord)),
                    api_key_env=str(pdata.get("api_key_env", cur.api_key_env)),
                    api_key_local=new_key,
                    timeout_s=float(pdata.get("timeout_s", cur.timeout_s)),
                    max_concurrency=int(pdata.get("max_concurrency", cur.max_concurrency)),
                )

            self._save_to_disk_locked()
            return {
                "active_profile": self.active_profile,
                "config_path": str(self.config_path),
                "profiles": {pid: p.to_public_dict() for pid, p in sorted(self.profiles.items())},
            }

    def get_profile(self, profile_id: Optional[str] = None) -> VlmProfile:
        with self._lock:
            pid = profile_id or self.active_profile
            if pid not in self.profiles:
                raise KeyError(f"Unknown VLM profile '{pid}'. Available: {sorted(self.profiles)}")
            return self.profiles[pid]


def mask_combat_hud_for_vlm(
    frame_bgr: np.ndarray,
    slot_count: int = 3,
    locked_boxes: Sequence[Mapping[str, Any]] = (),
) -> np.ndarray:
    """Mask static 2D HUD skill cards & pause controls so VLMs never box 2D portraits."""
    out = frame_bgr.copy()
    h, w = out.shape[:2]
    # Scale mask zones proportionally if image isn't 1280x720
    sx, sy = w / 1280.0, h / 720.0
    slate = (42, 34, 30)

    # Bottom-right skill card dock + Cost bar + Speed/Auto buttons (`y >= 545`)
    hud_x1 = int(round((605 if slot_count >= 5 else 740) * sx))
    hud_y1 = int(round(545 * sy))
    cv2.rectangle(out, (hud_x1, hud_y1), (w, h), slate, -1)
    cv2.putText(
        out,
        "HUD MASKED (IGNORE)",
        (hud_x1 + 14, min(h - 12, hud_y1 + 32)),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.55,
        (135, 130, 125),
        1,
        cv2.LINE_AA,
    )

    # Top-right Pause || button & timer (`y <= 82, x >= 1185`)
    cv2.rectangle(out, (int(round(1185 * sx)), 0), (w, int(round(82 * sy))), slate, -1)

    # Optional locked boxes overlay so VLM focuses only on missing targets
    for lb in locked_boxes:
        bx1 = int(round((float(lb["cx"]) - 0.5 * float(lb["w"])) * w))
        by1 = int(round((float(lb["cy"]) - 0.5 * float(lb["h"])) * h))
        bx2 = int(round((float(lb["cx"]) + 0.5 * float(lb["w"])) * w))
        by2 = int(round((float(lb["cy"]) + 0.5 * float(lb["h"])) * h))
        cv2.rectangle(out, (bx1, by1), (bx2, by2), (60, 200, 80), 2)
        tag = f"LOCKED:{lb.get('cls_name') or lb.get('cls_id', '')}"
        cv2.putText(
            out,
            tag[:22],
            (max(2, bx1), max(14, by1 - 4)),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.44,
            (80, 235, 100),
            1,
            cv2.LINE_AA,
        )
    return out


def add_exterior_ruler_14px(
    img_bgr: np.ndarray,
    pad: int = EXTERIOR_RULER_PAD_PX,
) -> np.ndarray:
    """Add a `14 px` exterior `0..1000` tick ruler outside `img_bgr` (`0` content pixels covered)."""
    h, w = img_bgr.shape[:2]
    pw, ph = w + 2 * pad, h + 2 * pad
    canvas = np.full((ph, pw, 3), (26, 28, 34), dtype=np.uint8)
    canvas[pad : pad + h, pad : pad + w] = img_bgr
    cv2.rectangle(canvas, (pad - 1, pad - 1), (pad + w, pad + h), (150, 160, 175), 1)

    for norm_v in range(0, 1001, 100):
        px = int(round((norm_v / 1000.0) * (pw - 1)))
        py = int(round((norm_v / 1000.0) * (ph - 1)))
        cv2.line(canvas, (px, 0), (px, pad - 1), (220, 225, 235), 1)
        cv2.line(canvas, (px, pad + h), (px, ph - 1), (220, 225, 235), 1)
        cv2.line(canvas, (0, py), (pad - 1, py), (220, 225, 235), 1)
        cv2.line(canvas, (pad + w, py), (pw - 1, py), (220, 225, 235), 1)
        if 0 < norm_v < 1000:
            lbl = str(norm_v // 100)
            cv2.putText(canvas, lbl, (max(1, px - 4), pad - 3), cv2.FONT_HERSHEY_PLAIN, 0.75, (235, 235, 240), 1)
            cv2.putText(canvas, lbl, (2, min(ph - 2, py + 4)), cv2.FONT_HERSHEY_PLAIN, 0.75, (235, 235, 240), 1)
    return canvas


def parse_vlm_box_to_px(
    raw_box: Sequence[float | int],
    inner_w: int,
    inner_h: int,
    coord_profile: str,
    has_exterior_ruler: bool = False,
    pad: int = EXTERIOR_RULER_PAD_PX,
) -> Tuple[float, float, float, float]:
    """Convert normalized `0..1000` VLM box into clamped `(x1, y1, x2, y2)` pixel coordinates."""
    if len(raw_box) != 4:
        raise ValueError(f"Expected 4 coordinates, got {raw_box}")
    v0, v1, v2, v3 = (float(raw_box[0]), float(raw_box[1]), float(raw_box[2]), float(raw_box[3]))

    if coord_profile == "gemini_native_yx1000":
        ymin, xmin, ymax, xmax = v0, v1, v2, v3
    else:
        xmin, ymin, xmax, ymax = v0, v1, v2, v3

    if xmin > xmax:
        xmin, xmax = xmax, xmin
    if ymin > ymax:
        ymin, ymax = ymax, ymin

    if has_exterior_ruler:
        pw, ph = inner_w + 2 * pad, inner_h + 2 * pad
        x1 = (xmin / 1000.0) * pw - pad
        y1 = (ymin / 1000.0) * ph - pad
        x2 = (xmax / 1000.0) * pw - pad
        y2 = (ymax / 1000.0) * ph - pad
    else:
        x1 = (xmin / 1000.0) * inner_w
        y1 = (ymin / 1000.0) * inner_h
        x2 = (xmax / 1000.0) * inner_w
        y2 = (ymax / 1000.0) * inner_h

    x1 = float(np.clip(x1, 0.0, float(inner_w)))
    y1 = float(np.clip(y1, 0.0, float(inner_h)))
    x2 = float(np.clip(x2, 0.0, float(inner_w)))
    y2 = float(np.clip(y2, 0.0, float(inner_h)))
    return x1, y1, x2, y2


def compute_stage2_roi_window(
    coarse_xyxy: Tuple[float, float, float, float],
    img_w: int = 1280,
    img_h: int = 720,
    base_side: int = 320,
) -> Tuple[int, int, int]:
    """Compute square crop window `(x0, y0, side_px)` centered on `coarse_xyxy`."""
    x1, y1, x2, y2 = coarse_xyxy
    cw, ch = max(8.0, x2 - x1), max(8.0, y2 - y1)
    cx, cy = 0.5 * (x1 + x2), 0.5 * (y1 + y2)
    max_dim = max(cw, ch)
    if max_dim > 180.0:
        side = int(np.clip(round(1.8 * max_dim), base_side, min(640, img_h)))
    else:
        side = min(base_side, img_w, img_h)
    x0 = int(np.clip(round(cx - 0.5 * side), 0, max(0, img_w - side)))
    y0 = int(np.clip(round(cy - 0.5 * side), 0, max(0, img_h - side)))
    return x0, y0, side


def backproject_stage2_box_to_yolo(
    fine_raw_box: Sequence[float | int],
    roi_origin_and_side: Tuple[int, int, int],
    coord_profile: str,
    img_w: int = 1280,
    img_h: int = 720,
    has_exterior_ruler: bool = False,
    crop_canvas_size: int = 320,
) -> Tuple[float, float, float, float, Tuple[float, float, float, float]]:
    """Back-project Stage-2 `320x320` zoom crop box into full-frame `(cx, cy, w, h)` & pixel `xyxy`."""
    x0, y0, side_px = roi_origin_and_side
    fx1, fy1, fx2, fy2 = parse_vlm_box_to_px(
        fine_raw_box,
        inner_w=crop_canvas_size,
        inner_h=crop_canvas_size,
        coord_profile=coord_profile,
        has_exterior_ruler=has_exterior_ruler,
    )
    scale = float(side_px) / float(crop_canvas_size)
    gx1 = float(np.clip(x0 + fx1 * scale, 0.0, float(img_w)))
    gy1 = float(np.clip(y0 + fy1 * scale, 0.0, float(img_h)))
    gx2 = float(np.clip(x0 + fx2 * scale, 0.0, float(img_w)))
    gy2 = float(np.clip(y0 + fy2 * scale, 0.0, float(img_h)))

    cx = 0.5 * (gx1 + gx2) / img_w
    cy = 0.5 * (gy1 + gy2) / img_h
    bw = (gx2 - gx1) / img_w
    bh = (gy2 - gy1) / img_h
    return cx, cy, bw, bh, (gx1, gy1, gx2, gy2)


def tighten_box_grabcut(
    frame_bgr: np.ndarray,
    xyxy: Tuple[float, float, float, float],
    min_accept_iou: float = 0.72,
) -> Tuple[float, float, float, float]:
    """HSV-masked 3-iter `cv2.grabCut` box tightener with bloom-safe IoU fallback."""
    h, w = frame_bgr.shape[:2]
    x1, y1, x2, y2 = xyxy
    bw, bh = x2 - x1, y2 - y1
    if bw < 20.0 or bh < 24.0:
        return xyxy

    pad = 24
    rx1 = max(0, int(round(x1)) - pad)
    ry1 = max(0, int(round(y1)) - pad)
    rx2 = min(w, int(round(x2)) + pad)
    ry2 = min(h, int(round(y2)) + pad)
    roi = frame_bgr[ry1:ry2, rx1:rx2]
    rh, rw = roi.shape[:2]
    rect_x = max(1, int(round(x1)) - rx1)
    rect_y = max(1, int(round(y1)) - ry1)
    rect_w = min(rw - rect_x - 1, max(4, int(round(bw))))
    rect_h = min(rh - rect_y - 1, max(4, int(round(bh))))
    if rect_w < 8 or rect_h < 8:
        return xyxy

    mask = np.full((rh, rw), cv2.GC_BGD, dtype=np.uint8)
    mask[rect_y : rect_y + rect_h, rect_x : rect_x + rect_w] = cv2.GC_PR_FGD

    # Force overhead green/cyan HP bar pixels in upper 22% of box to background
    hsv = cv2.cvtColor(roi, cv2.COLOR_BGR2HSV)
    top_band_end = min(rh, rect_y + max(6, int(round(rect_h * 0.22))))
    hp_mask = (
        (hsv[:top_band_end, :, 0] >= 35)
        & (hsv[:top_band_end, :, 0] <= 105)
        & (hsv[:top_band_end, :, 1] >= 115)
        & (hsv[:top_band_end, :, 2] >= 145)
    )
    mask[:top_band_end, :][hp_mask] = cv2.GC_BGD

    bgd_model = np.zeros((1, 65), np.float64)
    fgd_model = np.zeros((1, 65), np.float64)
    try:
        cv2.grabCut(roi, mask, None, bgd_model, fgd_model, 3, cv2.GC_INIT_WITH_MASK)
    except cv2.error:
        return xyxy

    fg = (mask == cv2.GC_FGD) | (mask == cv2.GC_PR_FGD)
    ys, xs = np.nonzero(fg)
    if len(xs) < 30:
        return xyxy

    nx1 = float(rx1 + int(xs.min()))
    ny1 = float(ry1 + int(ys.min()))
    nx2 = float(rx1 + int(xs.max()) + 1)
    ny2 = float(ry1 + int(ys.max()) + 1)

    orig_norm = (0.5 * (x1 + x2) / w, 0.5 * (y1 + y2) / h, bw / w, bh / h)
    new_norm = (0.5 * (nx1 + nx2) / w, 0.5 * (ny1 + ny2) / h, (nx2 - nx1) / w, (ny2 - ny1) / h)
    if box_iou_norm(orig_norm, new_norm) < min_accept_iou:
        return xyxy
    return nx1, ny1, nx2, ny2


def _encode_webp_b64(img_bgr: np.ndarray, quality: int = 88) -> str:
    ok, buf = cv2.imencode(".webp", img_bgr, [cv2.IMWRITE_WEBP_QUALITY, int(quality)])
    if not ok:
        raise RuntimeError("cv2.imencode('.webp') failed.")
    return base64.b64encode(bytes(buf)).decode("ascii")


def _extract_json_dict(raw_text: str) -> Dict[str, Any]:
    txt = raw_text.strip()
    if txt.startswith("```"):
        txt = re.sub(r"^```(?:json)?\s*", "", txt)
        txt = re.sub(r"\s*```$", "", txt)
    start = txt.find("{")
    end = txt.rfind("}")
    if start >= 0 and end > start:
        txt = txt[start : end + 1]
    return json.loads(txt)


def _default_http_vlm_call(
    profile: VlmProfile,
    images_bgr: Sequence[np.ndarray],
    prompt: str,
    stage: str,
) -> Dict[str, Any]:
    """Execute real Gemini or OpenAI-compatible multimodal structured JSON call via `httpx`."""
    api_key = profile.resolve_api_key()
    if not api_key:
        raise RuntimeError(
            f"VLM profile '{profile.profile_id}' ({profile.driver}) has no API key configured. "
            f"Set {profile.api_key_env or 'BAAS_VLM_API_KEY'} or configure via /api/v1/models/vlm."
        )

    if profile.driver == "gemini":
        url = f"{profile.base_url.rstrip('/')}/models/{profile.model}:generateContent"
        parts: List[Dict[str, Any]] = []
        for im in images_bgr:
            parts.append(
                {
                    "inline_data": {
                        "mime_type": "image/webp",
                        "data": _encode_webp_b64(im),
                    }
                }
            )
        parts.append({"text": prompt})
        box_desc = "2D bounding box [ymin, xmin, ymax, xmax] normalized 0-1000."
        schema: Dict[str, Any] = {
            "type": "OBJECT",
            "properties": {
                "detections": {
                    "type": "ARRAY",
                    "items": {
                        "type": "OBJECT",
                        "properties": {
                            "class_name": {"type": "STRING"},
                            "box_2d": {
                                "type": "ARRAY",
                                "description": box_desc,
                                "items": {"type": "INTEGER"},
                            },
                            "confidence": {"type": "NUMBER"},
                        },
                        "required": ["class_name", "box_2d"],
                    },
                }
            },
            "required": ["detections"],
        }
        body = {
            "contents": [{"parts": parts}],
            "generationConfig": {
                "temperature": 0.1,
                "responseMimeType": "application/json",
                "responseSchema": schema,
            },
        }
        with httpx.Client(timeout=profile.timeout_s) as client:
            resp = client.post(url, headers={"x-goog-api-key": api_key}, json=body)
            resp.raise_for_status()
            data = resp.json()
        text = data["candidates"][0]["content"]["parts"][0]["text"]
        return _extract_json_dict(text)

    # OpenAI-compatible (`/chat/completions`)
    url = f"{profile.base_url.rstrip('/')}/chat/completions"
    content: List[Dict[str, Any]] = []
    for im in images_bgr:
        b64 = _encode_webp_b64(im)
        content.append(
            {
                "type": "image_url",
                "image_url": {"url": f"data:image/webp;base64,{b64}", "detail": "high"},
            }
        )
    content.append({"type": "text", "text": prompt})
    json_schema = {
        "name": f"baas_{stage}_boxes",
        "strict": True,
        "schema": {
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "detections": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "additionalProperties": False,
                        "properties": {
                            "class_name": {"type": "string"},
                            "box_2d": {
                                "type": "array",
                                "items": {"type": "number"},
                            },
                            "confidence": {"type": "number"},
                        },
                        "required": ["class_name", "box_2d", "confidence"],
                    },
                }
            },
            "required": ["detections"],
        },
    }
    body = {
        "model": profile.model,
        "temperature": 0.1,
        "messages": [{"role": "user", "content": content}],
        "response_format": {"type": "json_schema", "json_schema": json_schema},
    }
    with httpx.Client(timeout=profile.timeout_s) as client:
        resp = client.post(url, headers={"Authorization": f"Bearer {api_key}"}, json=body)
        resp.raise_for_status()
        data = resp.json()
    text = data["choices"][0]["message"]["content"]
    return _extract_json_dict(text)


class VlmGrounder:
    """Coarse-to-Fine 2-Stage VLM Coordinate Grounder for unseen characters, Bosses & TS vehicles."""

    def __init__(
        self,
        config_mgr: VlmConfigManager,
        schaledb: Optional[SchaleDbCatalog] = None,
        transport_fn: Optional[Callable[[VlmProfile, Sequence[np.ndarray], str, str], Dict[str, Any]]] = None,
    ) -> None:
        self.config_mgr = config_mgr
        self.schaledb = schaledb or get_default_schaledb()
        self._transport_fn = transport_fn or _default_http_vlm_call

    def ground_frame_2stage(
        self,
        frame_bgr: np.ndarray,
        *,
        target_classes: Sequence[str],
        formation: Sequence[str] = (),
        enemy_formation: Sequence[str] = (),
        has_enemy_students: bool = False,
        dataset_classes: Sequence[str] = (),
        slot_count: int = 3,
        locked_boxes: Sequence[Mapping[str, Any]] = (),
        profile_id: Optional[str] = None,
        model_override: Optional[str] = None,
        two_stage_zoom: bool = True,
        refine_grabcut: bool = False,
        formation_header_bgr: Optional[np.ndarray] = None,
        include_hp_bars: bool = False,
    ) -> List[Dict[str, Any]]:
        """Detect `target_classes` on `frame_bgr` via Stage-1 coarse + Stage-2 `320x320` ROI zoom."""
        base_prof = self.config_mgr.get_profile(profile_id)
        prof = (
            VlmProfile(
                profile_id=base_prof.profile_id,
                driver=base_prof.driver,
                base_url=base_prof.base_url,
                model=model_override,
                coord_profile=base_prof.coord_profile,
                api_key_env=base_prof.api_key_env,
                api_key_local=base_prof.api_key_local,
                timeout_s=base_prof.timeout_s,
                max_concurrency=base_prof.max_concurrency,
            )
            if model_override
            else base_prof
        )

        img_h, img_w = frame_bgr.shape[:2]
        masked = mask_combat_hud_for_vlm(frame_bgr, slot_count=slot_count, locked_boxes=locked_boxes)
        use_ruler = prof.coord_profile == "gpt_ruler_xy1000"
        stage1_img = add_exterior_ruler_14px(masked) if use_ruler else masked

        eff_has_enemy = bool(has_enemy_students) or bool(enemy_formation)
        collisions = self.schaledb.detect_alt_collisions([*formation, *enemy_formation] or target_classes)
        collision_notes = " ".join(c["hint"] for c in collisions)
        order_desc = (
            "[ymin, xmin, ymax, xmax] normalized 0..1000"
            if prof.coord_profile == "gemini_native_yx1000"
            else "[xmin, ymin, xmax, ymax] normalized 0..1000"
        )
        if target_classes:
            targets_list = list(target_classes)
        else:
            targets_list = [
                r["name"] for r in self.schaledb.resolve_formation_roles(formation) if r["role"] == "main"
            ]
            for ef in enemy_formation:
                canon_ef = self.schaledb.canonicalize_name(ef) or str(ef)
                if canon_ef and canon_ef not in targets_list:
                    targets_list.append(canon_ef)
        if include_hp_bars and "stu_h_bar" not in targets_list:
            targets_list.append("stu_h_bar")
        hp_bar_note = (
            " For 'stu_h_bar', box ONLY allied students' full outer [left_white_border..right_white_border] "
            "overhead HP bars (even if bodies are occluded by smoke); NEVER box enemy red/yellow/cyan/purple armor HP bars."
            if (include_hp_bars or "stu_h_bar" in targets_list)
            else ""
        )
        enemy_note = (
            " Enemy 3D student units on the battlefield (Scrimmage/PvP/Hard Task) MUST also be labeled "
            "with their canonical SchaleDB en_name using the same body-box rules (mirror matches allow 2 "
            "non-overlapping boxes of the same class). NEVER box non-student mobs/summons. "
            "NEVER label enemy overhead armor-colored HP bars (red/yellow/cyan/purple with left dark-blue demon-eye badge)."
            if eff_has_enemy
            else ""
        )
        stage1_prompt = (
            f"Detect ONLY visible 3D battlefield targets from this allowed list: {targets_list}. "
            f"Ignore masked HUD and green LOCKED boxes. "
            f"{BODY_BOX_INCLUSION_POLICY} {OVERLAP_AND_UI_BUBBLE_POLICY} "
            f"{FLASH_OCCLUSION_RETENTION_POLICY}{hp_bar_note}{enemy_note} {collision_notes} "
            f"Return JSON {{'detections': [{{'class_name': exact_allowed_name, 'box_2d': {order_desc}, 'confidence': 0..1}}]}}."
        )
        s1_imgs: List[np.ndarray] = (
            [formation_header_bgr, stage1_img] if formation_header_bgr is not None else [stage1_img]
        )
        s1_resp = self._transport_fn(prof, s1_imgs, stage1_prompt, "stage1_coarse")
        coarse_items = s1_resp.get("detections", []) or []

        ds_id_by_name = {str(c): idx for idx, c in enumerate(dataset_classes)}
        allowed_canon = {str(t): str(t) for t in targets_list}
        for t in targets_list:
            c = self.schaledb.canonicalize_name(t)
            if c:
                allowed_canon[c.lower()] = t
            allowed_canon[t.lower()] = t

        results: List[Dict[str, Any]] = []
        for det in coarse_items:
            raw_name = str(det.get("class_name", "")).strip()
            raw_box = det.get("box_2d")
            if not raw_name or not isinstance(raw_box, (list, tuple)) or len(raw_box) != 4:
                continue
            cname = allowed_canon.get(raw_name.lower())
            if cname is None:
                sch = self.schaledb.canonicalize_name(raw_name)
                cname = allowed_canon.get(sch.lower()) if sch else None
            if cname is None and targets_list:
                continue
            final_name = cname or raw_name

            cx1, cy1, cx2, cy2 = parse_vlm_box_to_px(
                raw_box,
                inner_w=img_w,
                inner_h=img_h,
                coord_profile=prof.coord_profile,
                has_exterior_ruler=use_ruler,
            )
            is_hbar = final_name == "stu_h_bar"
            min_w_px = 14.0 if is_hbar else 8.0
            min_h_px = 2.5 if is_hbar else 8.0
            if (cx2 - cx1) < min_w_px or (cy2 - cy1) < min_h_px:
                continue
            conf = float(det.get("confidence", 0.85))
            gx1, gy1, gx2, gy2 = cx1, cy1, cx2, cy2

            if is_hbar:
                from .hp_bar_grounder import snap_hp_bar_in_roi

                pad_x = max(16, int(round(24.0 * (img_w / 1280.0))))
                pad_y = max(10, int(round(16.0 * (img_h / 720.0))))
                rx0 = max(0, int(round(cx1)) - pad_x)
                ry0 = max(0, int(round(cy1)) - pad_y)
                rx1 = min(img_w, int(round(cx2)) + pad_x)
                ry1 = min(img_h, int(round(cy2)) + pad_y)
                snapped = snap_hp_bar_in_roi(
                    frame_bgr[ry0:ry1, rx0:rx1],
                    roi_x0=rx0,
                    roi_y0=ry0,
                    img_w=img_w,
                    img_h=img_h,
                    expected_cx_px=0.5 * (cx1 + cx2),
                    full_img_bgr=frame_bgr,
                )
                if snapped is not None:
                    sx1, sy1, sx2, sy2 = snapped["xyxy_px"]
                    gx1, gy1, gx2, gy2 = float(sx1), float(sy1), float(sx2), float(sy2)
                    conf = max(conf, float(snapped["conf"]))
            elif two_stage_zoom:
                x0, y0, side = compute_stage2_roi_window((cx1, cy1, cx2, cy2), img_w=img_w, img_h=img_h)
                crop = frame_bgr[y0 : y0 + side, x0 : x0 + side]
                crop_320 = (
                    cv2.resize(crop, (320, 320), interpolation=cv2.INTER_AREA)
                    if side != 320
                    else crop.copy()
                )
                s2_img = add_exterior_ruler_14px(crop_320) if use_ruler else crop_320
                portraits = self.schaledb.load_reference_portraits_for_name(final_name, target_height=160)
                ref_card = np.hstack(portraits) if len(portraits) > 1 else portraits[0]
                s2_prompt = (
                    f"Image 1 is the reference portrait for '{final_name}'. Image 2 is a 1:1 zoomed combat crop. "
                    f"Output tight box_2d ({order_desc}) around '{final_name}' in Image 2. "
                    f"{ANTI_ANCHORING_EDGE_PROTOCOL} {BODY_BOX_INCLUSION_POLICY} "
                    f"{OVERLAP_AND_UI_BUBBLE_POLICY} {FLASH_OCCLUSION_RETENTION_POLICY}"
                )
                s2_resp = self._transport_fn(prof, [ref_card, s2_img], s2_prompt, "stage2_zoom")
                s2_dets = s2_resp.get("detections", []) or []
                if s2_dets and isinstance(s2_dets[0].get("box_2d"), (list, tuple)) and len(s2_dets[0]["box_2d"]) == 4:
                    _, _, _, _, (fx1, fy1, fx2, fy2) = backproject_stage2_box_to_yolo(
                        s2_dets[0]["box_2d"],
                        roi_origin_and_side=(x0, y0, side),
                        coord_profile=prof.coord_profile,
                        img_w=img_w,
                        img_h=img_h,
                        has_exterior_ruler=use_ruler,
                        crop_canvas_size=320,
                    )
                    if (fx2 - fx1) >= 12.0 and (fy2 - fy1) >= 16.0:
                        gx1, gy1, gx2, gy2 = fx1, fy1, fx2, fy2
                        conf = float(s2_dets[0].get("confidence", conf))

            if refine_grabcut and not is_hbar:
                gx1, gy1, gx2, gy2 = tighten_box_grabcut(frame_bgr, (gx1, gy1, gx2, gy2))

            entry: Dict[str, Any] = {
                "cls_name": final_name,
                "cx": round(float(0.5 * (gx1 + gx2) / img_w), 6),
                "cy": round(float(0.5 * (gy1 + gy2) / img_h), 6),
                "w": round(float((gx2 - gx1) / img_w), 6),
                "h": round(float((gy2 - gy1) / img_h), 6),
                "conf": round(float(np.clip(conf, 0.05, 1.0)), 4),
            }
            if final_name in ds_id_by_name:
                entry["cls_id"] = int(ds_id_by_name[final_name])
            results.append(entry)

        if include_hp_bars:
            from .hp_bar_grounder import ground_hp_bars_on_frame

            snapped_bars = ground_hp_bars_on_frame(
                frame_bgr,
                existing_boxes=[*locked_boxes, *results],
                dataset_classes=dataset_classes,
                formation=formation,
                ally_formation=formation,
                enemy_formation=enemy_formation,
                slot_count=slot_count,
                schaledb=self.schaledb,
            )
            results.extend(snapped_bars)

        return results
