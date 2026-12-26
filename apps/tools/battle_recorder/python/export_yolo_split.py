"""Export deduplicated labeled keyframes from BAAS MCAP + labels.pb to compact Ultralytics YOLO format.

Implements the BAAS YOLO Dataset Rules:
  1. Name-based distributed vocabulary resolution across divergent `labels.pb` files
     (`labels.yolo_class_names[yolo_cls[i]]`, falling back to root `yolo_classes.yaml` for legacy tables).
  2. Frequency-filtered compact `0 .. K-1` training class remapping (`--min-boxes`, `--min-frames`),
     preventing 0-box and ultra-low-sample tail classes from diluting YOLOv8/v11 TAL gradients or
     bloating C++ ONNX Runtime `[1, 4+nc, 8400]` output tensors.
  3. Rare-class false-negative background contamination guard (`--excluded-box-policy`):
     - `drop_frame` (default): skip any frame containing >=1 box of an excluded rare class so visible
       unboxed chibi sprites are never fed to YOLO as toxic background negatives.
     - `strip_box`: strip excluded-class boxes, EXCEPT if stripping leaves 0 boxes on a frame that
       originally had >=1 boxes, drop that frame rather than creating a fake negative.
     - True verified/labeled 0-box pure negatives (`original_box_count == 0`, e.g. EX 2D cut-ins)
       are always preserved as empty `.txt` negative samples.
  4. Emits compact `data.yaml` (`nc: K`, `names: 0..K-1`) + `export_manifest.json` audit trail.
"""

from __future__ import annotations

import argparse
import collections
import json
import os
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

import yaml

from mcap_dataset_reader import McapBattleSample

LABEL_SOURCE_UNLABELED = 0
LABEL_SOURCE_AUTO_PRELABEL = 1
LABEL_SOURCE_HUMAN_VERIFIED = 2
LABEL_SOURCE_HUMAN_SKIP = 3

VALID_MASK_COST = 0x01
VALID_MASK_TIMER = 0x02
VALID_MASK_BOSS_HP = 0x04
VALID_MASK_SKILL_SLOTS = 0x08
VALID_MASK_YOLO_BOXES = 0x10
VALID_MASK_BATTLE_PHASE = 0x20

VALID_EXCLUDED_BOX_POLICIES = frozenset({"drop_frame", "strip_box"})


def _utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _load_root_yolo_classes(classes_yaml: Optional[Path]) -> List[str]:
    if classes_yaml is None or not classes_yaml.is_file():
        return []
    raw = yaml.safe_load(classes_yaml.read_text(encoding="utf-8")) or {}
    names = raw.get("names", {})
    if isinstance(names, list):
        return [str(x).strip() for x in names]
    if isinstance(names, dict):
        items = sorted((int(k), str(v).strip()) for k, v in names.items())
        return [v for _, v in items]
    return []


def _load_schaledb_canonicalizer(battle_root: Optional[Path]) -> Optional[Callable[[str], Optional[str]]]:
    try:
        from baas_annotator.assist.schaledb import SchaleDbCatalog

        cat = SchaleDbCatalog(battle_root=battle_root)
        if cat.is_loaded:
            return cat.canonicalize_name
    except Exception:
        pass
    return None


def _validate_local_vocab(
    sample_id: str,
    raw_names: Sequence[str],
    canonicalize_fn: Optional[Callable[[str], Optional[str]]] = None,
) -> List[str]:
    out: List[str] = []
    seen: set[str] = set()
    for idx, raw in enumerate(raw_names):
        clean = str(raw).strip()
        if not clean:
            raise ValueError(f"[{sample_id}] blank class name at index {idx} in labels.yolo_class_names")
        if canonicalize_fn is not None:
            resolved = canonicalize_fn(clean)
            if resolved:
                clean = resolved
        if clean in seen:
            raise ValueError(f"[{sample_id}] duplicate class name {clean!r} in labels.yolo_class_names")
        seen.add(clean)
        out.append(clean)
    return out


def _format_yaml_class_scalar(cname: str) -> str:
    yaml_indicator_starts = ("*", "&", "!", "%", "@", "`", "'", '"', "?", "-")
    yaml_special_chars = (":", "#", "{", "}", "[", "]", ",")
    if not cname or cname.startswith(yaml_indicator_starts) or any(ch in cname for ch in yaml_special_chars):
        escaped = cname.replace("\\", "\\\\").replace('"', '\\"')
        return f'"{escaped}"'
    return cname


