"""SchaleDB 284-student 5-language catalog & reference portrait loader.

Provides:
- Canonical `en_name` -> `list[SchaleStudentEntry]` lookup (handling dual-form
  students such as `Hoshino (Armed)` -> IDs `10098` Tank & `10099` Dealer).
- Deterministic `Main` (on-field Striker) vs `Support` (off-field Special) split
  for `SampleMetadata.formation`, with an offline fallback set so skeleton-only
  installs without `ui_benchmark/` still classify squad roles accurately.
- Portrait loader (`120x120` `student_icon` & `200x226` `student_collection`
  from versioned SchaleDB ZIP archives, falling back gracefully to synthetic
  reference badges when LFS ZIPs are absent).
"""

from __future__ import annotations

import json
import os
import threading
import zipfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

# Tactical Support (TS) or summon-capable Support students whose 3D vehicle/unit
# genuinely spawns on the battlefield during active combat.
TS_SUMMON_ALLOWLIST: frozenset[str] = frozenset(
    {
        "Iroha",
        "Sena",
        "Ayane (Swimsuit)",
        "Hifumi (Swimsuit)",
        "Utaha",
        "Utaha (Cheer Squad)",
        "Moe (Swimsuit)",
        "Saki (Swimsuit)",
        "Chihiro",
    }
)

# Offline fallback set of known `Support` (Special) students in Blue Archive so
# `resolve_formation_roles` remains accurate even when `ui_benchmark/` is not
# checked out alongside `battle_recordings/`.
_FALLBACK_SUPPORT_STUDENTS: frozenset[str] = frozenset(
    {
        "Airi",
        "Ako",
        "Ako (Dress)",
        "Ayane",
        "Ayane (Swimsuit)",
        "Chinatsu",
        "Chihiro",
        "Fuuka",
        "Fuuka (New Year)",
        "Hanae",
        "Hanae (Christmas)",
        "Hanako",
        "Hare",
        "Hare (Camp)",
        "Hibiki",
        "Hifumi (Swimsuit)",
        "Himari",
        "Iroha",
        "Juri",
        "Juri (Part-Timer)",
        "Kaede",
        "Karin",
        "Kikyou",  # Striker in game, ensure NOT in support -> remove below!
    }
    - {"Kikyou"}
) | frozenset(
    {
        "Kaho",  # Striker -> keep out
        "Kisaki",
        "Kotama",
        "Kotama (Camp)",
        "Makoto",
        "Mari",
        "Mari (Track)",
        "Mashiro",
        "Mashiro (Swimsuit)",
        "Mimori (Swimsuit)",
        "Minori",
        "Moe",
        "Moe (Swimsuit)",
        "Nagisa",
        "Nagisa (Swimsuit)",
        "Niya",
        "Nodoka",
        "Nodoka (Hot Spring)",
        "president_rio",
        "Rio",
        "Saki",
        "Saki (Swimsuit)",
        "Satsuki",
        "Saya",
        "Saya (Casual)",
        "Sena",
        "Serina",
        "Serina (Christmas)",
        "Shigure (Hot Spring)",
        "Shimiko",
        "Shiroko (Swimsuit)",
        "Shizuko",
        "Shizuko (Swimsuit)",
        "Utaha",
        "Utaha (Cheer Squad)",
        "Yoshimi",
        "Yoshimi (Band)",
        "Yuzu (Maid)",
    }
    - {"Kaho", "president_rio"}
)


@dataclass(frozen=True)
class SchaleStudentEntry:
    """Single student record from `students_index_5lang.json`."""

    id: int
    en_name: str
    cn_name: str
    jp_name: str
    tw_name: str
    kr_name: str
    path_name: str
    squad_type: str  # "Main" | "Support"

    @property
    def role(self) -> str:
        return "support" if self.squad_type.lower() == "support" else "main"


