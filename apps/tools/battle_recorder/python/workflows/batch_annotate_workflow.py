"""Antigravity `run_workflow` multi-agent batch annotation orchestrator for BAAS battle recordings.

Runs inside the system Python 3 runtime provided by Antigravity `run_workflow` using ONLY Python
standard-library modules plus the injected workflow primitives (`phase`, `log`, `agent`, `parallel`,
`pipeline`, `with_budget`, `tokens_used`, `BudgetExceeded`, `args`, `CONVERSATION_ID`, `WORKSPACES`).

All heavy CV/MCAP/Protobuf/QA/FileLock/MCP operations are delegated asynchronously to
`workflows/batch_pipeline_helper.py` executed under `battle_recorder/python/.venv`.

Safety guarantees:
  - Never writes `labels.pb` (only stages single-frame `replace_frame_boxes` proposals to `ai_review.json`).
  - Strictly excludes `HUMAN_VERIFIED (2)` and `HUMAN_SKIP (3)` frames in Stage 0 and re-verifies in Stage 3.
  - Anti-anchoring cross-verification: Stage 2 verifiers receive images & coordinates only, zero Stage 1 prose.
  - Crash & budget safety: every shard writes its JSONL outbox atomically upon completion; even if
    `BudgetExceeded` fires mid-run, Stage 3 still runs to aggregate completed shards and emit `report.md`.
"""

from __future__ import annotations

import asyncio
import json
import os
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

# ---------------------------------------------------------------------------
# Strict JSON Schemas for All Workflow Agents
# ---------------------------------------------------------------------------

_ALLOWED_MODELS = frozenset({"inherit", "flash_lite", "flash", "pro"})

_PIXEL_BOX_SCHEMA: dict[str, Any] = {
    "type": "object",
    "required": ["cls_name", "xyxy"],
    "additionalProperties": False,
    "properties": {
        "cls_name": {"type": "string"},
        "xyxy": {
            "type": "array",
            "minItems": 4,
            "maxItems": 4,
            "items": {"type": "integer", "minimum": 0},
        },
        "conf": {"type": "number", "minimum": 0.0, "maximum": 1.0},
    },
}

GREEN_SCREEN_SCHEMA: dict[str, Any] = {
    "type": "object",
    "required": ["shard_id", "sample_id", "screened_frames", "escalated_frames", "summary"],
    "additionalProperties": False,
    "properties": {
        "shard_id": {"type": "string"},
        "sample_id": {"type": "string"},
        "screened_frames": {
            "type": "array",
            "items": {"type": "integer", "minimum": 0},
        },
        "escalated_frames": {
            "type": "array",
            "items": {
                "type": "object",
                "required": ["frame_idx", "reason_code", "reason"],
                "additionalProperties": False,
                "properties": {
                    "frame_idx": {"type": "integer", "minimum": 0},
                    "reason_code": {
                        "type": "string",
                        "enum": [
                            "missing_student",
                            "missing_hp_bar",
                            "wrong_class",
                            "bad_box_edges",
                            "ui_bubble_contamination",
                            "overlap_crowd",
                            "flash_or_smoke",
                            "extra_ghost_box",
                            "other_suspect",
                        ],
                    },
                    "reason": {"type": "string"},
                },
            },
        },
        "summary": {"type": "string"},
    },
}

PRECISION_AUDIT_SCHEMA: dict[str, Any] = {
    "type": "object",
    "required": ["shard_id", "sample_id", "frames"],
    "additionalProperties": False,
    "properties": {
        "shard_id": {"type": "string"},
        "sample_id": {"type": "string"},
        "frames": {
            "type": "array",
            "items": {
                "type": "object",
                "required": ["frame_idx", "decision", "boxes", "edge_checks", "notes"],
                "additionalProperties": False,
                "properties": {
                    "frame_idx": {"type": "integer", "minimum": 0},
                    "decision": {
                        "type": "string",
                        "enum": ["pass", "edit", "delete", "uncertain"],
                    },
                    "boxes": {
                        "type": "array",
                        "items": _PIXEL_BOX_SCHEMA,
                    },
                    "edge_checks": {
                        "type": "array",
                        "items": {
                            "type": "object",
                            "required": ["cls_name", "t_ok", "b_ok", "l_ok", "r_ok", "del_zero_contour_confirmed"],
                            "additionalProperties": False,
                            "properties": {
                                "cls_name": {"type": "string"},
                                "t_ok": {"type": "boolean"},
                                "b_ok": {"type": "boolean"},
                                "l_ok": {"type": "boolean"},
                                "r_ok": {"type": "boolean"},
                                "del_zero_contour_confirmed": {"type": "boolean"},
                            },
                        },
                    },
                    "notes": {"type": "string"},
                },
            },
        },
    },
}

VERIFIER_SCHEMA: dict[str, Any] = {
    "type": "object",
    "required": ["verify_shard_id", "sample_id", "verdicts"],
    "additionalProperties": False,
    "properties": {
        "verify_shard_id": {"type": "string"},
        "sample_id": {"type": "string"},
        "verdicts": {
            "type": "array",
            "items": {
                "type": "object",
                "required": [
                    "frame_idx",
                    "verdict",
                    "boxes",
                    "del_uncertain",
                    "needs_human_attention",
                    "notes",
                ],
                "additionalProperties": False,
                "properties": {
                    "frame_idx": {"type": "integer", "minimum": 0},
                    "verdict": {
                        "type": "string",
                        "enum": ["approve", "revise", "uncertain"],
                    },
                    "boxes": {
                        "type": "array",
                        "items": _PIXEL_BOX_SCHEMA,
                    },
                    "del_uncertain": {"type": "boolean"},
                    "needs_human_attention": {"type": "boolean"},
                    "notes": {"type": "string"},
                },
            },
        },
    },
}

# ---------------------------------------------------------------------------
# Embedded BAAS Annotation Rules (Aligned with SKILL.md)
# ---------------------------------------------------------------------------