def _frame_has_yolo_label(
    labels: Any,
    tick: int,
    has_csr: bool,
    offsets: Sequence[int],
    only_verified: bool,
) -> bool:
    """Check whether frame `tick` has an exportable YOLO annotation (including verified empty negatives)."""
    if labels is None:
        return False
    sources = labels.label_source
    masks = labels.valid_mask
    has_src = len(sources) > tick
    has_mask = len(masks) > tick

    if has_src and int(sources[tick]) == LABEL_SOURCE_HUMAN_SKIP:
        return False

    if only_verified:
        if not (has_src and int(sources[tick]) == LABEL_SOURCE_HUMAN_VERIFIED):
            return False
        return has_csr and has_mask and (int(masks[tick]) & VALID_MASK_YOLO_BOXES) != 0

    if has_src and has_mask:
        src = int(sources[tick])
        if src in (LABEL_SOURCE_AUTO_PRELABEL, LABEL_SOURCE_HUMAN_VERIFIED):
            return (int(masks[tick]) & VALID_MASK_YOLO_BOXES) != 0
        return False

    return has_csr and offsets[tick] < offsets[tick + 1]


def _clean_split_dirs(output_dir: Path) -> None:
    for split in ("train", "val"):
        img_dir = output_dir / "images" / split
        lbl_dir = output_dir / "labels" / split
        img_dir.mkdir(parents=True, exist_ok=True)
        lbl_dir.mkdir(parents=True, exist_ok=True)
        for stale in img_dir.glob("*.png"):
            stale.unlink(missing_ok=True)
        for stale in lbl_dir.glob("*.txt"):
            stale.unlink(missing_ok=True)


