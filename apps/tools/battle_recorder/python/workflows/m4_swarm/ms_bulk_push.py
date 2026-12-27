#!/usr/bin/env python3
"""Resumable ModelScope Full-Dataset Pusher (`ms_bulk_push.py`).

Pushes a unified BAAS battle dataset root (such as a zero-copy NTFS-junction merged D+E root)
to ModelScope (`Pur1fy/BAAS-Dataset@master`) safely and resumably:
  1. Queries `/repo/tree` SHA-256s up front so existing remote `.mcap` / `metadata.yaml` /
     unchanged files are NEVER re-uploaded (`0` redundant GB!).
  2. Phase 1 (New Battles — Resumable Battle-by-Battle): For each local sample missing from
     remote (or missing its `.mcap`), stages ONLY missing/changed files (`metadata.yaml`,
     `*.mcap`, `labels.pb`, optional `ai_review.json`) via hardlinks/junction-safe staging and
     commits one battle per `upload_folder` call — if interrupted at battle #30, rerunning
     resumes cleanly at battle #31!
  3. Phase 2 (Atomic Index & Existing-Sample Annotations): Stages all updated `labels.pb`
     (and optional `ai_review.json`) for pre-existing remote samples PLUS the 6 unified root
     index files (`manifest.parquet`, `tables/class_stats.parquet`, `tables/mode_stats.parquet`,
     `dataset_index.pb`, `annotation_tasks.json`, `yolo_classes.yaml`) into one final atomic
     commit.
  4. Always bypasses local HTTP proxies for `modelscope.cn` / `aliyuncs.com` via
     `_disable_proxy_on_hub_api` and runs `--dry-run` safely without requiring a write token.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import socket
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence

PIPELINE_DIR = Path(__file__).resolve().parent
if str(PIPELINE_DIR) not in sys.path:
    sys.path.insert(0, str(PIPELINE_DIR))

from common import BAAS_PY_ROOT, DEFAULT_BATTLE_ROOT, atomic_write_json, utc_now_iso

if str(BAAS_PY_ROOT) not in sys.path:
    sys.path.insert(0, str(BAAS_PY_ROOT))

from baas_annotator.columnar_store import BattleDatasetWorkspace
from baas_annotator.models import MODELSCOPE_DEFAULT_REPO_ID, MODELSCOPE_DEFAULT_REVISION, sha256_file
from baas_annotator.ms_sync import ModelScopeSyncManager

ROOT_INDEX_FILES = (
    Path("manifest.parquet"),
    Path("tables/class_stats.parquet"),
    Path("tables/mode_stats.parquet"),
    Path("dataset_index.pb"),
    Path("annotation_tasks.json"),
    Path("yolo_classes.yaml"),
)


def _list_remote_files_by_rel(ms: ModelScopeSyncManager, api: Any) -> Dict[str, Dict[str, Any]]:
    """List remote files under `battle_recordings/` (non-recursive root + per-sample dirs)."""
    out: Dict[str, Dict[str, Any]] = {}
    root_entries = ms._list_remote_tree(api, "battle_recordings", recursive=False)
    for e in root_entries:
        if e.get("Type") != "tree":
            p = str(e.get("Path") or "")
            if p.startswith("battle_recordings/"):
                out[p[len("battle_recordings/") :]] = e
    for sub in ("tables",):
        try:
            for e in ms._list_remote_tree(api, f"battle_recordings/{sub}", recursive=False):
                if e.get("Type") != "tree":
                    p = str(e.get("Path") or "")
                    if p.startswith("battle_recordings/"):
                        out[p[len("battle_recordings/") :]] = e
        except Exception:
            pass
    try:
        sample_dirs = ms._list_remote_tree(api, "battle_recordings/samples", recursive=False)
    except Exception:
        sample_dirs = []
    for sd in sample_dirs:
        spath = str(sd.get("Path") or "")
        if not spath:
            continue
        for fe in ms._list_remote_tree(api, spath, recursive=False):
            if fe.get("Type") != "tree":
                p = str(fe.get("Path") or "")
                if p.startswith("battle_recordings/"):
                    out[p[len("battle_recordings/") :]] = fe
    return out


def _stage_file_fast(src: Path, dst: Path) -> None:
    """Hardlink when on the same NTFS volume (0 extra disk for 3 GB .mcap!), else copy."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    real_src = src.resolve()
    try:
        os.link(real_src, dst)
    except OSError:
        shutil.copy2(real_src, dst)