_BAAS_CORE_RULES = """\
=== BAAS BATTLE ANNOTATOR CANONICAL RULES (MUST FOLLOW STRICTLY) ===
1. Student Body Box ("Include Gun Barrels"):
   - INCLUDE tightly: visible floating Halo (explicitly including low-contrast pale-purple / pale-pink /
     pale-blue halo dots and thin arcs — always cross-check Panel 3 CLAHE contrast view), hair/ears/headgear,
     full torso/outfit/skirt/shoe soles, AND visible held weapons & protruding gun barrels.
   - STRICTLY EXCLUDE: #12 stu_h_bar overhead HP bars, combat UI mood/expression speech bubbles (green/yellow/red
     smiley/neutral/angry face bubbles, reload magazine bubbles), damage numbers, buff/debuff icons, dark ground
     shadows / cast shadows, muzzle flashes / bullet tracers / skill VFX particles, and neighboring teammates.
2. Anti-Anchoring 4-Edge Audit Protocol (T / B / L / R):
   - Always inspect the UNMARKED LOSSLESS RAW IMAGE (Panel 1) FIRST to locate each target's true 4 visual
     extrema (Top = halo/hair, Bottom = shoe soles without ground shadow, Left/Right = body/hair/weapon/barrel).
   - Then verify Top (T), Bottom (B), Left (L), and Right (R) independently one edge at a time against the
     exterior 1px / 5px / 10px vernier pixel ruler (Panel 2) and CLAHE / adjacent panel (Panel 3).
   - Never rubber-stamp a box holistically. Output native integer pixel coordinates xyxy=[x1, y1, x2, y2].
3. Legal Passive Overlap vs Forbidden Active Expansion:
   - Passive box-corner overlap over a neighboring teammate (pale-gray dashed lines) or nearby UI speech bubble
     (amber dotted alert) is LEGAL ONLY when the target's own hair, halo, or protruding gun barrel objectively
     extends across it.
   - NEVER actively expand any box edge outward to trace a speech bubble's white border/tail or a neighboring
     teammate's silhouette.
4. Strong-Flash & Occlusion Box Deletion (DEL) 100% Zero-Contour Floor:
   - Under strong yellow/white skill flashes, bloom tinting, or semi-transparent VFX, if ANY recognizable
     humanoid silhouette, hair/outfit edge, or limb contour remains visible (verify with CLAHE & adjacent frame),
     the student box MUST BE KEPT.
   - Deleting (DEL) a student body box is permitted ONLY when the subject is 100% overexposed whiteout or 100%
     covered by an opaque occluder with ZERO discernible contour.
5. #12 stu_h_bar Full-Outer-Border Container Rule (ALLIED FRONTLINE ONLY):
   - Always enclose the full outer ALLIED HP bar container [left_white_border .. right_white_border]
     (~45-74 x 5-10 px at 1280x720, up to ~11-12 px with a stacked white shield strip; zero vertical over-padding).
   - Include depleted slate-gray trough, pure-white shield, Kurokage gray corrosion, and 0.20x EX dimmed bar.
   - NEVER truncate to only the remaining green HP fill stub.
   - STRICTLY EXCLUDE ALL ENEMY OVERHEAD HP BARS: Blue Archive enemy bars use 4 armor colors — Red (Light),
     Yellow (Heavy), Cyan (Special, e.g. Millennium Aris), and Purple (Elastic) — and display a left dark-blue
     circular demon-eye emblem. NEVER label any enemy HP bar as #12 stu_h_bar! Total stu_h_bar boxes can NEVER
     exceed allied frontline striker count (len(formation_main)). Also exclude ~92px Toramaru T.S. vehicle bars,
     allied summons/cover objects, and Boss/raid mechanic bars.
6. Enemy Student 3D Bodies (Scrimmage / PvP / Tactical Challenge / Hard Task):
   - When `has_enemy_students` is true, visible enemy student 3D bodies MUST be boxed with their canonical
     SchaleDB `en_name` under the exact same body-box standard (including halo and protruding gun barrels).
   - Mirror matches allow up to 2 NON-OVERLAPPING boxes of the same student class on one frame (ally + enemy).
   - Non-student mobs, drones, turrets, and summons remain strictly forbidden.
7. Smoke & Cut-In Policy:
   - 100% opaque smoke covering bodies but showing allied HP bars -> keep visible stu_h_bar boxes only (0 bodies).
   - Non-combat EX cut-in / loading / menu with 0 visible students and 0 HP bars -> 0 boxes.
8. Read-Only Agent Contract:
   - NEVER edit labels.pb, ai_review.json, or any dataset files directly; NEVER touch HUMAN_VERIFIED/HUMAN_SKIP.
   - Inspect the provided pre-rendered PNG files and return your structured JSON result via `finish`."""


# ---------------------------------------------------------------------------
# Parameter Parsing & Path Auto-Discovery
# ---------------------------------------------------------------------------


def _require_bool(raw: Any, key: str, default: bool) -> bool:
    if raw is None:
        return default
    if type(raw) is not bool:
        raise ValueError(f"args[{key!r}] must be a boolean, got {type(raw).__name__}")
    return raw


def _require_int(raw: Any, key: str, default: int | None, *, minimum: int = 1) -> int | None:
    if raw is None:
        return default
    if type(raw) is not int or raw < minimum:
        raise ValueError(f"args[{key!r}] must be an integer >= {minimum}, got {raw!r}")
    return raw


def _require_float(raw: Any, key: str, default: float, *, minimum: float = 0.0, maximum: float = 1.0) -> float:
    if raw is None:
        return default
    if type(raw) not in (int, float) or not (minimum <= float(raw) <= maximum):
        raise ValueError(f"args[{key!r}] must be a number in [{minimum}, {maximum}], got {raw!r}")
    return float(raw)


def _require_model(raw: Any, key: str, default: str) -> str:
    if raw is None:
        return default
    if type(raw) is not str:
        raise ValueError(f"args[{key!r}] must be a string in {sorted(_ALLOWED_MODELS)}, got {raw!r}")
    val = raw.strip()
    if val not in _ALLOWED_MODELS:
        raise ValueError(f"args[{key!r}] must be one of {sorted(_ALLOWED_MODELS)}, got {val!r}")
    return val


def _require_opt_str(raw: Any, key: str) -> str | None:
    if raw is None:
        return None
    if type(raw) is not str or not raw.strip():
        raise ValueError(f"args[{key!r}] must be a non-empty string or null, got {raw!r}")
    return raw.strip()


def _is_same_or_subpath(child: Path, parent: Path) -> bool:
    c_norm = os.path.normcase(str(child.resolve()))
    p_norm = os.path.normcase(str(parent.resolve()))
    try:
        return os.path.commonpath([c_norm, p_norm]) == p_norm
    except ValueError:
        return False


