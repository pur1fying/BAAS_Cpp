#!/usr/bin/env python3
"""Full-Scale 22-Battle (55,261 Net Frames) M1.1 / M2 Stage 0 Pre-Render & Shard Planner.

Features:
  - Reads sample list cleanly from `W/state/campaign_manifest.json`, with `--commit-gate` filter
    (`ready` = 19 enemy-free battles / 49,238 net frames; `all` = all 22 battles / 55,261 net frames),
    `--samples` subset, `--limit`, and `--skip-existing` resume support.
  - Runs 8-worker parallel Stage 0 (`m1_stage0_prepare.py`) per sample (OPT-01/02/03 + parallel WebP).
  - Plans **M2 Sparse Bootstrap Shards** (`select_m2_bootstrap_kfs`): picks 1 bootstrap KF every
    ~120 frames per continuous combat segment (start + interior + end), auto-skips 1-frame frozen EX
    diagonal-wipe segments (`<=8` frames after previous combat segment) for Step 2B carry-forward,
    and writes a turnkey `<sample_id>_m2_manifest.json` per battle!
  - Emits campaign-wide Stage 0 telemetry (`stage0_campaign_summary.json` + `.meta.json`).
"""

from __future__ import annotations

import argparse
import json
import math
import time
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Tuple

from common import (
    WORK_ROOT,
    atomic_write_json,
    emit_shard_meta,
    resolve_battle_root,
    resolve_work_root,
    utc_now_iso,
)
from m1_stage0_prepare import run_m1_stage0


def select_m2_bootstrap_kfs(
    plan_doc: Mapping[str, Any],
    *,
    max_boot_gap: int = 125,
) -> Tuple[List[int], List[int]]:
    """Select minimal M2 HP-Bar Kinematic Anchor bootstrap keyframes for a full battle.

    Rules:
      - 1-frame frozen EX diagonal-wipe segments immediately following a combat segment (`<=8` frames)
        are auto-carried forward from `prev_combat_end` straight into Step 2B Delta Grid (`0` Step 2A reads!).
      - Continuous segments pick `[start_kf, ..., end_kf]` with interior bootstrap anchors spaced by
        roughly `<= max_boot_gap` frames (~4 seconds @ 30fps) so departures/arrivals & pose scales stay tight.
    """
    boot_kfs: List[int] = []
    wipe_kfs: List[int] = []
    last_combat_end: Optional[int] = None

    for seg in plan_doc.get("combat_segments") or ():
        s_f, e_f = int(seg["start_frame"]), int(seg["end_frame"])
        kfs = sorted(int(f) for f in (seg.get("keyframes") or ()))
        if not kfs:
            continue
        if s_f == e_f and last_combat_end is not None and (0 < s_f - last_combat_end <= 8):
            wipe_kfs.append(s_f)
            last_combat_end = s_f
            continue
        last_combat_end = e_f

        if len(kfs) <= 2:
            boot_kfs.extend(kfs)
            continue

        span = kfs[-1] - kfs[0]
        n_intervals = max(1, int(math.ceil(span / float(max(30, max_boot_gap)))))
        picked: List[int] = [kfs[0]]
        for step in range(1, n_intervals):
            target = kfs[0] + (span * step) / float(n_intervals)
            best_kf = min(kfs, key=lambda x: abs(x - target))
            if best_kf not in picked:
                picked.append(best_kf)
        if kfs[-1] not in picked:
            picked.append(kfs[-1])
        boot_kfs.extend(sorted(picked))

    return sorted(set(boot_kfs)), sorted(set(wipe_kfs))