def _sample_candidate_files(sdir: Path, *, include_mcap: bool, include_ai_review: bool) -> List[Path]:
    files: List[Path] = []
    for name in ("metadata.yaml", "labels.pb"):
        p = sdir / name
        if p.is_file():
            files.append(p)
    if include_ai_review and (sdir / "ai_review.json").is_file():
        files.append(sdir / "ai_review.json")
    if include_mcap:
        for mp in sorted(sdir.glob("*.mcap")):
            if mp.is_file():
                files.append(mp)
    return files


def _assert_direct_non_tun_route(host: str = "www.modelscope.cn", port: int = 443) -> str:
    """Fail closed if the OS routes ModelScope through Clash/FlClash TUN (198.18.x.x) or loopback proxy."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        ip = socket.gethostbyname(host)
        s.connect((ip, port))
        local_ip = str(s.getsockname()[0])
    finally:
        s.close()
    if local_ip.startswith("198.18.") or local_ip.startswith("198.19.") or local_ip.startswith("127."):
        raise RuntimeError(
            f"BLOCKED_PROXY_OR_TUN_ROUTE: outbound route to {host} ({ip}) uses virtual/proxy interface "
            f"local_ip={local_ip}. Disable TUN mode or add modelscope.cn / aliyuncs.com / python.exe to DIRECT "
            f"in FlClash before uploading 157 GB, or pass --allow-tun to override."
        )
    return local_ip


def run_bulk_push(
    battle_root: Path,
    *,
    repo_id: str = MODELSCOPE_DEFAULT_REPO_ID,
    revision: str = MODELSCOPE_DEFAULT_REVISION,
    include_mcap: bool = True,
    include_ai_review: bool = True,
    dry_run: bool = True,
    max_workers: int = 4,
    batch_size: int = 4,
    require_direct: bool = True,
    stage_parent: Optional[Path] = None,
    receipt_path: Optional[Path] = None,
) -> Dict[str, Any]:
    t0 = time.perf_counter()
    if (not dry_run) and require_direct:
        local_ip = _assert_direct_non_tun_route("www.modelscope.cn", 443)
        print(f"[preflight] Verified direct physical outbound NIC: local_ip={local_ip} (non-TUN, non-proxy)", flush=True)
    ws = BattleDatasetWorkspace(battle_root)
    ms = ModelScopeSyncManager(ws, repo_id=repo_id, revision=revision)
    token_ok = ms.is_token_configured()

    try:
        api = ms._create_api(require_token=(not dry_run))
        remote_files = _list_remote_files_by_rel(ms, api)

        sample_dirs = sorted(p for p in (battle_root / "samples").iterdir() if p.is_dir())
        new_sample_batches: List[Dict[str, Any]] = []
        existing_sample_deltas: List[Dict[str, Any]] = []
        skipped_same_sha = 0
        skipped_bytes = 0

        for sdir in sample_dirs:
            sid = sdir.name
            cands = _sample_candidate_files(
                sdir, include_mcap=include_mcap, include_ai_review=include_ai_review
            )
            has_remote_mcap = any(
                k.startswith(f"samples/{sid}/") and k.endswith(".mcap") for k in remote_files.keys()
            )
            needed: List[Dict[str, Any]] = []
            for fp in cands:
                rel = f"samples/{sid}/{fp.name}"
                rem = remote_files.get(rel)
                fsize = fp.stat().st_size
                if rem is not None:
                    rsize = int(rem.get("Size") or -1)
                    rsha = str(rem.get("Sha256") or "")
                    # For large .mcap already present with identical size on remote, avoid re-hashing 3GB!
                    if fp.suffix == ".mcap" and rsize == fsize and rsize > 0:
                        skipped_same_sha += 1
                        skipped_bytes += fsize
                        continue
                    if rsha and sha256_file(fp) == rsha:
                        skipped_same_sha += 1
                        skipped_bytes += fsize
                        continue
                needed.append({"src": fp, "rel": rel, "bytes": fsize})

            if not needed:
                continue
            needs_mcap_upload = any(item["rel"].endswith(".mcap") for item in needed)
            if needs_mcap_upload or not has_remote_mcap:
                new_sample_batches.append({"sample_id": sid, "files": needed, "bytes": sum(x["bytes"] for x in needed)})
            else:
                existing_sample_deltas.append({"sample_id": sid, "files": needed, "bytes": sum(x["bytes"] for x in needed)})

        # Root index files (always uploaded in final atomic commit if changed)
        root_needed: List[Dict[str, Any]] = []
        for rfp in ROOT_INDEX_FILES:
            src = battle_root / rfp
            if not src.is_file():
                continue
            rel = rfp.as_posix()
            rem = remote_files.get(rel)
            rsha = str(rem.get("Sha256") or "") if rem else ""
            if rsha and sha256_file(src) == rsha:
                skipped_same_sha += 1
                skipped_bytes += src.stat().st_size
                continue
            root_needed.append({"src": src, "rel": rel, "bytes": src.stat().st_size})

        total_new_bytes = sum(b["bytes"] for b in new_sample_batches)
        total_delta_bytes = sum(b["bytes"] for b in existing_sample_deltas) + sum(x["bytes"] for x in root_needed)
        plan = {
            "mode": "dry_run" if dry_run else "live_push",
            "repo_id": repo_id,
            "revision": revision,
            "battle_root": str(battle_root),
            "token_configured": token_ok,
            "local_samples": len(sample_dirs),
            "remote_file_count": len(remote_files),
            "new_sample_batches": len(new_sample_batches),
            "new_sample_gb": round(total_new_bytes / (1024**3), 2),
            "existing_sample_delta_batches": len(existing_sample_deltas),
            "existing_and_index_mb": round(total_delta_bytes / (1024**2), 2),
            "root_index_files_to_upload": [x["rel"] for x in root_needed],
            "skipped_unchanged_files": skipped_same_sha,
            "skipped_unchanged_gb": round(skipped_bytes / (1024**3), 2),
        }

        if dry_run:
            return plan

        commits: List[Dict[str, Any]] = []
        stage_base = stage_parent or (battle_root.parent / ".baas_ms_stage_tmp")
        stage_base.mkdir(parents=True, exist_ok=True)

        # Phase 1: Resumable chunked multi-battle commits (batch_size battles in parallel so all max_workers
        # TCP streams saturate physical uplink concurrently instead of 1-file single-stream throttling!)
        eff_batch = max(1, int(batch_size))
        total_chunks = (len(new_sample_batches) + eff_batch - 1) // eff_batch
        for c_idx, off in enumerate(range(0, len(new_sample_batches), eff_batch), start=1):
            chunk = new_sample_batches[off : off + eff_batch]
            chunk_sids = [b["sample_id"] for b in chunk]
            chunk_bytes = sum(b["bytes"] for b in chunk)
            st_chunk = stage_base / f"chunk_{c_idx:03d}"
            if st_chunk.exists():
                shutil.rmtree(st_chunk)
            try:
                for b in chunk:
                    for item in b["files"]:
                        _stage_file_fast(item["src"], st_chunk / item["rel"])
                t_b = time.perf_counter()
                sids_short = ", ".join(chunk_sids[:2]) + (f" +{len(chunk_sids)-2}" if len(chunk_sids) > 2 else "")
                msg = (
                    f"Add {len(chunk_sids)} battles batch {c_idx}/{total_chunks} "
                    f"({sids_short}, {chunk_bytes / (1024**3):.2f} GB, prelabel)"
                )
                print(
                    f"[Phase 1 Batch {c_idx}/{total_chunks}] Uploading {len(chunk_sids)} battles in parallel "
                    f"({chunk_bytes / (1024**3):.2f} GB): {', '.join(chunk_sids)}",
                    flush=True,
                )
                info = None
                last_err: Optional[Exception] = None
                for attempt in range(1, 4):
                    try:
                        info = api.upload_folder(
                            repo_id=repo_id,
                            repo_type="dataset",
                            folder_path=str(st_chunk),
                            path_in_repo="battle_recordings",
                            revision=revision,
                            commit_message=msg,
                            max_workers=max(max_workers, len(chunk_sids)),
                            use_cache=False,
                            disable_tqdm=True,
                        )
                        last_err = None
                        break
                    except Exception as exc:
                        last_err = exc
                        print(f"  [retry {attempt}/3] batch {c_idx} error: {type(exc).__name__}: {exc}", flush=True)
                        if attempt < 3:
                            time.sleep(5 * attempt)
                if last_err is not None:
                    raise last_err
                oid = str(getattr(info, "oid", "") or "")
                dt_b = round(time.perf_counter() - t_b, 1)
                mbps = round((chunk_bytes / (1024**2)) / max(0.1, dt_b), 2)
                print(f"  -> OK batch {c_idx}/{total_chunks} oid={oid[:12]} ({dt_b}s, {mbps} MB/s)", flush=True)
                commits.append(
                    {
                        "phase": 1,
                        "batch": c_idx,
                        "sample_ids": chunk_sids,
                        "oid": oid,
                        "bytes": chunk_bytes,
                        "sec": dt_b,
                        "mb_s": mbps,
                    }
                )
                if receipt_path is not None:
                    atomic_write_json(
                        receipt_path,
                        {
                            **plan,
                            "batch_size": eff_batch,
                            "completed_new_battles": sum(len(c.get("sample_ids", [])) for c in commits if c.get("phase") == 1),
                            "commits": commits,
                            "in_progress": True,
                            "updated_at_utc": utc_now_iso(),
                        },
                    )
            finally:
                if st_chunk.exists():
                    shutil.rmtree(st_chunk, ignore_errors=True)

        # Phase 2: Atomic commit for all pre-existing battles' updated labels.pb/ai_review.json + 6 unified root index files!
        phase2_items: List[Dict[str, Any]] = []
        for batch in existing_sample_deltas:
            phase2_items.extend(batch["files"])
        phase2_items.extend(root_needed)

        if phase2_items:
            st_p2 = stage_base / "phase2_index_and_labels"
            if st_p2.exists():
                shutil.rmtree(st_p2)
            try:
                for item in phase2_items:
                    _stage_file_fast(item["src"], st_p2 / item["rel"])
                t_p2 = time.perf_counter()
                msg = (
                    f"Sync unified {len(sample_dirs)}-battle prelabels & 285-class index "
                    f"({len(existing_sample_deltas)} existing samples + {len(root_needed)} root index files)"
                )
                print(
                    f"[Phase 2] Uploading {len(phase2_items)} annotation/index files "
                    f"({total_delta_bytes / (1024**2):.1f} MB)...",
                    flush=True,
                )
                info = api.upload_folder(
                    repo_id=repo_id,
                    repo_type="dataset",
                    folder_path=str(st_p2),
                    path_in_repo="battle_recordings",
                    revision=revision,
                    commit_message=msg,
                    max_workers=max_workers,
                    use_cache=False,
                    disable_tqdm=True,
                )
                oid = str(getattr(info, "oid", "") or "")
                dt_p2 = round(time.perf_counter() - t_p2, 1)
                print(f"  -> OK oid={oid[:12]} ({dt_p2}s)", flush=True)
                commits.append({"phase": 2, "files": len(phase2_items), "oid": oid, "bytes": total_delta_bytes, "sec": dt_p2})
            finally:
                if st_p2.exists():
                    shutil.rmtree(st_p2, ignore_errors=True)

        shutil.rmtree(stage_base, ignore_errors=True)
        out = {
            **plan,
            "commits": commits,
            "total_elapsed_sec": round(time.perf_counter() - t0, 1),
            "finished_at_utc": utc_now_iso(),
        }
        if receipt_path is not None:
            atomic_write_json(receipt_path, out)
        return out
    finally:
        ws.close_all()


def main() -> None:
    ap = argparse.ArgumentParser(description="Resumable ModelScope full-dataset pusher for Pur1fy/BAAS-Dataset")
    ap.add_argument("--battle-root", type=Path, default=DEFAULT_BATTLE_ROOT)
    ap.add_argument("--repo-id", default=MODELSCOPE_DEFAULT_REPO_ID)
    ap.add_argument("--revision", default=MODELSCOPE_DEFAULT_REVISION)
    ap.add_argument("--skip-mcap", action="store_true", help="Skip uploading .mcap video files (annotations & indexes only).")
    ap.add_argument("--no-ai-review", action="store_true", help="Do not upload ai_review.json alongside labels.pb.")
    ap.add_argument("--commit", action="store_true", help="Execute live ModelScope uploads (default is read-only dry-run).")
    ap.add_argument("--allow-tun", action="store_true", help="Allow upload even if outbound socket binds to 198.18.x.x TUN.")
    ap.add_argument("--max-workers", type=int, default=4)
    ap.add_argument("--batch-size", type=int, default=4, help="Number of new battles uploaded concurrently per commit (default 4).")
    ap.add_argument("--receipt", type=Path, default=None)
    args = ap.parse_args()

    res = run_bulk_push(
        args.battle_root,
        repo_id=args.repo_id,
        revision=args.revision,
        include_mcap=not args.skip_mcap,
        include_ai_review=not args.no_ai_review,
        dry_run=not args.commit,
        max_workers=args.max_workers,
        batch_size=args.batch_size,
        require_direct=not args.allow_tun,
        receipt_path=args.receipt,
    )
    print(json.dumps(res, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
