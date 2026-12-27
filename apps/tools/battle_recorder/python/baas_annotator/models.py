"""Shared constants, domain exceptions, sidecar review CAS, and typed operation schemas."""

from __future__ import annotations

import hashlib
import json
import os
import tempfile
import uuid
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

import yaml

# Label source constants (baas_battle_recording.proto)
LABEL_SOURCE_UNLABELED = 0
LABEL_SOURCE_AUTO_PRELABEL = 1
LABEL_SOURCE_HUMAN_VERIFIED = 2
LABEL_SOURCE_HUMAN_SKIP = 3

# Valid mask bitflags (baas_battle_recording.proto)
VALID_MASK_COST = 0x01
VALID_MASK_TIMER = 0x02
VALID_MASK_BOSS_HP = 0x04
VALID_MASK_SKILL_SLOTS = 0x08
VALID_MASK_YOLO_BOXES = 0x10
VALID_MASK_BATTLE_PHASE = 0x20
VALID_MASK_HUD_ANY = (
    VALID_MASK_COST
    | VALID_MASK_TIMER
    | VALID_MASK_BOSS_HP
    | VALID_MASK_SKILL_SLOTS
    | VALID_MASK_BATTLE_PHASE
)

AI_REVIEW_SCHEMA = "baas.ai_review.v1"
MODELSCOPE_DEFAULT_REPO_ID = "Pur1fy/BAAS-Dataset"
MODELSCOPE_DEFAULT_REVISION = "master"

CLOSED_OPERATION_TYPES = frozenset(
    {
        "replace_frame_boxes",
        "mark_empty_negative_range",
        "set_empty_negative_range",  # accepted alias -> normalized to mark_empty_negative_range
        "set_frame_source_range",
        "set_label_source_range",  # accepted alias -> normalized to set_frame_source_range / clear_frames_unlabeled
        "upsert_box",
        "relabel_box_class_range",
        "relabel_track",  # accepted alias -> normalized to relabel_box_class_range
        "interpolate_box_gap",
        "delete_boxes_in_range",
        "clear_frames_unlabeled",
        "set_hud_fields_range",
    }
)

ENEMY_STUDENT_BATTLE_TYPES = frozenset(
    {
        "scrimmage",
        "pvp",
        "tactical_challenge",
        "arena",
        "hard_task",
    }
)

ENEMY_STUDENT_SCENE_TAGS = frozenset(
    {
        "scrimmage",
        "student_bosses",
        "pvp",
        "tactical_challenge",
        "enemy_students",
    }
)


def parse_formation_field(raw: Any) -> List[str]:
    """Parse a formation/tag list from CSV string, YAML list string, or sequence."""
    if raw is None:
        return []
    if isinstance(raw, (list, tuple, set)):
        return [str(x).strip() for x in raw if str(x).strip()]
    if isinstance(raw, str):
        text = raw.strip()
        if not text:
            return []
        if text.startswith("[") and text.endswith("]"):
            try:
                parsed = yaml.safe_load(text)
                if isinstance(parsed, list):
                    return [str(x).strip() for x in parsed if str(x).strip()]
            except Exception:
                pass
        return [part.strip() for part in text.split(",") if part.strip()]
    return []


def read_sample_metadata_custom_data(sample_dir: Path) -> Dict[str, Any]:
    """Read rosbag2_bagfile_information.custom_data from samples/<id>/metadata.yaml if present."""
    md_path = sample_dir / "metadata.yaml"
    if not md_path.is_file():
        return {}
    try:
        doc = yaml.safe_load(md_path.read_text(encoding="utf-8")) or {}
        bag = doc.get("rosbag2_bagfile_information") or {}
        cd = bag.get("custom_data")
        return dict(cd) if isinstance(cd, dict) else {}
    except Exception:
        return {}