def build_sample_m2_manifest(
    plan_doc: Mapping[str, Any],
    plan_path: Path,
    *,
    work_root: Optional[Path] = None,
    method_id: str = "M2_hp_anchor",
    boot_kfs_per_shard: int = 12,
    max_boot_gap: int = 125,
) -> Dict[str, Any]:
    """Build turnkey M2 bootstrap manifest & balanced Step 2A shards for one sample."""
    eff_work_root = resolve_work_root(work_root)
    sid = str(plan_doc["sample_id"])
    kf_by_f = {int(k["frame_idx"]): k for k in plan_doc["keyframes"]}
    boot_kfs, wipe_kfs = select_m2_bootstrap_kfs(plan_doc, max_boot_gap=max_boot_gap)
    total_kfs = len(plan_doc["keyframes"])

    n_shards = max(1, int(math.ceil(len(boot_kfs) / float(max(1, boot_kfs_per_shard)))))
    shards: List[Dict[str, Any]] = []
    for si in range(n_shards):
        sub = boot_kfs[si * boot_kfs_per_shard : (si + 1) * boot_kfs_per_shard]
        if not sub:
            continue
        imgs = [
            {
                "frame_idx": f,
                "raw_path": kf_by_f[f]["raw_path"],
                "overlay_path": kf_by_f[f]["overlay_path"],
            }
            for f in sub
            if f in kf_by_f
        ]
        shards.append(
            {
                "shard_id": f"{sid}__m2_s{si:02d}",
                "sample_id": sid,
                "slot_count": int(plan_doc["slot_count"]),
                "plan_path": str(plan_path),
                "formation_header_path": plan_doc["formation_header_path"],
                "noncombat_verify_pages": plan_doc["noncombat_verify_pages"] if si == 0 else [],
                "bootstrap_kfs": sub,
                "bootstrap_kf_count": len(sub),
                "bootstrap_images": imgs,
                "out_step2a_json": str(eff_work_root / "outbox" / method_id / f"{sid}__m2_s{si:02d}_boot.json"),
            }
        )

    return {
        "schema_version": "baas.m2_sample_manifest.v1",
        "sample_id": sid,
        "slot_count": int(plan_doc["slot_count"]),
        "plan_path": str(plan_path),
        "formation_header_path": plan_doc["formation_header_path"],
        "dedup_net_frames": int(plan_doc["stats"]["dedup_net_frames"]),
        "combat_frames": int(plan_doc["stats"]["combat_frames"]),
        "noncombat_frames": int(plan_doc["stats"]["noncombat_frames"]),
        "total_kfs": total_kfs,
        "bootstrap_kfs": boot_kfs,
        "bootstrap_kf_count": len(boot_kfs),
        "wipe_auto_carried_kfs": wipe_kfs,
        "auto_bootstrapped_kfs": max(0, total_kfs - len(boot_kfs)),
        "step2a_compression_ratio": round(int(plan_doc["stats"]["dedup_net_frames"]) / max(1, len(boot_kfs)), 2),
        "shard_count": len(shards),
        "shards": shards,
    }