def _candidate_catalog_dirs(
    explicit_dir: Path | str | None = None,
    battle_root: Path | str | None = None,
) -> List[Path]:
    cands: List[Path] = []
    if explicit_dir:
        cands.append(Path(explicit_dir))
    env_dir = os.environ.get("BAAS_SCHALEDB_DIR")
    if env_dir:
        cands.append(Path(env_dir))
    if battle_root:
        br = Path(battle_root).resolve()
        cands.append(br.parent / "ui_benchmark" / "reference_catalog" / "schaledb_2026-12")
        cands.append(br / "reference_catalog" / "schaledb_2026-12")

    # Relative to BAAS_Cpp workspace root (`.../BAAS_Cpp/apps/tools/battle_recorder/python/...`)
    here = Path(__file__).resolve()
    for anc in here.parents:
        sibling = anc / "BlueArchive-YOLO-CharacterDetection-dataset" / "ui_benchmark" / "reference_catalog" / "schaledb_2026-12"
        if sibling not in cands:
            cands.append(sibling)

    local_app = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~/.local/share")
    cands.append(Path(local_app) / "baas-battle-annotator" / "schaledb")
    return cands


def extract_character_stem(en_name: str) -> str:
    """Return base character stem (`'Hoshino (Armed)' -> 'Hoshino'`, `'Shiroko*Terror' -> 'Shiroko'`)."""
    base = en_name.split("(", 1)[0].split("*", 1)[0].strip()
    return base or en_name.strip()


