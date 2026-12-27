"""Loopback FastAPI + WebSocket (`/ws/annotator`) + Streamable HTTP MCP (`/mcp`) Companion Server.

Binds strictly to loopback (`127.0.0.1:8765`), serving the Tauri `pur1fy_dev` CVAT 4-point
annotation workbench, ModelScope `Pur1fy/BAAS-Dataset` sync endpoints, AI assist delegation,
and live external-CLI/MCP disk-change notifications.
"""

from __future__ import annotations

import asyncio
import importlib.util
import json
import os
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Set

from fastapi import FastAPI, Query, Request, Response, WebSocket, WebSocketDisconnect
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import JSONResponse

from sync_battle_index import PartialCacheSyncBlockedError

from . import __version__
from .calibration import calibration_queue, confirm_reference
from .columnar_store import BattleDatasetWorkspace, ColumnarSampleStore
from .mcp_cli import McpToolDispatcher
from .models import (
    MODELSCOPE_DEFAULT_REPO_ID,
    MODELSCOPE_DEFAULT_REVISION,
    AnnotatorError,
    ValidationFailureError,
    atomic_write_json,
    sha256_file,
    utc_now_iso,
)
from .ms_sync import ModelScopeSyncManager

_ALLOWED_LOOPBACK_HOSTS = frozenset({"127.0.0.1", "localhost", "::1"})


def _probe_runtime_capabilities() -> Dict[str, bool]:
    return {
        "verified_pixel_review": True,
        "onnx": importlib.util.find_spec("onnxruntime") is not None,
        "modelscope": importlib.util.find_spec("modelscope_hub") is not None,
        "cv2": importlib.util.find_spec("cv2") is not None,
    }


class WebSocketHub:
    """Broadcasts real-time annotator events to connected Tauri WebSocket clients."""

    def __init__(self) -> None:
        self._clients: Set[WebSocket] = set()
        self._loop: Optional[asyncio.AbstractEventLoop] = None

    def bind_loop(self, loop: asyncio.AbstractEventLoop) -> None:
        self._loop = loop

    async def connect(self, ws: WebSocket) -> None:
        await ws.accept()
        self._clients.add(ws)

    def disconnect(self, ws: WebSocket) -> None:
        self._clients.discard(ws)

    async def broadcast(self, event: Dict[str, Any]) -> None:
        if not self._clients:
            return
        dead: List[WebSocket] = []
        payload = json.dumps(event, ensure_ascii=False)
        for ws in list(self._clients):
            try:
                await ws.send_text(payload)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self._clients.discard(ws)

    def broadcast_from_thread(self, event: Dict[str, Any]) -> None:
        """Thread-safe fire-and-forget broadcast usable inside `asyncio.to_thread` workers."""
        loop = self._loop
        if loop is None or loop.is_closed() or not self._clients:
            return
        try:
            running = asyncio.get_running_loop()
        except RuntimeError:
            running = None

        if running is loop:
            loop.create_task(self.broadcast(event))
        else:
            asyncio.run_coroutine_threadsafe(self.broadcast(event), loop)


