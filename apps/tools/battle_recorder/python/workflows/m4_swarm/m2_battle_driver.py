#!/usr/bin/env python3
"""Turnkey 22-Battle M2 & M3 (Tight-Seed-First) Campaign Driver (`m2_battle_driver.py`).

Zero-friction CLI automating every mechanical transition for ANY full 90s battle:
  [M2 Mode — Direct Bootstrap -> Full Delta Grid]
    1. `merge-step2a`: merges `*_m2_s*_boot.json` -> `m2_hp_anchor_bootstrap` -> OPT-05 Delta Grids.
    2. `make-verify`:  merges Step 2B `*_delta_edits.json` -> Red-Old vs Cyan-New Blind Verify Grids.
    3. `finalize`:     `m1_verify_applier` + 8-worker OPT-07v2 `m1_propagate_and_audit`.

  [M3 Mode — Tight-Seed-First: Tighten 16-25 Seeds FIRST, Propagate Exact Tight Scale, Zero-Edit Skip Rest!]
    1. `m3-seed-grid`:      merges `*_m2_s*_boot.json` -> renders tiny 1-2 page OPT-05 grid for SEEDS ONLY.
    2. `m3-bootstrap-rest`: applies `*_m3_seed_edits.json` to tighten seeds to <=1px -> runs
                            `m2_hp_anchor_bootstrap` -> renders OPT-05 Delta Grid for NON-SEED KFs ONLY
                            (where 70-85% of bodies inherit <=1-2px tight fit -> zero-output skip!).
    3. `m3-make-verify`:    unifies seed + rest edits into one combined base/index/edits triple ->
                            renders compact Red-Old vs Cyan-New Blind Verify Grid (only edited cells!).
    4. `m3-finalize`:       `m1_verify_applier` + 8-worker OPT-07v2 `m1_propagate_and_audit`.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

from common import (
    BATTLE_ROOT,
    WORK_ROOT,
    atomic_write_json,
    is_enemy_red_hp_bar,
    is_in_static_hud,
    is_valid_hp_bar_geometry,
    lint_direction_sign_contradictions,
    norm_to_xyxy,
    rect_iou_xyxy,
    resolve_battle_root,
    resolve_work_root,
    xyxy_to_norm_box,
)


def _merge_boot_shards(sample_id: str, search_dirs: Sequence[Path], out_merged: Path) -> Tuple[Dict[str, Any], int]:
    shard_files: List[Path] = []
    for d in search_dirs:
        if d.is_dir():
            shard_files.extend(sorted(d.glob(f"{sample_id}__m2_s*_boot.json")))
            shard_files.extend(sorted(d.glob(f"{sample_id}__m3_s*_boot.json")))
    # Deduplicate by resolved path
    seen: set[Path] = set()
    uniq: List[Path] = []
    for p in shard_files:
        rp = p.resolve()
        if rp not in seen:
            seen.add(rp)
            uniq.append(p)
    if not uniq:
        for d in search_dirs:
            for nm in (f"{sample_id}__m2_boot.json", f"{sample_id}__m3_boot.json"):
                cand = d / nm
                if cand.is_file():
                    uniq.append(cand)
                    break
    if not uniq:
        raise FileNotFoundError(f"No Step 2A/3A boot shards found for {sample_id} in {[str(x) for x in search_dirs]}")

    merged_kfs: Dict[int, Dict[str, Any]] = {}
    confirmed_spans: set[int] = set()
    for sf in uniq:
        doc = json.loads(sf.read_text(encoding="utf-8"))
        for sp in doc.get("confirmed_noncombat_spans") or ():
            confirmed_spans.add(int(sp))
        raw_kfs = doc.get("keyframes") if isinstance(doc, dict) else doc
        if isinstance(raw_kfs, dict):
            for k, v in raw_kfs.items():
                merged_kfs[int(k)] = {"f": int(k), **v}
        else:
            for item in raw_kfs or ():
                f = int(item.get("frame_idx", item.get("f")))
                merged_kfs[f] = dict(item)

    merged_doc = {
        "sample_id": sample_id,
        "confirmed_noncombat_spans": sorted(confirmed_spans),
        "source_shards": [p.name for p in uniq],
        "keyframes": [merged_kfs[f] for f in sorted(merged_kfs.keys())],
    }
    atomic_write_json(out_merged, merged_doc)
    return merged_doc, len(uniq)


def _apply_delta_edits_with_adds(
    base_boxes: Mapping[int, Sequence[Mapping[str, Any]]],
    delta_index: Mapping[str, Any],
    delta_edits: Mapping[str, Any],
    width: int = 1280,
    height: int = 720,
) -> Dict[int, List[Dict[str, Any]]]:
    """Apply `body_edits`, `hp_edits`, and `extra_adds` onto `base_boxes`."""
    from m1_propagate_and_audit import _apply_delta_edits_to_boxes

    applied = _apply_delta_edits_to_boxes(base_boxes, delta_index, delta_edits, width=width, height=height)
    for add_item in delta_edits.get("extra_adds") or ():
        af = int(add_item.get("frame_idx", add_item.get("f", -1)))
        if af < 0:
            continue
        cname = str(add_item["cls_name"]).strip()
        side = "enemy" if add_item.get("side") == "enemy" else "ally"
        if cname.startswith(("E:", "enemy:")):
            side = "enemy"
            cname = cname.split(":", 1)[1].strip()
        axy = [int(v) for v in add_item["xyxy"]]
        nb = xyxy_to_norm_box(axy, cname, width, height, conf=0.98)
        if side == "enemy":
            nb["side"] = "enemy"
        applied.setdefault(af, []).append(nb)
    return applied


def _sample_dirs(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    work_root: Optional[Path] = None,
) -> Dict[str, Path]:
    eff_work_root = resolve_work_root(work_root)
    s_dir = campaign_root / sample_id
    outbox_dir = eff_work_root / "outbox" / method_id
    ver_dir = eff_work_root / "verified" / method_id
    outbox_dir.mkdir(parents=True, exist_ok=True)
    ver_dir.mkdir(parents=True, exist_ok=True)
    return {
        "work_root": eff_work_root,
        "s_dir": s_dir,
        "plan": s_dir / f"{sample_id}_stage0_plan.json",
        "m2_manifest": s_dir / f"{sample_id}_m2_manifest.json",
        # M2 paths
        "boot_merged": outbox_dir / f"{sample_id}__m2_boot_merged.json",
        "kf_boxes": s_dir / f"{sample_id}_m2_kf_boxes.json",
        "delta_dir": s_dir / "delta_grid",
        "delta_index": s_dir / "delta_grid" / f"{sample_id}_m2_delta_index.json",
        "delta_edits_merged": outbox_dir / f"{sample_id}__m2_delta_edits.json",
        "verify_dir": s_dir / "verify_grid",
        "verify_index": s_dir / "verify_grid" / f"{sample_id}_verify_index.json",
        "verdicts": ver_dir / f"{sample_id}__m2_verify_verdicts.json",
        "final_kf_boxes": s_dir / f"{sample_id}_m2_final_kf_boxes.json",
        "verified_jsonl": ver_dir / f"{sample_id}__m2_verified.jsonl",
        "outbox_jsonl": outbox_dir / f"{sample_id}__m2_final.jsonl",
        "audit_dir": s_dir / "supervisor_audit_final",
        # M3 Tight-Seed-First isolated paths
        "m3_boot_merged": outbox_dir / f"{sample_id}__m3_boot_merged.json",
        "m3_seed_raw": s_dir / f"{sample_id}_m3_seed_raw.json",
        "m3_seed_grid_dir": s_dir / "m3_seed_grid",
        "m3_seed_index": s_dir / "m3_seed_grid" / f"{sample_id}_m3_seed_index.json",
        "m3_seed_edits": outbox_dir / f"{sample_id}__m3_seed_edits.json",
        "m3_tight_seeds": s_dir / f"{sample_id}_m3_tight_seeds.json",
        "m3_all_kf_boxes": s_dir / f"{sample_id}_m3_all_kf_boxes.json",
        "m3_rest_grid_dir": s_dir / "m3_rest_grid",
        "m3_rest_index": s_dir / "m3_rest_grid" / f"{sample_id}_m3_rest_index.json",
        "m3_rest_edits": outbox_dir / f"{sample_id}__m3_rest_edits.json",
        "m3_comb_base": s_dir / f"{sample_id}_m3_combined_base_boxes.json",
        "m3_comb_index": s_dir / f"{sample_id}_m3_combined_delta_index.json",
        "m3_comb_edits": outbox_dir / f"{sample_id}__m3_combined_delta_edits.json",
        "m3_verify_dir": s_dir / "m3_verify_grid",
        "m3_verify_index": s_dir / "m3_verify_grid" / f"{sample_id}_verify_index.json",
        "m3_verdicts": ver_dir / f"{sample_id}__m3_verify_verdicts.json",
        "m3_final_kf_boxes": s_dir / f"{sample_id}_m3_final_kf_boxes.json",
        "m3_verified_jsonl": ver_dir / f"{sample_id}__m3_verified.jsonl",
        "m3_outbox_jsonl": outbox_dir / f"{sample_id}__m3_final.jsonl",
        "m3_audit_dir": s_dir / "m3_supervisor_audit_final",
    }


# ---------------------------------------------------------------------------
# M2 Commands
# ---------------------------------------------------------------------------


def cmd_merge_step2a(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
) -> Dict[str, Any]:
    from baas_annotator.assist import AssistService
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from m1_render_delta_grid import build_boxes_from_step1a, render_delta_grids_for_boxes
    from m2_hp_anchor_bootstrap import bootstrap_keyframes_via_hp_anchor

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    eff_work_root = paths["work_root"]
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8"))
    plan_mid = str(plan_doc.get("method_id") or "").strip()
    search_dirs = [eff_work_root / "outbox" / method_id, eff_work_root / "outbox" / "M2_hp_anchor"]
    if plan_mid:
        search_dirs.append(eff_work_root / "outbox" / plan_mid)
    merged_doc, n_shards = _merge_boot_shards(
        sample_id,
        search_dirs,
        paths["boot_merged"],
    )
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    ws = BattleDatasetWorkspace(eff_battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        assist = AssistService(eff_battle_root)
        resolved = build_boxes_from_step1a(plan_doc, merged_doc, store, assist)
    finally:
        ws.close_all()

    seed_resolved_path = paths["kf_boxes"].with_name(paths["kf_boxes"].stem + "_seed_resolved.json")
    atomic_write_json(seed_resolved_path, {str(k): v for k, v in sorted(resolved.items())})

    boot_res = bootstrap_keyframes_via_hp_anchor(
        paths["plan"],
        seed_resolved_path,
        paths["kf_boxes"],
        battle_root=eff_battle_root,
        method_id=method_id,
    )

    all_kf_boxes = {int(k): v for k, v in json.loads(paths["kf_boxes"].read_text(encoding="utf-8")).items()}
    ws = BattleDatasetWorkspace(eff_battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        dg_res = render_delta_grids_for_boxes(
            sample_id,
            all_kf_boxes,
            main_names=plan_doc["formation_main"],
            out_dir=paths["delta_dir"],
            method_id=method_id,
            stage_tag="m2_delta",
            store=store,
            render_high_risk_triplets=True,
        )
    finally:
        ws.close_all()

    return {
        "status": "ok",
        "mode": "M2",
        "sample_id": sample_id,
        "merged_boot_shards": n_shards,
        "bootstrap_kfs_merged": len(merged_doc["keyframes"]),
        "confirmed_noncombat_spans": merged_doc["confirmed_noncombat_spans"],
        "bootstrap": boot_res,
        "delta_grid": dg_res,
    }


def cmd_make_verify(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
) -> Dict[str, Any]:
    from m1_verify_grid import build_verify_grids

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    eff_work_root = paths["work_root"]
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8")) if paths["plan"].is_file() else None
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    outbox_dir = eff_work_root / "outbox" / method_id
    edit_files = sorted(outbox_dir.glob(f"{sample_id}__m2_s*_delta_edits.json"))
    if edit_files:
        body_edits: List[Any] = []
        hp_edits: List[Any] = []
        extra_adds: List[Any] = []
        for ef in edit_files:
            doc = json.loads(ef.read_text(encoding="utf-8"))
            body_edits.extend(doc.get("body_edits") or ())
            hp_edits.extend(doc.get("hp_edits") or ())
            extra_adds.extend(doc.get("extra_adds") or ())
        atomic_write_json(
            paths["delta_edits_merged"],
            {
                "sample_id": sample_id,
                "source_shards": [p.name for p in edit_files],
                "body_edits": body_edits,
                "hp_edits": hp_edits,
                "extra_adds": extra_adds,
            },
        )
    elif not paths["delta_edits_merged"].is_file():
        raise FileNotFoundError(f"No delta_edits found for {sample_id} in {outbox_dir}")

    return build_verify_grids(
        sample_id,
        paths["delta_index"],
        paths["delta_edits_merged"],
        paths["verify_dir"],
        battle_root=eff_battle_root,
        method_id=method_id,
    )


def cmd_finalize(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
    workers: int = 8,
    det_fusion: bool = False,
) -> Dict[str, Any]:
    from m1_propagate_and_audit import run_propagate_and_audit
    from m1_verify_applier import apply_verified_deltas

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8")) if paths["plan"].is_file() else None
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    va_res = apply_verified_deltas(
        paths["kf_boxes"],
        paths["delta_index"],
        paths["delta_edits_merged"],
        paths["verify_index"],
        paths["verdicts"],
        paths["final_kf_boxes"],
        paths["verified_jsonl"],
        method_id=method_id,
    )
    confirmed_spans: Optional[List[int]] = None
    if paths["boot_merged"].is_file():
        bm = json.loads(paths["boot_merged"].read_text(encoding="utf-8"))
        raw_cs = bm.get("confirmed_noncombat_spans")
        if isinstance(raw_cs, list) and len(raw_cs) > 0:
            confirmed_spans = [int(x) for x in raw_cs]
    prop_res = run_propagate_and_audit(
        paths["plan"],
        paths["final_kf_boxes"],
        outbox_path=paths["outbox_jsonl"],
        audit_dir=paths["audit_dir"],
        battle_root=eff_battle_root,
        noncombat_confirmed_spans=confirmed_spans,
        method_id=method_id,
        workers=workers,
        det_fusion=det_fusion,
    )
    return {"status": "ok", "mode": "M2", "sample_id": sample_id, "verify_apply": va_res, "propagate": prop_res}


# ---------------------------------------------------------------------------
# M3 Commands (Tight-Seed-First!)
# ---------------------------------------------------------------------------


def cmd_m3_seed_grid(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """M3 Step 1: Resolve bootstrap shards and render a tiny 1-2 page OPT-05 grid for SEEDS ONLY."""
    from baas_annotator.assist import AssistService
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from m1_render_delta_grid import build_boxes_from_step1a, render_delta_grids_for_boxes

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    eff_work_root = paths["work_root"]
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8"))
    plan_mid = str(plan_doc.get("method_id") or "").strip()
    search_dirs = [eff_work_root / "outbox" / method_id, eff_work_root / "outbox" / "M2_hp_anchor"]
    if plan_mid:
        search_dirs.append(eff_work_root / "outbox" / plan_mid)
    merged_doc, n_shards = _merge_boot_shards(
        sample_id,
        search_dirs,
        paths["m3_boot_merged"],
    )
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    ws = BattleDatasetWorkspace(eff_battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        assist = AssistService(eff_battle_root)
        resolved = build_boxes_from_step1a(plan_doc, merged_doc, store, assist)
        atomic_write_json(paths["m3_seed_raw"], {str(k): v for k, v in sorted(resolved.items())})
        dg_res = render_delta_grids_for_boxes(
            sample_id,
            resolved,
            main_names=plan_doc["formation_main"],
            out_dir=paths["m3_seed_grid_dir"],
            method_id=method_id,
            stage_tag="m3_seed",
            store=store,
            render_high_risk_triplets=True,
        )
    finally:
        ws.close_all()

    return {
        "status": "ok",
        "mode": "M3_seed_grid",
        "sample_id": sample_id,
        "merged_boot_shards": n_shards,
        "seed_frames": len(resolved),
        "expected_out_seed_edits": str(paths["m3_seed_edits"]),
        "seed_delta_grid": dg_res,
    }


def cmd_m3_bootstrap_rest(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
    m4_gated: bool = False,
) -> Dict[str, Any]:
    """M3/M4 Step 2: Apply seed-tighten edits -> HP-anchor bootstrap ALL KFs -> render Rest Delta Grid (M3 or M4 gated)."""
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from m1_render_delta_grid import render_delta_grids_for_boxes, render_m4_stratified_rest_grids
    from m2_hp_anchor_bootstrap import bootstrap_keyframes_via_hp_anchor

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8"))
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    w, h = int(plan_doc["width"]), int(plan_doc["height"])

    seed_raw = {int(k): v for k, v in json.loads(paths["m3_seed_raw"].read_text(encoding="utf-8")).items()}
    seed_idx = json.loads(paths["m3_seed_index"].read_text(encoding="utf-8"))
    seed_edits = json.loads(paths["m3_seed_edits"].read_text(encoding="utf-8"))
    seed_sign_warnings = lint_direction_sign_contradictions(seed_edits)

    tight_seeds = _apply_delta_edits_with_adds(seed_raw, seed_idx, seed_edits, width=w, height=h)
    atomic_write_json(paths["m3_tight_seeds"], {str(k): v for k, v in sorted(tight_seeds.items())})

    boot_res = bootstrap_keyframes_via_hp_anchor(
        paths["plan"],
        paths["m3_tight_seeds"],
        paths["m3_all_kf_boxes"],
        battle_root=eff_battle_root,
        method_id=method_id,
    )

    all_kf = {int(k): v for k, v in json.loads(paths["m3_all_kf_boxes"].read_text(encoding="utf-8")).items()}
    seed_f_set = set(seed_raw.keys())
    rest_kf = {f: boxes for f, boxes in sorted(all_kf.items()) if f not in seed_f_set}

    ws = BattleDatasetWorkspace(eff_battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        if m4_gated:
            rest_dg = render_m4_stratified_rest_grids(
                sample_id,
                rest_kf,
                plan_doc=plan_doc,
                tight_seeds_by_frame=tight_seeds,
                out_dir=paths["m3_rest_grid_dir"],
                method_id=method_id,
                stage_tag="m3_rest",
                store=store,
                render_high_risk_triplets=True,
            )
        else:
            rest_dg = render_delta_grids_for_boxes(
                sample_id,
                rest_kf,
                main_names=plan_doc["formation_main"],
                out_dir=paths["m3_rest_grid_dir"],
                method_id=method_id,
                stage_tag="m3_rest",
                store=store,
                render_high_risk_triplets=True,
            )
    finally:
        ws.close_all()

    return {
        "status": "ok",
        "mode": "M4_bootstrap_rest_gated" if m4_gated else "M3_bootstrap_rest",
        "sample_id": sample_id,
        "tight_seed_frames": len(tight_seeds),
        "rest_kf_frames": len(rest_kf),
        "expected_out_rest_edits": str(paths["m3_rest_edits"]),
        "seed_direction_lint_warnings": seed_sign_warnings,
        "bootstrap": boot_res,
        "rest_delta_grid": rest_dg,
    }


def _scan_opt18_hp_alarms(
    sample_id: str,
    post_boxes_by_f: Mapping[int, Sequence[Optional[Mapping[str, Any]]]],
    *,
    battle_root: Path,
    slot_count: int = 3,
    width: int = 1280,
    height: int = 720,
) -> List[Dict[str, Any]]:
    """OPT-18 (2-second full-KF HP pixel self-check): inspect EVERY non-None KF `stu_h_bar`
    (including `zero_edit`, `M4-A` auto-pass, and already-edited bars) for:
      1. `OPT18_SHIFT`: `snap_hp_bar_in_roi(expected_cx_px=None)` finds a clean non-sibling allied
         green bar (`strict_g >= 0.12`) with `IoU < 0.55` and `(|dx| >= 5 or |dy| >= 4)`.
      2. `OPT18_ZERO_GREEN`: strict allied lime-green fraction `< 0.05` (catches off-target bubbles/buffs).
    """
    from baas_annotator.assist import snap_hp_bar_in_roi
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from m1_render_delta_grid import _allied_hp_green_ratio
    import cv2
    import numpy as np

    sx, sy = width / 1280.0, height / 720.0
    alarms: List[Dict[str, Any]] = []
    ws = BattleDatasetWorkspace(battle_root)
    try:
        store = ws.get_sample_store(sample_id)
        for fi in sorted(post_boxes_by_f.keys()):
            blist = post_boxes_by_f[fi]
            bars: List[Tuple[int, List[int]]] = []
            for bi, b in enumerate(blist):
                if b is not None and str(b.get("cls_name")) == "stu_h_bar":
                    bars.append((bi, norm_to_xyxy(b, width, height)))
            if not bars:
                continue
            img = store.read_frame_bgr(int(fi))
            if img is None:
                continue

            for bi, xy in bars:
                strict_g = _allied_hp_green_ratio(img, xy)
                # Loose green (handles translucent blue-shield hex barrier tinting green toward cyan-green)
                ix1, iy1 = max(0, xy[0] + 1), max(0, xy[1] + 1)
                ix2, iy2 = min(width, xy[2] - 1), min(height, xy[3] - 1)
                if ix2 > ix1 and iy2 > iy1:
                    iroi = img[iy1:iy2, ix1:ix2]
                    ihsv = cv2.cvtColor(iroi, cv2.COLOR_BGR2HSV)
                    ib = iroi[:, :, 0].astype(np.int16)
                    ig = iroi[:, :, 1].astype(np.int16)
                    ir = iroi[:, :, 2].astype(np.int16)
                    loose_g = float(
                        ((ihsv[:, :, 0] >= 34) & (ihsv[:, :, 0] <= 78) & (ihsv[:, :, 1] >= 75) & (ihsv[:, :, 2] >= 70) & ((ig - ir) >= 10) & ((ig - ib) >= 18)).mean()
                    )
                else:
                    loose_g = 0.0
                other_bars = [oxy for obi, oxy in bars if obi != bi]
                rx0 = max(0, xy[0] - int(round(28 * sx)))
                rx1 = min(width, xy[2] + int(round(28 * sx)))
                ry0 = max(0, xy[1] - int(round(22 * sy)))
                ry1 = min(height, xy[3] + int(round(22 * sy)))
                sxy: Optional[List[int]] = None
                s_gr = 0.0
                if (rx1 - rx0) >= 44 and (ry1 - ry0) >= 10:
                    sn = snap_hp_bar_in_roi(
                        img[ry0:ry1, rx0:rx1],
                        roi_x0=rx0,
                        roi_y0=ry0,
                        img_w=width,
                        img_h=height,
                        expected_cx_px=None,
                        min_score=0.45,
                    )
                    if sn is not None:
                        cand = norm_to_xyxy(sn, width, height)
                        c_gr = _allied_hp_green_ratio(img, cand)
                        max_snap_w = int(round((68 if slot_count >= 5 else 84) * sx))
                        if (
                            is_valid_hp_bar_geometry(cand, width, height)
                            and (int(cand[2] - cand[0]) <= max_snap_w)
                            and c_gr >= 0.12
                            and not is_enemy_red_hp_bar(img, cand)
                            and not is_in_static_hud(cand, slot_count=slot_count, width=width, height=height)
                            and not any(rect_iou_xyxy(cand, ob) >= 0.30 for ob in other_bars)
                        ):
                            sxy = cand
                            s_gr = c_gr

                shift_alarm = False
                shift_subreason: Optional[str] = None
                dx_px, dy_px, iou_sn = 0, 0, 1.0
                if sxy is not None:
                    iou_sn = float(rect_iou_xyxy(xy, sxy))
                    dx_px = int(round(0.5 * (sxy[0] + sxy[2]) - 0.5 * (xy[0] + xy[2])))
                    dy_px = int(round(0.5 * (sxy[1] + sxy[3]) - 0.5 * (xy[1] + xy[3])))
                    cur_w = int(xy[2] - xy[0])
                    sw = int(sxy[2] - sxy[0])
                    min_snap_w = 56 if slot_count >= 5 else 68
                    # #524 golden FP guard: legit low-HP/shield full-width bar where snap only grabbed left green stub
                    is_low_hp_stub_fp = (abs(xy[0] - sxy[0]) <= 4) and (abs(xy[3] - sxy[3]) <= 3) and (sw < cur_w - 6)
                    edge_shift = (abs(xy[0] - sxy[0]) >= 5) or (abs(xy[3] - sxy[3]) >= 4) or (abs(dx_px) >= 5) or (abs(dy_px) >= 4)
                    if (
                        (not is_low_hp_stub_fp)
                        and iou_sn < 0.55
                        and edge_shift
                        and (strict_g < 0.45 or s_gr > strict_g + 0.10)
                        and (sw >= min_snap_w or strict_g < 0.12)
                    ):
                        shift_alarm = True
                    else:
                        # OPT-18D (#547): allied HP always drains right-to-left, so a left-shifted damaged bar
                        # can keep high overall strict_g (excluding right trough) while leaving a zero-green gap
                        # [xy[0]..sxy[0]] >= 10px on the left! Catch it without inflating FRR 60-63px bars.
                        dl_x1 = int(sxy[0] - xy[0])
                        min_lshf_w = 48 if slot_count >= 5 else 54
                        if (
                            (not is_low_hp_stub_fp)
                            and dl_x1 >= 10
                            and sw >= min_lshf_w
                            and s_gr >= 0.35
                            and abs(int(sxy[3]) - int(xy[3])) <= 4
                        ):
                            gy1 = max(xy[1], xy[3] - 8) if (xy[3] - xy[1]) >= 12 else xy[1]
                            gap_g = _allied_hp_green_ratio(img, [xy[0], gy1, sxy[0], xy[3]])
                            gsub = img[max(0, gy1):min(height, xy[3]), max(0, xy[0]):min(width, sxy[0])]
                            if gsub.size:
                                ghsv = cv2.cvtColor(gsub, cv2.COLOR_BGR2HSV)
                                white_frac = float(((ghsv[:, :, 1] <= 45) & (ghsv[:, :, 2] >= 185)).mean())
                            else:
                                white_frac = 0.0
                            if gap_g < 0.06 and (dl_x1 >= 14 or white_frac < 0.45):
                                # Preserve full bar width when snap only grabbed low-HP green stub on the right
                                if cur_w >= min_snap_w and sw < cur_w - 4:
                                    prop_w = min(cur_w, 63) if slot_count >= 5 else min(cur_w, 74)
                                    prop_xy = [sxy[0], sxy[1], min(width, sxy[0] + prop_w), sxy[3]]
                                    if not any(rect_iou_xyxy(prop_xy, ob) >= 0.30 for ob in other_bars):
                                        sxy = prop_xy
                                        dx_px = int(round(0.5 * (sxy[0] + sxy[2]) - 0.5 * (xy[0] + xy[2])))
                                        iou_sn = float(rect_iou_xyxy(xy, sxy))
                                shift_alarm = True
                                shift_subreason = "left_shift_asymmetric_drain"
                        if (not shift_alarm) and sw < min_snap_w:
                            sxy = None

                zgrn_alarm = (strict_g < 0.05) and (loose_g < 0.38)
                if shift_alarm or zgrn_alarm:
                    rec = {
                        "frame_idx": int(fi),
                        "box_idx": int(bi),
                        "cur_xyxy": xy,
                        "reason": "OPT18_SHIFT" if shift_alarm else "OPT18_ZERO_GREEN",
                        "strict_green": round(strict_g, 4),
                        "snap_xyxy": sxy if shift_alarm else (sxy if (sxy is not None and rect_iou_xyxy(xy, sxy) < 0.80) else None),
                        "snap_green": round(s_gr, 4),
                        "snap_iou": round(iou_sn, 3),
                        "dx_px": dx_px,
                        "dy_px": dy_px,
                    }
                    if shift_subreason is not None:
                        rec["subreason"] = shift_subreason
                    alarms.append(rec)
    finally:
        ws.close_all()
    return alarms


def _scan_opt19_body_alarms(
    post_boxes_by_f: Mapping[int, Sequence[Optional[Mapping[str, Any]]]],
    *,
    width: int = 1280,
    height: int = 720,
) -> List[Dict[str, Any]]:
    """OPT-19 (<0.2s pure-Python full-KF body self-check): inspect EVERY non-None KF body
    (including `zero_edit` bodies that bypassed `verify_body`) for:
      1. `OPT19_NOHP` (ally only, `not enemy`): when frame has >=2 allied HPs, no overhead HP bar
         within `-20 <= by1 - hy2 <= 65` and `|bcx - hcx| <= 32px`.
      2. `OPT19_TINY` (all bodies incl. Scrimmage `E:`): `w < 0.62*med_w` or `h < 0.62*med_h`
         or `area < 0.45*med_area` (for classes with >=3 KF boxes).
      3. `OPT19_SPIKE` (all bodies incl. Scrimmage `E:`): single-KF jump/swap spike
         `d(prev,cur) > 38 & d(cur,next) > 38 & d(prev,next) < 38` within `dt <= 50` frames.
    """
    import math
    import statistics

    sx, sy = width / 1280.0, height / 720.0
    frame_bodies: Dict[int, List[Tuple[int, str, bool, List[int]]]] = {}
    frame_hps: Dict[int, List[List[int]]] = {}
    stats_by_cls: Dict[Tuple[str, bool], List[Tuple[float, float, float]]] = {}
    track_by_cls: Dict[Tuple[str, bool], List[Tuple[int, int, List[int], float, float]]] = {}

    for fi in sorted(post_boxes_by_f.keys()):
        blist = post_boxes_by_f[fi]
        bs: List[Tuple[int, str, bool, List[int]]] = []
        hs: List[List[int]] = []
        cls_counts: Dict[Tuple[str, bool], int] = {}
        for bi, b in enumerate(blist):
            if b is None:
                continue
            cname = str(b.get("cls_name") or "")
            xy = norm_to_xyxy(b, width, height)
            if cname == "stu_h_bar":
                hs.append(xy)
            else:
                is_en = (b.get("side") == "enemy") or cname.startswith("E:")
                bs.append((bi, cname, is_en, xy))
                ckey = (cname, is_en)
                cls_counts[ckey] = cls_counts.get(ckey, 0) + 1
                bw = float(max(1, xy[2] - xy[0]))
                bh = float(max(1, xy[3] - xy[1]))
                stats_by_cls.setdefault(ckey, []).append((bw, bh, bw * bh))
        frame_bodies[int(fi)] = bs
        frame_hps[int(fi)] = hs
        # Only track single-instance classes per frame for spike detection (safe on mirror matches)
        for bi, cname, is_en, xy in bs:
            ckey = (cname, is_en)
            if cls_counts.get(ckey, 0) == 1:
                track_by_cls.setdefault(ckey, []).append(
                    (int(fi), int(bi), xy, 0.5 * (xy[0] + xy[2]), 0.5 * (xy[1] + xy[3]))
                )

    med_by_cls: Dict[Tuple[str, bool], Tuple[float, float, float]] = {}
    for ckey, vals in stats_by_cls.items():
        if len(vals) >= 3:
            med_by_cls[ckey] = (
                float(statistics.median(v[0] for v in vals)),
                float(statistics.median(v[1] for v in vals)),
                float(statistics.median(v[2] for v in vals)),
            )

    reasons_by_f_bi: Dict[Tuple[int, int], List[str]] = {}
    meta_by_f_bi: Dict[Tuple[int, int], Dict[str, Any]] = {}

    def _add(fi: int, bi: int, cname: str, is_en: bool, xy: List[int], reason: str, detail: Dict[str, Any]) -> None:
        k = (fi, bi)
        rl = reasons_by_f_bi.setdefault(k, [])
        if reason not in rl:
            rl.append(reason)
        m = meta_by_f_bi.setdefault(
            k,
            {
                "frame_idx": fi,
                "box_idx": bi,
                "cls_name": cname,
                "is_enemy": is_en,
                "cur_xyxy": xy,
                "reasons": rl,
            },
        )
        m.update(detail)

    # 1) NOHP (ally only) + TINY (all classes)
    for fi in sorted(frame_bodies.keys()):
        hs = frame_hps[fi]
        for bi, cname, is_en, xy in frame_bodies[fi]:
            bw = float(max(1, xy[2] - xy[0]))
            bh = float(max(1, xy[3] - xy[1]))
            barea = bw * bh
            bcx = 0.5 * (xy[0] + xy[2])
            by1 = float(xy[1])
            if (not is_en) and len(hs) >= 2:
                cands = [hxy for hxy in hs if (-20.0 * sy) <= (by1 - float(hxy[3])) <= (65.0 * sy)]
                min_dx = min((abs(bcx - 0.5 * (hxy[0] + hxy[2])) for hxy in cands), default=9999.0)
                if (not cands) or min_dx > 32.0 * sx:
                    _add(fi, bi, cname, is_en, xy, "OPT19_NOHP", {"hp_min_dx": round(min_dx, 1)})
            ckey = (cname, is_en)
            if ckey in med_by_cls:
                mw, mh, ma = med_by_cls[ckey]
                if bw < 0.62 * mw or bh < 0.62 * mh or barea < 0.45 * ma:
                    _add(
                        fi,
                        bi,
                        cname,
                        is_en,
                        xy,
                        "OPT19_TINY",
                        {"w_ratio": round(bw / max(1.0, mw), 2), "h_ratio": round(bh / max(1.0, mh), 2), "area_ratio": round(barea / max(1.0, ma), 2)},
                    )

    # 2) SPIKE (all classes)
    for (cname, is_en), pts in track_by_cls.items():
        for i in range(1, len(pts) - 1):
            fp, _bp, _xyp, cxp, cyp = pts[i - 1]
            fc, bc, xyc, cxc, cyc = pts[i]
            fn, _bn, _xyn, cxn, cyn = pts[i + 1]
            if (fn - fp) <= 50:
                d_pc = math.hypot(cxc - cxp, cyc - cyp)
                d_cn = math.hypot(cxn - cxc, cyn - cyc)
                d_pn = math.hypot(cxn - cxp, cyn - cyp)
                if d_pc > 38.0 * sx and d_cn > 38.0 * sx and d_pn < 38.0 * sx:
                    _add(
                        fc,
                        bc,
                        cname,
                        is_en,
                        xyc,
                        "OPT19_SPIKE",
                        {"spike_d_pc": round(d_pc, 1), "spike_d_cn": round(d_cn, 1), "spike_d_pn": round(d_pn, 1)},
                    )

    prio = ("OPT19_SPIKE", "OPT19_TINY", "OPT19_NOHP")
    alarms: List[Dict[str, Any]] = []
    for k in sorted(meta_by_f_bi.keys()):
        m = meta_by_f_bi[k]
        rl = m["reasons"]
        badge = next((p for p in prio if p in rl), rl[0])
        m["badge"] = badge
        m["reason"] = badge
        alarms.append(m)
    return alarms


def _compute_post_edit_slots(
    comb_base: Mapping[int, Sequence[Mapping[str, Any]]],
    comb_index: Mapping[str, Any],
    comb_edits: Mapping[str, Any],
    *,
    width: int = 1280,
    height: int = 720,
) -> Dict[int, List[Optional[Dict[str, Any]]]]:
    """Apply `comb_edits` onto `comb_base` while preserving original `box_idx` slots (`None` for dropped)."""
    out: Dict[int, List[Optional[Dict[str, Any]]]] = {
        int(f): [dict(b) for b in blist] for f, blist in comb_base.items()
    }
    for kind, key in (("body", "body_edits"), ("hp", "hp_edits")):
        by_n = {int(e["n"]): e for e in (comb_index.get(f"{kind}_entries") or ())}
        for ed in comb_edits.get(key) or ():
            if isinstance(ed, Mapping):
                n_v = int(ed["n"])
                is_drop = str(ed.get("op") or "").strip().lower() in ("drop", "del", "delete")
                dxy = [0, 0, 0, 0] if is_drop else [int(v) for v in ed.get("dxyxy", [0, 0, 0, 0])]
            else:
                n_v = int(ed[0])
                is_drop = isinstance(ed[1], str) and ed[1].strip().lower() in ("drop", "del", "delete")
                dxy = [0, 0, 0, 0] if is_drop else [int(ed[1]), int(ed[2]), int(ed[3]), int(ed[4])]
            ent = by_n.get(n_v)
            if ent is None:
                continue
            fi, bi = int(ent["frame_idx"]), int(ent["box_idx"])
            if fi not in out or not (0 <= bi < len(out[fi])) or out[fi][bi] is None:
                continue
            if is_drop:
                out[fi][bi] = None
            else:
                cur = out[fi][bi]
                assert cur is not None
                ox = norm_to_xyxy(cur, width, height)
                nx = [
                    max(0, min(width - 2, ox[0] + dxy[0])),
                    max(0, min(height - 2, ox[1] + dxy[1])),
                    max(2, min(width, ox[2] + dxy[2])),
                    max(2, min(height, ox[3] + dxy[3])),
                ]
                nb = xyxy_to_norm_box(nx, cur["cls_name"], width, height, conf=float(cur.get("conf", 0.98)))
                if cur.get("side") == "enemy":
                    nb["side"] = "enemy"
                out[fi][bi] = nb
    return out


def cmd_m3_make_verify(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """M3 Step 3: Unify seed + rest base/index/edits -> OPT-18 full-KF HP self-check -> render 40/p Blind Verify Grid."""
    from m1_verify_grid import build_verify_grids

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8")) if paths["plan"].is_file() else None
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    w = int((plan_doc or {}).get("width", 1280))
    h = int((plan_doc or {}).get("height", 720))
    slot_count = int((plan_doc or {}).get("slot_count", 3))
    seed_raw = {int(k): v for k, v in json.loads(paths["m3_seed_raw"].read_text(encoding="utf-8")).items()}
    all_kf = {int(k): v for k, v in json.loads(paths["m3_all_kf_boxes"].read_text(encoding="utf-8")).items()}
    seed_idx = json.loads(paths["m3_seed_index"].read_text(encoding="utf-8"))
    rest_idx = json.loads(paths["m3_rest_index"].read_text(encoding="utf-8"))
    seed_edits = json.loads(paths["m3_seed_edits"].read_text(encoding="utf-8"))
    rest_edits = json.loads(paths["m3_rest_edits"].read_text(encoding="utf-8"))

    # Combined base boxes: pre-edit seeds on seed frames + tight-propagated boxes on rest frames
    comb_base: Dict[int, List[Dict[str, Any]]] = {}
    for f, blist in sorted(all_kf.items()):
        comb_base[f] = seed_raw[f] if f in seed_raw else blist
    atomic_write_json(paths["m3_comb_base"], {str(k): v for k, v in sorted(comb_base.items())})

    # Re-index rest entries after seed entries with zero `n` collision
    b_off = len(seed_idx.get("body_entries") or ())
    h_off = len(seed_idx.get("hp_entries") or ())
    comb_body_entries = list(seed_idx.get("body_entries") or ())
    for e in rest_idx.get("body_entries") or ():
        ne = dict(e)
        ne["n"] = int(e["n"]) + b_off
        comb_body_entries.append(ne)
    comb_hp_entries = list(seed_idx.get("hp_entries") or ())
    for e in rest_idx.get("hp_entries") or ():
        ne = dict(e)
        ne["n"] = int(e["n"]) + h_off
        comb_hp_entries.append(ne)

    def _shift_edit_n(ed: Any, off: int) -> Any:
        if isinstance(ed, dict):
            d = dict(ed)
            d["n"] = int(d["n"]) + off
            return d
        lst = list(ed)
        lst[0] = int(lst[0]) + off
        return lst

    comb_edits = {
        "sample_id": sample_id,
        "body_edits": list(seed_edits.get("body_edits") or ())
        + [_shift_edit_n(e, b_off) for e in (rest_edits.get("body_edits") or ())],
        "hp_edits": list(seed_edits.get("hp_edits") or ())
        + [_shift_edit_n(e, h_off) for e in (rest_edits.get("hp_edits") or ())],
        "extra_adds": list(seed_edits.get("extra_adds") or ()) + list(rest_edits.get("extra_adds") or ()),
    }

    # OPT-18A: Chinese direction-word vs `[dl,dt,dr,db]` sign-contradiction linter!
    sign_warnings = lint_direction_sign_contradictions(comb_edits)
    alarm_badges: Dict[str, Dict[int, str]] = {"body": {}, "hp": {}}
    for sw in sign_warnings:
        alarm_badges[sw["kind"]][int(sw["n"])] = "SIGN?"

    # OPT-18B: 2-second full-KF HP pixel self-check across ALL KFs (edited + zero_edit + M4-A auto-pass!)
    comb_index = {
        "schema_version": "baas.m3_combined_delta_index.v1",
        "sample_id": sample_id,
        "method_id": method_id,
        "body_entries": comb_body_entries,
        "hp_entries": comb_hp_entries,
    }
    post_slots = _compute_post_edit_slots(comb_base, comb_index, comb_edits, width=w, height=h)
    opt18_alarms = _scan_opt18_hp_alarms(
        sample_id, post_slots, battle_root=eff_battle_root, slot_count=slot_count, width=w, height=h
    )

    hp_n_by_f_bi: Dict[Tuple[int, int], int] = {
        (int(e["frame_idx"]), int(e["box_idx"])): int(e["n"]) for e in comb_hp_entries
    }
    edited_hp_ns: set[int] = set()
    for ed in comb_edits["hp_edits"]:
        edited_hp_ns.add(int(ed["n"]) if isinstance(ed, Mapping) else int(ed[0]))

    opt18_meta_by_n: Dict[int, Dict[str, Any]] = {}
    opt18_injected_snap = 0
    opt18_injected_audit = 0
    opt18_flagged_existing = 0

    for al in opt18_alarms:
        fi, bi = int(al["frame_idx"]), int(al["box_idx"])
        key = (fi, bi)
        orig_box = comb_base[fi][bi]
        orig_xy = norm_to_xyxy(orig_box, w, h)
        if key in hp_n_by_f_bi:
            cn = hp_n_by_f_bi[key]
        else:
            # Was an M4-A auto-passed bar (absent from hp_entries) -> materialize entry cleanly!
            cn = len(comb_hp_entries)
            comb_hp_entries.append(
                {
                    "n": cn,
                    "frame_idx": fi,
                    "box_idx": bi,
                    "cls_name": "stu_h_bar",
                    "xyxy": orig_xy,
                    "triggers": ["OPT18_M4A_INJECTED"],
                    "triplet_path": None,
                }
            )
            hp_n_by_f_bi[key] = cn

        opt18_meta_by_n[cn] = al
        if cn in edited_hp_ns:
            # Already edited by annotator, yet STILL triggers OPT-18 -> red alarm header!
            alarm_badges["hp"][cn] = "OPT18!"
            opt18_flagged_existing += 1
        else:
            # Unedited (`zero_edit` or `M4-A` auto-pass) -> force-inject into verify_hp!
            sxy = al.get("snap_xyxy")
            if sxy is not None:
                dxy = [int(sxy[k]) - int(orig_xy[k]) for k in range(4)]
                comb_edits["hp_edits"].append([cn, dxy[0], dxy[1], dxy[2], dxy[3], "OPT18_SHIFT_ALARM"])
                alarm_badges["hp"][cn] = "OPT18_SNAP"
                opt18_injected_snap += 1
            else:
                comb_edits["hp_edits"].append([cn, 0, 0, 0, 0, "OPT18_ZERO_GREEN"])
                alarm_badges["hp"][cn] = "OPT18_0GRN"
                opt18_injected_audit += 1
            edited_hp_ns.add(cn)

    # OPT-19: <0.2s full-KF body self-check (catches zero_edit swaps, empty-floor drifts, tiny slivers & ghosts!)
    opt19_alarms = _scan_opt19_body_alarms(post_slots, width=w, height=h)
    body_n_by_f_bi: Dict[Tuple[int, int], int] = {
        (int(e["frame_idx"]), int(e["box_idx"])): int(e["n"]) for e in comb_body_entries
    }
    edited_body_ns: set[int] = set()
    for ed in comb_edits["body_edits"]:
        edited_body_ns.add(int(ed["n"]) if isinstance(ed, Mapping) else int(ed[0]))

    opt19_meta_by_n: Dict[int, Dict[str, Any]] = {}
    opt19_injected_zero_edit = 0
    opt19_flagged_existing = 0
    main_names = list((plan_doc or {}).get("formation_main") or ())
    letter_by_cls = {name: chr(ord("A") + idx) for idx, name in enumerate(main_names)}

    for al in opt19_alarms:
        fi, bi = int(al["frame_idx"]), int(al["box_idx"])
        key = (fi, bi)
        orig_box = comb_base[fi][bi]
        orig_xy = norm_to_xyxy(orig_box, w, h)
        if key in body_n_by_f_bi:
            cn = body_n_by_f_bi[key]
        else:
            cn = len(comb_body_entries)
            cname = str(orig_box.get("cls_name") or "")
            new_ent: Dict[str, Any] = {
                "n": cn,
                "frame_idx": fi,
                "box_idx": bi,
                "cls_name": cname,
                "letter": "E" if (orig_box.get("side") == "enemy" or cname.startswith("E:")) else letter_by_cls.get(cname, "?"),
                "xyxy": orig_xy,
                "triggers": [al["badge"]],
                "triplet_path": None,
            }
            if orig_box.get("side") == "enemy":
                new_ent["side"] = "enemy"
            comb_body_entries.append(new_ent)
            body_n_by_f_bi[key] = cn

        opt19_meta_by_n[cn] = al
        if cn in edited_body_ns:
            if cn not in alarm_badges["body"]:
                alarm_badges["body"][cn] = al["badge"]
            opt19_flagged_existing += 1
        else:
            comb_edits["body_edits"].append([cn, 0, 0, 0, 0, al["badge"]])
            alarm_badges["body"][cn] = al["badge"]
            edited_body_ns.add(cn)
            opt19_injected_zero_edit += 1

    atomic_write_json(paths["m3_comb_index"], comb_index)
    atomic_write_json(paths["m3_comb_edits"], comb_edits)

    # M4-3 Circuit-Breaker Fuse: audit the silent 15% HP blind sample if `m4_gating` was enabled!
    m4_fuse_report: Optional[Dict[str, Any]] = None
    m4_gate = rest_idx.get("m4_gating")
    if isinstance(m4_gate, Mapping) and m4_gate.get("hp_audit_sample_ns"):
        audit_ns = {int(n) for n in m4_gate["hp_audit_sample_ns"]}
        audit_dels: List[int] = []
        audit_gt4: List[Tuple[int, int]] = []
        for ed in rest_edits.get("hp_edits") or ():
            if isinstance(ed, Mapping):
                en = int(ed["n"])
                is_drop = str(ed.get("op") or "").strip().lower() in ("drop", "del", "delete")
                dxy = [0, 0, 0, 0] if is_drop else [int(v) for v in ed.get("dxyxy", [0, 0, 0, 0])]
            else:
                en = int(ed[0])
                is_drop = isinstance(ed[1], str) and ed[1].strip().lower() in ("drop", "del", "delete")
                dxy = [0, 0, 0, 0] if is_drop else [int(ed[1]), int(ed[2]), int(ed[3]), int(ed[4])]
            if en not in audit_ns:
                continue
            if is_drop:
                audit_dels.append(en)
            else:
                m_delta = max(abs(v) for v in dxy)
                if m_delta > 4:
                    audit_gt4.append((en, m_delta))
        gt4_rate = len(audit_gt4) / float(max(1, len(audit_ns)))
        fuse_triggered = (len(audit_dels) >= 1) or (gt4_rate > 0.08)
        m4_fuse_report = {
            "audit_sample_count": len(audit_ns),
            "hp_auto_passed_count": int(m4_gate.get("hp_auto_passed_count", 0)),
            "audit_dels_count": len(audit_dels),
            "audit_dels_ns": audit_dels,
            "audit_gt4_count": len(audit_gt4),
            "audit_gt4_rate": round(gt4_rate, 4),
            "audit_gt4_details": audit_gt4,
            "fuse_triggered": fuse_triggered,
            "verdict": "FUSE_TRIPPED_FALLBACK_TO_FULL_M3_HP" if fuse_triggered else "PASS",
        }

    vg_res = build_verify_grids(
        sample_id,
        paths["m3_comb_index"],
        paths["m3_comb_edits"],
        paths["m3_verify_dir"],
        battle_root=eff_battle_root,
        method_id=method_id,
        alarm_badges_by_kind_n=alarm_badges,
        opt18_alarms_meta=opt18_meta_by_n,
        opt19_alarms_meta=opt19_meta_by_n,
    )
    vg_res["opt18_self_check"] = {
        "total_hp_alarms": len(opt18_alarms),
        "injected_zero_edit_or_m4a_snap": opt18_injected_snap,
        "injected_zero_edit_or_m4a_audit": opt18_injected_audit,
        "flagged_existing_edits": opt18_flagged_existing,
        "direction_sign_warnings": sign_warnings,
    }
    vg_res["opt19_self_check"] = {
        "total_body_alarms": len(opt19_alarms),
        "injected_zero_edit_body_audit": opt19_injected_zero_edit,
        "flagged_existing_body_edits": opt19_flagged_existing,
        "by_reason": {
            "OPT19_SPIKE": sum(1 for a in opt19_alarms if "OPT19_SPIKE" in a["reasons"]),
            "OPT19_TINY": sum(1 for a in opt19_alarms if "OPT19_TINY" in a["reasons"]),
            "OPT19_NOHP": sum(1 for a in opt19_alarms if "OPT19_NOHP" in a["reasons"]),
        },
    }
    if m4_fuse_report is not None:
        vg_res["m4_audit_fuse"] = m4_fuse_report
    return vg_res


def cmd_opt18_scan(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """Standalone 2-second OPT-18 full-KF HP scan on an already-verified or finalized battle.

    If `alarms > 0`, also emits a crisp 40-cell/page `[OPT18_SHIFT_ALARM]` micro-verify grid
    into `<s_dir>/m3_verify_grid/` so a verifier can inspect & adjudicate in seconds!
    """
    import math
    import numpy as np
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from common import write_capped_image
    from m1_verify_applier import apply_verified_deltas
    from m1_verify_grid import make_compare_cell

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8")) if paths["plan"].is_file() else None
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    w = int((plan_doc or {}).get("width", 1280))
    h = int((plan_doc or {}).get("height", 720))
    slot_count = int((plan_doc or {}).get("slot_count", 3))

    # Resolve best available KF state: finalized -> post-verdict preview -> post-comb-edits
    source_tag = ""
    if paths["m3_final_kf_boxes"].is_file():
        kf_boxes = {int(k): v for k, v in json.loads(paths["m3_final_kf_boxes"].read_text(encoding="utf-8")).items()}
        source_tag = "m3_final_kf_boxes"
    elif paths["m3_verdicts"].is_file() and paths["m3_verify_index"].is_file() and paths["m3_comb_base"].is_file():
        tmp_kf = paths["s_dir"] / f"{sample_id}_opt18_preview_kf.json"
        tmp_vj = paths["s_dir"] / f"{sample_id}_opt18_preview_ver.jsonl"
        apply_verified_deltas(
            paths["m3_comb_base"],
            paths["m3_comb_index"],
            paths["m3_comb_edits"],
            paths["m3_verify_index"],
            paths["m3_verdicts"],
            tmp_kf,
            tmp_vj,
            method_id=method_id,
            width=w,
            height=h,
        )
        kf_boxes = {int(k): v for k, v in json.loads(tmp_kf.read_text(encoding="utf-8")).items()}
        source_tag = "post_verdicts_preview"
    elif paths["m3_comb_base"].is_file() and paths["m3_comb_index"].is_file() and paths["m3_comb_edits"].is_file():
        cb = {int(k): v for k, v in json.loads(paths["m3_comb_base"].read_text(encoding="utf-8")).items()}
        ci = json.loads(paths["m3_comb_index"].read_text(encoding="utf-8"))
        ce = json.loads(paths["m3_comb_edits"].read_text(encoding="utf-8"))
        kf_boxes = _compute_post_edit_slots(cb, ci, ce, width=w, height=h)
        source_tag = "post_comb_edits"
    else:
        raise FileNotFoundError(f"No KF boxes / verify artifacts found for {sample_id} under {paths['s_dir']}")

    alarms = _scan_opt18_hp_alarms(
        sample_id, kf_boxes, battle_root=eff_battle_root, slot_count=slot_count, width=w, height=h
    )
    alarm_pages: List[Dict[str, Any]] = []
    out_json = paths["m3_verify_dir"] / f"{sample_id}_opt18_alarms.json"
    paths["m3_verify_dir"].mkdir(parents=True, exist_ok=True)
    if alarms:
        ws = BattleDatasetWorkspace(eff_battle_root)
        try:
            st = ws.get_sample_store(sample_id)
            cells = []
            for idx_a, al in enumerate(alarms):
                im = st.read_frame_bgr(int(al["frame_idx"]))
                if im is None:
                    continue
                old_xy = al["cur_xyxy"]
                new_xy = al.get("snap_xyxy") or old_xy
                badge = "OPT18_SNAP" if al.get("snap_xyxy") else "OPT18_0GRN"
                cells.append(
                    make_compare_cell(im, old_xy, new_xy, idx_a, int(al["frame_idx"]), "HP", is_bar=True, alarm_badge=badge)
                )
            if cells:
                cols, rows = 5, 8
                per_p = cols * rows
                ch, cw = cells[0].shape[:2]
                for pi, off in enumerate(range(0, len(cells), per_p)):
                    sub = cells[off : off + per_p]
                    er = math.ceil(len(sub) / float(cols))
                    can = np.full((er * ch, cols * cw, 3), (12, 14, 18), dtype=np.uint8)
                    for k_c, im_c in enumerate(sub):
                        r, c = divmod(k_c, cols)
                        can[r * ch : (r + 1) * ch, c * cw : (c + 1) * cw] = im_c
                    pp = paths["m3_verify_dir"] / f"{sample_id}_opt18_alarm_p{pi:03d}.jpg"
                    q, sz = write_capped_image(pp, can, max_bytes=780_000)
                    alarm_pages.append({"page_idx": pi, "path": str(pp), "cell_count": len(sub), "quality": q, "bytes": sz})
        finally:
            ws.close_all()

    report = {
        "schema_version": "baas.opt18_scan_report.v1",
        "sample_id": sample_id,
        "source": source_tag,
        "alarm_count": len(alarms),
        "alarm_pages": alarm_pages,
        "alarms": alarms,
    }
    atomic_write_json(out_json, report)
    return report


def cmd_opt19_scan(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
) -> Dict[str, Any]:
    """Standalone <1s OPT-19 full-KF body self-check on an already-verified or finalized battle.

    Emits `*_opt19_alarms.json` plus crimson-badged `*_opt19_alarm_p*.jpg` sheets (40 cells/page)
    into `<s_dir>/m3_verify_grid/` so a verifier or supervisor can inspect every alarm in seconds!
    """
    import math
    import numpy as np
    from baas_annotator.columnar_store import BattleDatasetWorkspace
    from common import write_capped_image
    from m1_verify_applier import apply_verified_deltas
    from m1_verify_grid import make_compare_cell

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8")) if paths["plan"].is_file() else None
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    w = int((plan_doc or {}).get("width", 1280))
    h = int((plan_doc or {}).get("height", 720))

    source_tag = ""
    if paths["m3_final_kf_boxes"].is_file():
        kf_boxes = {int(k): v for k, v in json.loads(paths["m3_final_kf_boxes"].read_text(encoding="utf-8")).items()}
        source_tag = "m3_final_kf_boxes"
    elif paths["m3_verdicts"].is_file() and paths["m3_verify_index"].is_file() and paths["m3_comb_base"].is_file():
        tmp_kf = paths["s_dir"] / f"{sample_id}_opt19_preview_kf.json"
        tmp_vj = paths["s_dir"] / f"{sample_id}_opt19_preview_ver.jsonl"
        apply_verified_deltas(
            paths["m3_comb_base"],
            paths["m3_comb_index"],
            paths["m3_comb_edits"],
            paths["m3_verify_index"],
            paths["m3_verdicts"],
            tmp_kf,
            tmp_vj,
            method_id=method_id,
            width=w,
            height=h,
        )
        kf_boxes = {int(k): v for k, v in json.loads(tmp_kf.read_text(encoding="utf-8")).items()}
        source_tag = "post_verdicts_preview"
    elif paths["m3_comb_base"].is_file() and paths["m3_comb_index"].is_file() and paths["m3_comb_edits"].is_file():
        cb = {int(k): v for k, v in json.loads(paths["m3_comb_base"].read_text(encoding="utf-8")).items()}
        ci = json.loads(paths["m3_comb_index"].read_text(encoding="utf-8"))
        ce = json.loads(paths["m3_comb_edits"].read_text(encoding="utf-8"))
        kf_boxes = _compute_post_edit_slots(cb, ci, ce, width=w, height=h)
        source_tag = "post_comb_edits"
    else:
        raise FileNotFoundError(f"No KF boxes / verify artifacts found for {sample_id} under {paths['s_dir']}")

    alarms = _scan_opt19_body_alarms(kf_boxes, width=w, height=h)
    alarm_pages: List[Dict[str, Any]] = []
    out_json = paths["m3_verify_dir"] / f"{sample_id}_opt19_alarms.json"
    paths["m3_verify_dir"].mkdir(parents=True, exist_ok=True)
    for old_p in paths["m3_verify_dir"].glob(f"{sample_id}_opt19_alarm_*.jpg"):
        try:
            old_p.unlink()
        except OSError:
            pass
    if alarms:
        ws = BattleDatasetWorkspace(eff_battle_root)
        try:
            st = ws.get_sample_store(sample_id)
            frame_cache: Dict[int, Optional[np.ndarray]] = {}
            cells = []
            for idx_a, al in enumerate(alarms):
                fi = int(al["frame_idx"])
                if fi not in frame_cache:
                    frame_cache[fi] = st.read_frame_bgr(fi)
                im = frame_cache[fi]
                if im is None:
                    continue
                xy = al["cur_xyxy"]
                short = f"{al['cls_name'][:7]}"
                cells.append(
                    make_compare_cell(im, xy, xy, idx_a, fi, short, is_bar=False, alarm_badge=str(al["badge"]))
                )
            if cells:
                cols, rows = 8, 5
                per_p = cols * rows
                ch, cw = cells[0].shape[:2]
                for pi, off in enumerate(range(0, len(cells), per_p)):
                    sub = cells[off : off + per_p]
                    er = math.ceil(len(sub) / float(cols))
                    can = np.full((er * ch, cols * cw, 3), (12, 14, 18), dtype=np.uint8)
                    for k_c, im_c in enumerate(sub):
                        r, c = divmod(k_c, cols)
                        can[r * ch : (r + 1) * ch, c * cw : (c + 1) * cw] = im_c
                    pp = paths["m3_verify_dir"] / f"{sample_id}_opt19_alarm_p{pi:03d}.jpg"
                    q, sz = write_capped_image(pp, can, max_bytes=660_000)
                    alarm_pages.append({"page_idx": pi, "path": str(pp), "cell_count": len(sub), "quality": q, "bytes": sz})
        finally:
            ws.close_all()

    report = {
        "schema_version": "baas.opt19_scan_report.v1",
        "sample_id": sample_id,
        "source": source_tag,
        "alarm_count": len(alarms),
        "by_reason": {
            "OPT19_SPIKE": sum(1 for a in alarms if "OPT19_SPIKE" in a["reasons"]),
            "OPT19_TINY": sum(1 for a in alarms if "OPT19_TINY" in a["reasons"]),
            "OPT19_NOHP": sum(1 for a in alarms if "OPT19_NOHP" in a["reasons"]),
        },
        "alarm_pages": alarm_pages,
        "alarms": alarms,
    }
    atomic_write_json(out_json, report)
    return report


def cmd_m3_finalize(
    sample_id: str,
    campaign_root: Path,
    method_id: str,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
    workers: int = 8,
    det_fusion: bool = False,
    skip_verify_apply: bool = False,
) -> Dict[str, Any]:
    from m1_propagate_and_audit import run_propagate_and_audit
    from m1_verify_applier import apply_verified_deltas

    paths = _sample_dirs(sample_id, campaign_root, method_id, work_root=work_root)
    plan_doc = json.loads(paths["plan"].read_text(encoding="utf-8")) if paths["plan"].is_file() else None
    eff_battle_root = resolve_battle_root(battle_root, plan_doc=plan_doc)
    if skip_verify_apply:
        if not paths["m3_final_kf_boxes"].is_file():
            raise FileNotFoundError(f"--skip-verify-apply requires existing {paths['m3_final_kf_boxes']}")
        va_res: Dict[str, Any] = {"status": "skipped_using_existing_final_kf_boxes", "final_boxes_path": str(paths["m3_final_kf_boxes"])}
    else:
        va_res = apply_verified_deltas(
            paths["m3_comb_base"],
            paths["m3_comb_index"],
            paths["m3_comb_edits"],
            paths["m3_verify_index"],
            paths["m3_verdicts"],
            paths["m3_final_kf_boxes"],
            paths["m3_verified_jsonl"],
            method_id=method_id,
        )
    confirmed_spans: Optional[List[int]] = None
    if paths["m3_boot_merged"].is_file():
        bm = json.loads(paths["m3_boot_merged"].read_text(encoding="utf-8"))
        raw_cs = bm.get("confirmed_noncombat_spans")
        if isinstance(raw_cs, list) and len(raw_cs) > 0:
            confirmed_spans = [int(x) for x in raw_cs]
    prop_res = run_propagate_and_audit(
        paths["plan"],
        paths["m3_final_kf_boxes"],
        outbox_path=paths["m3_outbox_jsonl"],
        audit_dir=paths["m3_audit_dir"],
        battle_root=eff_battle_root,
        noncombat_confirmed_spans=confirmed_spans,
        method_id=method_id,
        workers=workers,
        det_fusion=det_fusion,
    )

    # M4 Guardrail #4 (`#205`): Emit 3 dedicated `m4_hp_auto_pass` 4x CLAHE triplets into supervisor_audit_final!
    m4_triplets_emitted: List[Dict[str, Any]] = []
    if paths["m3_rest_index"].is_file():
        r_idx = json.loads(paths["m3_rest_index"].read_text(encoding="utf-8"))
        ap_list = list((r_idx.get("m4_gating") or {}).get("hp_auto_pass") or ())
        if ap_list:
            from baas_annotator.assist import detect_high_risk_review_targets, render_edge_audit_triplet
            from baas_annotator.columnar_store import BattleDatasetWorkspace

            # Pick 3 evenly-spaced auto-passed HP bars from distinct frames
            by_f: Dict[int, Dict[str, Any]] = {}
            for item in ap_list:
                by_f.setdefault(int(item["frame_idx"]), item)
            distinct = [by_f[k] for k in sorted(by_f.keys())]
            picks = (
                distinct
                if len(distinct) <= 3
                else [distinct[0], distinct[len(distinct) // 2], distinct[-1]]
            )
            final_kfs = {int(k): v for k, v in json.loads(paths["m3_final_kf_boxes"].read_text(encoding="utf-8")).items()}
            ws = BattleDatasetWorkspace(eff_battle_root)
            try:
                st = ws.get_sample_store(sample_id)
                w, h = int(st.width), int(st.height)
                for ti, item in enumerate(picks):
                    fi = int(item["frame_idx"])
                    img = st.read_frame_bgr(fi)
                    if img is None:
                        continue
                    f_boxes = final_kfs.get(fi, [])
                    target = xyxy_to_norm_box(item["xyxy"], "stu_h_bar", w, h, conf=float(item.get("hp_score", 0.92)))
                    hr = detect_high_risk_review_targets(img, f_boxes, frame_idx=fi)
                    trip = render_edge_audit_triplet(
                        img,
                        target,
                        neighbor_boxes=f_boxes,
                        frame_idx=fi,
                        zoom=4,
                        padding=24,
                        include_ui_alerts=True,
                        right_panel_mode="clahe",
                        high_risk_report=hr,
                    )
                    tp = paths["m3_audit_dir"] / f"{sample_id}_f{fi:06d}_m4_hp_autopass_t{ti}.png"
                    tp.write_bytes(trip["triplet_png"])
                    m4_triplets_emitted.append(
                        {
                            "frame_idx": fi,
                            "xyxy": item["xyxy"],
                            "hp_score": item.get("hp_score"),
                            "hp_chord_err": item.get("hp_chord_err"),
                            "triplet_path": str(tp),
                        }
                    )
            finally:
                ws.close_all()

            audit_manifest_p = Path(prop_res["supervisor_audit_manifest"])
            if audit_manifest_p.is_file() and m4_triplets_emitted:
                am = json.loads(audit_manifest_p.read_text(encoding="utf-8"))
                am["m4_hp_auto_pass_triplets"] = m4_triplets_emitted
                atomic_write_json(audit_manifest_p, am)

    res_out: Dict[str, Any] = {"status": "ok", "mode": "M3", "sample_id": sample_id, "verify_apply": va_res, "propagate": prop_res}
    if m4_triplets_emitted:
        res_out["mode"] = "M4"
        res_out["m4_hp_auto_pass_triplets"] = m4_triplets_emitted
    return res_out


def main() -> int:
    p = argparse.ArgumentParser(description="Turnkey 22-battle M2, M3 (Tight-Seed), and M4 (Stratified+HP-AutoPass) driver.")
    sub = p.add_subparsers(dest="cmd", required=True)
    for name in (
        "merge-step2a",
        "make-verify",
        "finalize",
        "m3-seed-grid",
        "m3-bootstrap-rest",
        "m3-make-verify",
        "m3-finalize",
        "opt18-scan",
        "opt19-scan",
    ):
        sp = sub.add_parser(name)
        sp.add_argument("--sample-id", required=True)
        sp.add_argument("--battle-root", type=Path, default=None, help="Read-only battle dataset root (default: BAAS_BATTLE_ROOT > plan_doc > D:).")
        sp.add_argument("--work-root", type=Path, default=None, help="Isolated work root for renders/outbox/verified (default: BAAS_WORK_ROOT or W).")
        sp.add_argument("--campaign-root", type=Path, default=None, help="Explicit renders/campaign_m2 directory (default: <work-root>/renders/campaign_m2).")
        sp.add_argument("--method-id", default="M3_tight_seed" if name.startswith(("m3-", "opt18-", "opt19-")) else "M2_hp_anchor")
        if name == "m3-bootstrap-rest":
            sp.add_argument("--m4-gated", action="store_true", default=False, help="Enable M4-A HP auto-pass + M4-B 48/80 dual-density body grid")
        if name in ("finalize", "m3-finalize"):
            sp.add_argument("--workers", type=int, default=8)
            sp.add_argument("--det-fusion", action="store_true", default=False)
        if name == "m3-finalize":
            sp.add_argument("--skip-verify-apply", action="store_true", default=False, help="Re-propagate directly from surgically patched m3_final_kf_boxes.json")
    ns = p.parse_args()

    eff_work_root = resolve_work_root(ns.work_root)
    eff_campaign_root = ns.campaign_root if ns.campaign_root is not None else (eff_work_root / "renders" / "campaign_m2")
    dispatch = {
        "merge-step2a": lambda: cmd_merge_step2a(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root),
        "make-verify": lambda: cmd_make_verify(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root),
        "finalize": lambda: cmd_finalize(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root, workers=ns.workers, det_fusion=ns.det_fusion),
        "m3-seed-grid": lambda: cmd_m3_seed_grid(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root),
        "m3-bootstrap-rest": lambda: cmd_m3_bootstrap_rest(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root, m4_gated=bool(ns.m4_gated)),
        "m3-make-verify": lambda: cmd_m3_make_verify(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root),
        "m3-finalize": lambda: cmd_m3_finalize(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root, workers=ns.workers, det_fusion=ns.det_fusion, skip_verify_apply=bool(ns.skip_verify_apply)),
        "opt18-scan": lambda: cmd_opt18_scan(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root),
        "opt19-scan": lambda: cmd_opt19_scan(ns.sample_id, eff_campaign_root, ns.method_id, battle_root=ns.battle_root, work_root=eff_work_root),
    }
    res = dispatch[ns.cmd]()
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