def _discover_helper_path(explicit: Any) -> Path:
    explicit_str = _require_opt_str(explicit, "helper_path")
    if explicit_str is not None:
        p = Path(explicit_str).expanduser().resolve()
        if not p.is_file():
            raise ValueError(f"helper_path does not exist: {p}")
        return p

    candidates: list[Path] = []
    script_file = globals().get("__file__")
    if script_file:
        candidates.append(Path(str(script_file)).resolve().parent / "batch_pipeline_helper.py")
    for ws in globals().get("WORKSPACES") or ():
        ws_p = Path(str(ws))
        candidates.append(ws_p / "workflows" / "batch_pipeline_helper.py")
        candidates.append(ws_p / "apps" / "tools" / "battle_recorder" / "python" / "workflows" / "batch_pipeline_helper.py")
    candidates.append(
        Path("D:/github/BAAS_Cpp/apps/tools/battle_recorder/python/workflows/batch_pipeline_helper.py")
    )
    for cand in candidates:
        if cand.is_file():
            return cand.resolve()
    raise ValueError("Could not locate workflows/batch_pipeline_helper.py; pass args['helper_path'] explicitly.")


def _discover_annotator_python(explicit: Any, helper_path: Path) -> Path:
    explicit_str = _require_opt_str(explicit, "annotator_python")
    if explicit_str is not None:
        p = Path(explicit_str).expanduser().resolve()
        if not p.is_file():
            raise ValueError(f"annotator_python does not exist: {p}")
        return p

    py_root = helper_path.parent.parent
    for rel in (".venv/Scripts/python.exe", ".venv/bin/python"):
        cand = py_root / rel
        if cand.is_file():
            return cand.resolve()
    return Path(sys.executable).resolve()


def _parse_workflow_config(raw_args: Any) -> dict[str, Any]:
    if not isinstance(raw_args, dict):
        raise ValueError("Workflow `args` must be a JSON object.")

    raw_battle_root = _require_opt_str(raw_args.get("battle_root"), "battle_root")
    if raw_battle_root is None:
        raise ValueError("args['battle_root'] is required (path to dataset root containing samples/).")
    battle_root = Path(raw_battle_root).expanduser().resolve()
    if not battle_root.is_dir():
        raise ValueError(f"args['battle_root'] is not an existing directory: {battle_root}")

    helper_path = _discover_helper_path(raw_args.get("helper_path"))
    annotator_python = _discover_annotator_python(raw_args.get("annotator_python"), helper_path)
    raw_skill_path = _require_opt_str(raw_args.get("skill_path"), "skill_path")
    skill_path = (
        Path(raw_skill_path).expanduser().resolve()
        if raw_skill_path is not None
        else (helper_path.parent.parent / "skill" / "baas-battle-annotator" / "SKILL.md").resolve()
    )

    raw_samples = raw_args.get("sample_ids")
    sample_ids: list[str] = []
    if type(raw_samples) is str:
        sample_ids = [s.strip() for s in raw_samples.split(",") if s.strip()]
    elif type(raw_samples) is list:
        for idx, elem in enumerate(raw_samples):
            if type(elem) is not str or not elem.strip():
                raise ValueError(f"args['sample_ids'][{idx}] must be a non-empty string, got {elem!r}")
            sample_ids.append(elem.strip())
    elif raw_samples is not None:
        raise ValueError("args['sample_ids'] must be a list of strings, comma-separated string, or null.")

    raw_work_dir = _require_opt_str(raw_args.get("work_dir"), "work_dir")
    if raw_work_dir is not None:
        work_dir = Path(raw_work_dir).expanduser().resolve()
    else:
        conv_id = str(globals().get("CONVERSATION_ID") or f"local_{int(time.time())}")
        safe_conv = "".join(ch if ch.isalnum() or ch in ("-", "_") else "_" for ch in conv_id)[:48]
        base_cache = Path(os.environ.get("LOCALAPPDATA") or tempfile.gettempdir())
        work_dir = (base_cache / "baas-battle-annotator" / "workflow_runs" / f"batch_{safe_conv}").resolve()

    if _is_same_or_subpath(work_dir, battle_root):
        raise ValueError(
            f"args['work_dir'] ({work_dir}) must be outside args['battle_root'] ({battle_root})."
        )

    filter_state = _require_opt_str(raw_args.get("filter_state"), "filter_state")
    shard_max_frames = _require_int(raw_args.get("shard_max_frames"), "shard_max_frames", 180, minimum=1)
    assert shard_max_frames is not None

    return {
        "battle_root": str(battle_root),
        "sample_ids": sample_ids,
        "filter_state": filter_state,
        "work_dir": str(work_dir),
        "annotator_python": str(annotator_python),
        "helper_path": str(helper_path),
        "skill_path": str(skill_path),
        "run_prelabel": _require_bool(raw_args.get("run_prelabel"), "run_prelabel", False),
        "frame_limit_per_sample": _require_int(
            raw_args.get("frame_limit_per_sample"), "frame_limit_per_sample", None, minimum=1
        ),
        "max_concurrency": _require_int(raw_args.get("max_concurrency"), "max_concurrency", 4, minimum=1),
        "shard_max_frames": shard_max_frames,
        "green_tile_count": _require_int(raw_args.get("green_tile_count"), "green_tile_count", 24, minimum=1),
        "green_model": _require_model(raw_args.get("green_model"), "green_model", "flash"),
        "precision_model": _require_model(raw_args.get("precision_model"), "precision_model", "inherit"),
        "verifier_model": _require_model(raw_args.get("verifier_model"), "verifier_model", "inherit"),
        "verify_pass_sample_rate": _require_float(
            raw_args.get("verify_pass_sample_rate"), "verify_pass_sample_rate", 0.15, minimum=0.0, maximum=1.0
        ),
        "max_tokens": _require_int(raw_args.get("max_tokens"), "max_tokens", 8_000_000, minimum=1),
        "max_agents": _require_int(raw_args.get("max_agents"), "max_agents", 64, minimum=1),
        "max_seconds": _require_int(raw_args.get("max_seconds"), "max_seconds", 7200, minimum=1),
        "resume": _require_bool(raw_args.get("resume"), "resume", True),
        "dry_run": _require_bool(raw_args.get("dry_run"), "dry_run", False),
        "commit_proposals": _require_bool(raw_args.get("commit_proposals"), "commit_proposals", True),
    }