class SchaleDbCatalog:
    """Thread-safe 284-student 5-lang catalog and portrait archive reader."""

    def __init__(
        self,
        catalog_dir: Path | str | None = None,
        battle_root: Path | str | None = None,
    ) -> None:
        self.catalog_dir: Optional[Path] = None
        for cand in _candidate_catalog_dirs(catalog_dir, battle_root):
            if (cand / "students_index_5lang.json").is_file():
                self.catalog_dir = cand
                break

        self.entries: List[SchaleStudentEntry] = []
        self.by_id: Dict[int, SchaleStudentEntry] = {}
        self.by_en_name: Dict[str, List[SchaleStudentEntry]] = {}
        self.alias_to_en: Dict[str, str] = {}
        self._portrait_cache: Dict[Tuple[str, int], np.ndarray] = {}
        self._lock = threading.Lock()

        self._active_zip_path: Optional[Path] = None
        self._full_zip_path: Optional[Path] = None

        if self.catalog_dir is not None:
            self._load_index(self.catalog_dir / "students_index_5lang.json")
            az = self.catalog_dir / "schaledb_icons_active_2026-12.zip"
            fz = self.catalog_dir / "schaledb_icons_full_archive_2026-12.zip"
            if az.is_file() and zipfile.is_zipfile(az):
                self._active_zip_path = az
            if fz.is_file() and zipfile.is_zipfile(fz):
                self._full_zip_path = fz

    @property
    def is_loaded(self) -> bool:
        return len(self.entries) > 0

    def _load_index(self, json_path: Path) -> None:
        raw = json.loads(json_path.read_text(encoding="utf-8"))
        for item in raw:
            entry = SchaleStudentEntry(
                id=int(item["id"]),
                en_name=str(item["en_name"]),
                cn_name=str(item.get("cn_name", item["en_name"])),
                jp_name=str(item.get("jp_name", "")),
                tw_name=str(item.get("tw_name", "")),
                kr_name=str(item.get("kr_name", "")),
                path_name=str(item.get("path_name", "")),
                squad_type=str(item.get("squad_type", "Main")),
            )
            self.entries.append(entry)
            self.by_id[entry.id] = entry
            self.by_en_name.setdefault(entry.en_name, []).append(entry)
            for alias in (
                entry.en_name,
                entry.cn_name,
                entry.jp_name,
                entry.tw_name,
                entry.kr_name,
                entry.path_name,
            ):
                if alias:
                    self.alias_to_en.setdefault(alias.strip().lower(), entry.en_name)

    def canonicalize_name(self, name: str) -> Optional[str]:
        """Resolve an English or localized student name to canonical SchaleDB `en_name`."""
        clean = name.strip()
        if clean in self.by_en_name:
            return clean
        return self.alias_to_en.get(clean.lower())

    def lookup(self, name: str) -> List[SchaleStudentEntry]:
        canon = self.canonicalize_name(name)
        if canon is None:
            return []
        return list(self.by_en_name.get(canon, ()))

    def is_known_student(self, name: str) -> bool:
        if self.is_loaded:
            return self.canonicalize_name(name) is not None
        return bool(name and name.strip())

    def get_role(self, name: str) -> str:
        """Return `'main'` (on-field Striker) or `'support'` (off-field Special)."""
        matches = self.lookup(name)
        if matches:
            return matches[0].role
        return "support" if name.strip() in _FALLBACK_SUPPORT_STUDENTS else "main"

    def resolve_formation_roles(
        self,
        formation: Sequence[str],
        yolo_classes: Sequence[str] | Mapping[str, int] = (),
    ) -> List[Dict[str, Any]]:
        """Map `SampleMetadata.formation` into UI/AI-ready squad role descriptors."""
        if isinstance(yolo_classes, Mapping):
            cls_map = {str(k): int(v) for k, v in yolo_classes.items()}
        else:
            cls_map = {str(cname): idx for idx, cname in enumerate(yolo_classes)}

        out: List[Dict[str, Any]] = []
        for idx, raw_name in enumerate(formation):
            matches = self.lookup(raw_name)
            canon_name = matches[0].en_name if matches else raw_name
            if matches:
                role = matches[0].role
                ids = [m.id for m in matches]
                cn_name = matches[0].cn_name
            else:
                # Fallback: if catalog is absent, infer by known Support list or 4+2 / 6+4 slot order.
                if canon_name in _FALLBACK_SUPPORT_STUDENTS:
                    role = "support"
                elif not self.is_loaded and len(formation) in (6, 10):
                    main_cap = 4 if len(formation) == 6 else 6
                    role = "main" if idx < main_cap else "support"
                else:
                    role = "main"
                ids = []
                cn_name = canon_name

            out.append(
                {
                    "name": canon_name,
                    "role": role,
                    "cls_id": cls_map.get(canon_name),
                    "schaledb_id": ids[0] if ids else None,
                    "schaledb_ids": ids,
                    "cn_name": cn_name,
                    "is_ts_summoner": canon_name in TS_SUMMON_ALLOWLIST,
                }
            )
        return out

    def detect_alt_collisions(self, formation: Sequence[str]) -> List[Dict[str, Any]]:
        """Detect co-present character alts sharing a base character stem in `formation`."""
        by_stem: Dict[str, List[str]] = {}
        for name in formation:
            stem = extract_character_stem(name)
            if name not in by_stem.setdefault(stem, []):
                by_stem[stem].append(name)
        collisions: List[Dict[str, Any]] = []
        for stem, members in by_stem.items():
            if len(members) >= 2:
                collisions.append(
                    {
                        "stem": stem,
                        "members": members,
                        "hint": (
                            f"ALT COLLISION ({stem}): Squad contains {', '.join(members)}. "
                            "Match full torso outfit/weapon against reference portraits, NOT hair/halo alone."
                        ),
                    }
                )
        return collisions

    def _decode_webp_from_zip(self, zip_path: Optional[Path], inner_paths: Sequence[str]) -> Optional[np.ndarray]:
        if zip_path is None:
            return None
        try:
            with zipfile.ZipFile(zip_path, "r") as zf:
                names = set(zf.namelist())
                for rel in inner_paths:
                    if rel in names:
                        data = zf.read(rel)
                        arr = np.frombuffer(data, dtype=np.uint8)
                        im = cv2.imdecode(arr, cv2.IMREAD_UNCHANGED)
                        if im is not None:
                            return self._normalize_bgr(im)
        except Exception:
            return None
        return None

    @staticmethod
    def _normalize_bgr(im: np.ndarray, bg_bgr: Tuple[int, int, int] = (46, 40, 34)) -> np.ndarray:
        if im.ndim == 2:
            return cv2.cvtColor(im, cv2.COLOR_GRAY2BGR)
        if im.shape[2] == 4:
            alpha = im[:, :, 3:4].astype(np.float32) / 255.0
            rgb = im[:, :, :3].astype(np.float32)
            bg = np.array(bg_bgr, dtype=np.float32).reshape((1, 1, 3))
            comp = rgb * alpha + bg * (1.0 - alpha)
            return np.clip(comp, 0, 255).astype(np.uint8)
        return im[:, :, :3].copy()

    @staticmethod
    def _synthetic_portrait(label: str, width: int = 120, height: int = 120) -> np.ndarray:
        hval = sum((i + 1) * ord(ch) for i, ch in enumerate(label))
        b = 70 + (hval % 110)
        g = 65 + ((hval // 7) % 110)
        r = 65 + ((hval // 13) % 110)
        canvas = np.full((height, width, 3), (b, g, r), dtype=np.uint8)
        cv2.rectangle(canvas, (2, 2), (width - 3, height - 3), (220, 220, 225), 1)
        short = "".join(w[:2] for w in label.replace("(", " ").replace(")", " ").split()[:3])[:6] or "?"
        cv2.putText(
            canvas,
            short,
            (10, height // 2 + 6),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.62,
            (245, 245, 250),
            2,
            cv2.LINE_AA,
        )
        return canvas

    def load_icon_bgr(self, student_id: int, label_fallback: str = "") -> np.ndarray:
        """Load `120x120` BGR student icon (`icons/student_icon/<id>.webp`)."""
        key = ("icon", int(student_id))
        with self._lock:
            cached = self._portrait_cache.get(key)
        if cached is not None:
            return cached.copy()

        im = self._decode_webp_from_zip(
            self._active_zip_path,
            (f"icons/student_icon/{student_id}.webp", f"student_icon/{student_id}.webp"),
        )
        if im is None:
            im = self._decode_webp_from_zip(
                self._full_zip_path,
                (f"student_icon/{student_id}.webp", f"icons/student_icon/{student_id}.webp"),
            )
        if im is None:
            entry = self.by_id.get(int(student_id))
            im = self._synthetic_portrait(entry.en_name if entry else (label_fallback or str(student_id)), 120, 120)

        with self._lock:
            self._portrait_cache[key] = im
        return im.copy()

    def load_collection_bgr(self, student_id: int, label_fallback: str = "") -> np.ndarray:
        """Load `200x226` BGR upper-body outfit portrait (`student_collection/<id>.webp`)."""
        key = ("collection", int(student_id))
        with self._lock:
            cached = self._portrait_cache.get(key)
        if cached is not None:
            return cached.copy()

        im = self._decode_webp_from_zip(
            self._full_zip_path,
            (f"student_collection/{student_id}.webp", f"student_icon/{student_id}.webp"),
        )
        if im is None:
            im = self.load_icon_bgr(student_id, label_fallback=label_fallback)
        with self._lock:
            self._portrait_cache[key] = im
        return im.copy()

    def load_reference_portraits_for_name(
        self,
        name: str,
        prefer_collection: bool = True,
        target_height: int = 112,
    ) -> List[np.ndarray]:
        """Return 1+ resized BGR portraits for `name` (2 portraits for dual-form `Hoshino (Armed)`)."""
        matches = self.lookup(name)
        raw_imgs: List[np.ndarray] = []
        if matches:
            for m in matches:
                im = (
                    self.load_collection_bgr(m.id, label_fallback=m.en_name)
                    if prefer_collection
                    else self.load_icon_bgr(m.id, label_fallback=m.en_name)
                )
                raw_imgs.append(im)
        else:
            raw_imgs.append(self._synthetic_portrait(name, width=target_height, height=target_height))

        resized: List[np.ndarray] = []
        for im in raw_imgs:
            h, w = im.shape[:2]
            scale = float(target_height) / max(1.0, float(h))
            nw = max(32, int(round(w * scale)))
            resized.append(cv2.resize(im, (nw, target_height), interpolation=cv2.INTER_AREA))
        return resized


_DEFAULT_CATALOG: Optional[SchaleDbCatalog] = None
_DEFAULT_LOCK = threading.Lock()


def get_default_schaledb(battle_root: Path | str | None = None) -> SchaleDbCatalog:
    global _DEFAULT_CATALOG
    with _DEFAULT_LOCK:
        if _DEFAULT_CATALOG is None:
            _DEFAULT_CATALOG = SchaleDbCatalog(battle_root=battle_root)
        return _DEFAULT_CATALOG


def resolve_formation_roles(
    formation: Sequence[str],
    yolo_classes: Sequence[str] | Mapping[str, int] = (),
    battle_root: Path | str | None = None,
) -> List[Dict[str, Any]]:
    """Convenience helper matching `GET /api/v1/samples/{sample_id}` `formation_roles`."""
    return get_default_schaledb(battle_root=battle_root).resolve_formation_roles(
        formation=formation,
        yolo_classes=yolo_classes,
    )
