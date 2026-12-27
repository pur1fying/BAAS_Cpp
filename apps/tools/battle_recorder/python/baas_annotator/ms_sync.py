"""ModelScope (Pur1fy/BAAS-Dataset@master) Remote Status, Selective Pull & Atomic CAS Push Manager.

Uses `modelscope_hub` (`v0.7.3`) directly over domestic HTTPS (bypassing Windows localhost proxies)
for:
  1. `get_remote_status(refresh)` -> 40.6 KB Parquet/JSON pull + `%LOCALAPPDATA%` snapshot cache
  2. `pull_skeleton()` -> 161.2 KiB zero-MCAP skeleton flattened into `<battle_root>/`
  3. `pull_sample(sample_id)` / `cancel_pull(sample_id)` -> single-session `.mcap` + progress callbacks
  4. `push_annotations(...)` -> pre-push `/repo/tree` SHA-256 CAS + `sync_battle_dataset` + staged
     7-file atomic `upload_folder(use_cache=False)` (0 `.mcap` re-uploads, 0 `.ms_upload_cache` files)
"""

from __future__ import annotations

import json
import os
import shutil
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple
from urllib.parse import parse_qs, quote, urlparse

import pyarrow.parquet as pq

from sync_battle_index import PartialCacheSyncBlockedError, sync_battle_dataset

from .columnar_store import BattleDatasetWorkspace
from .models import (
    MODELSCOPE_DEFAULT_REPO_ID,
    MODELSCOPE_DEFAULT_REVISION,
    AnnotatorError,
    RevisionConflictError,
    atomic_write_bytes,
    atomic_write_json,
    format_yolo_classes_yaml_bytes,
    load_yolo_classes_yaml,
    local_appdata_dir,
    sha256_file,
    utc_now_iso,
)

_DIRECT_NO_PROXY_DOMAINS = "modelscope.cn,.modelscope.cn,.aliyuncs.com,aliyuncs.com,127.0.0.1,localhost"


def _ensure_direct_domestic_no_proxy() -> None:
    """Ensure domestic ModelScope & Alibaba OSS domains bypass system HTTP proxies."""
    for env_key in ("NO_PROXY", "no_proxy"):
        cur = os.environ.get(env_key, "")
        existing = {p.strip() for p in cur.split(",") if p.strip()}
        needed = [d for d in _DIRECT_NO_PROXY_DOMAINS.split(",") if d not in existing]
        if needed:
            os.environ[env_key] = ",".join([*([cur] if cur else []), *needed])


def _disable_proxy_on_hub_api(api: Any) -> Any:
    """Set `trust_env = False` on internal requests sessions of `modelscope_hub.HubApi`."""
    _ensure_direct_domestic_no_proxy()
    for sub_name in ("legacy", "openapi", "downloader", "uploader"):
        sub = getattr(api, sub_name, None)
        if sub is None:
            continue
        for sess_attr in ("_session", "_read_session", "session"):
            sess = getattr(sub, sess_attr, None)
            if sess is not None and hasattr(sess, "trust_env"):
                sess.trust_env = False
    return api


def _normalize_remote_sample_row(
    row: Dict[str, Any],
    *,
    workspace: BattleDatasetWorkspace,
    registered_classes: set[str],
) -> Dict[str, Any]:
    sid = str(row.get("sample_id", ""))
    sdir = workspace.samples_root / sid
    has_mcap = sdir.is_dir() and bool(list(sdir.glob("*.mcap")))
    local_lsha = sha256_file(sdir / "labels.pb")
    remote_lsha = str(row.get("label_sha256") or "")
    fc = int(row.get("frame_count") or 0)
    vf = int(row.get("yolo_verified_frames") or 0)
    pf = int(row.get("yolo_prelabeled_frames") or 0)
    bx = int(row.get("yolo_box_count") or 0)
    formation = list(row.get("formation") or [])
    unreg = [name for name in formation if name not in registered_classes]
    synced = (local_lsha == remote_lsha) if (local_lsha or remote_lsha) else True

    return {
        **row,
        "has_local_mcap": has_mcap,
        "mcap_cached": has_mcap,
        "verified_frames": vf,
        "prelabeled_frames": pf,
        "unlabeled_frames": max(0, fc - vf - pf),
        "box_count": bx,
        "labels_sha256": remote_lsha,
        "local_labels_sha256": local_lsha,
        "synced_with_remote": synced,
        "unregistered_formation_members": unreg,
    }


def _normalize_class_stat_rows(rows: Sequence[Dict[str, Any]]) -> List[Dict[str, Any]]:
    out: List[Dict[str, Any]] = []
    for cs in rows:
        raw_cid = int(cs.get("class_id", -1))
        cid_opt = raw_cid if raw_cid >= 0 else None
        out.append(
            {
                **cs,
                "cls_id": cid_opt,
                "id": cid_opt,
                "name": str(cs.get("class_name", "")),
                "registered": bool(cs.get("is_registered_class", False)),
                "sample_appearances": int(cs.get("sessions_in_formation", 0)),
                "sample_count": int(cs.get("sessions_labeled", 0)),
                "total_boxes": int(cs.get("verified_boxes", 0)) + int(cs.get("prelabeled_boxes", 0)),
            }
        )
    return out