class AnnotatorDaemonContainer:
    """Holds shared Workspace, ModelScopeSyncManager, AssistService, WebSocketHub & MCP Dispatcher."""

    def __init__(
        self,
        battle_root: Path | str,
        *,
        repo_id: str = MODELSCOPE_DEFAULT_REPO_ID,
        revision: str = MODELSCOPE_DEFAULT_REVISION,
        appdata_dir: Optional[Path] = None,
        hub_api_factory: Optional[Callable[[Optional[str]], Any]] = None,
        assist_service: Optional[Any] = None,
        daemon_host: Optional[str] = None,
        daemon_port: Optional[int] = None,
    ) -> None:
        self.workspace = BattleDatasetWorkspace(battle_root)
        self.appdata_dir = appdata_dir
        self.ms_sync = ModelScopeSyncManager(
            self.workspace,
            repo_id=repo_id,
            revision=revision,
            appdata_dir=appdata_dir,
            hub_api_factory=hub_api_factory,
        )
        self.ws_hub = WebSocketHub()
        self._assist_instance = assist_service
        self.daemon_host = daemon_host
        self.daemon_port = daemon_port
        self.capabilities = _probe_runtime_capabilities()
        self._last_review_shas: Dict[str, str] = {}

        self.mcp_dispatcher = McpToolDispatcher(
            self.workspace,
            assist_getter=self.get_assist,
            appdata_dir=appdata_dir,
            enforce_lease=True,
            use_filelock=False,
            on_event=self.ws_hub.broadcast_from_thread,
        )

    def get_assist(self) -> Any:
        if self._assist_instance is None:
            try:
                from .assist import AssistService

                self._assist_instance = AssistService(
                    battle_root=self.workspace.battle_root,
                    appdata_dir=self.appdata_dir,
                )
            except Exception:
                self._assist_instance = None
        return self._assist_instance

    def resolve_formation_roles(self, store: ColumnarSampleStore) -> Optional[List[Dict[str, Any]]]:
        assist = self.get_assist()
        if assist is not None and hasattr(assist, "resolve_formation_roles"):
            try:
                return assist.resolve_formation_roles(store.formation, store.yolo_class_names)
            except Exception:
                return None
        return None

    def resolve_enemy_formation_roles(self, store: ColumnarSampleStore) -> Optional[List[Dict[str, Any]]]:
        if not store.enemy_formation:
            return []
        assist = self.get_assist()
        if assist is not None and hasattr(assist, "resolve_formation_roles"):
            try:
                return assist.resolve_formation_roles(store.enemy_formation, store.yolo_class_names)
            except Exception:
                return None
        return None

    def known_schaledb_names(self) -> Optional[Set[str]]:
        assist = self.get_assist()
        if assist is not None and getattr(getattr(assist, "schaledb", None), "is_loaded", False):
            return set(assist.schaledb.by_en_name.keys())
        return None

    @property
    def daemon_marker_path(self) -> Path:
        return self.workspace.battle_root / ".annotator_daemon.json"

    def write_daemon_marker(self) -> None:
        if self.daemon_host and self.daemon_port and self.workspace.battle_root.is_dir():
            try:
                atomic_write_json(
                    self.daemon_marker_path,
                    {
                        "pid": os.getpid(),
                        "host": self.daemon_host,
                        "port": int(self.daemon_port),
                        "battle_root": str(self.workspace.battle_root),
                        "version": __version__,
                        "started_at": utc_now_iso(),
                    },
                )
            except OSError:
                pass

    def remove_daemon_marker(self) -> None:
        try:
            self.daemon_marker_path.unlink(missing_ok=True)
        except OSError:
            pass

    async def poll_external_disk_changes(self) -> None:
        """Detect external CLI edits on open samples and push live WebSocket updates."""
        while True:
            await asyncio.sleep(1.0)
            try:
                classes, _ = self.workspace.get_yolo_classes()
                open_items = list(self.workspace._stores.items())
                for sid, st in open_items:
                    prev_lsha = st.labels_sha256
                    if st.reload_if_changed_on_disk(global_yolo_classes=classes):
                        await self.ws_hub.broadcast(
                            {
                                "type": "labels_updated",
                                "sample_id": sid,
                                "prev_sha256": prev_lsha,
                                "labels_sha256": st.labels_sha256,
                                "actor": "external_disk",
                                "summary": "External labels.pb update detected on disk",
                            }
                        )
                    cur_rsha = sha256_file(st.review_path)
                    prev_rsha = self._last_review_shas.get(sid)
                    if prev_rsha is None:
                        self._last_review_shas[sid] = cur_rsha
                    elif cur_rsha != prev_rsha:
                        self._last_review_shas[sid] = cur_rsha
                        await self.ws_hub.broadcast(
                            {
                                "type": "review_updated",
                                "sample_id": sid,
                                "review_sha256": cur_rsha,
                                "label_sha256": st.labels_sha256,
                            }
                        )
            except asyncio.CancelledError:
                break
            except Exception:
                pass