def run_campaign_stage0(
    sample_ids: List[str],
    out_root: Path,
    *,
    battle_root: Optional[Path] = None,
    work_root: Optional[Path] = None,
    method_id: str = "M2_hp_anchor",
    workers: int = 8,
    boot_kfs_per_shard: int = 12,
    max_boot_gap: int = 125,
    max_kf_gap: int = 24,
    cum_flow_trigger: float = 40.0,
    skip_existing: bool = True,
) -> Dict[str, Any]:
    started_utc = utc_now_iso()
    t0 = time.perf_counter()
    eff_battle_root = resolve_battle_root(battle_root)
    eff_work_root = resolve_work_root(work_root)
    out_root.mkdir(parents=True, exist_ok=True)

    per_sample: List[Dict[str, Any]] = []
    all_shards: List[Dict[str, Any]] = []
    total_net_frames = 0
    total_combat_frames = 0
    total_noncombat_frames = 0
    total_keyframes = 0
    total_boot_kfs = 0

    for idx, sid in enumerate(sample_ids, start=1):
        s_dir = out_root / sid
        plan_path = s_dir / f"{sid}_stage0_plan.json"
        if skip_existing and plan_path.is_file():
            plan_doc = json.loads(plan_path.read_text(encoding="utf-8"))
            stats = plan_doc["stats"]
            timings = plan_doc["timings_sec"]
            resumed = True
        else:
            res = run_m1_stage0(
                sid,
                start_frame=0,
                end_frame=None,
                work_dir=s_dir,
                battle_root=eff_battle_root,
                method_id=method_id,
                workers=workers,
                max_kf_gap=max_kf_gap,
                cum_flow_trigger=cum_flow_trigger,
            )
            plan_doc = json.loads(Path(res["plan_path"]).read_text(encoding="utf-8"))
            stats = res["stats"]
            timings = res["timings_sec"]
            resumed = False

        m2_manifest = build_sample_m2_manifest(
            plan_doc,
            plan_path,
            work_root=eff_work_root,
            method_id=method_id,
            boot_kfs_per_shard=boot_kfs_per_shard,
            max_boot_gap=max_boot_gap,
        )
        m2_manifest_path = s_dir / f"{sid}_m2_manifest.json"
        atomic_write_json(m2_manifest_path, m2_manifest)
        all_shards.extend(m2_manifest["shards"])

        total_net_frames += int(stats["dedup_net_frames"])
        total_combat_frames += int(stats["combat_frames"])
        total_noncombat_frames += int(stats["noncombat_frames"])
        total_keyframes += int(stats["keyframe_count"])
        total_boot_kfs += int(m2_manifest["bootstrap_kf_count"])

        per_sample.append(
            {
                "order": idx,
                "sample_id": sid,
                "resumed": resumed,
                "slot_count": int(plan_doc["slot_count"]),
                "dedup_net_frames": int(stats["dedup_net_frames"]),
                "combat_frames": int(stats["combat_frames"]),
                "noncombat_frames": int(stats["noncombat_frames"]),
                "keyframe_count": int(stats["keyframe_count"]),
                "m2_bootstrap_kf_count": int(m2_manifest["bootstrap_kf_count"]),
                "m2_wipe_carried_count": len(m2_manifest["wipe_auto_carried_kfs"]),
                "m2_step2a_compression": float(m2_manifest["step2a_compression_ratio"]),
                "estimated_leverage": float(stats["estimated_leverage_ratio"]),
                "stage0_sec": float(timings["total_stage0_sec"]),
                "stage0_frames_per_hour": float(timings["stage0_frames_per_hour"]),
                "m2_shard_count": int(m2_manifest["shard_count"]),
                "plan_path": str(plan_path),
                "m2_manifest_path": str(m2_manifest_path),
            }
        )
        print(
            f"[{idx}/{len(sample_ids)}] {sid}: net={stats['dedup_net_frames']} "
            f"kfs={stats['keyframe_count']} m2_boot={m2_manifest['bootstrap_kf_count']} "
            f"({m2_manifest['step2a_compression_ratio']}x) stage0={timings['total_stage0_sec']}s "
            f"({timings['stage0_frames_per_hour']} f/h)",
            flush=True,
        )

    elapsed = time.perf_counter() - t0
    finished_utc = utc_now_iso()
    fph = round(total_net_frames / (elapsed / 3600.0), 2) if elapsed > 0 else 0.0
    avg_lev = round(total_net_frames / max(1, total_keyframes), 2)
    boot_lev = round(total_net_frames / max(1, total_boot_kfs), 2)

    summary = {
        "schema_version": "baas.campaign_stage0_summary.v2",
        "method_id": method_id,
        "battle_root": str(eff_battle_root),
        "work_root": str(eff_work_root),
        "started_at_utc": started_utc,
        "finished_at_utc": finished_utc,
        "wall_elapsed_sec": round(elapsed, 3),
        "samples_count": len(per_sample),
        "total_net_frames": total_net_frames,
        "total_combat_frames": total_combat_frames,
        "total_noncombat_frames": total_noncombat_frames,
        "total_keyframes": total_keyframes,
        "total_m2_bootstrap_kfs": total_boot_kfs,
        "overall_kf_leverage": avg_lev,
        "overall_m2_boot_leverage": boot_lev,
        "stage0_frames_per_hour": fph,
        "total_m2_shards": len(all_shards),
        "samples": per_sample,
        "shards": all_shards,
    }
    atomic_write_json(out_root / "stage0_campaign_summary.json", summary)
    emit_shard_meta(
        out_root / "stage0_campaign.meta.json",
        method_id=method_id,
        sample_id=f"CAMPAIGN_{len(per_sample)}_SAMPLES",
        shard_id="campaign_stage0",
        source_stage="prelabel",
        agent_id="m1_batch_campaign",
        model_name="parallel_stage0_m1_1",
        started_at_utc=started_utc,
        finished_at_utc=finished_utc,
        wall_elapsed_sec=elapsed,
        net_frames_covered=total_net_frames,
        visually_inspected_frames=0,
        propagated_frames=0,
        stage_timings_sec={"stage0_prep_sec": elapsed},
        extra={
            "samples_count": len(per_sample),
            "total_keyframes": total_keyframes,
            "total_m2_bootstrap_kfs": total_boot_kfs,
            "overall_kf_leverage": avg_lev,
            "overall_m2_boot_leverage": boot_lev,
            "total_m2_shards": len(all_shards),
        },
    )
    return summary