# ---------------------------------------------------------------------------
# Async Helper Subprocess & Atomic JSONL Persistence
# ---------------------------------------------------------------------------


async def _run_helper(cfg: dict[str, Any], helper_args: list[str]) -> dict[str, Any]:
    """Run `batch_pipeline_helper.py` asynchronously with UTF-8 stdio and cancellation cleanup."""
    env = {**os.environ, "PYTHONUTF8": "1", "PYTHONIOENCODING": "utf-8"}
    proc = await asyncio.create_subprocess_exec(
        cfg["annotator_python"],
        cfg["helper_path"],
        *helper_args,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
        env=env,
    )
    try:
        stdout_b, stderr_b = await proc.communicate()
    except BaseException:
        if proc.returncode is None:
            try:
                proc.kill()
            except OSError:
                pass
            await proc.wait()
        raise
    stdout_s = stdout_b.decode("utf-8", errors="replace").strip()
    stderr_s = stderr_b.decode("utf-8", errors="replace").strip()
    if proc.returncode != 0:
        cmd_name = helper_args[0] if helper_args else "<unknown>"
        raise RuntimeError(
            f"batch_pipeline_helper.py {cmd_name} exited with code {proc.returncode}: "
            f"{stderr_s[:1200] or stdout_s[:600]}"
        )
    if not stdout_s:
        raise RuntimeError(f"batch_pipeline_helper.py produced empty output for args={helper_args[:2]}")
    return json.loads(stdout_s)


def _write_jsonl_atomic(path: Path, records: list[dict[str, Any]]) -> None:
    """Atomically persist records as UTF-8 + LF JSONL."""
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = "".join(json.dumps(r, ensure_ascii=False) + "\n" for r in records).encode("utf-8")
    fd, tmp_str = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=str(path.parent))
    tmp_path = Path(tmp_str)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(payload)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_path, path)
    except BaseException:
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        raise


def _read_jsonl_records(path: Path) -> list[dict[str, Any]]:
    if not path.is_file():
        return []
    out: list[dict[str, Any]] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        s = line.strip()
        if s:
            out.append(json.loads(s))
    return out


def _chunked(items: list[Any], size: int) -> list[list[Any]]:
    return [items[i : i + size] for i in range(0, len(items), max(1, size))]


# ---------------------------------------------------------------------------
# Prompt Builders (Embedding Rules, SKILL.md Path & Pre-Rendered Image Paths)
# ---------------------------------------------------------------------------


def _format_enemy_context_lines(doc: dict[str, Any]) -> str:
    has_enemy = bool(doc.get("has_enemy_students", False))
    enemy_form = doc.get("enemy_formation") or []
    lines = [
        f"Has enemy students on battlefield (Scrimmage/PvP/Hard): {has_enemy}",
        f"Enemy student formation (explicit, may be empty on auto-detected stages): {enemy_form}",
    ]
    if has_enemy:
        lines.append(
            "ENEMY-STUDENT STAGE NOTICE: Box visible enemy student 3D bodies with canonical SchaleDB en_name "
            "(halo + protruding gun barrels; mirror matches allow 2 non-overlapping boxes of the same class; "
            "NEVER box non-student mobs/summons). NEVER label enemy 4-color armor HP bars (red/yellow/cyan/purple "
            "+ left dark-blue demon-eye emblem) as #12 stu_h_bar — allied bars <= len(formation_main) even when "
            "total student bodies > len(formation_main)."
        )
    return "\n".join(lines) + "\n"


def _build_green_prompt(shard_doc: dict[str, Any], skill_path: str) -> str:
    pages_lines = [
        f"  - Page {p['page_idx']}: `{p['path']}` (frames: {p['frame_indices']})"
        for p in shard_doc.get("pages", [])
    ]
    qa_warn = shard_doc.get("sample_qa_warnings") or []
    warn_txt = json.dumps(qa_warn, ensure_ascii=False) if qa_warn else "[]"
    return (
        f"Green fast-screen shard `{shard_doc['shard_id']}` for sample `{shard_doc['sample_id']}`.\n\n"
        f"Reference skill document: `{skill_path}`\n"
        f"Formation header (if present): `{shard_doc.get('formation_header_path') or 'N/A'}`\n"
        f"On-field Main Strikers: {shard_doc.get('formation_main', [])}\n"
        f"Off-field Support Specials (DO NOT box unless TS summon or enemy on-field student): "
        f"{shard_doc.get('formation_support', [])}\n"
        f"{_format_enemy_context_lines(shard_doc)}"
        f"Sample-level QA notices: {warn_txt}\n\n"
        f"{_BAAS_CORE_RULES}\n\n"
        "=== YOUR TASK (STAGE 1A GREEN FAST SCREENING) ===\n"
        "Inspect each pre-rendered contact-sheet PNG below (each tile shows `f=<frame_idx>` and light proposal outlines).\n"
        "Your ONLY job is high-recall triage: flag any frame that might have a missing student (ally or enemy on\n"
        "enemy-student stages), missing allied stu_h_bar, mislabeled enemy armor-colored HP bar, wrong class identity,\n"
        "loose/clipped edges (missing halo or protruding gun barrel, or box expanded onto a speech bubble / neighbor /\n"
        "ground shadow), crowded overlap, strong flash/smoke, or stray ghost box.\n"
        "When in doubt, ESCALATE the frame so Stage 1B Precision Audit inspects it at full resolution + 4x triplets.\n\n"
        "Contact sheet PNGs to inspect:\n"
        + "\n".join(pages_lines)
        + f"\n\nExpected frame_indices to cover in `screened_frames`: {shard_doc['frame_indices']}\n"
        "Return strict JSON matching the output schema via `finish`."
    )


