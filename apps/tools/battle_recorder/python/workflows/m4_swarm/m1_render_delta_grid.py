#!/usr/bin/env python3
"""M1/M2 High-Density Vernier Delta Grid & Selective CLAHE Triplet Renderer.

Upgrades `recheck_1226/detail.py` with SKILL.md quality guardrails:
  - Body Delta Grid: 8x6 = 48 cells/page (200x204 px/cell, up to 3.4x nearest-neighbor zoom)
    with exterior cyan box guides, 5/10/15px yellow vernier ticks (zero interior pixels covered),
    pale-gray dashed neighbor outlines, and [OVL]/[UI]/[FL] high-risk badges.
  - HP Bar Delta Grid: 7x14 = 98 cells/page (248x74 px/cell) with full-outer-border vernier guides.
  - Selective 4x 3-Panel CLAHE Triplets ONLY for high-risk targets ([FL], [UI], [OVL]).
  - Also parses compact Step 1A Keyframe Identity assignments (`assign` / `drop` / `add`) and
    body-anchors `stu_h_bar` boxes cleanly before rendering the Delta Grid.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import random
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

from common import (
    BAAS_PY_ROOT,
    BATTLE_ROOT,
    atomic_write_json,
    emit_shard_meta,
    is_enemy_red_hp_bar,
    is_in_static_hud,
    is_valid_hp_bar_geometry,
    norm_to_xyxy,
    rect_iou_xyxy,
    resolve_battle_root,
    utc_now_iso,
    write_capped_image,
    xyxy_to_norm_box,
)

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.assist import (
    AssistService,
    detect_high_risk_review_targets,
    ground_hp_bars_on_frame,
    render_edge_audit_triplet,
    snap_hp_bar_in_roi,
)
from baas_annotator.columnar_store import BattleDatasetWorkspace


def _draw_text_outline(
    img: np.ndarray,
    text: str,
    pt: Tuple[int, int],
    color: Tuple[int, int, int],
    scale: float = 0.37,
) -> None:
    cv2.putText(img, text, pt, cv2.FONT_HERSHEY_SIMPLEX, scale, (0, 0, 0), 2, cv2.LINE_AA)
    cv2.putText(img, text, pt, cv2.FONT_HERSHEY_SIMPLEX, scale, color, 1, cv2.LINE_AA)


def make_vernier_delta_cell(
    frame_bgr: np.ndarray,
    box_xyxy: Sequence[int],
    label: str,
    *,
    is_bar: bool = False,
    neighbor_xyxys: Sequence[Sequence[int]] = (),
    risk_badge: str = "",
    cell_size: Optional[Tuple[int, int]] = None,
) -> np.ndarray:
    """Render one nearest-neighbor zoomed vernier cell with exterior cyan guides & 5..25px ticks (OPT-05)."""
    x1, y1, x2, y2 = [int(v) for v in box_xyxy]
    # OPT-22: Wide-pad (`pad_x=68, pad_y=44`, 380x340 cell, +-60px ticks) is NOW the default for body cells
    # so 50+ px devil/dragon tails (Hikari/Renge), floating halos, shoes, and long gun barrels never clip out of view!
    opt22_wide = (not is_bar) and (os.environ.get("BAAS_OPT22_WIDE_PAD", "1").strip().lower() not in ("0", "false", "no"))
    if cell_size is not None:
        w_cell, h_cell = int(cell_size[0]), int(cell_size[1])
    elif opt22_wide:
        w_cell, h_cell = 380, 340
    else:
        w_cell, h_cell = (248, 74) if is_bar else (216, 220)
    hdr_h = 20 if opt22_wide else 17
    bw, bh = max(1, x2 - x1), max(1, y2 - y1)
    if is_bar:
        pad_x = pad_y = 14
    elif opt22_wide:
        pad_x, pad_y = 68, 44
    else:
        pad_x = pad_y = 30

    scale = min((w_cell - 8) / float(bw + pad_x * 2), (h_cell - hdr_h - 4) / float(bh + pad_y * 2), 3.5 if is_bar else (2.6 if opt22_wide else 2.9))
    dx = w_cell / 2.0 - 0.5 * (x1 + x2) * scale
    dy = (h_cell + hdr_h) / 2.0 - 0.5 * (y1 + y2) * scale

    mat = np.float32([[scale, 0.0, dx + (scale - 1.0) * 0.5], [0.0, scale, dy + (scale - 1.0) * 0.5]])
    cell = cv2.warpAffine(frame_bgr, mat, (w_cell, h_cell), flags=cv2.INTER_NEAREST, borderValue=(14, 16, 20))

    # Draw faint pale-gray dashed neighbor boxes BEFORE exterior target guides (non-obscuring!)
    if not is_bar and neighbor_xyxys:
        nb_col = (175, 180, 190)
        for nxy in neighbor_xyxys:
            nx1 = int(round(nxy[0] * scale + dx))
            ny1 = int(round(nxy[1] * scale + dy))
            nx2 = int(round(nxy[2] * scale + dx)) - 1
            ny2 = int(round(nxy[3] * scale + dy)) - 1
            if nx2 <= 0 or nx1 >= w_cell or ny2 <= hdr_h or ny1 >= h_cell:
                continue
            xa, xb = max(0, nx1), min(w_cell - 1, nx2)
            ya, yb = max(hdr_h, ny1), min(h_cell - 1, ny2)
            if hdr_h <= ny1 < h_cell:
                for px in range(xa, xb, 7):
                    cv2.line(cell, (px, ny1), (min(px + 3, xb), ny1), nb_col, 1)
            if hdr_h <= ny2 < h_cell:
                for px in range(xa, xb, 7):
                    cv2.line(cell, (px, ny2), (min(px + 3, xb), ny2), nb_col, 1)
            if 0 <= nx1 < w_cell:
                for py in range(ya, yb, 7):
                    cv2.line(cell, (nx1, py), (nx1, min(py + 3, yb)), nb_col, 1)
            if 0 <= nx2 < w_cell:
                for py in range(ya, yb, 7):
                    cv2.line(cell, (nx2, py), (nx2, min(py + 3, yb)), nb_col, 1)

    # Header bar
    cell[:hdr_h, :] = (20, 22, 28)
    _draw_text_outline(cell, label[:24], (3, 13), (70, 235, 255), scale=0.37)
    if risk_badge:
        bcol = (60, 120, 255) if "FL" in risk_badge else (60, 200, 255)
        (tw, _), _ = cv2.getTextSize(risk_badge, cv2.FONT_HERSHEY_SIMPLEX, 0.34, 1)
        _draw_text_outline(cell, risk_badge, (max(3, w_cell - tw - 4), 13), bcol, scale=0.34)

    # Exterior cyan boundary lines aligned to exact first & last pixel inside the half-open box [x1..x2-1]
    c_main = (240, 250, 20)
    c_tick = (70, 195, 240)
    gx1 = int(round(x1 * scale + dx))
    gy1 = int(round(y1 * scale + dy))
    gx2 = int(round(x2 * scale + dx)) - 1
    gy2 = int(round(y2 * scale + dy)) - 1

    # OPT-22: +-5..+-60px vernier ticks so long tails/weapons are accurately measurable
    tick_offs = (-15, -10, -5, 5, 10, 15) if is_bar else (
        (-60, -50, -40, -30, -20, -15, -10, -5, 5, 10, 15, 20, 30, 40, 50, 60)
        if opt22_wide
        else (-25, -20, -15, -10, -5, 5, 10, 15, 20, 25)
    )
    for anchor, sign in ((gx1, 1), (gx2, -1)):
        for off in tick_offs:
            p = int(round(anchor + off * sign * scale))
            if 1 <= p < w_cell - 1:
                tlen = 7 if abs(off) in (10, 20) else 4
                cv2.line(cell, (p, hdr_h), (p, hdr_h + tlen), c_tick, 1)
                cv2.line(cell, (p, h_cell - 1), (p, h_cell - 1 - tlen), c_tick, 1)
    for anchor, sign in ((gy1, 1), (gy2, -1)):
        for off in tick_offs:
            p = int(round(anchor + off * sign * scale))
            if hdr_h < p < h_cell - 1:
                tlen = 7 if abs(off) in (10, 20) else 4
                cv2.line(cell, (0, p), (tlen, p), c_tick, 1)
                cv2.line(cell, (w_cell - 1, p), (w_cell - 1 - tlen, p), c_tick, 1)

    # Exterior cyan guide lines (stop 2px before the box edge so interior target pixels are 100% untouched!)
    for vx in (gx1, gx2):
        if 0 <= vx < w_cell:
            if gy1 - 2 > hdr_h:
                cv2.line(cell, (vx, hdr_h), (vx, gy1 - 2), c_main, 1)
            if gy2 + 2 < h_cell - 1:
                cv2.line(cell, (vx, gy2 + 2), (vx, h_cell - 1), c_main, 1)
    for vy in (gy1, gy2):
        if hdr_h <= vy < h_cell:
            if gx1 - 2 > 0:
                cv2.line(cell, (0, vy), (gx1 - 2, vy), c_main, 1)
            if gx2 + 2 < w_cell - 1:
                cv2.line(cell, (gx2 + 2, vy), (w_cell - 1, vy), c_main, 1)

    # Subtle 1px cell separator frame
    cv2.rectangle(cell, (0, 0), (w_cell - 1, h_cell - 1), (42, 46, 56), 1)
    return cell


def build_boxes_from_step1a(
    plan_doc: Mapping[str, Any],
    step1a_doc: Mapping[str, Any],
    store: Any,
    assist: AssistService,
) -> Dict[int, List[Dict[str, Any]]]:
    """Resolve compact Step 1A keyframe assignments into full body + body-anchored HP bar boxes."""
    w, h = int(plan_doc["width"]), int(plan_doc["height"])
    letter_map: Dict[str, str] = dict(plan_doc["formation_letter_map"])
    main_names: List[str] = list(plan_doc["formation_main"])
    valid_mains = set(main_names)
    kf_by_f = {int(k["frame_idx"]): k for k in plan_doc["keyframes"]}

    def _resolve_name_and_side(tok: str) -> Tuple[str, str]:
        """Resolve token (`A..F`, `E:Name`, or canonical `en_name`) to `(cls_name, side)`."""
        t = str(tok).strip()
        side = "ally"
        if t.startswith(("E:", "enemy:")):
            side = "enemy"
            t = t.split(":", 1)[1].strip()
        if t in letter_map:
            return letter_map[t], side
        if t in valid_mains:
            return t, side
        # Allow canonical enemy student en_name on scrimmage/enemy-student battles
        if side == "enemy" or t:
            return t, side
        raise ValueError(f"Unknown student letter/name '{tok}'; allowed: {letter_map}")

    # Accept either `{"keyframes": [...]}` or `{frame_idx_str: {...}}`
    raw_items = step1a_doc.get("keyframes") if isinstance(step1a_doc, Mapping) else step1a_doc
    if isinstance(raw_items, Mapping):
        items_list = [{"frame_idx": int(k), **v} for k, v in raw_items.items()]
    else:
        items_list = list(raw_items or ())

    boxes_by_f: Dict[int, List[Dict[str, Any]]] = {}
    for item in items_list:
        f = int(item.get("frame_idx", item.get("f")))
        kf = kf_by_f.get(f)
        if kf is None:
            continue
        body_cands = kf.get("body_candidates") or []
        hp_cands = kf.get("hp_bar_candidates") or []
        drop_set = {int(i) for i in (item.get("drop") or ())}
        hp_drop_set = {int(i) for i in (item.get("hp_drop") or ())}
        assign_map = item.get("assign") or {}

        bodies: List[Dict[str, Any]] = []
        # Track `(cls_name, side)` so mirror matches allow 2 non-overlapping same-name students (ally + enemy)!
        seen_keys: set[Tuple[str, str]] = set()
        for idx_str, tok in assign_map.items():
            bi = int(idx_str)
            if bi in drop_set or not (0 <= bi < len(body_cands)):
                continue
            cname, side = _resolve_name_and_side(tok)
            key = (cname, side)
            if key in seen_keys:
                continue
            seen_keys.add(key)
            xy = [int(v) for v in body_cands[bi]["xyxy"]]
            box_d = xyxy_to_norm_box(xy, cname, w, h, conf=0.95)
            if side == "enemy":
                box_d["side"] = "enemy"
            bodies.append(box_d)

        for add_item in item.get("add") or ():
            if isinstance(add_item, Mapping):
                cname, side = _resolve_name_and_side(add_item["cls_name"])
                if add_item.get("side") == "enemy":
                    side = "enemy"
                xy = [int(v) for v in add_item["xyxy"]]
            else:
                cname, side = _resolve_name_and_side(add_item[0])
                xy = [int(v) for v in add_item[1]]
            key = (cname, side)
            if key not in seen_keys:
                seen_keys.add(key)
                box_d = xyxy_to_norm_box(xy, cname, w, h, conf=0.95)
                if side == "enemy":
                    box_d["side"] = "enemy"
                bodies.append(box_d)

        # Body-anchored HP bar snapping STRICTLY above ALLIED student bodies only (NEVER enemy red bars!)
        ally_bodies = [bd for bd in bodies if bd.get("side") != "enemy"]
        img = store.read_frame_bgr(f)
        bars: List[Dict[str, Any]] = []
        if img is not None:
            sx, sy = w / 1280.0, h / 720.0
            for bd in ally_bodies:
                x1, y1, x2, y2 = bd["xyxy"]
                cx_px = 0.5 * (x1 + x2)
                bw_px = float(x2 - x1)
                bh_ref = (y2 - y1) / sy
                half_rx = max(int(round(68.0 * sx)), int(round(0.65 * bw_px + 34.0 * sx)))
                rx0 = max(0, int(round(cx_px - half_rx)))
                rx1 = min(w, int(round(cx_px + half_rx)))
                ry0 = max(0, int(round(y1 - 38.0 * sy)))
                ry1 = min(h, int(round(y1 + min(22.0 * sy, 0.35 * (y2 - y1)))))
                if rx1 - rx0 >= int(round(46.0 * sx)) and ry1 - ry0 >= int(round(8.0 * sy)):
                    snapped = snap_hp_bar_in_roi(
                        img[ry0:ry1, rx0:rx1],
                        roi_x0=rx0,
                        roi_y0=ry0,
                        img_w=w,
                        img_h=h,
                        expected_cx_px=cx_px,
                        char_bh_ref=bh_ref,
                        min_score=0.42,
                    )
                    if snapped is not None:
                        bxy = norm_to_xyxy(snapped, w, h)
                        if (
                            is_valid_hp_bar_geometry(bxy, w, h)
                            and not is_enemy_red_hp_bar(img, bxy)
                            and not is_in_static_hud(bxy, slot_count=int(plan_doc["slot_count"]), width=w, height=h)
                        ):
                            if not any(rect_iou_xyxy(bxy, prev["xyxy"]) >= 0.32 for prev in bars):
                                bars.append(xyxy_to_norm_box(bxy, "stu_h_bar", w, h, conf=float(snapped.get("conf", 0.9))))

            # 2) Also include kept visual hp_cands (e.g. smoke-occluded ally bar with 0 body) up to main_count
            if len(bars) < len(main_names):
                for hi, hcand in enumerate(hp_cands):
                    if hi in hp_drop_set:
                        continue
                    bxy = [int(v) for v in hcand["xyxy"]]
                    if not is_valid_hp_bar_geometry(bxy, w, h) or is_enemy_red_hp_bar(img, bxy):
                        continue
                    if any(rect_iou_xyxy(bxy, prev["xyxy"]) >= 0.30 for prev in bars):
                        continue
                    if not ally_bodies or any(
                        abs(0.5 * (bxy[0] + bxy[2]) - 0.5 * (bd["xyxy"][0] + bd["xyxy"][2])) <= 72.0 * sx
                        and -48.0 * sy <= (bd["xyxy"][1] - bxy[3]) <= 30.0 * sy
                        for bd in ally_bodies
                    ):
                        bars.append(xyxy_to_norm_box(bxy, "stu_h_bar", w, h, conf=float(hcand.get("conf", 0.8))))
                    if len(bars) >= len(main_names):
                        break

        for hxy in item.get("hp_add") or ():
            bars.append(xyxy_to_norm_box([int(v) for v in hxy], "stu_h_bar", w, h, conf=0.95))

        boxes_by_f[f] = bodies + bars
    return boxes_by_f


def render_delta_grids_for_boxes(
    sample_id: str,
    boxes_by_frame: Mapping[int, Sequence[Mapping[str, Any]]],
    *,
    main_names: Sequence[str],
    out_dir: Path,
    method_id: str,
    stage_tag: str = "kf_delta",
    store: Any,
    render_high_risk_triplets: bool = True,
) -> Dict[str, Any]:
    """Render high-density vernier delta grids (body 8x6=48/page, HP 7x14=98/page) + selective CLAHE triplets."""
    started_utc = utc_now_iso()
    t0 = time.perf_counter()
    out_dir.mkdir(parents=True, exist_ok=True)
    trip_dir = out_dir / "triplets"
    if render_high_risk_triplets:
        trip_dir.mkdir(parents=True, exist_ok=True)

    letter_by_name = {nm: chr(65 + i) for i, nm in enumerate(main_names)}
    body_entries: List[Dict[str, Any]] = []
    hp_entries: List[Dict[str, Any]] = []
    body_cells: List[np.ndarray] = []
    hp_cells: List[np.ndarray] = []

    for f in sorted(boxes_by_frame.keys()):
        img = store.read_frame_bgr(int(f))
        if img is None:
            continue
        h, w = img.shape[:2]
        boxes = list(boxes_by_frame[f])
        hr = detect_high_risk_review_targets(img, boxes, frame_idx=int(f))
        targets_by_idx = {int(t["box_idx"]): t for t in (hr.get("targets") or ())}
        all_body_xyxys = [
            (bi, norm_to_xyxy(b, w, h)) for bi, b in enumerate(boxes) if str(b.get("cls_name")) != "stu_h_bar"
        ]

        for bi, b in enumerate(boxes):
            cname = str(b.get("cls_name") or "")
            xy = norm_to_xyxy(b, w, h)
            t_info = targets_by_idx.get(bi) or {}
            triggers = list(t_info.get("triggers") or ())

            # Compact risk badge for cell header
            badges: List[str] = []
            if "OPENING_OR_FLASH_FRAME" in triggers:
                badges.append("FL")
            if "UI_BUBBLE_NEAR_EDGE" in triggers:
                badges.append("UI")
            if "OVERLAP_CROWDED" in triggers:
                badges.append("OVL")
            badge_str = "/".join(badges)

            # Selective 4x CLAHE triplets ONLY for high-risk flash/UI frames (avoids 100+ redundant OVL triplets!)
            needs_triplet = ("OPENING_OR_FLASH_FRAME" in triggers) or ("UI_BUBBLE_NEAR_EDGE" in triggers)
            trip_path_str: Optional[str] = None
            if render_high_risk_triplets and needs_triplet and cname != "stu_h_bar":
                neighbors = [nb for j, nb in enumerate(boxes) if j != bi]
                trip = render_edge_audit_triplet(
                    img,
                    b,
                    neighbor_boxes=neighbors,
                    frame_idx=int(f),
                    zoom=4,
                    padding=24,
                    include_ui_alerts=True,
                    right_panel_mode="clahe",
                    high_risk_report=hr,
                )
                tp = trip_dir / f"{sample_id}_f{f:06d}_b{bi:02d}_triplet.png"
                tp.write_bytes(trip["triplet_png"])
                trip_path_str = str(tp)

            if cname == "stu_h_bar":
                n_idx = len(hp_entries)
                lbl = f"{n_idx} f{f} HP"
                cell = make_vernier_delta_cell(img, xy, lbl, is_bar=True, risk_badge=badge_str)
                hp_cells.append(cell)
                hp_entries.append(
                    {
                        "n": n_idx,
                        "frame_idx": int(f),
                        "box_idx": int(bi),
                        "cls_name": "stu_h_bar",
                        "xyxy": xy,
                        "triggers": triggers,
                        "triplet_path": trip_path_str,
                    }
                )
            else:
                n_idx = len(body_entries)
                side = "enemy" if b.get("side") == "enemy" else "ally"
                let = "E" if side == "enemy" else letter_by_name.get(cname, "?")
                short = cname[:10]
                lbl = f"{n_idx} f{f} [{let}]{short}"
                nb_xyxys = [nxy for j, nxy in all_body_xyxys if j != bi]
                cell = make_vernier_delta_cell(
                    img, xy, lbl, is_bar=False, neighbor_xyxys=nb_xyxys, risk_badge=badge_str
                )
                body_cells.append(cell)
                entry_d: Dict[str, Any] = {
                    "n": n_idx,
                    "frame_idx": int(f),
                    "box_idx": int(bi),
                    "cls_name": cname,
                    "letter": let,
                    "side": side,
                    "xyxy": xy,
                    "triggers": triggers,
                    "triplet_path": trip_path_str,
                }
                body_entries.append(entry_d)

    def _pack_pages(cells: List[np.ndarray], entries: List[Dict[str, Any]], kind: str, cols: int, rows: int) -> List[Dict[str, Any]]:
        if not cells:
            return []
        per_page = cols * rows
        ch, cw = cells[0].shape[:2]
        pages: List[Dict[str, Any]] = []
        for pi, off in enumerate(range(0, len(cells), per_page)):
            sub = cells[off : off + per_page]
            eff_rows = math.ceil(len(sub) / float(cols))
            canvas = np.full((eff_rows * ch, cols * cw, 3), (12, 14, 18), dtype=np.uint8)
            for k, im in enumerate(sub):
                r, c = divmod(k, cols)
                canvas[r * ch : (r + 1) * ch, c * cw : (c + 1) * cw] = im
            p_path = out_dir / f"{sample_id}_{stage_tag}_{kind}_p{pi:03d}.webp"
            q, sz = write_capped_image(p_path, canvas, max_bytes=620_000, qualities=(94, 88, 82, 76))
            pages.append(
                {
                    "page_idx": pi,
                    "kind": kind,
                    "path": str(p_path),
                    "n_start": off,
                    "n_end": off + len(sub) - 1,
                    "cell_count": len(sub),
                    "quality": q,
                    "bytes": sz,
                }
            )
        return pages

    # OPT-22: Low-density 4x3 = 12 body cells/page (replaces blind-spot 48/p!)
    body_pages = _pack_pages(body_cells, body_entries, "body", cols=4, rows=3)
    hp_pages = _pack_pages(hp_cells, hp_entries, "hp", cols=5, rows=8)
    elapsed = time.perf_counter() - t0
    finished_utc = utc_now_iso()

    index_doc = {
        "schema_version": "baas.delta_grid_index.v1",
        "method_id": method_id,
        "sample_id": sample_id,
        "stage_tag": stage_tag,
        "frame_count": len(boxes_by_frame),
        "body_count": len(body_entries),
        "hp_count": len(hp_entries),
        "triplet_count": sum(1 for e in body_entries if e["triplet_path"]),
        "body_pages": body_pages,
        "hp_pages": hp_pages,
        "body_entries": body_entries,
        "hp_entries": hp_entries,
        "render_elapsed_sec": round(elapsed, 3),
    }
    index_path = out_dir / f"{sample_id}_{stage_tag}_index.json"
    atomic_write_json(index_path, index_doc)

    emit_shard_meta(
        out_dir / f"{sample_id}_{stage_tag}_render.meta.json",
        method_id=method_id,
        sample_id=sample_id,
        shard_id=f"{stage_tag}_render",
        source_stage="prelabel",
        agent_id="m1_render_delta_grid",
        model_name="vernier_delta_grid_v1",
        started_at_utc=started_utc,
        finished_at_utc=finished_utc,
        wall_elapsed_sec=elapsed,
        net_frames_covered=len(boxes_by_frame),
        visually_inspected_frames=0,
        propagated_frames=0,
        stage_timings_sec={"delta_grid_render_sec": elapsed},
        extra={
            "index_path": str(index_path),
            "body_pages": len(body_pages),
            "hp_pages": len(hp_pages),
            "triplet_count": index_doc["triplet_count"],
        },
    )
    return {"index_path": str(index_path), "summary": {k: index_doc[k] for k in ("frame_count", "body_count", "hp_count", "triplet_count", "render_elapsed_sec")}, "body_pages": body_pages, "hp_pages": hp_pages}


def _allied_hp_green_ratio(im: np.ndarray, hxy: Sequence[int]) -> float:
    """OPT-15D + OPT-17: Strict allied-HP lime-green fraction inside an HP bar ROI.

    Uses tight Blue Archive allied lime-green hue (`34<=H<=68`) plus BGR dominance
    (`G-R>=8, G-B>=42`) so cyan-blue floors/lasers (`H=90..115`, e.g. Aris base_def)
    and orange-yellow fire/buff icons (`H=18..33`) score `0.000` and can NEVER pass `M4-A`.
    """
    h, w = im.shape[:2]
    x1, y1, x2, y2 = [int(v) for v in hxy]
    x1, y1 = max(0, x1 + 1), max(0, y1 + 1)
    x2, y2 = min(w, x2 - 1), min(h, y2 - 1)
    if x2 <= x1 or y2 <= y1:
        return 0.0
    roi = im[y1:y2, x1:x2]
    hsv = cv2.cvtColor(roi, cv2.COLOR_BGR2HSV)
    b = roi[:, :, 0].astype(np.int16)
    g = roi[:, :, 1].astype(np.int16)
    r = roi[:, :, 2].astype(np.int16)
    mask = (
        (hsv[:, :, 0] >= 34)
        & (hsv[:, :, 0] <= 68)
        & (hsv[:, :, 1] >= 115)
        & (hsv[:, :, 2] >= 70)
        & ((g - r) >= 8)
        & ((g - b) >= 42)
    )
    return float(mask.mean())


def _shield_above_ratio(im: np.ndarray, hxy: Sequence[int]) -> float:
    """Fraction of bright white/cyan shield-bar pixels immediately above `stu_h_bar` (`y1-7..y1-1`)."""
    h, w = im.shape[:2]
    x1, y1, x2, _y2 = [int(v) for v in hxy]
    sy0, sy1 = max(0, y1 - 7), max(1, y1 - 1)
    sx0, sx1 = max(0, x1 + 2), min(w, x2 - 2)
    if sx1 <= sx0 or sy1 <= sy0:
        return 0.0
    patch = im[sy0:sy1, sx0:sx1]
    b, g, r = patch[:, :, 0], patch[:, :, 1], patch[:, :, 2]
    mask = ((b >= 210) & (g >= 210) & (r >= 200)) | ((b >= 220) & (g >= 200) & (r >= 130))
    return float(mask.mean())


def render_m4_stratified_rest_grids(
    sample_id: str,
    rest_boxes_by_frame: Mapping[int, Sequence[Mapping[str, Any]]],
    *,
    plan_doc: Mapping[str, Any],
    tight_seeds_by_frame: Mapping[int, Sequence[Mapping[str, Any]]],
    out_dir: Path,
    method_id: str,
    stage_tag: str = "m3_rest",
    store: Any,
    render_high_risk_triplets: bool = True,
    audit_sample_frac: float = 0.15,
    audit_seed: int = 1227,
) -> Dict[str, Any]:
    """M4 (`M4-A` + `M4-B`) Rest Grid Renderer approved in `#205`:

    - M4-A (HP Auto-Pass `H_A2_hr0_ch45`): Auto-passes deterministically clean allied HP bars
      (`not wipe_carried & ex_dist>=15 & not frame_has_enemy & paired_to_ally_body & hp_score>=0.82
       & 71<=w<=75 & 7<=h<=9 & shield_above<=0.05 & n_hr==0 & hp_chord_err<=45px`), silently mixing
      a fixed-seed 15% blind audit sample into normal HP pages (ZERO hints!) for the M4-3 fuse.
    - M4-B (Zero-Blind-Skip 48/80 Dual-Density Body Grid): 100% of body cells stay visually reviewed!
      Tier 1 high-risk (`48/p, 216x220` + CLAHE triplets) covers enemy, `lk_fallback`, `wipe_carried`,
      `ex_dist<15`, `n_hr>0`, `body_h<80`, `max_sib_iou>0.15`, `hp_score<0.72`, `hp_h>=10`, `white_f>0.12`.
      Tier 2 clean HP-anchored cells pack into `80/p (10x8, 192x192 + 30px pad + 5..25px vernier)`.
    """
    from m2_hp_anchor_bootstrap import pair_bodies_to_bars_1to1

    started_utc = utc_now_iso()
    t0 = time.perf_counter()
    out_dir.mkdir(parents=True, exist_ok=True)
    # Remove any stale WebP sheets from a prior M3/M4 render in this directory
    for old_wp in out_dir.glob(f"{sample_id}_{stage_tag}_*.webp"):
        try:
            old_wp.unlink()
        except OSError:
            pass
    trip_dir = out_dir / "triplets"
    if render_high_risk_triplets:
        trip_dir.mkdir(parents=True, exist_ok=True)

    main_names = list(plan_doc["formation_main"])
    slot_count = int(plan_doc.get("slot_count") or (5 if len(main_names) >= 5 else 3))
    # M4-A FRR 5-slot foolproof guard (`#261/#262`): 6-Main FRR HP bars are 62-63px wide
    # (never 71-75px), so force M4-A auto-pass OFF on slot_count>=5 while preserving M4-B!
    allow_m4a_hp_autopass = (slot_count < 5) and (len(main_names) <= 4)
    w, h = int(plan_doc["width"]), int(plan_doc["height"])
    sx, sy = w / 1280.0, h / 720.0
    letter_by_name = {nm: chr(65 + i) for i, nm in enumerate(main_names)}

    # Noncombat boundary frames & 1-frame wipe-carried segments
    nc_bounds: List[int] = []
    for sp in plan_doc.get("noncombat_spans") or ():
        fs = [int(f) for f in sp["frame_indices"]]
        if fs:
            nc_bounds.extend([min(fs), max(fs)])

    seed_f_set = {int(k) for k in tight_seeds_by_frame.keys()}
    seg_by_f: Dict[int, Mapping[str, Any]] = {}
    wipe_carried_fs: set[int] = set()
    for seg in plan_doc.get("combat_segments") or ():
        sf0, ef0 = int(seg["start_frame"]), int(seg["end_frame"])
        if sf0 == ef0 and not any(sf0 <= bf <= ef0 for bf in seed_f_set):
            wipe_carried_fs.add(sf0)
        for kf in seg.get("keyframes") or ():
            seg_by_f[int(kf)] = seg

    # Pre-index tightened seed paired HP bars per `(cls_name, "ally")`
    seed_bar_by_tk_f: Dict[Tuple[str, str], Dict[int, List[int]]] = {}
    for sf, blist in tight_seeds_by_frame.items():
        for tk, hxy in pair_bodies_to_bars_1to1(blist, w, h).items():
            if hxy is not None:
                seed_bar_by_tk_f.setdefault(tk, {})[int(sf)] = hxy

    def _hp_chord_err(f: int, tk: Tuple[str, str], hxy: Sequence[int]) -> float:
        seg = seg_by_f.get(f)
        if seg is None:
            return 999.0
        s0, e0 = int(seg["start_frame"]), int(seg["end_frame"])
        sfs = sorted(sf for sf in seed_bar_by_tk_f.get(tk, {}).keys() if s0 <= sf <= e0)
        lo = [sf for sf in sfs if sf <= f]
        hi = [sf for sf in sfs if sf >= f]
        if not lo or not hi:
            return 999.0
        fl, fr = lo[-1], hi[0]
        hl, hr_b = seed_bar_by_tk_f[tk][fl], seed_bar_by_tk_f[tk][fr]
        al = (f - fl) / float(max(1, fr - fl))
        ecx = (1.0 - al) * 0.5 * (hl[0] + hl[2]) + al * 0.5 * (hr_b[0] + hr_b[2])
        ecy = (1.0 - al) * 0.5 * (hl[1] + hl[3]) + al * 0.5 * (hr_b[1] + hr_b[3])
        return float(np.hypot(0.5 * (hxy[0] + hxy[2]) - ecx, 0.5 * (hxy[1] + hxy[3]) - ecy))

    # First pass: evaluate gating criteria for all Rest body & HP cells
    t1_body_items: List[Dict[str, Any]] = []
    t2_body_items: List[Dict[str, Any]] = []
    hp_review_raw: List[Dict[str, Any]] = []
    hp_autopass_cands: List[Dict[str, Any]] = []

    for f in sorted(rest_boxes_by_frame.keys()):
        img = store.read_frame_bgr(int(f))
        if img is None:
            continue
        boxes = list(rest_boxes_by_frame[f])
        hr = detect_high_risk_review_targets(img, boxes, frame_idx=int(f))
        targets_by_idx = {int(t["box_idx"]): t for t in (hr.get("targets") or ())}
        paired_map = pair_bodies_to_bars_1to1(boxes, w, h)
        all_body_xyxys = [
            (bi, norm_to_xyxy(b, w, h)) for bi, b in enumerate(boxes) if str(b.get("cls_name")) != "stu_h_bar"
        ]
        frame_has_enemy = any(b.get("side") == "enemy" for b in boxes)
        ex_dist = min([abs(int(f) - nb) for nb in nc_bounds] or [999])
        is_wipe = int(f) in wipe_carried_fs

        # Snap-score every HP bar on this frame once (OPT-17: also record IoU & max-edge diff vs snapped bar!)
        hp_snap_score_by_bi: Dict[int, float] = {}
        hp_snap_iou_by_bi: Dict[int, float] = {}
        hp_snap_max_err_by_bi: Dict[int, int] = {}
        hp_bar_bi_by_tk: Dict[Tuple[str, str], int] = {}
        for bi, b in enumerate(boxes):
            if str(b.get("cls_name")) != "stu_h_bar":
                continue
            hxy = norm_to_xyxy(b, w, h)
            rx0 = max(0, hxy[0] - int(round(12 * sx)))
            rx1 = min(w, hxy[2] + int(round(12 * sx)))
            ry0 = max(0, hxy[1] - int(round(10 * sy)))
            ry1 = min(h, hxy[3] + int(round(10 * sy)))
            sn = (
                snap_hp_bar_in_roi(
                    img[ry0:ry1, rx0:rx1],
                    roi_x0=rx0,
                    roi_y0=ry0,
                    img_w=w,
                    img_h=h,
                    expected_cx_px=0.5 * (hxy[0] + hxy[2]),
                    min_score=0.30,
                )
                if (rx1 - rx0 >= 40 and ry1 - ry0 >= 8)
                else None
            )
            hp_snap_score_by_bi[bi] = float(sn.get("conf", 0.0)) if sn is not None else 0.0
            if sn is not None:
                sxy = norm_to_xyxy(sn, w, h)
                hp_snap_iou_by_bi[bi] = float(rect_iou_xyxy(hxy, sxy))
                hp_snap_max_err_by_bi[bi] = max(abs(hxy[k] - sxy[k]) for k in range(4))
            else:
                hp_snap_iou_by_bi[bi] = 0.0
                hp_snap_max_err_by_bi[bi] = 999
            for tk, phxy in paired_map.items():
                if phxy is not None and rect_iou_xyxy(hxy, phxy) >= 0.50:
                    hp_bar_bi_by_tk[tk] = bi

        for bi, b in enumerate(boxes):
            cname = str(b.get("cls_name") or "")
            xy = norm_to_xyxy(b, w, h)
            t_info = targets_by_idx.get(bi) or {}
            triggers = list(t_info.get("triggers") or ())
            badges: List[str] = []
            if "OPENING_OR_FLASH_FRAME" in triggers:
                badges.append("FL")
            if "UI_BUBBLE_NEAR_EDGE" in triggers:
                badges.append("UI")
            if "OVERLAP_CROWDED" in triggers:
                badges.append("OVL")
            badge_str = "/".join(badges)

            if cname == "stu_h_bar":
                pw, ph = xy[2] - xy[0], xy[3] - xy[1]
                sc = hp_snap_score_by_bi.get(bi, 0.0)
                sn_iou = hp_snap_iou_by_bi.get(bi, 0.0)
                sn_err = hp_snap_max_err_by_bi.get(bi, 999)
                sh_r = _shield_above_ratio(img, xy)
                strict_gr = _allied_hp_green_ratio(img, xy)
                paired_tk = next((tk for tk, hbi in hp_bar_bi_by_tk.items() if hbi == bi), None)
                ch_err = _hp_chord_err(int(f), paired_tk, xy) if paired_tk is not None else 999.0
                passes_m4a = (
                    allow_m4a_hp_autopass
                    and (not is_wipe)
                    and (ex_dist >= 15)
                    and (not frame_has_enemy)
                    and (paired_tk is not None)
                    and (sc >= 0.82)
                    and (sn_iou >= 0.55)
                    and (sn_err <= 2)
                    and (71 <= pw <= 75)
                    and (7 <= ph <= 9)
                    and (sh_r <= 0.05)
                    and (not is_enemy_red_hp_bar(img, xy))
                    and (strict_gr >= 0.12)
                    and (len(triggers) == 0)
                    and (ch_err <= 45.0)
                )
                rec = {
                    "frame_idx": int(f),
                    "box_idx": int(bi),
                    "xyxy": xy,
                    "triggers": triggers,
                    "badge_str": badge_str,
                    "hp_score": round(sc, 4),
                    "hp_chord_err": round(ch_err, 1),
                    "shield_above": round(sh_r, 4),
                }
                if passes_m4a:
                    hp_autopass_cands.append(rec)
                else:
                    hp_review_raw.append(rec)
            else:
                side = "enemy" if b.get("side") == "enemy" else "ally"
                tk = (cname, side)
                let = "E" if side == "enemy" else letter_by_name.get(cname, "?")
                bh_px = xy[3] - xy[1]
                max_sib_iou = max((rect_iou_xyxy(xy, nxy) for j, nxy in all_body_xyxys if j != bi), default=0.0)
                roi = img[xy[1] : xy[3], xy[0] : xy[2]]
                white_f = float(((roi[:, :, 0] >= 240) & (roi[:, :, 1] >= 240) & (roi[:, :, 2] >= 240)).mean()) if roi.size else 1.0
                hbi = hp_bar_bi_by_tk.get(tk)
                p_hxy = paired_map.get(tk)
                is_hp_anchored = (float(b.get("conf", 0.0)) >= 0.90) and (p_hxy is not None) and (side == "ally")
                h_sc = hp_snap_score_by_bi.get(hbi, 0.0) if hbi is not None else 0.0
                h_hpx = (p_hxy[3] - p_hxy[1]) if p_hxy is not None else 999

                # M4-B Tier 1 High-Risk criteria (`#205` approved spec!)
                is_tier1 = (
                    (side == "enemy")
                    or (not is_hp_anchored)
                    or is_wipe
                    or (ex_dist < 15)
                    or (len(triggers) > 0)
                    or (bh_px < 80)
                    or (max_sib_iou > 0.15)
                    or (h_sc < 0.72)
                    or (h_hpx >= 10)
                    or (white_f > 0.12)
                )

                needs_triplet = ("OPENING_OR_FLASH_FRAME" in triggers) or ("UI_BUBBLE_NEAR_EDGE" in triggers)
                trip_path_str: Optional[str] = None
                if render_high_risk_triplets and needs_triplet:
                    neighbors = [nb for j, nb in enumerate(boxes) if j != bi]
                    trip = render_edge_audit_triplet(
                        img,
                        b,
                        neighbor_boxes=neighbors,
                        frame_idx=int(f),
                        zoom=4,
                        padding=24,
                        include_ui_alerts=True,
                        right_panel_mode="clahe",
                        high_risk_report=hr,
                    )
                    tp = trip_dir / f"{sample_id}_f{f:06d}_b{bi:02d}_triplet.png"
                    tp.write_bytes(trip["triplet_png"])
                    trip_path_str = str(tp)

                item_d = {
                    "frame_idx": int(f),
                    "box_idx": int(bi),
                    "cls_name": cname,
                    "letter": let,
                    "side": side,
                    "xyxy": xy,
                    "triggers": triggers,
                    "badge_str": badge_str,
                    "triplet_path": trip_path_str,
                    "neighbor_xyxys": [nxy for j, nxy in all_body_xyxys if j != bi],
                    "tier": "tier1_48" if is_tier1 else "tier2_80",
                }
                if is_tier1:
                    t1_body_items.append(item_d)
                else:
                    t2_body_items.append(item_d)

    # Deterministic 15% blind audit sample from `hp_autopass_cands` (silently mixed into normal HP pages!)
    hp_autopass_cands.sort(key=lambda r: (r["frame_idx"], r["box_idx"]))
    rng = random.Random(f"{audit_seed}:{sample_id}")
    n_cands = len(hp_autopass_cands)
    n_audit = max(1, int(round(audit_sample_frac * n_cands))) if n_cands > 0 else 0
    audit_idx_set = set(rng.sample(range(n_cands), n_audit)) if n_audit > 0 else set()

    hp_final_review: List[Dict[str, Any]] = []
    hp_auto_passed: List[Dict[str, Any]] = []
    for idx_c, rec in enumerate(hp_autopass_cands):
        if idx_c in audit_idx_set:
            rec_a = dict(rec)
            rec_a["_is_m4_audit_sample"] = True
            hp_final_review.append(rec_a)
        else:
            hp_auto_passed.append(rec)
    for rec in hp_review_raw:
        rec_r = dict(rec)
        rec_r["_is_m4_audit_sample"] = False
        hp_final_review.append(rec_r)
    # Sort HP review cells chronologically by `(frame_idx, box_idx)` so 15% audit cells are indistinguishable!
    hp_final_review.sort(key=lambda r: (r["frame_idx"], r["box_idx"]))

    # Render cells with cached frames
    frame_img_cache: Dict[int, np.ndarray] = {}

    def _get_fimg(fi: int) -> np.ndarray:
        if fi not in frame_img_cache:
            im = store.read_frame_bgr(fi)
            assert im is not None
            frame_img_cache[fi] = im
        return frame_img_cache[fi]

    body_entries: List[Dict[str, Any]] = []
    t1_cells: List[np.ndarray] = []
    t2_cells: List[np.ndarray] = []
    for item in t1_body_items:
        n_idx = len(body_entries)
        lbl = f"{n_idx} f{item['frame_idx']} [{item['letter']}]{item['cls_name'][:10]}"
        cell = make_vernier_delta_cell(
            _get_fimg(item["frame_idx"]),
            item["xyxy"],
            lbl,
            is_bar=False,
            neighbor_xyxys=item["neighbor_xyxys"],
            risk_badge=item["badge_str"],
            cell_size=(380, 340),
        )
        t1_cells.append(cell)
        body_entries.append(
            {
                "n": n_idx,
                "frame_idx": item["frame_idx"],
                "box_idx": item["box_idx"],
                "cls_name": item["cls_name"],
                "letter": item["letter"],
                "side": item["side"],
                "tier": "tier1_12",
                "xyxy": item["xyxy"],
                "triggers": item["triggers"],
                "triplet_path": item["triplet_path"],
            }
        )
    for item in t2_body_items:
        n_idx = len(body_entries)
        lbl = f"{n_idx} f{item['frame_idx']} [{item['letter']}]{item['cls_name'][:11]}"
        cell = make_vernier_delta_cell(
            _get_fimg(item["frame_idx"]),
            item["xyxy"],
            lbl,
            is_bar=False,
            neighbor_xyxys=item["neighbor_xyxys"],
            risk_badge="",
            cell_size=(360, 320),
        )
        t2_cells.append(cell)
        body_entries.append(
            {
                "n": n_idx,
                "frame_idx": item["frame_idx"],
                "box_idx": item["box_idx"],
                "cls_name": item["cls_name"],
                "letter": item["letter"],
                "side": item["side"],
                "tier": "tier2_16",
                "xyxy": item["xyxy"],
                "triggers": item["triggers"],
                "triplet_path": item["triplet_path"],
            }
        )

    hp_entries: List[Dict[str, Any]] = []
    hp_cells: List[np.ndarray] = []
    hp_audit_sample_ns: List[int] = []
    for item in hp_final_review:
        n_idx = len(hp_entries)
        lbl = f"{n_idx} f{item['frame_idx']} HP"
        # ZERO special badge on audit cells — 100% blind review!
        cell = make_vernier_delta_cell(_get_fimg(item["frame_idx"]), item["xyxy"], lbl, is_bar=True, risk_badge=item["badge_str"])
        hp_cells.append(cell)
        if item.get("_is_m4_audit_sample"):
            hp_audit_sample_ns.append(n_idx)
        hp_entries.append(
            {
                "n": n_idx,
                "frame_idx": item["frame_idx"],
                "box_idx": item["box_idx"],
                "cls_name": "stu_h_bar",
                "xyxy": item["xyxy"],
                "triggers": item["triggers"],
                "triplet_path": None,
            }
        )

    def _pack_tier_pages(
        cells: List[np.ndarray],
        kind: str,
        cols: int,
        rows: int,
        *,
        start_page_idx: int = 0,
        start_n: int = 0,
        tier_tag: str = "",
    ) -> List[Dict[str, Any]]:
        if not cells:
            return []
        per_page = cols * rows
        ch, cw = cells[0].shape[:2]
        pages: List[Dict[str, Any]] = []
        for k_p, off in enumerate(range(0, len(cells), per_page)):
            pi = start_page_idx + k_p
            sub = cells[off : off + per_page]
            eff_rows = math.ceil(len(sub) / float(cols))
            canvas = np.full((eff_rows * ch, cols * cw, 3), (12, 14, 18), dtype=np.uint8)
            for k, im in enumerate(sub):
                r, c = divmod(k, cols)
                canvas[r * ch : (r + 1) * ch, c * cw : (c + 1) * cw] = im
            p_path = out_dir / f"{sample_id}_{stage_tag}_{kind}_p{pi:03d}.webp"
            q, sz = write_capped_image(p_path, canvas, max_bytes=660_000, qualities=(94, 88, 82, 76))
            p_doc: Dict[str, Any] = {
                "page_idx": pi,
                "kind": kind,
                "path": str(p_path),
                "n_start": start_n + off,
                "n_end": start_n + off + len(sub) - 1,
                "cell_count": len(sub),
                "cols": cols,
                "rows": eff_rows,
                "quality": q,
                "bytes": sz,
            }
            if tier_tag:
                p_doc["tier"] = tier_tag
            pages.append(p_doc)
        return pages

    # OPT-22: Low-density body pages (`4x3 = 12/p` high-risk, `4x4 = 16/p` standard — NEVER 48/80!)
    body_pages_t1 = _pack_tier_pages(t1_cells, "body", cols=4, rows=3, start_page_idx=0, start_n=0, tier_tag="tier1_12")
    body_pages_t2 = _pack_tier_pages(
        t2_cells, "body", cols=4, rows=4, start_page_idx=len(body_pages_t1), start_n=len(t1_cells), tier_tag="tier2_16"
    )
    body_pages = body_pages_t1 + body_pages_t2
    hp_pages = _pack_tier_pages(hp_cells, "hp", cols=5, rows=8, start_page_idx=0, start_n=0, tier_tag="hp_m4a")

    elapsed = time.perf_counter() - t0
    finished_utc = utc_now_iso()
    m4_gating = {
        "gate_spec": "M4_A_H_A2_hr0_ch45 + M4_B_dual_density_48_80",
        "body_tier1_48_count": len(t1_cells),
        "body_tier2_80_count": len(t2_cells),
        "body_tier1_pages": len(body_pages_t1),
        "body_tier2_pages": len(body_pages_t2),
        "hp_total_before_gate": len(hp_final_review) + len(hp_auto_passed),
        "hp_autopass_candidates": n_cands,
        "hp_auto_passed_count": len(hp_auto_passed),
        "hp_audit_sample_count": len(hp_audit_sample_ns),
        "hp_rendered_count": len(hp_entries),
        "hp_audit_sample_ns": hp_audit_sample_ns,
        "hp_auto_pass": [
            {
                "frame_idx": r["frame_idx"],
                "box_idx": r["box_idx"],
                "xyxy": r["xyxy"],
                "hp_score": r["hp_score"],
                "hp_chord_err": r["hp_chord_err"],
                "shield_above": r["shield_above"],
            }
            for r in hp_auto_passed
        ],
    }

    index_doc = {
        "schema_version": "baas.delta_grid_index.v1",
        "method_id": method_id,
        "sample_id": sample_id,
        "stage_tag": stage_tag,
        "frame_count": len(rest_boxes_by_frame),
        "body_count": len(body_entries),
        "hp_count": len(hp_entries),
        "triplet_count": sum(1 for e in body_entries if e["triplet_path"]),
        "m4_gating": m4_gating,
        "body_pages": body_pages,
        "hp_pages": hp_pages,
        "body_entries": body_entries,
        "hp_entries": hp_entries,
        "render_elapsed_sec": round(elapsed, 3),
    }
    index_path = out_dir / f"{sample_id}_{stage_tag}_index.json"
    atomic_write_json(index_path, index_doc)

    emit_shard_meta(
        out_dir / f"{sample_id}_{stage_tag}_render.meta.json",
        method_id=method_id,
        sample_id=sample_id,
        shard_id=f"{stage_tag}_render_m4",
        source_stage="prelabel",
        agent_id="m1_render_delta_grid",
        model_name="vernier_delta_grid_m4_stratified_v1",
        started_at_utc=started_utc,
        finished_at_utc=finished_utc,
        wall_elapsed_sec=elapsed,
        net_frames_covered=len(rest_boxes_by_frame),
        visually_inspected_frames=0,
        propagated_frames=0,
        stage_timings_sec={"delta_grid_render_sec": elapsed},
        extra={
            "index_path": str(index_path),
            "body_pages": len(body_pages),
            "body_tier1_pages": len(body_pages_t1),
            "body_tier2_pages": len(body_pages_t2),
            "hp_pages": len(hp_pages),
            "hp_auto_passed_count": len(hp_auto_passed),
            "hp_audit_sample_count": len(hp_audit_sample_ns),
            "triplet_count": index_doc["triplet_count"],
        },
    )
    return {
        "index_path": str(index_path),
        "summary": {k: index_doc[k] for k in ("frame_count", "body_count", "hp_count", "triplet_count", "render_elapsed_sec")},
        "m4_gating_summary": {k: v for k, v in m4_gating.items() if k not in ("hp_auto_pass", "hp_audit_sample_ns")},
        "body_pages": body_pages,
        "hp_pages": hp_pages,
    }


def main() -> int:
    p = argparse.ArgumentParser(description="Resolve Step 1A keyframe identities and render high-density vernier delta grids.")
    p.add_argument("--plan-json", type=Path, required=True)
    p.add_argument("--step1a-json", type=Path, default=None, help="Compact Step 1A identity assignment JSON.")
    p.add_argument("--boxes-json", type=Path, default=None, help="Alternative: direct {frame_idx: [boxes]} JSON.")
    p.add_argument("--out-dir", type=Path, required=True)
    p.add_argument("--battle-root", type=Path, default=None, help="Read-only battle dataset root (default: BAAS_BATTLE_ROOT > plan_doc > D:).")
    p.add_argument("--stage-tag", default="kf_delta")
    p.add_argument("--no-triplets", action="store_true", default=False)
    ns = p.parse_args()

    plan_doc = json.loads(ns.plan_json.read_text(encoding="utf-8"))
    sid = str(plan_doc["sample_id"])
    method_id = str(plan_doc.get("method_id") or "M1_kf_track")
    eff_battle_root = resolve_battle_root(ns.battle_root, plan_doc=plan_doc)
    ws = BattleDatasetWorkspace(eff_battle_root)
    assist = AssistService(battle_root=eff_battle_root)
    try:
        store = ws.get_sample_store(sid)
        if ns.step1a_json is not None:
            step1a_doc = json.loads(ns.step1a_json.read_text(encoding="utf-8"))
            boxes_by_f = build_boxes_from_step1a(plan_doc, step1a_doc, store, assist)
            atomic_write_json(ns.out_dir / f"{sid}_step1a_boxes.json", {str(k): v for k, v in sorted(boxes_by_f.items())})
        elif ns.boxes_json is not None:
            raw = json.loads(ns.boxes_json.read_text(encoding="utf-8"))
            boxes_by_f = {int(k): v for k, v in raw.items()}
        else:
            raise ValueError("Provide either --step1a-json or --boxes-json.")

        res = render_delta_grids_for_boxes(
            sid,
            boxes_by_f,
            main_names=plan_doc["formation_main"],
            out_dir=ns.out_dir,
            method_id=method_id,
            stage_tag=ns.stage_tag,
            store=store,
            render_high_risk_triplets=not ns.no_triplets,
        )
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0
    finally:
        ws.close_all()


if __name__ == "__main__":
    raise SystemExit(main())