def create_app(
    battle_root: Path | str,
    *,
    repo_id: str = MODELSCOPE_DEFAULT_REPO_ID,
    revision: str = MODELSCOPE_DEFAULT_REVISION,
    appdata_dir: Optional[Path] = None,
    hub_api_factory: Optional[Callable[[Optional[str]], Any]] = None,
    assist_service: Optional[Any] = None,
    daemon_host: Optional[str] = None,
    daemon_port: Optional[int] = None,
) -> FastAPI:
    """Create the FastAPI application instance."""
    container = AnnotatorDaemonContainer(
        battle_root,
        repo_id=repo_id,
        revision=revision,
        appdata_dir=appdata_dir,
        hub_api_factory=hub_api_factory,
        assist_service=assist_service,
        daemon_host=daemon_host,
        daemon_port=daemon_port,
    )

    @asynccontextmanager
    async def lifespan(_app: FastAPI):
        container.ws_hub.bind_loop(asyncio.get_running_loop())
        container.write_daemon_marker()
        watcher_task = asyncio.create_task(container.poll_external_disk_changes())
        try:
            yield
        finally:
            watcher_task.cancel()
            try:
                await watcher_task
            except asyncio.CancelledError:
                pass
            container.remove_daemon_marker()
            container.workspace.close_all()

    app = FastAPI(
        title="BAAS Battle Annotator Companion Service",
        version=__version__,
        lifespan=lifespan,
    )
    app.state.container = container

    app.add_middleware(
        CORSMiddleware,
        allow_origin_regex=r"^(tauri://localhost|https?://tauri\.localhost|https?://(127\.0\.0\.1|localhost)(:\d+)?)$",
        allow_credentials=True,
        allow_methods=["*"],
        allow_headers=["*"],
        expose_headers=["ETag", "Cache-Control"],
    )

    # ------------------------------------------------------------------
    # Structured Domain Exception Handlers
    # ------------------------------------------------------------------

    @app.exception_handler(AnnotatorError)
    async def _handle_annotator_error(_req: Request, exc: AnnotatorError) -> JSONResponse:
        return JSONResponse(status_code=exc.status_code, content=exc.to_dict())

    @app.exception_handler(PartialCacheSyncBlockedError)
    async def _handle_shrink_error(_req: Request, exc: PartialCacheSyncBlockedError) -> JSONResponse:
        return JSONResponse(
            status_code=409,
            content={
                "code": exc.code,
                "error": exc.code,
                "message": str(exc),
                "details": {
                    "missing_samples": exc.missing_samples[:32],
                    "resolved_count": exc.resolved_count,
                    "existing_count": exc.existing_count,
                },
            },
        )

    # ------------------------------------------------------------------
    # Health, Overview, Remote Status & Workspace Root
    # ------------------------------------------------------------------

    @app.get("/api/v1/health")
    @app.get("/healthz")
    @app.get("/status")
    async def get_health() -> Dict[str, Any]:
        samples_root = container.workspace.samples_root
        sample_count = (
            sum(
                1
                for p in samples_root.iterdir()
                if p.is_dir() and ((p / "metadata.yaml").is_file() or bool(list(p.glob("*.mcap"))))
            )
            if samples_root.is_dir()
            else 0
        )
        return {
            "status": "ok",
            "version": __version__,
            "battle_root": str(container.workspace.battle_root),
            "sample_count": sample_count,
            "capabilities": container.capabilities,
        }

    @app.get("/api/v1/overview")
    async def get_overview() -> Dict[str, Any]:
        return await asyncio.to_thread(container.workspace.get_overview, limit=0)

    @app.get("/api/v1/calibration")
    async def get_calibration() -> Dict[str, Any]:
        return await asyncio.to_thread(calibration_queue, container.workspace, container.appdata_dir)

    @app.get("/api/v1/remote/status")
    async def get_remote_status(refresh: int = Query(0)) -> Dict[str, Any]:
        return await asyncio.to_thread(container.ms_sync.get_remote_status, refresh=bool(refresh))

    @app.post("/api/v1/config/root")
    async def post_config_root(request: Request) -> Dict[str, Any]:
        body = await request.json()
        raw_root = str((body or {}).get("battle_root") or "").strip()
        if not raw_root:
            raise ValidationFailureError("battle_root is required.")
        new_root = Path(raw_root).expanduser().resolve()
        if not new_root.exists():
            new_root.mkdir(parents=True, exist_ok=True)
        container.remove_daemon_marker()
        container.workspace.set_battle_root(new_root)
        assist = container._assist_instance
        if assist is not None and hasattr(assist, "set_battle_root"):
            assist.set_battle_root(new_root)
        container.write_daemon_marker()
        ov = await asyncio.to_thread(container.workspace.get_overview, limit=0)
        return {
            "battle_root": str(container.workspace.battle_root),
            "sample_count": ov["total_samples"],
            "overview": ov,
        }

    # ------------------------------------------------------------------
    # 100k-Frame Sample Timeline, 256-Frame CSR Window & O(1) Entity PNGs
    # ------------------------------------------------------------------

    @app.get("/api/v1/samples/{sample_id}")
    async def get_sample_detail(sample_id: str) -> Dict[str, Any]:
        store = container.workspace.get_sample_store(sample_id)
        roles = container.resolve_formation_roles(store)
        enemy_roles = container.resolve_enemy_formation_roles(store)
        return store.build_sample_payload(
            formation_roles=roles,
            enemy_formation_roles=enemy_roles,
        )

    @app.get("/api/v1/samples/{sample_id}/window")
    async def get_sample_window(
        sample_id: str,
        start: int = Query(0, ge=0),
        count: int = Query(256, ge=1, le=1024),
    ) -> Dict[str, Any]:
        store = container.workspace.get_sample_store(sample_id)
        return store.get_window(start=start, count=count)

    @app.get("/api/v1/samples/{sample_id}/entities/{entity_id}.png")
    async def get_entity_png(sample_id: str, entity_id: int, request: Request) -> Response:
        etag = f'"{sample_id}-e{entity_id}"'
        if request.headers.get("if-none-match") == etag:
            return Response(status_code=304, headers={"ETag": etag})
        store = container.workspace.get_sample_store(sample_id)
        png_bytes = store.get_entity_png_bytes(entity_id)
        return Response(
            content=png_bytes,
            media_type="image/png",
            headers={
                "ETag": etag,
                "Cache-Control": "public, max-age=31536000, immutable",
            },
        )

    @app.get("/api/v1/samples/{sample_id}/frames/{frame_idx}.png")
    async def get_frame_png(sample_id: str, frame_idx: int, request: Request) -> Response:
        store = container.workspace.get_sample_store(sample_id)
        if frame_idx < 0 or frame_idx >= store.frame_count:
            raise AnnotatorError("FRAME_OUT_OF_RANGE", f"frame_idx={frame_idx} out of range", status_code=404)
        entity_id = int(store.ref_frame[frame_idx])
        etag = f'"{sample_id}-e{entity_id}"'
        if request.headers.get("if-none-match") == etag:
            return Response(status_code=304, headers={"ETag": etag})
        png_bytes = store.get_frame_png_bytes(frame_idx)
        if png_bytes is None:
            raise AnnotatorError("FRAME_NOT_AVAILABLE", f"No PNG available for frame {frame_idx}", status_code=404)
        return Response(
            content=png_bytes,
            media_type="image/png",
            headers={
                "ETag": etag,
                "Cache-Control": "public, max-age=31536000, immutable",
            },
        )

    # ------------------------------------------------------------------
    # Vectorized Atomic CSR Patch, Writer Lease, Sidecar Review & Classes
    # ------------------------------------------------------------------

    @app.post("/api/v1/samples/{sample_id}/patch")
    async def post_sample_patch(sample_id: str, request: Request) -> Dict[str, Any]:
        body = await request.json()
        ops = (body or {}).get("operations")
        if not isinstance(ops, list):
            raise ValidationFailureError("operations list is required.")
        actor = (body or {}).get("actor")
        if actor not in ("human_ui", "ai_agent"):
            raise ValidationFailureError("An explicit patch actor is required.")
        expected_sha = (body or {}).get("expected_labels_sha256")
        target_src = (body or {}).get("target_label_source")
        preview_only = bool((body or {}).get("preview_only", False))
        on_hv = str((body or {}).get("on_human_verified") or "reject")

        store = container.workspace.get_sample_store(sample_id)
        known_names = container.known_schaledb_names() if actor == "ai_agent" else None
        res = await asyncio.to_thread(
            store.apply_operations,
            ops,
            expected_labels_sha256=expected_sha,
            actor=actor,
            checked_frames=body.get("checked_frames"),
            target_label_source=int(target_src) if target_src is not None else None,
            preview_only=preview_only,
            on_human_verified=on_hv,
            enforce_lease=True,
            auto_register_class_fn=lambda cname: int(
                container.workspace.register_class(
                    cname,
                    actor=actor,
                    known_schaledb_names=known_names,
                    sample_id=sample_id,
                )["cls_id"]
            ),
        )
        if res.applied and res.labels_sha256 != res.prev_sha256:
            await container.ws_hub.broadcast(
                {
                    "type": "labels_updated",
                    "sample_id": sample_id,
                    "prev_sha256": res.prev_sha256,
                    "labels_sha256": res.labels_sha256,
                    "actor": str(actor),
                    "changed_ranges": res.diff_ranges,
                }
            )
        if res.diverted_proposal_ids:
            rev = store.get_review_report()
            container._last_review_shas[sample_id] = rev["review_sha256"]
            await container.ws_hub.broadcast(
                {
                    "type": "review_updated",
                    "sample_id": sample_id,
                    "review_sha256": rev["review_sha256"],
                    "label_sha256": rev["labels_sha256"],
                    "open_count": rev["report"]["summary"]["open_count"],
                }
            )
        return res.to_dict()

    @app.post("/api/v1/samples/{sample_id}/lease")
    async def post_sample_lease(sample_id: str, request: Request) -> Dict[str, Any]:
        body = await request.json()
        lease = str((body or {}).get("writer_lease") or "").strip().lower()
        if lease not in ("ui", "mcp"):
            raise ValidationFailureError("writer_lease must be 'ui' or 'mcp'.")
        store = container.workspace.get_sample_store(sample_id)
        store.writer_lease = lease
        await container.ws_hub.broadcast(
            {
                "type": "lease_changed",
                "sample_id": sample_id,
                "writer_lease": lease,
                "active_tool": store.active_tool,
            }
        )
        return {"sample_id": sample_id, "writer_lease": lease}

    @app.get("/api/v1/samples/{sample_id}/review")
    async def get_sample_review(sample_id: str) -> Dict[str, Any]:
        store = container.workspace.get_sample_store(sample_id)
        rev = store.get_review_report()
        report = dict(rev["report"])
        return {
            **report,
            "sample_id": sample_id,
            "review_sha256": rev["review_sha256"],
            "labels_sha256": rev["labels_sha256"],
            "report": report,
        }

    @app.post("/api/v1/samples/{sample_id}/review")
    async def post_sample_review(sample_id: str, request: Request) -> Dict[str, Any]:
        body = await request.json() or {}
        op = str(body.get("op") or "list")
        if op == "confirm_calibration":
            return await asyncio.to_thread(
                confirm_reference, container.workspace, container.appdata_dir, sample_id, body
            )
        actor = body.get("actor", "ai_agent")
        store = container.workspace.get_sample_store(sample_id)
        res = await asyncio.to_thread(
            store.manage_review,
            op=op,
            body_checked=body.get("body_checked"),
            hp_checked=body.get("hp_checked"),
            verification_token=body.get("verification_token"),
            issues=body.get("issues"),
            issue_id=body.get("issue_id"),
            issue_ids=body.get("issue_ids"),
            action=body.get("action"),
            resolution_note=str(body.get("resolution_note") or ""),
            reviewer=body.get("reviewer"),
            decision=body.get("decision"),
            expected_review_sha256=body.get("expected_review_sha256"),
            expected_labels_sha256=body.get("expected_labels_sha256"),
            actor=actor,
            auto_register_class_fn=lambda cname: int(
                container.workspace.register_class(
                    cname,
                    actor=actor,
                    known_schaledb_names=container.known_schaledb_names() if actor == "ai_agent" else None,
                    sample_id=sample_id,
                )["cls_id"]
            ),
        )
        container._last_review_shas[sample_id] = res["review_sha256"]
        open_cnt = int(res["report"]["summary"]["open_count"])
        if op not in ("list", "verify_proposal"):
            await container.ws_hub.broadcast(
                {
                    "type": "review_updated",
                    "sample_id": sample_id,
                    "review_sha256": res["review_sha256"],
                    "label_sha256": res["labels_sha256"],
                    "open_count": open_cnt,
                }
            )
            if res.get("patch_result"):
                pr_d = res["patch_result"]
                await container.ws_hub.broadcast(
                    {
                        "type": "labels_updated",
                        "sample_id": sample_id,
                        "prev_sha256": pr_d.get("prev_sha256", ""),
                        "labels_sha256": pr_d.get("labels_sha256", ""),
                        "actor": str(actor),
                        "changed_ranges": pr_d.get("diff_ranges", []),
                    }
                )
        report_with_sha = {**res["report"], "review_sha256": res["review_sha256"]}
        return {
            "ok": True,
            "sample_id": sample_id,
            "review_sha256": res["review_sha256"],
            "labels_sha256": res["labels_sha256"],
            "open_count": open_cnt,
            "report": report_with_sha,
            **({"verification_token": res["verification_token"]} if "verification_token" in res else {}),
            **({"patch_result": res["patch_result"]} if "patch_result" in res else {}),
        }

    @app.post("/api/v1/classes")
    async def post_register_class(request: Request) -> Dict[str, Any]:
        body = await request.json() or {}
        cname = str(body.get("name") or body.get("class_name") or "").strip()
        actor = body.get("actor", "human_ui")
        sample_id = body.get("sample_id")
        known_names = container.known_schaledb_names() if actor == "ai_agent" else None
        return await asyncio.to_thread(
            container.workspace.register_class,
            cname,
            actor=actor,
            expected_classes_sha256=body.get("expected_classes_sha256"),
            known_schaledb_names=known_names,
            sample_id=str(sample_id).strip() if isinstance(sample_id, str) and sample_id.strip() else None,
        )

    @app.post("/api/v1/export/yolo")
    async def post_export_yolo(request: Request) -> Dict[str, Any]:
        body = await request.json() or {}
        raw_out = str(body.get("output_dir") or "").strip()
        if not raw_out:
            raise ValidationFailureError("output_dir is required.")
        sids = body.get("sample_ids")
        sample_ids = [str(x) for x in sids] if isinstance(sids, list) else None
        return await asyncio.to_thread(
            container.workspace.export_yolo,
            raw_out,
            min_boxes=int(body.get("min_boxes", 50)),
            min_frames=int(body.get("min_frames", 0)),
            val_ratio=float(body.get("val_ratio", 0.15)),
            stride=int(body.get("stride", 1)),
            only_verified=bool(body.get("only_verified", True)),
            keep_empty_classes=bool(body.get("keep_empty_classes", False)),
            excluded_box_policy=str(body.get("excluded_box_policy") or "drop_frame"),
            sample_ids=sample_ids,
        )

    # ------------------------------------------------------------------
    # ModelScope Selective Sync, Cache Eviction & Staged Atomic Push
    # ------------------------------------------------------------------

    @app.post("/api/v1/sync/pull-skeleton")
    async def post_pull_skeleton() -> Dict[str, Any]:
        res = await asyncio.to_thread(
            container.ms_sync.pull_skeleton,
            progress_cb=container.ws_hub.broadcast_from_thread,
        )
        await container.ws_hub.broadcast({"type": "index_synced"})
        return res

    @app.post("/api/v1/sync/pull-sample")
    async def post_pull_sample(request: Request) -> Dict[str, Any]:
        body = await request.json() or {}
        sid = str(body.get("sample_id") or "").strip()
        if not sid:
            raise ValidationFailureError("sample_id is required.")
        return await asyncio.to_thread(
            container.ms_sync.pull_sample,
            sid,
            progress_cb=container.ws_hub.broadcast_from_thread,
        )

    @app.post("/api/v1/sync/cancel-pull")
    async def post_cancel_pull(request: Request) -> Dict[str, Any]:
        body = await request.json() if await request.body() else {}
        sid = (body or {}).get("sample_id")
        return container.ms_sync.cancel_pull(str(sid) if sid else None)

    @app.post("/api/v1/sync/evict-mcap")
    async def post_evict_mcap(request: Request) -> Dict[str, Any]:
        body = await request.json() if await request.body() else {}
        sids: Optional[List[str]] = None
        if isinstance(body, dict):
            if isinstance(body.get("sample_ids"), list):
                sids = [str(x) for x in body["sample_ids"]]
            elif body.get("sample_id"):
                sids = [str(body["sample_id"])]
        res = await asyncio.to_thread(
            container.workspace.evict_local_mcaps,
            sids,
            require_clean_or_synced=bool((body or {}).get("require_clean_or_synced", True)),
        )
        await container.ws_hub.broadcast({"type": "index_synced"})
        return {"ok": True, **res}

    @app.post("/api/v1/sync/push")
    async def post_sync_push(request: Request) -> Dict[str, Any]:
        body = await request.json() if await request.body() else {}
        sids: Optional[List[str]] = None
        if isinstance(body, dict):
            if isinstance(body.get("sample_ids"), list):
                sids = [str(x) for x in body["sample_ids"]]
            elif body.get("sample_id"):
                sids = [str(body["sample_id"])]
        res = await asyncio.to_thread(
            container.ms_sync.push_annotations,
            sample_ids=sids,
            commit_message=(body or {}).get("commit_message"),
            expected_remote_sha=(body or {}).get("expected_remote_sha"),
        )
        await container.ws_hub.broadcast({"type": "index_synced"})
        return res

    # ------------------------------------------------------------------
    # Pluggable YOLO `.onnx`, VLM Config & AI Assist Delegation (`#18`)
    # ------------------------------------------------------------------

    def _require_assist() -> Any:
        assist = container.get_assist()
        if assist is None:
            raise AnnotatorError("ASSIST_UNAVAILABLE", "baas_annotator.assist module is not available.", status_code=501)
        return assist

    @app.get("/api/v1/models/yolo")
    @app.get("/api/v1/yolo/models")
    async def get_yolo_models() -> Dict[str, Any]:
        assist = _require_assist()
        models = await asyncio.to_thread(assist.list_yolo_models)
        return {"models": models}

    @app.post("/api/v1/models/yolo")
    @app.post("/api/v1/yolo/register")
    async def post_register_yolo_model(request: Request) -> Dict[str, Any]:
        assist = _require_assist()
        body = await request.json() or {}
        onnx_path = str(body.get("onnx_path") or "").strip()
        if not onnx_path:
            raise ValidationFailureError("onnx_path is required.")
        return await asyncio.to_thread(
            assist.register_yolo_model,
            onnx_path=onnx_path,
            yaml_path=body.get("yaml_path"),
            name=body.get("name"),
            preprocess_mode=str(body.get("preprocess_mode") or "auto"),
            model_id=body.get("model_id"),
        )

    @app.get("/api/v1/models/vlm")
    @app.get("/api/v1/config/vlm-providers")
    async def get_vlm_models_config() -> Dict[str, Any]:
        assist = _require_assist()
        return await asyncio.to_thread(assist.get_vlm_config)

    @app.put("/api/v1/models/vlm")
    @app.post("/api/v1/config/vlm-providers")
    async def put_vlm_models_config(request: Request) -> Dict[str, Any]:
        assist = _require_assist()
        body = await request.json() or {}
        return await asyncio.to_thread(assist.update_vlm_config, body)

    @app.post("/api/v1/samples/{sample_id}/assist")
    async def post_run_sample_assist(sample_id: str, request: Request) -> Dict[str, Any]:
        assist = _require_assist()
        body = await request.json() or {}
        task = str(body.get("task") or "").strip()
        if not task:
            raise ValidationFailureError("task is required.")
        params = body.get("params") if isinstance(body.get("params"), dict) else {}
        store = container.workspace.get_sample_store(sample_id)

        known_names = (
            set(assist.schaledb.by_en_name.keys())
            if getattr(getattr(assist, "schaledb", None), "is_loaded", False)
            else None
        )

        base_sha = params.get("expected_labels_sha256", store.labels_sha256)

        def _apply_patch_from_ui_assist(operations: List[Dict[str, Any]], actor: Any = "ai_agent") -> Dict[str, Any]:
            pr = store.apply_operations(
                operations,
                actor="ai_agent",
                expected_labels_sha256=base_sha,
                on_human_verified="reject",
                enforce_lease=True,
                auto_register_class_fn=lambda cname: int(
                    container.workspace.register_class(
                        cname,
                        actor="ai_agent",
                        known_schaledb_names=known_names,
                        sample_id=sample_id,
                    )["cls_id"]
                ),
            )
            if pr.applied and pr.labels_sha256 != pr.prev_sha256:
                container.ws_hub.broadcast_from_thread(
                    {
                        "type": "labels_updated",
                        "sample_id": sample_id,
                        "prev_sha256": pr.prev_sha256,
                        "labels_sha256": pr.labels_sha256,
                        "actor": "ai_agent",
                        "changed_ranges": pr.diff_ranges,
                        "summary": f"Assist {task} updated {pr.mutated_frames} frames",
                    }
                )
            return pr.to_dict()

        try:
            res = await asyncio.to_thread(
                assist.run_assist_task,
                sample_id,
                task,
                params,
                store=store,
                apply_patch_fn=_apply_patch_from_ui_assist,
            )
        except ValueError as exc:
            raise ValidationFailureError(str(exc)) from exc

        if task.strip().lower() == "validate_annotation_batch":
            from .calibration import attach_calibration_metrics
            await asyncio.to_thread(
                attach_calibration_metrics, container.workspace, container.appdata_dir, store, res,
                params["operations"], catalog=assist.schaledb,
            )
        if res.get("sidecar_path"):
            rev = store.get_review_report()
            container._last_review_shas[sample_id] = rev["review_sha256"]
            await container.ws_hub.broadcast(
                {
                    "type": "review_updated",
                    "sample_id": sample_id,
                    "review_sha256": rev["review_sha256"],
                    "label_sha256": rev["labels_sha256"],
                    "open_count": rev["report"]["summary"]["open_count"],
                }
            )
        return res

    # ------------------------------------------------------------------
    # Streamable HTTP MCP (`POST /mcp`) & Live WebSocket (`/ws/annotator`)
    # ------------------------------------------------------------------

    @app.post("/mcp")
    async def post_streamable_mcp(request: Request) -> Response:
        payload = await request.json()
        if isinstance(payload, list):
            responses = []
            for item in payload:
                r = await asyncio.to_thread(container.mcp_dispatcher.handle_jsonrpc, item)
                if r is not None:
                    responses.append(r)
            if not responses:
                return Response(status_code=202)
            return JSONResponse(content=responses)

        resp = await asyncio.to_thread(container.mcp_dispatcher.handle_jsonrpc, payload)
        if resp is None:
            return Response(status_code=202)
        return JSONResponse(content=resp)

    @app.websocket("/ws/annotator")
    async def websocket_annotator(ws: WebSocket) -> None:
        await container.ws_hub.connect(ws)
        try:
            while True:
                raw = await ws.receive_text()
                try:
                    msg = json.loads(raw)
                    if isinstance(msg, dict) and msg.get("type") == "ping":
                        await ws.send_text(json.dumps({"type": "pong"}))
                except Exception:
                    pass
        except WebSocketDisconnect:
            pass
        finally:
            container.ws_hub.disconnect(ws)

    return app


def run_server(
    *,
    battle_root: Path | str,
    host: str = "127.0.0.1",
    port: int = 8765,
) -> None:
    """Start Uvicorn strictly on a loopback address."""
    if host not in _ALLOWED_LOOPBACK_HOSTS:
        raise ValueError(
            f"Refusing to bind companion server to non-loopback host {host!r}; "
            f"allowed: {sorted(_ALLOWED_LOOPBACK_HOSTS)}"
        )
    import uvicorn

    app = create_app(battle_root, daemon_host=host, daemon_port=port)
    uvicorn.run(app, host=host, port=port, log_level="info")