def _build_precision_prompt(shard_doc: dict[str, Any], skill_path: str) -> str:
    frame_blocks: list[str] = []
    for f_entry in shard_doc.get("frames", []):
        r = f_entry.get("renders") or {}
        trip_lines = []
        for t in r.get("triplets") or []:
            adj_part = f" | adj_triplet=`{t['adjacent_triplet_path']}`" if t.get("adjacent_triplet_path") else ""
            trip_lines.append(
                f"      * b{t['box_idx']} ({t['cls_name']}) xyxy={t['target_xyxy']} triggers={t.get('high_risk_triggers', [])}: "
                f"`{t['triplet_path']}`{adj_part}"
            )
        cand_compact = [
            {
                "cls_name": b.get("cls_name"),
                "xyxy": b.get("xyxy"),
                "conf": b.get("conf", 1.0),
            }
            for b in f_entry.get("candidate_boxes", [])
        ]
        block = [
            f"- Frame f={f_entry['frame_idx']} (bucket={f_entry.get('bucket')}, hud={f_entry.get('hud_phase')}, "
            f"triggers={f_entry.get('triggers', [])}):",
            f"    raw_png: `{r.get('raw_path')}`",
            f"    overlay_png: `{r.get('overlay_path')}`",
            f"    candidate_boxes (native xyxy): {json.dumps(cand_compact, ensure_ascii=False)}",
            f"    adjacent_context (+-2 frames): {json.dumps(f_entry.get('adjacent_context', []), ensure_ascii=False)}",
        ]
        if trip_lines:
            block.append("    triplets (Panel 1 Raw | Panel 2 1/5/10px Ruler + Isolated Overlay | Panel 3 CLAHE/Adj):")
            block.extend(trip_lines)
        frame_blocks.append("\n".join(block))

    return (
        f"Precision 4-edge audit shard `{shard_doc['shard_id']}` for sample `{shard_doc['sample_id']}` "
        f"(resolution {shard_doc['width']}x{shard_doc['height']}).\n\n"
        f"Reference skill document: `{skill_path}`\n"
        f"Formation header: `{shard_doc.get('formation_header_path') or 'N/A'}`\n"
        f"On-field Main Strikers: {shard_doc.get('formation_main', [])}\n"
        f"Off-field Support Specials: {shard_doc.get('formation_support', [])}\n"
        f"{_format_enemy_context_lines(shard_doc)}"
        f"Registered YOLO classes: {shard_doc.get('yolo_classes', [])}\n"
        f"Sample-level QA notices: {json.dumps(shard_doc.get('sample_qa_warnings', []), ensure_ascii=False)}\n\n"
        f"{_BAAS_CORE_RULES}\n\n"
        "=== YOUR TASK (STAGE 1B PRECISION AUDIT) ===\n"
        "For EVERY frame below:\n"
        "1. Open `raw_png` FIRST to count all visible students and all visible stu_h_bar containers without anchoring.\n"
        "2. Inspect `overlay_png` and every 3-panel triplet PNG (Panel 1 Raw -> Panel 2 1/5/10px Vernier Ruler -> "
        "Panel 3 CLAHE / Adjacent).\n"
        "3. Audit T, B, L, and R edges independently for each box (record in `edge_checks`).\n"
        "4. Return the COMPLETE final box list for each frame in native integer `xyxy=[x1, y1, x2, y2]` coordinates.\n"
        "   - Use `decision='pass'` if candidate boxes are accurate; `'edit'` if coordinates/classes/counts changed;\n"
        "     `'delete'` if any candidate box was removed (ONLY with 100% zero-contour confirmation!);\n"
        "     `'uncertain'` if genuinely ambiguous (never guess).\n\n"
        "Frames to audit:\n"
        + "\n".join(frame_blocks)
        + "\n\nReturn strict JSON matching the output schema via `finish`."
    )


def _build_verifier_prompt(verify_shard_doc: dict[str, Any], skill_path: str) -> str:
    """Build blind independent verification prompt (STRICTLY ZERO Stage 1 prose/notes)."""
    frame_blocks: list[str] = []
    for f_entry in verify_shard_doc.get("frames", []):
        r = f_entry.get("renders") or {}
        trip_lines = [
            f"      * b{t.get('box_idx')} ({t.get('cls_name')}) xyxy={t.get('target_xyxy')}: `{t.get('triplet_path')}`"
            + (f" | adj=`{t['adjacent_triplet_path']}`" if t.get("adjacent_triplet_path") else "")
            for t in (r.get("triplets") or [])
        ]
        block = [
            f"- Frame f={f_entry['frame_idx']} (bucket={f_entry.get('bucket')}, "
            f"select_reasons={f_entry.get('select_reasons', [])}, "
            f"diff={json.dumps(f_entry.get('diff_summary', {}), ensure_ascii=False)}):",
            f"    raw_png: `{r.get('raw_path')}`",
            f"    candidate_overlay_png: `{r.get('candidate_overlay_path')}`",
            f"    proposed_overlay_png: `{r.get('proposed_overlay_path') or 'N/A (unchanged)'}`",
            f"    candidate_boxes (before): {json.dumps(f_entry.get('candidate_boxes', []), ensure_ascii=False)}",
            f"    proposed_boxes (after):   {json.dumps(f_entry.get('proposed_boxes', []), ensure_ascii=False)}",
        ]
        if trip_lines:
            block.append("    triplets:")
            block.extend(trip_lines)
        frame_blocks.append("\n".join(block))

    return (
        f"Independent blind cross-verification shard `{verify_shard_doc['verify_shard_id']}` for sample "
        f"`{verify_shard_doc['sample_id']}` (resolution {verify_shard_doc['width']}x{verify_shard_doc['height']}).\n\n"
        f"Reference skill document: `{skill_path}`\n"
        f"Formation header: `{verify_shard_doc.get('formation_header_path') or 'N/A'}`\n"
        f"On-field Main Strikers: {verify_shard_doc.get('formation_main', [])}\n"
        f"Off-field Support Specials: {verify_shard_doc.get('formation_support', [])}\n"
        f"{_format_enemy_context_lines(verify_shard_doc)}"
        f"Registered YOLO classes: {verify_shard_doc.get('yolo_classes', [])}\n\n"
        f"{_BAAS_CORE_RULES}\n\n"
        "=== YOUR TASK (STAGE 2 INDEPENDENT BLIND CROSS-VERIFICATION) ===\n"
        "You are an independent verifier. No Stage 1 rationale has been provided so you form an unbiased judgment.\n"
        "For EVERY frame below:\n"
        "1. Inspect `raw_png` and triplets FIRST (Panel 1 Raw -> Panel 2 Vernier Ruler -> Panel 3 CLAHE/Adj).\n"
        "2. Compare `candidate_boxes` (before) vs `proposed_boxes` (after) and `proposed_overlay_png`.\n"
        "3. Pay EXTREME attention to box deletions (`deleted_count > 0`): if ANY recognizable contour/hair/limb\n"
        "   remains visible under flash or VFX, you MUST reject the deletion (either `verdict='revise'` restoring\n"
        "   the student box, or set `del_uncertain=true` and `verdict='uncertain'`).\n"
        "4. Check that no edge actively expanded onto a UI mood/reload bubble rim or neighboring teammate, and that\n"
        "   faint halos, protruding gun barrels, and full outer stu_h_bar borders are properly enclosed.\n"
        "5. Output per frame:\n"
        "   - `verdict='approve'`: proposed_boxes are accurate (return proposed_boxes in `boxes`).\n"
        "   - `verdict='revise'`: return your corrected complete native xyxy box list in `boxes`.\n"
        "   - `verdict='uncertain'`: ambiguous or deletion in doubt (set `needs_human_attention=true`).\n\n"
        "Frames to verify:\n"
        + "\n".join(frame_blocks)
        + "\n\nReturn strict JSON matching the output schema via `finish`."
    )