def main() -> int:
    p = argparse.ArgumentParser(description="Run full Stage 0 pre-render and M2/M4 sparse bootstrap shard planning.")
    p.add_argument("--battle-root", type=Path, default=None, help="Read-only battle dataset root (default: BAAS_BATTLE_ROOT or D:).")
    p.add_argument("--work-root", type=Path, default=None, help="Isolated work root for renders/outbox/verified (default: BAAS_WORK_ROOT or W).")
    p.add_argument("--samples", default=None, help="Optional comma-separated sample IDs.")
    p.add_argument("--sample-glob", default=None, help="Optional glob under <battle-root>/samples/ (e.g. '20261227_cn_nemu_skc_*').")
    p.add_argument("--commit-gate", default="ready", choices=("ready", "all"), help="Filter campaign_manifest.json by commit_gate.")
    p.add_argument("--limit", type=int, default=0, help="If >0, process only the first N matching samples (e.g. Wave 1).")
    p.add_argument("--out-root", type=Path, default=None, help="Explicit Stage 0 render root (default: <work-root>/renders/campaign_m2).")
    p.add_argument("--method-id", default="M2_hp_anchor")
    p.add_argument("--workers", type=int, default=8)
    p.add_argument("--boot-kfs-per-shard", type=int, default=12)
    p.add_argument("--max-boot-gap", type=int, default=125)
    p.add_argument("--max-kf-gap", type=int, default=24)
    p.add_argument("--cum-flow-trigger", type=float, default=40.0)
    p.add_argument("--no-skip-existing", action="store_true", default=False)
    ns = p.parse_args()

    eff_battle_root = resolve_battle_root(ns.battle_root)
    eff_work_root = resolve_work_root(ns.work_root)
    eff_out_root = ns.out_root if ns.out_root is not None else (eff_work_root / "renders" / "campaign_m2")

    if ns.samples:
        sids = [s.strip() for s in ns.samples.split(",") if s.strip()]
    elif ns.sample_glob:
        samples_dir = eff_battle_root / "samples"
        sids = sorted(
            d.name for d in samples_dir.glob(ns.sample_glob)
            if d.is_dir() and any(d.glob("*.mcap"))
        )
        if ns.limit > 0:
            sids = sids[: ns.limit]
    else:
        manifest_path = eff_work_root / "state" / "campaign_manifest.json"
        if not manifest_path.is_file():
            manifest_path = WORK_ROOT / "state" / "campaign_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        entries = sorted(manifest["samples"].items())
        if ns.commit_gate == "ready":
            sids = [k for k, v in entries if v.get("commit_gate") == "ready"]
        else:
            sids = [k for k, _ in entries]
        if ns.limit > 0:
            sids = sids[: ns.limit]

    res = run_campaign_stage0(
        sids,
        eff_out_root,
        battle_root=eff_battle_root,
        work_root=eff_work_root,
        method_id=ns.method_id,
        workers=ns.workers,
        boot_kfs_per_shard=ns.boot_kfs_per_shard,
        max_boot_gap=ns.max_boot_gap,
        max_kf_gap=ns.max_kf_gap,
        cum_flow_trigger=ns.cum_flow_trigger,
        skip_existing=not ns.no_skip_existing,
    )
    print(json.dumps({k: v for k, v in res.items() if k != "shards"}, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