def _normalize_mode_stat_rows(rows: Sequence[Dict[str, Any]]) -> List[Dict[str, Any]]:
    return [
        {
            **ms,
            "sample_count": int(ms.get("sessions", 0)),
            "frame_count": int(ms.get("total_frames", 0)),
            "verified_frames": int(ms.get("yolo_verified_frames", 0)),
            "total_boxes": int(ms.get("yolo_box_count", 0)),
            "mcap_size_mb": float(
                ms["total_mb"] if ms.get("total_mb") is not None else round(float(ms.get("total_gib", 0.0)) * 1024.0, 2)
            ),
        }
        for ms in rows
    ]


class ModelScopeSyncManager:
    """Manages remote status snapshots, zero-MCAP skeleton pulls, single-session pulls, and atomic pushes."""

    def __init__(
        self,
        workspace: BattleDatasetWorkspace,
        *,
        repo_id: str = MODELSCOPE_DEFAULT_REPO_ID,
        revision: str = MODELSCOPE_DEFAULT_REVISION,
        appdata_dir: Optional[Path] = None,
        hub_api_factory: Optional[Callable[[Optional[str]], Any]] = None,
        snapshot_ttl_sec: float = 300.0,
    ) -> None:
        self.workspace = workspace
        self.repo_id = repo_id
        self.revision = revision
        self.appdata_dir = Path(appdata_dir) if appdata_dir is not None else local_appdata_dir()
        self.snapshot_ttl_sec = float(snapshot_ttl_sec)
        self._hub_api_factory = hub_api_factory
        self._lock = threading.RLock()
        self._cancel_events: Dict[str, threading.Event] = {}

    @property
    def snapshot_path(self) -> Path:
        return self.appdata_dir / "remote_status_snapshot.json"

    @property
    def sync_state_path(self) -> Path:
        return self.appdata_dir / "sync_state.json"

    @property
    def remote_cache_dir(self) -> Path:
        return self.appdata_dir / "remote_cache"

    # ------------------------------------------------------------------
    # Auth & HubApi initialization
    # ------------------------------------------------------------------

    def _resolve_token(self) -> Optional[str]:
        env_tok = (os.environ.get("MODELSCOPE_API_TOKEN") or "").strip()
        if env_tok:
            return env_tok
        try:
            from modelscope_hub.config import HubConfig

            if hasattr(HubConfig, "get_token"):
                tok = HubConfig.get_token()
                if tok and str(tok).strip():
                    return str(tok).strip()
        except Exception:
            pass
        return None

    def _has_persisted_hub_credentials(self) -> bool:
        try:
            from modelscope_hub.config import HubConfig

            cfg = HubConfig()
            has_git = bool(getattr(cfg, "load_git_token", lambda: None)())
            has_cookies = bool(getattr(cfg, "load_cookies", lambda: None)())
            return has_git or has_cookies
        except Exception:
            return False

    def is_token_configured(self) -> bool:
        return bool(self._resolve_token()) or self._has_persisted_hub_credentials()

    def _create_api(self, *, require_token: bool = False) -> Any:
        token = self._resolve_token()
        has_auth = bool(token) or self._has_persisted_hub_credentials()
        if require_token and not has_auth:
            raise AnnotatorError(
                "MODELSCOPE_TOKEN_MISSING",
                "ModelScope API token is not configured. Set MODELSCOPE_API_TOKEN or run `modelscope login`.",
                status_code=401,
                exit_code=1,
            )
        if self._hub_api_factory is not None:
            return self._hub_api_factory(token)
        from modelscope_hub import HubApi

        api = HubApi(token=token) if token else HubApi()
        return _disable_proxy_on_hub_api(api)

    # ------------------------------------------------------------------
    # Sync baseline persistence (base_label_sha256 for pre-push CAS)
    # ------------------------------------------------------------------

    def _load_sync_state(self) -> Dict[str, Any]:
        if not self.sync_state_path.is_file():
            return {
                "repo_id": self.repo_id,
                "revision": self.revision,
                "remote_head_sha": "",
                "manifest_sha256": "",
                "sample_label_shas": {},
                "updated_at": "",
            }
        try:
            doc = json.loads(self.sync_state_path.read_text(encoding="utf-8"))
            if isinstance(doc, dict):
                doc.setdefault("sample_label_shas", {})
                return doc
        except Exception:
            pass
        return {
            "repo_id": self.repo_id,
            "revision": self.revision,
            "remote_head_sha": "",
            "manifest_sha256": "",
            "sample_label_shas": {},
            "updated_at": "",
        }

    def _save_sync_state(self, state: Dict[str, Any]) -> None:
        state["repo_id"] = self.repo_id
        state["revision"] = self.revision
        state["updated_at"] = utc_now_iso()
        atomic_write_json(self.sync_state_path, state)

    def record_synced_baseline(
        self,
        sample_shas: Dict[str, str],
        *,
        remote_head_sha: Optional[str] = None,
        manifest_sha256: Optional[str] = None,
    ) -> None:
        with self._lock:
            st = self._load_sync_state()
            existing = dict(st.get("sample_label_shas") or {})
            existing.update(sample_shas)
            st["sample_label_shas"] = existing
            if remote_head_sha:
                st["remote_head_sha"] = remote_head_sha
            if manifest_sha256:
                st["manifest_sha256"] = manifest_sha256
            self._save_sync_state(st)

    # ------------------------------------------------------------------
    # Low-level ModelScope /repo/tree & HEAD revision helpers
    # ------------------------------------------------------------------

    def _list_remote_tree(self, api: Any, root: str, *, recursive: bool = False) -> List[Dict[str, Any]]:
        """Query `/api/v1/datasets/{repo_id}/repo/tree` returning per-file Sha256, Size, Type, Revision."""
        if hasattr(api, "list_repo_tree_entries"):
            # Explicit hook for unit tests / custom adapters
            return list(api.list_repo_tree_entries(self.repo_id, root=root, revision=self.revision, recursive=recursive))

        resp = api.legacy._request(
            "GET",
            f"datasets/{self.repo_id}/repo/tree",
            params={
                "Revision": self.revision,
                "Root": root,
                "Recursive": "True" if recursive else "False",
            },
        )
        payload = resp.json() if hasattr(resp, "json") else resp
        data = (payload or {}).get("Data") or {}
        files = data.get("Files") or []
        return [f for f in files if isinstance(f, dict)]

    def _probe_remote_head_sha(self, api: Any, fallback_entries: Sequence[Dict[str, Any]] = ()) -> str:
        """Resolve exact 40-char Git HEAD commit SHA on `master` via 302 redirect or tree Revision."""
        if hasattr(api, "get_branch_head_sha"):
            return str(api.get_branch_head_sha(self.repo_id, revision=self.revision))

        try:
            endpoint = getattr(api.legacy, "endpoint", "https://www.modelscope.cn")
            sess = getattr(api.legacy, "_read_session", None) or getattr(api.legacy, "_session", None)
            if sess is not None:
                encoded_fp = quote("battle_recordings/manifest.parquet", safe="")
                url = f"{endpoint}/api/v1/datasets/{self.repo_id}/repo?Revision={self.revision}&FilePath={encoded_fp}"
                headers = api.legacy._auth_headers() if hasattr(api.legacy, "_auth_headers") else {}
                r = sess.head(url, headers=headers, allow_redirects=False, timeout=10)
                loc = r.headers.get("Location") or r.headers.get("location") or ""
                if loc:
                    qs = parse_qs(urlparse(loc).query)
                    rev = (qs.get("revision") or qs.get("Revision") or [""])[0]
                    if len(rev) == 40:
                        return rev
        except Exception:
            pass

        # Fallback: take Commit Revision field from `/repo/tree` entries (latest modified entry)
        best_ts = -1
        best_sha = ""
        for ent in fallback_entries:
            rev = str(ent.get("Revision") or "")
            ts = int(ent.get("CommittedDate") or 0)
            if len(rev) == 40 and ts >= best_ts:
                best_ts = ts
                best_sha = rev
        return best_sha

    def _download_single_remote_file(
        self,
        api: Any,
        repo_file_path: str,
        dest_file: Path,
        *,
        expected_sha256: str = "",
        file_size: Optional[int] = None,
        progress_callbacks: Optional[List[Any]] = None,
        cancel_event: Optional[threading.Event] = None,
    ) -> Path:
        """Download one repo file cleanly to `dest_file` (caching if SHA-256 already matches)."""
        if expected_sha256 and dest_file.is_file() and sha256_file(dest_file) == expected_sha256:
            return dest_file

        with tempfile.TemporaryDirectory(prefix="baas_ms_dl_") as tmp_s:
            tmp_dir = Path(tmp_s)
            downloader = getattr(api, "downloader", None)
            if downloader is not None and hasattr(downloader, "download_file"):
                dl_kwargs: Dict[str, Any] = {
                    "repo_id": self.repo_id,
                    "repo_type": "dataset",
                    "file_path": repo_file_path,
                    "local_dir": str(tmp_dir),
                    "revision": self.revision,
                }
                if expected_sha256:
                    dl_kwargs["expected_sha256"] = expected_sha256
                if file_size is not None:
                    dl_kwargs["file_size"] = int(file_size)
                if progress_callbacks:
                    dl_kwargs["progress_callbacks"] = progress_callbacks
                if cancel_event is not None:
                    dl_kwargs["_cancel_event"] = cancel_event
                downloaded = Path(downloader.download_file(**dl_kwargs))
            else:
                dl_kwargs = {
                    "repo_id": self.repo_id,
                    "repo_type": "dataset",
                    "file_path": repo_file_path,
                    "local_dir": str(tmp_dir),
                    "revision": self.revision,
                }
                if progress_callbacks:
                    dl_kwargs["progress_callbacks"] = progress_callbacks
                downloaded = Path(api.download_file(**dl_kwargs))

            if cancel_event is not None and cancel_event.is_set():
                return dest_file

            dest_file.parent.mkdir(parents=True, exist_ok=True)
            tmp_target = dest_file.with_name(f".{dest_file.name}.{os.getpid()}.part")
            shutil.move(str(downloaded), str(tmp_target))
            os.replace(tmp_target, dest_file)
        return dest_file

    # ------------------------------------------------------------------
    # 1. Remote Status Dashboard (<50 KB Parquet fetch + offline snapshot)
    # ------------------------------------------------------------------

    def _hydrate_snapshot_overlay(self, snap: Dict[str, Any]) -> Dict[str, Any]:
        classes, _ = self.workspace.get_yolo_classes()
        reg_set = set(classes)
        raw_samples = snap.get("samples") or []
        samples = [
            _normalize_remote_sample_row(dict(r), workspace=self.workspace, registered_classes=reg_set)
            for r in raw_samples
        ]
        return {
            **snap,
            "repo_id": snap.get("repo_id") or self.repo_id,
            "revision": snap.get("revision") or self.revision,
            "token_configured": self.is_token_configured(),
            "samples": samples,
            "class_stats": _normalize_class_stat_rows(snap.get("class_stats") or []),
            "mode_stats": _normalize_mode_stat_rows(snap.get("mode_stats") or []),
        }

    def get_remote_status(self, *, refresh: bool = False) -> Dict[str, Any]:
        token_ok = self.is_token_configured()
        if not refresh and self.snapshot_path.is_file():
            try:
                age = time.time() - self.snapshot_path.stat().st_mtime
                if age < self.snapshot_ttl_sec:
                    snap = json.loads(self.snapshot_path.read_text(encoding="utf-8"))
                    if isinstance(snap, dict) and snap.get("samples") is not None:
                        return self._hydrate_snapshot_overlay(snap)
            except Exception:
                pass

        try:
            api = self._create_api(require_token=False)
            root_entries = self._list_remote_tree(api, "battle_recordings", recursive=False)
            table_entries = self._list_remote_tree(api, "battle_recordings/tables", recursive=False)
            all_entries = [*root_entries, *table_entries]
            by_path = {str(e.get("Path") or ""): e for e in all_entries}
            head_sha = self._probe_remote_head_sha(api, fallback_entries=all_entries)

            cache_root = self.remote_cache_dir
            cache_root.mkdir(parents=True, exist_ok=True)

            target_files = [
                ("battle_recordings/manifest.parquet", cache_root / "manifest.parquet"),
                ("battle_recordings/tables/class_stats.parquet", cache_root / "tables" / "class_stats.parquet"),
                ("battle_recordings/tables/mode_stats.parquet", cache_root / "tables" / "mode_stats.parquet"),
                ("battle_recordings/annotation_tasks.json", cache_root / "annotation_tasks.json"),
            ]
            for repo_fp, local_fp in target_files:
                ent = by_path.get(repo_fp)
                if ent is None:
                    continue
                self._download_single_remote_file(
                    api,
                    repo_fp,
                    local_fp,
                    expected_sha256=str(ent.get("Sha256") or ""),
                    file_size=int(ent["Size"]) if ent.get("Size") is not None else None,
                )

            manifest_rows = (
                pq.read_table(cache_root / "manifest.parquet").to_pylist()
                if (cache_root / "manifest.parquet").is_file()
                else []
            )
            class_rows = (
                pq.read_table(cache_root / "tables" / "class_stats.parquet").to_pylist()
                if (cache_root / "tables" / "class_stats.parquet").is_file()
                else []
            )
            mode_rows = (
                pq.read_table(cache_root / "tables" / "mode_stats.parquet").to_pylist()
                if (cache_root / "tables" / "mode_stats.parquet").is_file()
                else []
            )

            # Determine registered classes from remote class_stats or local yolo_classes.yaml
            local_classes, _ = self.workspace.get_yolo_classes()
            reg_set = set(local_classes) | {
                str(r["class_name"]) for r in class_rows if r.get("is_registered_class") and r.get("class_name")
            }

            synced_at = utc_now_iso()
            snapshot_doc: Dict[str, Any] = {
                "repo_id": self.repo_id,
                "revision": self.revision,
                "connected": True,
                "token_configured": token_ok,
                "synced_at": synced_at,
                "remote_head_sha": head_sha,
                "samples": [
                    _normalize_remote_sample_row(r, workspace=self.workspace, registered_classes=reg_set)
                    for r in manifest_rows
                ],
                "class_stats": _normalize_class_stat_rows(class_rows),
                "mode_stats": _normalize_mode_stat_rows(mode_rows),
            }
            atomic_write_json(self.snapshot_path, snapshot_doc)
            return snapshot_doc

        except Exception as exc:
            err_msg = str(exc)
            if self.snapshot_path.is_file():
                try:
                    cached = json.loads(self.snapshot_path.read_text(encoding="utf-8"))
                    if isinstance(cached, dict):
                        hydrated = self._hydrate_snapshot_overlay(cached)
                        hydrated["connected"] = False
                        hydrated["offline_snapshot"] = True
                        hydrated["error"] = err_msg
                        return hydrated
                except Exception:
                    pass
            return {
                "repo_id": self.repo_id,
                "revision": self.revision,
                "connected": False,
                "token_configured": token_ok,
                "synced_at": None,
                "samples": [],
                "class_stats": [],
                "mode_stats": [],
                "error": err_msg,
            }

    # ------------------------------------------------------------------
    # 2. Zero-MCAP Skeleton Pull (161.2 KiB -> flattened into battle_root)
    # ------------------------------------------------------------------

    def pull_skeleton(
        self,
        *,
        preserve_dirty_labels_for: Optional[set[str]] = None,
        progress_cb: Optional[Callable[[Dict[str, Any]], None]] = None,
    ) -> Dict[str, Any]:
        api = self._create_api(require_token=False)
        sync_state = self._load_sync_state()
        baseline_shas: Dict[str, str] = dict(sync_state.get("sample_label_shas") or {})
        protected_sids = set(preserve_dirty_labels_for or ())

        with tempfile.TemporaryDirectory(prefix="baas_ms_skel_") as tmp_s:
            tmp_dir = Path(tmp_s)
            api.download_repo(
                repo_id=self.repo_id,
                repo_type="dataset",
                revision=self.revision,
                local_dir=str(tmp_dir),
                allow_patterns=["battle_recordings/*"],
                ignore_patterns=["*.mcap"],
                max_workers=4,
            )

            src_root = tmp_dir / "battle_recordings"
            if not src_root.is_dir():
                src_root = tmp_dir

            downloaded_files = 0
            total_bytes = 0
            preserved_dirty: List[str] = []
            pulled_sample_shas: Dict[str, str] = {}

            for src_file in sorted(p for p in src_root.rglob("*") if p.is_file()):
                rel = src_file.relative_to(src_root)
                if rel.suffix.lower() == ".mcap" or any(part.startswith(".ms_") for part in rel.parts):
                    continue

                dest_file = self.workspace.battle_root / rel
                payload = src_file.read_bytes()
                incoming_sha = sha256_file(src_file)

                # Never clobber unpushed local labels.pb edits!
                if len(rel.parts) == 3 and rel.parts[0] == "samples" and rel.parts[2] == "labels.pb":
                    sid = rel.parts[1]
                    pulled_sample_shas[sid] = incoming_sha
                    if sid in protected_sids:
                        preserved_dirty.append(sid)
                        continue
                    if dest_file.is_file():
                        local_sha = sha256_file(dest_file)
                        base_sha = baseline_shas.get(sid)
                        if base_sha is not None and local_sha != base_sha and local_sha != incoming_sha:
                            preserved_dirty.append(sid)
                            continue
                    atomic_write_bytes(dest_file, payload)
                    self.workspace.invalidate_sample(sid)
                elif rel.as_posix() == "yolo_classes.yaml" and dest_file.is_file():
                    # Adopt remote yolo_classes.yaml as canonical prefix and append any offline local-only tail classes!
                    remote_names, _ = load_yolo_classes_yaml(src_file)
                    local_names, _ = load_yolo_classes_yaml(dest_file)
                    remote_set = set(remote_names)
                    merged_names = [*remote_names, *[n for n in local_names if n not in remote_set]]
                    atomic_write_bytes(dest_file, format_yolo_classes_yaml_bytes(merged_names))
                else:
                    atomic_write_bytes(dest_file, payload)

                downloaded_files += 1
                total_bytes += len(payload)
                if progress_cb is not None:
                    progress_cb(
                        {
                            "type": "pull_progress",
                            "sample_id": "__skeleton__",
                            "file": rel.as_posix(),
                            "downloaded_bytes": total_bytes,
                            "total_bytes": total_bytes,
                            "status": "downloading",
                            "done": False,
                        }
                    )

        # Also seed baseline SHAs from pulled manifest.parquet for samples with 0 labels.pb
        manifest_sha = sha256_file(self.workspace.battle_root / "manifest.parquet")
        if (self.workspace.battle_root / "manifest.parquet").is_file():
            for row in pq.read_table(self.workspace.battle_root / "manifest.parquet").to_pylist():
                sid = str(row.get("sample_id") or "")
                if sid and sid not in pulled_sample_shas:
                    pulled_sample_shas[sid] = str(row.get("label_sha256") or "")

        head_sha = self._probe_remote_head_sha(api)
        self.record_synced_baseline(pulled_sample_shas, remote_head_sha=head_sha, manifest_sha256=manifest_sha)

        sample_count = (
            sum(
                1
                for p in self.workspace.samples_root.iterdir()
                if p.is_dir() and ((p / "metadata.yaml").is_file() or bool(list(p.glob("*.mcap"))))
            )
            if self.workspace.samples_root.is_dir()
            else 0
        )
        if progress_cb is not None:
            progress_cb(
                {
                    "type": "pull_progress",
                    "sample_id": "__skeleton__",
                    "downloaded_bytes": total_bytes,
                    "total_bytes": total_bytes,
                    "status": "done",
                    "done": True,
                }
            )
        return {
            "ok": True,
            "downloaded_files": downloaded_files,
            "total_bytes": total_bytes,
            "sample_count": sample_count,
            "preserved_dirty_samples": preserved_dirty,
            "revision": head_sha or self.revision,
        }

    # ------------------------------------------------------------------
    # 3. Single-Session On-Demand Pull + Cancellation
    # ------------------------------------------------------------------

    def cancel_pull(self, sample_id: Optional[str] = None) -> Dict[str, Any]:
        cancelled: List[str] = []
        with self._lock:
            if sample_id:
                ev = self._cancel_events.get(sample_id)
                if ev is not None:
                    ev.set()
                    cancelled.append(sample_id)
            else:
                for sid, ev in self._cancel_events.items():
                    ev.set()
                    cancelled.append(sid)
        return {"ok": True, "cancelled_samples": cancelled}

    def pull_sample(
        self,
        sample_id: str,
        *,
        progress_cb: Optional[Callable[[Dict[str, Any]], None]] = None,
    ) -> Dict[str, Any]:
        api = self._create_api(require_token=False)
        cancel_ev = threading.Event()
        with self._lock:
            prev_ev = self._cancel_events.get(sample_id)
            if prev_ev is not None:
                prev_ev.set()
            self._cancel_events[sample_id] = cancel_ev

        try:
            entries = [
                e
                for e in self._list_remote_tree(api, f"battle_recordings/samples/{sample_id}", recursive=False)
                if e.get("Type") != "tree"
            ]
            if not entries:
                raise AnnotatorError(
                    "REMOTE_SAMPLE_NOT_FOUND",
                    f"Sample {sample_id!r} not found in remote {self.repo_id}@{self.revision}.",
                    status_code=404,
                )

            total_bytes = sum(max(0, int(e.get("Size") or 0)) for e in entries)
            started_t = time.perf_counter()
            state_box = {"completed_files_bytes": 0, "current_file_bytes": 0, "last_emit_t": 0.0}

            from modelscope_hub import ProgressCallback

            def _make_progress_cls(file_label: str) -> type:
                class _SampleTransferProgress(ProgressCallback):
                    def __init__(self, filename: str, file_size: int) -> None:
                        super().__init__(filename, file_size)
                        state_box["current_file_bytes"] = 0

                    def update(self, size: int) -> None:
                        state_box["current_file_bytes"] = max(0, state_box["current_file_bytes"] + int(size))
                        now = time.perf_counter()
                        if progress_cb is not None and (now - state_box["last_emit_t"]) >= 0.08:
                            state_box["last_emit_t"] = now
                            dl_now = min(
                                total_bytes,
                                state_box["completed_files_bytes"] + state_box["current_file_bytes"],
                            )
                            elapsed = max(1e-3, now - started_t)
                            progress_cb(
                                {
                                    "type": "pull_progress",
                                    "sample_id": sample_id,
                                    "file": file_label,
                                    "received": dl_now,
                                    "total": total_bytes,
                                    "downloaded_bytes": dl_now,
                                    "total_bytes": total_bytes,
                                    "speed_bps": round(dl_now / elapsed, 1),
                                    "status": "downloading",
                                    "done": False,
                                }
                            )

                    def end(self) -> None:
                        pass

                return _SampleTransferProgress

            # Ensure yolo_classes.yaml is present locally
            if not self.workspace.classes_yaml_path.is_file():
                try:
                    self._download_single_remote_file(
                        api,
                        "battle_recordings/yolo_classes.yaml",
                        self.workspace.classes_yaml_path,
                    )
                except Exception:
                    pass

            sync_state = self._load_sync_state()
            baseline_shas: Dict[str, str] = dict(sync_state.get("sample_label_shas") or {})
            dest_sample_dir = self.workspace.samples_root / sample_id
            dest_sample_dir.mkdir(parents=True, exist_ok=True)

            # Release Windows mmap on existing sample before replacing .mcap
            self.workspace.invalidate_sample(sample_id)

            pulled_files: List[str] = []
            remote_label_sha = ""
            for ent in entries:
                if cancel_ev.is_set():
                    break
                repo_fp = str(ent.get("Path") or "")
                fname = Path(repo_fp).name
                fsize = int(ent.get("Size") or 0)
                fsha = str(ent.get("Sha256") or "")
                dest_fp = dest_sample_dir / fname

                if fname == "labels.pb":
                    remote_label_sha = fsha
                    if dest_fp.is_file():
                        local_sha = sha256_file(dest_fp)
                        base_sha = baseline_shas.get(sample_id)
                        if base_sha is not None and local_sha != base_sha and local_sha != fsha:
                            # Keep dirty local labels.pb intact!
                            state_box["completed_files_bytes"] += fsize
                            continue

                prog_cls = _make_progress_cls(fname)
                self._download_single_remote_file(
                    api,
                    repo_fp,
                    dest_fp,
                    expected_sha256=fsha,
                    file_size=fsize,
                    progress_callbacks=[prog_cls],
                    cancel_event=cancel_ev,
                )
                if cancel_ev.is_set():
                    break
                state_box["completed_files_bytes"] += fsize
                pulled_files.append(fname)

            if cancel_ev.is_set():
                if progress_cb is not None:
                    progress_cb(
                        {
                            "type": "pull_progress",
                            "sample_id": sample_id,
                            "downloaded_bytes": state_box["completed_files_bytes"],
                            "total_bytes": total_bytes,
                            "status": "cancelled",
                            "done": False,
                        }
                    )
                return {"ok": False, "sample_id": sample_id, "status": "cancelled"}

            self.workspace.invalidate_sample(sample_id)
            self.record_synced_baseline({sample_id: remote_label_sha})
            elapsed_total = max(1e-3, time.perf_counter() - started_t)
            if progress_cb is not None:
                progress_cb(
                    {
                        "type": "pull_progress",
                        "sample_id": sample_id,
                        "received": total_bytes,
                        "total": total_bytes,
                        "downloaded_bytes": total_bytes,
                        "total_bytes": total_bytes,
                        "speed_bps": round(total_bytes / elapsed_total, 1),
                        "status": "done",
                        "done": True,
                    }
                )
            return {
                "ok": True,
                "sample_id": sample_id,
                "status": "done",
                "downloaded_bytes": total_bytes,
                "files": pulled_files,
            }
        finally:
            with self._lock:
                if self._cancel_events.get(sample_id) is cancel_ev:
                    self._cancel_events.pop(sample_id, None)

    # ------------------------------------------------------------------
    # 4. Pre-Push CAS + Local Index Rebuild + Staged Atomic Push
    # ------------------------------------------------------------------

    def _detect_dirty_samples(self, baseline_shas: Dict[str, str]) -> List[str]:
        dirty: List[str] = []
        manifest_map = self.workspace._read_manifest_map()
        if not self.workspace.samples_root.is_dir():
            return dirty
        for sdir in sorted(p for p in self.workspace.samples_root.iterdir() if p.is_dir()):
            lp = sdir / "labels.pb"
            if not lp.is_file():
                continue
            sid = sdir.name
            cur_sha = sha256_file(lp)
            base_sha = baseline_shas.get(sid)
            if base_sha is None:
                base_sha = str((manifest_map.get(sid) or {}).get("label_sha256") or "")
            if cur_sha != base_sha:
                dirty.append(sid)
        return dirty

    def push_annotations(
        self,
        *,
        sample_ids: Optional[Sequence[str]] = None,
        commit_message: Optional[str] = None,
        expected_remote_sha: Optional[str] = None,
    ) -> Dict[str, Any]:
        api = self._create_api(require_token=True)
        sync_state = self._load_sync_state()
        baseline_shas: Dict[str, str] = dict(sync_state.get("sample_label_shas") or {})

        if sample_ids:
            targets = sorted({str(s) for s in sample_ids if str(s).strip()})
            for sid in targets:
                lp = self.workspace.samples_root / sid / "labels.pb"
                if not lp.is_file():
                    raise AnnotatorError(
                        "LABELS_NOT_FOUND",
                        f"Cannot push {sid}: local labels.pb does not exist.",
                        status_code=404,
                    )
        else:
            targets = self._detect_dirty_samples(baseline_shas)

        if not targets:
            return {
                "ok": True,
                "commit_sha": sync_state.get("remote_head_sha") or "",
                "revision": self.revision,
                "uploaded_files": [],
                "total_bytes": 0,
                "message": "No modified labels.pb samples to push.",
            }

        # 1. Pre-push remote tree & HEAD CAS verification
        root_entries = self._list_remote_tree(api, "battle_recordings", recursive=False)
        root_by_path = {str(e.get("Path") or ""): e for e in root_entries}
        remote_head_sha = self._probe_remote_head_sha(api, fallback_entries=root_entries)

        if expected_remote_sha and remote_head_sha and expected_remote_sha != remote_head_sha:
            raise RevisionConflictError(
                f"Remote {self.repo_id}@{self.revision} HEAD moved: expected {expected_remote_sha}, got {remote_head_sha}",
                details={"expected_remote_sha": expected_remote_sha, "actual_remote_sha": remote_head_sha},
            )

        manifest_map = self.workspace._read_manifest_map()
        for sid in targets:
            local_lp = self.workspace.samples_root / sid / "labels.pb"
            local_sha = sha256_file(local_lp)
            sample_entries = self._list_remote_tree(api, f"battle_recordings/samples/{sid}", recursive=False)
            remote_lp_ent = next(
                (e for e in sample_entries if Path(str(e.get("Path") or "")).name == "labels.pb"),
                None,
            )
            remote_lsha = str(remote_lp_ent.get("Sha256") or "") if remote_lp_ent else ""
            base_lsha = baseline_shas.get(sid)
            if base_lsha is None:
                base_lsha = str((manifest_map.get(sid) or {}).get("label_sha256") or "")

            if remote_lsha and remote_lsha != base_lsha and remote_lsha != local_sha:
                raise RevisionConflictError(
                    f"Remote conflict on samples/{sid}/labels.pb: remote SHA-256 ({remote_lsha[:12]}) "
                    f"diverged from synced baseline ({base_lsha[:12] if base_lsha else 'none'}).",
                    details={
                        "sample_id": sid,
                        "expected_remote_label_sha256": base_lsha,
                        "actual_remote_label_sha256": remote_lsha,
                        "local_label_sha256": local_sha,
                    },
                )

        # 2. Auto-rebase skeleton if remote manifest.parquet advanced on OTHER samples!
        remote_manifest_ent = root_by_path.get("battle_recordings/manifest.parquet")
        remote_manifest_sha = str(remote_manifest_ent.get("Sha256") or "") if remote_manifest_ent else ""
        base_manifest_sha = str(sync_state.get("manifest_sha256") or "")
        local_manifest_path = self.workspace.battle_root / "manifest.parquet"
        if not local_manifest_path.is_file() or (
            remote_manifest_sha and base_manifest_sha and remote_manifest_sha != base_manifest_sha
        ):
            self.pull_skeleton(preserve_dirty_labels_for=set(targets))

        # 3. Reconcile distributed labels.pb vocabularies + rebuild derived Parquet/Protobuf index (with 409 shrink guard!)
        try:
            sync_summary = sync_battle_dataset(
                self.workspace.battle_root,
                allow_prune=False,
                canonicalize_in_place=True,
            )
        except PartialCacheSyncBlockedError as exc:
            raise AnnotatorError(
                exc.code,
                str(exc),
                status_code=409,
                exit_code=3,
                details={
                    "missing_samples": exc.missing_samples[:32],
                    "resolved_count": exc.resolved_count,
                    "existing_count": exc.existing_count,
                },
            ) from exc

        for c_sid in sync_summary.get("canonicalized_samples") or []:
            self.workspace.invalidate_sample(c_sid)

        all_push_sids = sorted(set(targets) | set(sync_summary.get("canonicalized_samples") or []))

        # 4. Stage ONLY the 6 index/registry files + target/canonicalized samples/<sid>/labels.pb in a clean temp folder!
        rel_files_to_stage = [
            Path("manifest.parquet"),
            Path("tables/class_stats.parquet"),
            Path("tables/mode_stats.parquet"),
            Path("dataset_index.pb"),
            Path("annotation_tasks.json"),
            Path("yolo_classes.yaml"),
            *[Path("samples") / sid / "labels.pb" for sid in all_push_sids],
        ]

        msg = (
            commit_message.strip()
            if commit_message and commit_message.strip()
            else f"Annotate {', '.join(targets[:4])}{'...' if len(targets) > 4 else ''} "
            f"({sync_summary['total_verified_frames']} verified frames, {sync_summary['total_boxes']} boxes)"
        )

        uploaded_rel: List[str] = []
        total_bytes = 0
        with tempfile.TemporaryDirectory(prefix="baas_ms_push_") as stage_s:
            stage_dir = Path(stage_s)
            for rel_fp in rel_files_to_stage:
                src_fp = self.workspace.battle_root / rel_fp
                if not src_fp.is_file():
                    continue
                dst_fp = stage_dir / rel_fp
                dst_fp.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src_fp, dst_fp)
                uploaded_rel.append(f"battle_recordings/{rel_fp.as_posix()}")
                total_bytes += dst_fp.stat().st_size

            commit_info = api.upload_folder(
                repo_id=self.repo_id,
                repo_type="dataset",
                folder_path=str(stage_dir),
                path_in_repo="battle_recordings",
                revision=self.revision,
                commit_message=msg,
                max_workers=4,
                use_cache=False,
                disable_tqdm=True,
            )

        commit_sha = str(getattr(commit_info, "oid", "") or "")
        if not commit_sha:
            commit_sha = self._probe_remote_head_sha(api)

        # 5. Record updated SHA-256 baselines & refresh remote status snapshot
        new_sample_shas = {
            sid: sha256_file(self.workspace.samples_root / sid / "labels.pb") for sid in all_push_sids
        }
        new_manifest_sha = sha256_file(self.workspace.battle_root / "manifest.parquet")
        self.record_synced_baseline(
            new_sample_shas,
            remote_head_sha=commit_sha,
            manifest_sha256=new_manifest_sha,
        )
        try:
            self.get_remote_status(refresh=True)
        except Exception:
            pass

        return {
            "ok": True,
            "commit_sha": commit_sha,
            "revision": self.revision,
            "uploaded_files": uploaded_rel,
            "total_bytes": total_bytes,
            "sample_ids": targets,
            "sync_summary": sync_summary,
        }