# ---------------------------------------------------------------------------
# Main Orchestration Coroutine
# ---------------------------------------------------------------------------


async def _run_workflow() -> dict[str, Any]:
    cfg = _parse_workflow_config(args)
    work_dir = Path(cfg["work_dir"])
    outbox_dir = work_dir / "outbox"
    verified_dir = work_dir / "verified"
    outbox_dir.mkdir(parents=True, exist_ok=True)
    verified_dir.mkdir(parents=True, exist_ok=True)

    # ------------------------------------------------------------------
    # Stage 0: Triage & Offline Render (0 LLM)
    # ------------------------------------------------------------------
    phase("Stage 0: Triage & Offline Render")
    plan_cmd = [
        "plan",
        "--battle-root",
        cfg["battle_root"],
        "--work-dir",
        cfg["work_dir"],
        "--shard-max-frames",
        str(cfg["shard_max_frames"]),
        "--green-tile-count",
        str(cfg["green_tile_count"]),
        "--resume" if cfg["resume"] else "--no-resume",
    ]
    if cfg["sample_ids"]:
        plan_cmd.extend(["--samples", ",".join(cfg["sample_ids"])])
    elif cfg["filter_state"]:
        plan_cmd.extend(["--filter-state", cfg["filter_state"]])
    if cfg["frame_limit_per_sample"] is not None:
        plan_cmd.extend(["--frame-limit-per-sample", str(cfg["frame_limit_per_sample"])])
    if cfg["run_prelabel"]:
        plan_cmd.append("--run-prelabel")

    plan_res = await _run_helper(cfg, plan_cmd)
    plan_totals = plan_res.get("totals") or {}
    shards = list(plan_res.get("shards") or [])
    green_shards_all = [s for s in shards if s.get("bucket") == "green"]
    prec_shards_all = [s for s in shards if s.get("bucket") == "precision"]
    pending_green = [s for s in green_shards_all if s.get("status") != "done"]
    pending_prec = [s for s in prec_shards_all if s.get("status") != "done"]

    est_min_agents = len(pending_green) + len(pending_prec)
    log(
        f"[stage0] Planned {plan_totals.get('samples_planned', 0)} sample(s), "
        f"eligible={plan_totals.get('eligible_frames', 0)} "
        f"(excluded protected={plan_totals.get('protected_frames_excluded', 0)}, "
        f"dup={plan_totals.get('duplicate_frames_excluded', 0)}, "
        f"dropped={plan_totals.get('dropped_frames_excluded', 0)})"
    )
    log(
        f"[stage0] Buckets: green={plan_totals.get('green_frames', 0)} "
        f"({plan_totals.get('green_pages', 0)} pages, {len(green_shards_all)} shards), "
        f"yellow={plan_totals.get('yellow_frames', 0)}, "
        f"red={plan_totals.get('red_frames', 0)} "
        f"({plan_totals.get('triplets_rendered', 0)} triplets, {len(prec_shards_all)} precision shards); "
        f"resumed_done={plan_totals.get('shards_done_resumed', 0)}, pending_base_agents={est_min_agents}"
    )

    if cfg["dry_run"]:
        log(
            f"[dry-run] Stopping after Stage 0 (0 LLM calls, 0 dataset writes). "
            f"Manifest: {plan_res.get('manifest_path')}"
        )
        return {
            "status": "dry_run_ok",
            "manifest_path": plan_res.get("manifest_path"),
            "work_dir": cfg["work_dir"],
            "totals": plan_totals,
            "estimated_stage1_agents": est_min_agents,
            "tokens_used": tokens_used(),
        }

    # Shared progress trackers across LLM stages (survive BudgetExceeded!)
    failed_shards: list[dict[str, Any]] = []
    escalated_items: list[dict[str, Any]] = []
    stage_stats = {
        "green_completed": 0,
        "green_escalated_frames": 0,
        "precision_completed": 0,
        "verifier_completed": 0,
    }

    # Recover any previously escalated frames from already-completed resumed green outboxes
    for gs in green_shards_all:
        if gs.get("status") == "done":
            for rec in _read_jsonl_records(Path(gs["outbox_path"])):
                if rec.get("decision") == "escalate":
                    escalated_items.append(
                        {
                            "sample_id": rec["sample_id"],
                            "frame_idx": rec["frame_idx"],
                            "reason_code": rec.get("reason_code", "green_escalated"),
                            "reason": rec.get("reason", ""),
                        }
                    )

    async def _run_green_shard(shard_meta: dict[str, Any]) -> dict[str, Any]:
        shard_id = shard_meta["shard_id"]
        try:
            shard_doc = json.loads(Path(shard_meta["shard_path"]).read_text(encoding="utf-8"))
            prompt = _build_green_prompt(shard_doc, cfg["skill_path"])
            res = await agent(
                prompt,
                schema=GREEN_SCREEN_SCHEMA,
                role=f"Green Screen {shard_id}",
                model=cfg["green_model"],
            )
            valid_frame_set = {int(f) for f in shard_doc["frame_indices"]}
            esc_by_f: dict[int, dict[str, Any]] = {}
            for item in res.get("escalated_frames") or []:
                f_idx = int(item["frame_idx"])
                if f_idx in valid_frame_set:
                    esc_by_f[f_idx] = item

            records: list[dict[str, Any]] = []
            for f_idx in shard_doc["frame_indices"]:
                if f_idx in esc_by_f:
                    e_item = esc_by_f[f_idx]
                    records.append(
                        {
                            "shard_id": shard_id,
                            "sample_id": shard_doc["sample_id"],
                            "bucket": "green",
                            "frame_idx": f_idx,
                            "decision": "escalate",
                            "reason_code": e_item.get("reason_code", "other_suspect"),
                            "reason": e_item.get("reason", ""),
                        }
                    )
                else:
                    records.append(
                        {
                            "shard_id": shard_id,
                            "sample_id": shard_doc["sample_id"],
                            "bucket": "green",
                            "frame_idx": f_idx,
                            "decision": "pass",
                        }
                    )
            _write_jsonl_atomic(Path(shard_meta["outbox_path"]), records)
            stage_stats["green_completed"] += 1
            return {
                "shard_id": shard_id,
                "ok": True,
                "escalated": [
                    {
                        "sample_id": shard_doc["sample_id"],
                        "frame_idx": int(e["frame_idx"]),
                        "reason_code": e.get("reason_code", "other_suspect"),
                        "reason": e.get("reason", ""),
                    }
                    for e in esc_by_f.values()
                ],
            }
        except BudgetExceeded:
            raise
        except Exception as exc:
            log(f"[warn] Green shard {shard_id} failed (isolated): {exc}")
            failed_shards.append({"stage": "stage1a_green", "shard_id": shard_id, "error": str(exc)})
            return {"shard_id": shard_id, "ok": False, "error": str(exc), "escalated": []}

    async def _run_precision_shard(shard_meta: dict[str, Any]) -> dict[str, Any]:
        shard_id = shard_meta["shard_id"]
        try:
            shard_doc = json.loads(Path(shard_meta["shard_path"]).read_text(encoding="utf-8"))
            prompt = _build_precision_prompt(shard_doc, cfg["skill_path"])
            res = await agent(
                prompt,
                schema=PRECISION_AUDIT_SCHEMA,
                role=f"Precision Audit {shard_id}",
                model=cfg["precision_model"],
            )
            by_f: dict[int, dict[str, Any]] = {}
            for item in res.get("frames") or []:
                by_f[int(item["frame_idx"])] = item

            cand_by_f = {int(fe["frame_idx"]): fe.get("candidate_boxes", []) for fe in shard_doc.get("frames", [])}
            records: list[dict[str, Any]] = []
            for f_idx in shard_doc["frame_indices"]:
                item = by_f.get(f_idx)
                if item is None:
                    # Defensive fallback so omitted frames never silently disappear.
                    records.append(
                        {
                            "shard_id": shard_id,
                            "sample_id": shard_doc["sample_id"],
                            "bucket": shard_doc.get("bucket", "precision"),
                            "frame_idx": f_idx,
                            "decision": "uncertain",
                            "boxes": cand_by_f.get(f_idx, []),
                            "edge_checks": [],
                            "notes": "Omitted by precision agent; marked uncertain conservatively.",
                        }
                    )
                else:
                    records.append(
                        {
                            "shard_id": shard_id,
                            "sample_id": shard_doc["sample_id"],
                            "bucket": shard_doc.get("bucket", "precision"),
                            "frame_idx": f_idx,
                            "decision": item.get("decision", "uncertain"),
                            "boxes": item.get("boxes", []),
                            "edge_checks": item.get("edge_checks", []),
                            "notes": item.get("notes", ""),
                        }
                    )
            _write_jsonl_atomic(Path(shard_meta["outbox_path"]), records)
            stage_stats["precision_completed"] += 1
            return {"shard_id": shard_id, "ok": True, "frames_written": len(records)}
        except BudgetExceeded:
            raise
        except Exception as exc:
            log(f"[warn] Precision shard {shard_id} failed (isolated): {exc}")
            failed_shards.append({"stage": "stage1b_precision", "shard_id": shard_id, "error": str(exc)})
            return {"shard_id": shard_id, "ok": False, "error": str(exc)}

    async def _run_verify_shard(v_meta: dict[str, Any]) -> dict[str, Any]:
        v_id = v_meta["verify_shard_id"]
        try:
            v_doc = json.loads(Path(v_meta["shard_path"]).read_text(encoding="utf-8"))
            prompt = _build_verifier_prompt(v_doc, cfg["skill_path"])
            res = await agent(
                prompt,
                schema=VERIFIER_SCHEMA,
                role=f"Cross-Verifier {v_id}",
                model=cfg["verifier_model"],
            )
            by_f: dict[int, dict[str, Any]] = {}
            for item in res.get("verdicts") or []:
                by_f[int(item["frame_idx"])] = item

            records: list[dict[str, Any]] = []
            for f_idx in v_doc["frame_indices"]:
                item = by_f.get(f_idx)
                if item is None:
                    records.append(
                        {
                            "verify_shard_id": v_id,
                            "sample_id": v_doc["sample_id"],
                            "frame_idx": f_idx,
                            "verdict": "uncertain",
                            "boxes": [],
                            "del_uncertain": True,
                            "needs_human_attention": True,
                            "notes": "Omitted by verifier agent; conservatively flagged uncertain.",
                        }
                    )
                else:
                    records.append(
                        {
                            "verify_shard_id": v_id,
                            "sample_id": v_doc["sample_id"],
                            "frame_idx": f_idx,
                            "verdict": item.get("verdict", "uncertain"),
                            "boxes": item.get("boxes", []),
                            "del_uncertain": bool(item.get("del_uncertain", False)),
                            "needs_human_attention": bool(item.get("needs_human_attention", False)),
                            "notes": item.get("notes", ""),
                        }
                    )
            _write_jsonl_atomic(Path(v_meta["verified_path"]), records)
            stage_stats["verifier_completed"] += 1
            return {"verify_shard_id": v_id, "ok": True, "frames_written": len(records)}
        except BudgetExceeded:
            raise
        except Exception as exc:
            log(f"[warn] Verify shard {v_id} failed (isolated): {exc}")
            failed_shards.append({"stage": "stage2_verify", "shard_id": v_id, "error": str(exc)})
            return {"verify_shard_id": v_id, "ok": False, "error": str(exc)}

    async def _run_llm_stages(scope: Any) -> None:
        # --------------------------------------------------------------
        # Stage 1: Tiered Parallel Vision Audit (1A Green -> 1B Precision)
        # --------------------------------------------------------------
        phase("Stage 1: Tiered Parallel Vision Audit")

        # 1A: Green fast screening in concurrency-capped waves
        if pending_green:
            log(
                f"[stage1a] Running {len(pending_green)} pending Green shard(s) "
                f"(model={cfg['green_model']}, max_concurrency={cfg['max_concurrency']})"
            )
            for wave_idx, wave in enumerate(_chunked(pending_green, cfg["max_concurrency"]), start=1):
                wave_out = await parallel(wave, _run_green_shard)
                for r in wave_out:
                    escalated_items.extend(r.get("escalated") or [])
                log(
                    f"[stage1a] Wave {wave_idx} done | cumulative escalated={len(escalated_items)} | "
                    f"tokens={tokens_used(scope)['total_tokens']}"
                )

        # Dynamic on-demand rendering for escalated Green frames
        pending_escalated: list[dict[str, Any]] = []
        if escalated_items:
            esc_input_path = work_dir / "escalated_frames.json"
            esc_input_path.write_text(
                json.dumps({"escalated": escalated_items}, ensure_ascii=False, indent=2) + "\n",
                encoding="utf-8",
            )
            esc_res = await _run_helper(
                cfg,
                [
                    "render-escalated",
                    "--work-dir",
                    cfg["work_dir"],
                    "--battle-root",
                    cfg["battle_root"],
                    "--escalated-json",
                    str(esc_input_path),
                    "--resume" if cfg["resume"] else "--no-resume",
                ],
            )
            stage_stats["green_escalated_frames"] = int(esc_res.get("rendered_frames", 0))
            pending_escalated = [
                s for s in (esc_res.get("escalated_shards") or []) if s.get("status") != "done"
            ]
            log(
                f"[stage1a->1b] Rendered {stage_stats['green_escalated_frames']} escalated frame(s) "
                f"into {len(pending_escalated)} pending precision shard(s)"
            )

        # 1B: Precision audit (Red/Yellow + Escalated) in concurrency-capped waves
        all_pending_precision = pending_prec + pending_escalated
        if all_pending_precision:
            log(
                f"[stage1b] Running {len(all_pending_precision)} pending Precision shard(s) "
                f"(model={cfg['precision_model']}, max_concurrency={cfg['max_concurrency']})"
            )
            for wave_idx, wave in enumerate(_chunked(all_pending_precision, cfg["max_concurrency"]), start=1):
                await parallel(wave, _run_precision_shard)
                log(
                    f"[stage1b] Wave {wave_idx} done | completed={stage_stats['precision_completed']} | "
                    f"tokens={tokens_used(scope)['total_tokens']}"
                )
        else:
            log("[stage1b] No pending precision shards to run.")

        # --------------------------------------------------------------
        # Stage 2: Independent Cross-Verification
        # --------------------------------------------------------------
        phase("Stage 2: Independent Cross-Verification")
        sel_res = await _run_helper(
            cfg,
            [
                "select-verify",
                "--work-dir",
                cfg["work_dir"],
                "--verify-pass-sample-rate",
                str(cfg["verify_pass_sample_rate"]),
                "--resume" if cfg["resume"] else "--no-resume",
            ],
        )
        verify_shards = list(sel_res.get("verify_shards") or [])
        pending_verify = [v for v in verify_shards if v.get("status") != "done"]
        log(
            f"[stage2] Selected {sel_res.get('stats', {}).get('selected_total', 0)} frame(s) into "
            f"{len(verify_shards)} verify shard(s) ({len(pending_verify)} pending, model={cfg['verifier_model']})"
        )
        if pending_verify:
            for wave_idx, wave in enumerate(_chunked(pending_verify, cfg["max_concurrency"]), start=1):
                await parallel(wave, _run_verify_shard)
                log(
                    f"[stage2] Wave {wave_idx} done | completed={stage_stats['verifier_completed']} | "
                    f"tokens={tokens_used(scope)['total_tokens']}"
                )

    budget_exceeded = False
    budget_error = ""
    try:
        await with_budget(
            _run_llm_stages,
            max_tokens=cfg["max_tokens"],
            max_agents=cfg["max_agents"],
            max_seconds=cfg["max_seconds"],
        )
    except BudgetExceeded as exc:
        budget_exceeded = True
        budget_error = str(exc)
        log(
            f"[budget] BudgetExceeded reached ({exc}); preserving all completed outbox/verified shards "
            "and proceeding to Stage 3 single-writer merge."
        )

    # ------------------------------------------------------------------
    # Stage 3: Single-Writer Merge & QA Gate (ALWAYS RUNS!)
    # ------------------------------------------------------------------
    phase("Stage 3: Single-Writer Merge & QA Gate")
    merge_cmd = [
        "merge",
        "--work-dir",
        cfg["work_dir"],
        "--battle-root",
        cfg["battle_root"],
    ]
    if cfg["commit_proposals"]:
        merge_cmd.append("--commit")

    merge_res = await _run_helper(cfg, merge_cmd)
    usage = tokens_used()
    log(
        f"[stage3] Merge finished (committed={merge_res.get('committed')}, "
        f"transport={merge_res.get('transport')}, labels_pb_untouched={merge_res.get('labels_pb_untouched')})"
    )
    log(
        f"[stage3] Totals: proposals_ready={merge_res.get('totals', {}).get('proposals_ready', 0)}, "
        f"proposals_committed={merge_res.get('totals', {}).get('proposals_committed', 0)}, "
        f"needs_human_attention={merge_res.get('totals', {}).get('needs_human_attention', 0)}, "
        f"skipped_protected={merge_res.get('totals', {}).get('skipped_protected', 0)}, "
        f"rejected={merge_res.get('totals', {}).get('rejected_frames', 0)}"
    )
    log(
        f"[stage3] Tokens used: total={usage.get('total_tokens', 0)} "
        f"(input={usage.get('input_tokens', 0)}, output={usage.get('output_tokens', 0)}, "
        f"cache_read={usage.get('cache_read_tokens', 0)}) | "
        f"budget_exceeded={budget_exceeded} | failed_shards={len(failed_shards)}"
    )
    log(f"[stage3] Report: {merge_res.get('report_path')}")
    log(f"[stage3] Summary: {merge_res.get('summary_path')}")

    return {
        "status": "budget_stopped_merged" if budget_exceeded else "ok",
        "budget_exceeded": budget_exceeded,
        "budget_error": budget_error,
        "failed_shards": failed_shards,
        "stage_stats": stage_stats,
        "tokens_used": usage,
        "merge": merge_res,
        "report_path": merge_res.get("report_path"),
        "summary_path": merge_res.get("summary_path"),
    }


_workflow_output = await _run_workflow()