def detect_has_enemy_students(
    battle_type: Optional[str] = None,
    scene_tags: Optional[Sequence[str] | str] = None,
    enemy_formation: Optional[Sequence[str] | str] = None,
) -> bool:
    """Return True when a sample may contain enemy student 3D bodies on the battlefield."""
    if parse_formation_field(enemy_formation):
        return True
    if battle_type and str(battle_type).strip().lower() in ENEMY_STUDENT_BATTLE_TYPES:
        return True
    for tag in parse_formation_field(scene_tags):
        if tag.lower() in ENEMY_STUDENT_SCENE_TAGS:
            return True
    return False


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def local_appdata_dir() -> Path:
    """Return user-local annotator state directory outside battle_root."""
    base = os.environ.get("LOCALAPPDATA") or os.environ.get("XDG_CACHE_HOME")
    if base:
        return Path(base) / "baas-battle-annotator"
    return Path.home() / ".cache" / "baas-battle-annotator"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    if not path.is_file():
        return ""
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def atomic_write_bytes(path: Path, payload: bytes) -> None:
    """Write bytes atomically with mkstemp + fsync + os.replace."""
    path.parent.mkdir(parents=True, exist_ok=True)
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


def atomic_write_json(path: Path, doc: Any) -> str:
    """Serialize JSON atomically and return its SHA-256 hex digest."""
    raw = (json.dumps(doc, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    atomic_write_bytes(path, raw)
    return sha256_bytes(raw)


class AnnotatorError(Exception):
    """Structured domain exception carrying HTTP status, CLI exit code, and error code."""

    def __init__(
        self,
        code: str,
        message: str,
        *,
        status_code: int = 400,
        exit_code: int = 1,
        details: Optional[Dict[str, Any]] = None,
    ) -> None:
        super().__init__(message)
        self.code = code
        self.message = message
        self.status_code = status_code
        self.exit_code = exit_code
        self.details = details or {}

    def to_dict(self) -> Dict[str, Any]:
        payload: Dict[str, Any] = {
            "code": self.code,
            "error": self.code,
            "message": self.message,
        }
        if self.details:
            payload["details"] = self.details
            if "actual_labels_sha256" in self.details and "current_sha256" not in payload:
                payload["current_sha256"] = self.details["actual_labels_sha256"]
        return payload


class RevisionConflictError(AnnotatorError):
    def __init__(self, message: str, *, details: Optional[Dict[str, Any]] = None) -> None:
        super().__init__(
            "REVISION_CONFLICT",
            message,
            status_code=409,
            exit_code=3,
            details=details,
        )


class LeaseConflictError(AnnotatorError):
    def __init__(self, code: str, message: str, *, details: Optional[Dict[str, Any]] = None) -> None:
        super().__init__(
            code,
            message,
            status_code=423,
            exit_code=3,
            details=details,
        )


class HumanVerifiedProtectedError(AnnotatorError):
    def __init__(self, protected_frames: Sequence[int], *, sample_id: str = "") -> None:
        preview = [int(f) for f in list(protected_frames)[:32]]
        super().__init__(
            "HUMAN_VERIFIED_PROTECTED",
            f"AI agent cannot overwrite HUMAN_VERIFIED/HUMAN_SKIP frames (count={len(protected_frames)}).",
            status_code=409,
            exit_code=3,
            details={
                "sample_id": sample_id,
                "protected_frame_count": len(protected_frames),
                "protected_frames_preview": preview,
            },
        )


class ValidationFailureError(AnnotatorError):
    def __init__(self, message: str, *, code: str = "VALIDATION_ERROR", details: Optional[Dict[str, Any]] = None) -> None:
        super().__init__(
            code,
            message,
            status_code=422,
            exit_code=2,
            details=details,
        )


def normalize_actor_role(actor: Any) -> Tuple[str, str]:
    """Return (role, display_name) where role is 'human_ui' or 'ai_agent'."""
    # Only the canonical UI actor may approve a proposal or promote a draft.
    if actor == "human_ui":
        return "human_ui", "human_ui"
    return "ai_agent", str(actor.get("name", "ai_agent")) if isinstance(actor, dict) else "ai_agent"


# =====================================================================
# Append-only yolo_classes.yaml management
# =====================================================================


def load_yolo_classes_yaml(classes_yaml: Path) -> Tuple[List[str], str]:
    """Return (ordered_class_names, file_sha256)."""
    if not classes_yaml.is_file():
        return [], ""
    raw_bytes = classes_yaml.read_bytes()
    digest = sha256_bytes(raw_bytes)
    doc = yaml.safe_load(raw_bytes.decode("utf-8")) or {}
    names = doc.get("names", {})
    if isinstance(names, list):
        return [str(x) for x in names], digest
    if isinstance(names, dict):
        items = sorted((int(k), str(v)) for k, v in names.items())
        expected = list(range(len(items)))
        actual = [k for k, _ in items]
        if actual != expected:
            raise ValidationFailureError(
                f"Non-contiguous class IDs in {classes_yaml}: {actual}",
                code="INVALID_CLASS_REGISTRY",
            )
        return [v for _, v in items], digest
    raise ValidationFailureError(f"Unsupported names format in {classes_yaml}", code="INVALID_CLASS_REGISTRY")


def format_yolo_classes_yaml_bytes(class_names: Sequence[str]) -> bytes:
    """Serialize canonical append-only yolo_classes.yaml with safe YAML quoting."""
    header = (
        "# Canonical append-only YOLO class registry for Pur1fy/BAAS-Dataset.\n"
        "# RULE: NEVER renumber or remove existing IDs (0..16 preserved from legacy labels.yaml).\n"
        "# Always append new students/bosses strictly at the tail.\n"
        "names:\n"
    )
    yaml_indicator_starts = ("*", "&", "!", "%", "@", "`", "'", '"', "?", "-")
    yaml_special_chars = (":", "#", "{", "}", "[", "]", ",")
    lines = [header]
    for cid, raw_name in enumerate(class_names):
        cname = str(raw_name).strip()
        needs_quote = (
            not cname
            or cname.startswith(yaml_indicator_starts)
            or any(ch in cname for ch in yaml_special_chars)
        )
        if needs_quote:
            escaped = cname.replace("\\", "\\\\").replace('"', '\\"')
            lines.append(f'  {cid}: "{escaped}"\n')
        else:
            lines.append(f"  {cid}: {cname}\n")
    return "".join(lines).encode("utf-8")


def validate_local_yolo_vocab(
    local_names: Sequence[str],
    *,
    sample_id: str = "",
    alias_resolver: Optional[Callable[[str], Optional[str]]] = None,
) -> List[str]:
    """Validate and normalize one labels.pb's embedded yolo_class_names (rejecting blanks/duplicates)."""
    prefix = f"[{sample_id}] " if sample_id else ""
    normalized: List[str] = []
    seen: set[str] = set()
    for idx, raw in enumerate(local_names):
        clean = str(raw).strip()
        if not clean:
            raise ValidationFailureError(
                f"{prefix}Blank class name at index {idx} in labels.pb yolo_class_names.",
                code="INVALID_LOCAL_VOCAB",
                details={"sample_id": sample_id, "index": idx},
            )
        if alias_resolver is not None:
            resolved = alias_resolver(clean)
            if resolved:
                clean = resolved
        if clean in seen:
            raise ValidationFailureError(
                f"{prefix}Duplicate class name {clean!r} in labels.pb yolo_class_names.",
                code="DUPLICATE_LOCAL_CLASS",
                details={"sample_id": sample_id, "class_name": clean},
            )
        seen.add(clean)
        normalized.append(clean)
    return normalized


def merge_yolo_classes_atomic(
    classes_yaml: Path,
    incoming_names: Sequence[str],
    *,
    alias_resolver: Optional[Callable[[str], Optional[str]]] = None,
    dry_run: bool = False,
) -> Dict[str, Any]:
    """Deterministically append any new canonical class names to root yolo_classes.yaml."""
    existing, cur_sha = load_yolo_classes_yaml(classes_yaml)
    merged = list(existing)
    seen = set(existing)
    added: List[str] = []
    for raw in incoming_names:
        clean = str(raw).strip()
        if not clean:
            continue
        if alias_resolver is not None:
            resolved = alias_resolver(clean)
            if resolved:
                clean = resolved
        if clean not in seen:
            seen.add(clean)
            merged.append(clean)
            added.append(clean)

    changed = bool(added) or (not classes_yaml.is_file() and bool(merged))
    new_sha = cur_sha
    if changed and not dry_run:
        raw_out = format_yolo_classes_yaml_bytes(merged)
        atomic_write_bytes(classes_yaml, raw_out)
        new_sha = sha256_bytes(raw_out)
    return {
        "classes": merged,
        "added": added,
        "changed": changed,
        "classes_sha256": new_sha,
    }


def append_yolo_class_atomic(
    classes_yaml: Path,
    class_name: str,
    *,
    actor_role: str,
    expected_classes_sha256: Optional[str] = None,
    allowed_formation_students: Optional[set[str]] = None,
    known_schaledb_names: Optional[set[str]] = None,
    allow_any_known_student: bool = False,
) -> Dict[str, Any]:
    """Append a new class at the tail of yolo_classes.yaml with CAS and formation guard."""
    canonical = class_name.strip()
    if not canonical:
        raise ValidationFailureError("Class name must not be empty.")

    existing, cur_sha = load_yolo_classes_yaml(classes_yaml)
    if expected_classes_sha256 is not None and expected_classes_sha256 != cur_sha:
        raise RevisionConflictError(
            f"yolo_classes.yaml SHA-256 mismatch: expected {expected_classes_sha256}, got {cur_sha}",
            details={"expected_sha256": expected_classes_sha256, "actual_sha256": cur_sha},
        )

    for idx, name in enumerate(existing):
        if name == canonical:
            return {
                "created": False,
                "id": idx,
                "cls_id": idx,
                "name": canonical,
                "total_classes": len(existing),
                "yolo_classes": [{"id": i, "name": n} for i, n in enumerate(existing)],
                "classes_sha256": cur_sha,
            }

    if actor_role == "ai_agent" and canonical != "stu_h_bar":
        if known_schaledb_names is not None and len(known_schaledb_names) > 0 and canonical not in known_schaledb_names:
            raise AnnotatorError(
                "FORMATION_PRIOR_REQUIRED",
                f"AI agent cannot register unknown non-SchaleDB class {canonical!r}; human UI confirmation required.",
                status_code=403,
                exit_code=3,
                details={"class_name": canonical},
            )
        if allow_any_known_student:
            if known_schaledb_names is None or len(known_schaledb_names) == 0:
                if allowed_formation_students is not None and canonical not in allowed_formation_students:
                    raise AnnotatorError(
                        "FORMATION_PRIOR_REQUIRED",
                        f"AI agent cannot register non-formation class {canonical!r} without SchaleDB catalog; human UI confirmation required.",
                        status_code=403,
                        exit_code=3,
                        details={"class_name": canonical},
                    )
        elif allowed_formation_students is not None and canonical not in allowed_formation_students:
            raise AnnotatorError(
                "FORMATION_PRIOR_REQUIRED",
                f"AI agent cannot register non-formation class {canonical!r}; human UI confirmation required.",
                status_code=403,
                exit_code=3,
                details={"class_name": canonical},
            )

    new_id = len(existing)
    updated = [*existing, canonical]
    raw_out = format_yolo_classes_yaml_bytes(updated)
    atomic_write_bytes(classes_yaml, raw_out)
    new_sha = sha256_bytes(raw_out)
    return {
        "created": True,
        "id": new_id,
        "cls_id": new_id,
        "name": canonical,
        "total_classes": len(updated),
        "yolo_classes": [{"id": i, "name": n} for i, n in enumerate(updated)],
        "classes_sha256": new_sha,
    }


def resolve_class_ref(
    obj: Dict[str, Any],
    *,
    id_keys: Sequence[str],
    name_keys: Sequence[str],
    class_names: Sequence[str],
    allow_auto_register_fn: Optional[Callable[[str], int]] = None,
    required: bool = True,
) -> Optional[int]:
    """Resolve ClassRef (integer cls_id/cls OR canonical cls_name) to 0..N-1."""
    for ik in id_keys:
        if ik in obj and obj[ik] is not None:
            cid = int(obj[ik])
            if cid < 0 or (len(class_names) > 0 and cid >= len(class_names)):
                raise ValidationFailureError(
                    f"Out-of-range {ik}={cid} (num_classes={len(class_names)})",
                    details={"field": ik, "value": cid, "num_classes": len(class_names)},
                )
            return cid

    for nk in name_keys:
        val = obj.get(nk)
        if isinstance(val, str) and val.strip():
            cname = val.strip()
            for idx, existing in enumerate(class_names):
                if existing == cname:
                    return idx
            if allow_auto_register_fn is not None:
                return allow_auto_register_fn(cname)
            raise ValidationFailureError(
                f"Unregistered class name {cname!r} in {nk}; register it first or enable formation auto-register.",
                code="UNREGISTERED_CLASS",
                details={"field": nk, "class_name": cname},
            )

    if required:
        raise ValidationFailureError(
            f"Missing class reference (expected one of {list(id_keys)} or {list(name_keys)})."
        )
    return None


# =====================================================================
# Sidecar samples/<sample_id>/ai_review.json (Dual-CAS)
# =====================================================================


def default_review_doc(sample_id: str, frame_count: int, label_sha256: str) -> Dict[str, Any]:
    return {
        "schema": AI_REVIEW_SCHEMA,
        "frame_number_base": 0,
        "range_end_inclusive": True,
        "sample_id": sample_id,
        "frame_count": int(frame_count),
        "label_sha256": label_sha256,
        "updated_at": utc_now_iso(),
        "reviewer": "ai-qa",
        "decision": "pending",
        "summary": {
            "errors": 0,
            "warnings": 0,
            "infos": 0,
            "open_count": 0,
            "audited_frames": int(frame_count),
        },
        "issues": [],
    }


def recompute_review_summary(doc: Dict[str, Any]) -> Dict[str, Any]:
    issues = doc.get("issues") or []
    errors = 0
    warnings = 0
    infos = 0
    open_count = 0
    for item in issues:
        status = str(item.get("status") or "open")
        sev = str(item.get("severity") or "warning")
        if status == "open":
            open_count += 1
            if sev == "error":
                errors += 1
            elif sev == "info":
                infos += 1
            else:
                warnings += 1
    prev_summary = doc.get("summary") if isinstance(doc.get("summary"), dict) else {}
    doc["summary"] = {
        "errors": errors,
        "warnings": warnings,
        "infos": infos,
        "open_count": open_count,
        "total_issues": len(issues),
        "audited_frames": int(prev_summary.get("audited_frames", doc.get("frame_count", 0))),
    }
    return doc


def load_review_sidecar(
    sample_dir: Path,
    *,
    sample_id: str,
    frame_count: int,
    current_label_sha256: str,
    slice_digest_fn: Optional[Callable[[int, int], str]] = None,
) -> Tuple[Dict[str, Any], str]:
    """Load ai_review.json and compute per-issue staleness via anchor_frame_box_digest."""
    review_path = sample_dir / "ai_review.json"
    if not review_path.is_file():
        return default_review_doc(sample_id, frame_count, current_label_sha256), ""

    raw = review_path.read_bytes()
    r_sha = sha256_bytes(raw)
    try:
        doc = json.loads(raw.decode("utf-8"))
    except ValueError as exc:
        raise ValidationFailureError("Invalid review JSON; refusing to overwrite it.", code="INVALID_REVIEW") from exc
    if (not isinstance(doc, dict) or doc.get("sample_id", sample_id) != sample_id
            or not isinstance(doc.get("issues", []), list)):
        raise ValidationFailureError("Review does not match the current sample.", code="INVALID_REVIEW")

    doc.setdefault("schema", AI_REVIEW_SCHEMA)
    doc.setdefault("frame_number_base", 0)
    doc.setdefault("range_end_inclusive", True)
    doc.setdefault("sample_id", sample_id)
    doc["frame_count"] = int(frame_count)
    issues = doc.get("issues")
    if not isinstance(issues, list):
        issues = []
        doc["issues"] = issues

    file_sha_matches = doc.get("label_sha256") == current_label_sha256
    for issue in issues:
        if not isinstance(issue, dict):
            continue
        s = max(0, int(issue.get("start_frame", issue.get("anchor_frame", 0))))
        e = min(max(0, frame_count - 1), int(issue.get("end_frame", s))) if frame_count > 0 else 0
        anchor_digest = issue.get("anchor_frame_box_digest")
        # Re-saving an unrelated issue advances the file-level SHA but never
        # refreshes the original proposal's slice or its label provenance.
        if issue.get("status") == "open":
            if anchor_digest and slice_digest_fn is not None and frame_count > 0:
                issue["stale"] = slice_digest_fn(s, e) != anchor_digest
            else:
                issue["stale"] = bool(issue.get("stale")) or not file_sha_matches

    recompute_review_summary(doc)
    return doc, r_sha


def save_review_sidecar_cas(
    sample_dir: Path,
    doc: Dict[str, Any],
    *,
    expected_review_sha256: Optional[str] = None,
    expected_labels_sha256: Optional[str] = None,
    current_label_sha256: str = "",
) -> Tuple[Dict[str, Any], str]:
    """Atomically persist ai_review.json with dual optimistic CAS."""
    review_path = sample_dir / "ai_review.json"
    actual_review_sha = sha256_file(review_path)
    if expected_review_sha256 is not None and expected_review_sha256 != actual_review_sha:
        raise RevisionConflictError(
            f"ai_review.json SHA-256 mismatch: expected {expected_review_sha256}, got {actual_review_sha}",
            details={"expected_review_sha256": expected_review_sha256, "actual_review_sha256": actual_review_sha},
        )
    if expected_labels_sha256 is not None and expected_labels_sha256 != current_label_sha256:
        raise RevisionConflictError(
            f"labels.pb SHA-256 mismatch for review write: expected {expected_labels_sha256}, got {current_label_sha256}",
            details={"expected_labels_sha256": expected_labels_sha256, "actual_labels_sha256": current_label_sha256},
        )

    if sha256_file(sample_dir / "labels.pb") != current_label_sha256:
        raise RevisionConflictError("The on-disk labels changed before the review could be saved.")
    doc["label_sha256"] = current_label_sha256
    doc["updated_at"] = utc_now_iso()
    recompute_review_summary(doc)
    new_sha = atomic_write_json(review_path, doc)
    return doc, new_sha


def make_review_issue(
    *,
    rule_id: str,
    message: str,
    start_frame: int,
    end_frame: int,
    anchor_frame: Optional[int] = None,
    severity: str = "warning",
    status: str = "open",
    target_label_source: int = LABEL_SOURCE_HUMAN_VERIFIED,
    anchor_frame_box_digest: str = "",
    evidence_view: str = "",
    proposed_patch: Optional[Dict[str, Any]] = None,
    proposed_boxes: Optional[Sequence[Dict[str, Any]]] = None,
    issue_id: Optional[str] = None,
    track_id: Optional[int] = None,
) -> Dict[str, Any]:
    """Construct a normalized issue/proposal entry for ai_review.json."""
    item: Dict[str, Any] = {
        "id": issue_id or f"qa-{uuid.uuid4().hex[:10]}",
        "rule_id": rule_id,
        "severity": severity if severity in ("error", "warning", "info") else "warning",
        "status": status,
        "target_label_source": int(target_label_source),
        "start_frame": int(start_frame),
        "end_frame": int(end_frame),
        "anchor_frame": int(start_frame if anchor_frame is None else anchor_frame),
        "anchor_frame_box_digest": anchor_frame_box_digest,
        "evidence_view": evidence_view,
        "message": message,
        "proposed_patch": proposed_patch,
        "resolution_note": "",
        "stale": False,
    }
    if proposed_boxes is not None:
        item["proposed_boxes"] = [dict(b) for b in proposed_boxes]
    if track_id is not None:
        item["track_id"] = int(track_id)
    return item


@dataclass(slots=True)
class PatchResult:
    applied: bool
    prev_sha256: str
    labels_sha256: str
    mutated_frames: int
    mutated_entities: int
    diverted_proposal_ids: List[str]
    diff_ranges: List[List[int]]
    elapsed_ms: float

    def to_dict(self) -> Dict[str, Any]:
        return {
            "applied": self.applied,
            "prev_sha256": self.prev_sha256,
            "labels_sha256": self.labels_sha256,
            "mutated_frames": self.mutated_frames,
            "mutated_entities": self.mutated_entities,
            "diverted_proposal_ids": self.diverted_proposal_ids,
            "diff_ranges": self.diff_ranges,
            "elapsed_ms": round(self.elapsed_ms, 3),
        }