def export_samples_to_yolo(
    sample_dirs: Sequence[Path],
    output_dir: Path,
    val_ratio: float = 0.15,
    stride: int = 1,
    only_labeled: bool = True,
    only_verified: bool = True,
    *,
    battle_root: Optional[Path] = None,
    global_classes: Optional[Sequence[str]] = None,
    min_boxes: int = 1,
    min_frames: int = 0,
    keep_empty_classes: bool = False,
    excluded_box_policy: str = "drop_frame",
) -> Dict[str, Any]:
    """Stream unique entity frames + compact `0..K-1` CSR YOLO boxes into Ultralytics layout."""
    policy = str(excluded_box_policy or "drop_frame").strip().lower()
    if policy not in VALID_EXCLUDED_BOX_POLICIES:
        raise ValueError(
            f"Unsupported excluded_box_policy={excluded_box_policy!r}; expected one of {sorted(VALID_EXCLUDED_BOX_POLICIES)}"
        )
    if int(min_boxes) <= 0 and not keep_empty_classes:
        raise ValueError(
            "min_boxes <= 0 requires keep_empty_classes=True (--keep-empty-classes); "
            "exporting 0-box empty classes is prohibited by BAAS YOLO Dataset Rules."
        )
    effective_min_boxes = 0 if (keep_empty_classes and int(min_boxes) <= 0) else max(0, int(min_boxes))
    effective_min_frames = max(0, int(min_frames))
    val_ratio_f = max(0.0, min(0.95, float(val_ratio)))
    step = max(1, int(stride))

    inferred_root = battle_root
    if inferred_root is None and sample_dirs:
        cand_root = Path(sample_dirs[0]).resolve().parent.parent
        if (cand_root / "yolo_classes.yaml").is_file():
            inferred_root = cand_root

    canonicalize_fn = _load_schaledb_canonicalizer(inferred_root)
    if global_classes is not None:
        all_known_classes = _validate_local_vocab("global_classes", list(global_classes), canonicalize_fn=canonicalize_fn)
    else:
        all_known_classes = _load_root_yolo_classes(
            (inferred_root / "yolo_classes.yaml") if inferred_root is not None else None
        )
    known_set = set(all_known_classes)

    # ------------------------------------------------------------------
    # Pass 1: Plan deduplicated exportable entity frames & count frequencies by canonical class name
    # ------------------------------------------------------------------
    class_box_counts: Dict[str, int] = collections.defaultdict(int)
    class_frame_counts: Dict[str, int] = collections.defaultdict(int)
    # (sample_dir, sample_id, [(tick, entity_id, [(class_name, cx, cy, w, h), ...]), ...])
    planned_samples: List[Tuple[Path, str, List[Tuple[int, int, List[Tuple[str, float, float, float, float]]]]]] = []

    for raw_sdir in sample_dirs:
        sample_dir = Path(raw_sdir)
        with McapBattleSample(sample_dir) as sample:
            sid = sample.meta.sample_id or sample_dir.name
            labels = sample.load_labels()
            if labels is None:
                if only_labeled or only_verified:
                    continue
                local_vocab: List[str] = list(all_known_classes)
            else:
                raw_local = list(labels.yolo_class_names)
                if raw_local:
                    local_vocab = _validate_local_vocab(sid, raw_local, canonicalize_fn=canonicalize_fn)
                    for cname in local_vocab:
                        if cname not in known_set:
                            known_set.add(cname)
                            all_known_classes.append(cname)
                else:
                    local_vocab = list(all_known_classes)

            seen_entities: set[int] = set()
            offsets = labels.yolo_box_offset if labels is not None else []
            has_csr = labels is not None and len(offsets) == sample.frame_count + 1
            planned_frames: List[Tuple[int, int, List[Tuple[str, float, float, float, float]]]] = []

            for t in range(0, sample.frame_count, step):
                eid = int(sample.ref_frame[t])
                if eid < 0 or eid in seen_entities:
                    continue
                if labels is not None and len(labels.label_source) > t:
                    if int(labels.label_source[t]) == LABEL_SOURCE_HUMAN_SKIP:
                        continue
                if only_labeled or only_verified:
                    if not _frame_has_yolo_label(labels, t, has_csr, offsets, only_verified):
                        continue
                seen_entities.add(eid)

                frame_boxes: List[Tuple[str, float, float, float, float]] = []
                if has_csr and labels is not None:
                    b0 = int(offsets[t])
                    b1 = int(offsets[t + 1])
                    seen_cls_in_frame: set[str] = set()
                    for bi in range(b0, b1):
                        cid = int(labels.yolo_cls[bi])
                        if cid < 0 or cid >= len(local_vocab):
                            raise ValueError(
                                f"[{sid}] frame {t} box {bi} has out-of-range class id {cid} (vocab_len={len(local_vocab)})"
                            )
                        cname = local_vocab[cid]
                        cx = float(labels.yolo_cx[bi])
                        cy = float(labels.yolo_cy[bi])
                        bw = float(labels.yolo_w[bi])
                        bh = float(labels.yolo_h[bi])
                        frame_boxes.append((cname, cx, cy, bw, bh))
                        class_box_counts[cname] += 1
                        seen_cls_in_frame.add(cname)
                    for cname in seen_cls_in_frame:
                        class_frame_counts[cname] += 1

                planned_frames.append((t, eid, frame_boxes))

            if planned_frames:
                planned_samples.append((sample_dir, sid, planned_frames))

    # ------------------------------------------------------------------
    # Build Compact 0 .. K-1 Training Vocabulary & Audit Ledger
    # ------------------------------------------------------------------
    included_classes: List[Dict[str, Any]] = []
    excluded_classes: List[Dict[str, Any]] = []
    train_id_by_name: Dict[str, int] = {}

    for global_id, cname in enumerate(all_known_classes):
        b_cnt = int(class_box_counts.get(cname, 0))
        f_cnt = int(class_frame_counts.get(cname, 0))
        meets_boxes = (b_cnt >= effective_min_boxes) and (b_cnt > 0 or keep_empty_classes)
        meets_frames = f_cnt >= effective_min_frames
        if meets_boxes and meets_frames:
            train_id = len(included_classes)
            train_id_by_name[cname] = train_id
            included_classes.append(
                {
                    "train_id": train_id,
                    "global_id": global_id,
                    "name": cname,
                    "boxes": b_cnt,
                    "frames": f_cnt,
                }
            )
        else:
            excluded_classes.append(
                {
                    "global_id": global_id,
                    "name": cname,
                    "boxes": b_cnt,
                    "frames": f_cnt,
                }
            )

    compact_class_names = [c["name"] for c in included_classes]

    # ------------------------------------------------------------------
    # Pass 2: Apply False-Negative Contamination Guard & Stream PNG/TXT
    # ------------------------------------------------------------------
    output_dir = Path(output_dir)
    _clean_split_dirs(output_dir)

    exported_train = 0
    exported_val = 0
    exported_boxes = 0
    exported_negatives = 0
    dropped_contaminated_frames = 0
    stripped_excluded_boxes = 0

    for sample_dir, sid, planned_frames in planned_samples:
        surviving_frames: List[Tuple[int, int, List[Tuple[int, float, float, float, float]]]] = []
        for t, eid, frame_boxes in planned_frames:
            orig_n = len(frame_boxes)
            if orig_n == 0:
                # True 0-box verified/prelabeled negative (e.g. EX skill cut-in) -> always keep!
                surviving_frames.append((t, eid, []))
                continue

            kept: List[Tuple[int, float, float, float, float]] = []
            excluded_on_frame = 0
            for cname, cx, cy, bw, bh in frame_boxes:
                tid = train_id_by_name.get(cname)
                if tid is None:
                    excluded_on_frame += 1
                else:
                    kept.append((tid, cx, cy, bw, bh))

            if excluded_on_frame > 0:
                if policy == "drop_frame":
                    dropped_contaminated_frames += 1
                    continue
                # policy == "strip_box": never turn a non-empty frame into a fake 0-box negative!
                if not kept:
                    dropped_contaminated_frames += 1
                    continue
                stripped_excluded_boxes += excluded_on_frame

            surviving_frames.append((t, eid, kept))

        if not surviving_frames:
            continue

        n_val = int(round(len(surviving_frames) * val_ratio_f)) if (val_ratio_f > 0.0 and len(surviving_frames) > 1) else 0
        split_cut = max(1, len(surviving_frames) - n_val) if len(surviving_frames) > 1 else 1

        with McapBattleSample(sample_dir) as sample:
            for idx, (t, eid, kept_boxes) in enumerate(surviving_frames):
                split = "val" if idx >= split_cut else "train"
                stem = f"{sid}_f{t:06d}_e{eid:06d}"

                png_bytes = sample.get_entity_png_bytes(eid)
                (output_dir / "images" / split / f"{stem}.png").write_bytes(png_bytes)

                lines = [
                    f"{tid} {cx:.6f} {cy:.6f} {bw:.6f} {bh:.6f}"
                    for tid, cx, cy, bw, bh in kept_boxes
                ]
                if lines:
                    exported_boxes += len(lines)
                else:
                    exported_negatives += 1

                (output_dir / "labels" / split / f"{stem}.txt").write_text(
                    "\n".join(lines) + ("\n" if lines else ""),
                    encoding="utf-8",
                )
                if split == "val":
                    exported_val += 1
                else:
                    exported_train += 1

    # Write compact 0..K-1 data.yaml
    data_yaml_path = output_dir / "data.yaml"
    yaml_lines = [
        f"path: {output_dir.resolve().as_posix()}",
        "train: images/train",
        "val: images/val",
        f"nc: {len(compact_class_names)}",
        "names:" if compact_class_names else "names: {}",
    ]
    for tid, cname in enumerate(compact_class_names):
        yaml_lines.append(f"  {tid}: {_format_yaml_class_scalar(cname)}")
    data_yaml_tmp = data_yaml_path.with_suffix(f".yaml.{os.getpid()}.tmp")
    data_yaml_tmp.write_text("\n".join(yaml_lines) + "\n", encoding="utf-8")
    os.replace(data_yaml_tmp, data_yaml_path)

    # Write export_manifest.json audit artifact
    manifest_path = output_dir / "export_manifest.json"
    manifest_doc: Dict[str, Any] = {
        "schema": "baas.yolo_export_manifest.v1",
        "exported_at": _utc_now_iso(),
        "battle_root": str(inferred_root.resolve()) if inferred_root is not None else "",
        "output_dir": str(output_dir.resolve()),
        "data_yaml": str(data_yaml_path.resolve()),
        "export_manifest_path": str(manifest_path.resolve()),
        "min_boxes": effective_min_boxes,
        "min_frames": effective_min_frames,
        "keep_empty_classes": bool(keep_empty_classes),
        "val_ratio": val_ratio_f,
        "stride": step,
        "only_verified": bool(only_verified),
        "excluded_box_policy": policy,
        "nc": len(included_classes),
        "included_classes": included_classes,
        "excluded_classes": excluded_classes,
        "exported_train_frames": exported_train,
        "exported_val_frames": exported_val,
        "exported_boxes": exported_boxes,
        "exported_negative_frames": exported_negatives,
        "dropped_contaminated_frames": dropped_contaminated_frames,
        "stripped_excluded_boxes": stripped_excluded_boxes,
    }
    manifest_tmp = manifest_path.with_suffix(f".json.{os.getpid()}.tmp")
    manifest_tmp.write_text(json.dumps(manifest_doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(manifest_tmp, manifest_path)

    return {
        **manifest_doc,
        "manifest_path": str(manifest_path.resolve()),
        # Backward-compatible summary keys:
        "train": exported_train,
        "val": exported_val,
        "boxes": exported_boxes,
        "negatives": exported_negatives,
        "classes": compact_class_names,
    }


def export_yolo_dataset(
    battle_root: Path,
    output_dir: Path,
    *,
    min_boxes: int = 50,
    min_frames: int = 0,
    val_ratio: float = 0.15,
    stride: int = 1,
    only_verified: bool = True,
    keep_empty_classes: bool = False,
    excluded_box_policy: str = "drop_frame",
    sample_ids: Optional[Sequence[str]] = None,
) -> Dict[str, Any]:
    """Export YOLO training dataset from `<battle_root>/samples` with production defaults (`min_boxes=50`)."""
    if only_verified is not True:
        raise ValueError("Training export requires only_verified=true.")
    if sample_ids is not None and not any(str(s).strip() for s in sample_ids):
        raise ValueError("An explicit training sample list must not be empty.")
    battle_root = Path(battle_root).expanduser().resolve()
    samples_root = battle_root / "samples"
    if not samples_root.is_dir():
        sample_dirs: List[Path] = []
    elif sample_ids:
        wanted = {str(s).strip() for s in sample_ids if str(s).strip()}
        sample_dirs = sorted(
            p for p in samples_root.iterdir() if p.is_dir() and p.name in wanted and bool(list(p.glob("*.mcap")))
        )
    else:
        sample_dirs = sorted(p for p in samples_root.iterdir() if p.is_dir() and bool(list(p.glob("*.mcap"))))

    return export_samples_to_yolo(
        sample_dirs=sample_dirs,
        output_dir=Path(output_dir).expanduser().resolve(),
        val_ratio=val_ratio,
        stride=stride,
        only_labeled=True,
        only_verified=only_verified,
        battle_root=battle_root,
        min_boxes=min_boxes,
        min_frames=min_frames,
        keep_empty_classes=keep_empty_classes,
        excluded_box_policy=excluded_box_policy,
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    root_grp = parser.add_mutually_exclusive_group(required=True)
    root_grp.add_argument("--samples-root", type=Path, help="Directory containing <sample_id> folders.")
    root_grp.add_argument("--battle-root", type=Path, help="Battle dataset root containing samples/ & yolo_classes.yaml.")
    parser.add_argument("--output-dir", type=Path, required=True, help="Target YOLO export directory.")
    parser.add_argument("--val-ratio", type=float, default=0.15)
    parser.add_argument("--stride", type=int, default=1)
    parser.add_argument(
        "--min-boxes",
        type=int,
        default=1,
        help="Minimum deduplicated box count required to include a class (default 1; use 50 for production training).",
    )
    parser.add_argument(
        "--min-frames",
        type=int,
        default=0,
        help="Minimum deduplicated frame count required to include a class (default 0).",
    )
    parser.add_argument(
        "--keep-empty-classes",
        action="store_true",
        help="Explicitly permit 0-box classes when --min-boxes 0 is passed.",
    )
    parser.add_argument(
        "--excluded-box-policy",
        choices=["drop_frame", "strip_box"],
        default="drop_frame",
        help="How to handle frames containing boxes of filtered-out rare classes (default: drop_frame).",
    )
    parser.add_argument(
        "--only-verified",
        action="store_true",
        default=True,
        help="Always export only HUMAN_VERIFIED frames with valid YOLO annotations, including verified negatives.",
    )
    args = parser.parse_args()

    if args.battle_root is not None:
        battle_root = args.battle_root.expanduser().resolve()
        samples_root = battle_root / "samples"
    else:
        samples_root = args.samples_root.expanduser().resolve()
        battle_root = samples_root.parent if (samples_root.parent / "yolo_classes.yaml").is_file() else None

    sample_dirs = (
        sorted(p for p in samples_root.iterdir() if p.is_dir() and bool(list(p.glob("*.mcap"))))
        if samples_root.is_dir()
        else []
    )
    stats = export_samples_to_yolo(
        sample_dirs=sample_dirs,
        output_dir=args.output_dir,
        val_ratio=args.val_ratio,
        stride=args.stride,
        only_labeled=True,
        only_verified=args.only_verified,
        battle_root=battle_root,
        min_boxes=args.min_boxes,
        min_frames=args.min_frames,
        keep_empty_classes=args.keep_empty_classes,
        excluded_box_policy=args.excluded_box_policy,
    )
    print(
        f"[yolo-export] nc={stats['nc']} (excluded={len(stats['excluded_classes'])}) "
        f"train={stats['train']} val={stats['val']} boxes={stats['boxes']} "
        f"negatives={stats['negatives']} dropped_contaminated={stats['dropped_contaminated_frames']} "
        f"yaml={stats['data_yaml']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
