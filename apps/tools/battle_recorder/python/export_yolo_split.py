"""Export deduplicated labeled keyframes from BAAS MCAP + labels.pb to Ultralytics YOLO format.

Keeps `<sample_id>_0.mcap + labels.pb` as the single source of truth while
streaming only deduplicated, labeled keyframes into an ephemeral YOLO directory
(`images/{train,val}`, `labels/{train,val}`, `data.yaml`) when training.
"""

from __future__ import annotations

import argparse
from pathlib import Path
from typing import List, Sequence

from mcap_dataset_reader import McapBattleSample


def export_samples_to_yolo(
    sample_dirs: Sequence[Path],
    output_dir: Path,
    val_ratio: float = 0.15,
    stride: int = 1,
    only_labeled: bool = True,
) -> dict:
    """Stream unique entity frames + CSR YOLO boxes into standard Ultralytics layout."""
    for split in ("train", "val"):
        (output_dir / "images" / split).mkdir(parents=True, exist_ok=True)
        (output_dir / "labels" / split).mkdir(parents=True, exist_ok=True)

    class_names: List[str] = []
    exported_train = 0
    exported_val = 0

    for sample_dir in sample_dirs:
        with McapBattleSample(sample_dir) as sample:
            labels = sample.load_labels()
            if labels is None:
                if only_labeled:
                    continue
                class_names_local: List[str] = []
            else:
                class_names_local = list(labels.yolo_class_names)
                if not class_names and class_names_local:
                    class_names = class_names_local

            # Deduplicate by entity_id so identical consecutive frames are never exported twice.
            seen_entities = set()
            selected_ticks: List[int] = []
            offsets = labels.yolo_box_offset if labels is not None else []
            has_csr = labels is not None and len(offsets) == sample.frame_count + 1

            for t in range(0, sample.frame_count, max(1, stride)):
                eid = int(sample.ref_frame[t])
                if eid < 0 or eid in seen_entities:
                    continue
                if only_labeled:
                    if not has_csr or offsets[t] == offsets[t + 1]:
                        continue
                seen_entities.add(eid)
                selected_ticks.append(t)

            if not selected_ticks:
                continue

            # Contiguous temporal tail split per sample avoids frame-leakage between train and val.
            n_val = int(round(len(selected_ticks) * val_ratio)) if val_ratio > 0.0 else 0
            split_cut = max(1, len(selected_ticks) - n_val) if len(selected_ticks) > 1 else 1

            for idx, t in enumerate(selected_ticks):
                split = "val" if idx >= split_cut else "train"
                eid = int(sample.ref_frame[t])
                stem = f"{sample.meta.sample_id}_f{t:06d}_e{eid:06d}"

                png_bytes = sample.get_entity_png_bytes(eid)
                (output_dir / "images" / split / f"{stem}.png").write_bytes(png_bytes)

                lines: List[str] = []
                if has_csr:
                    b0 = int(offsets[t])
                    b1 = int(offsets[t + 1])
                    for bi in range(b0, b1):
                        lines.append(
                            f"{int(labels.yolo_cls[bi])} "
                            f"{labels.yolo_cx[bi]:.6f} {labels.yolo_cy[bi]:.6f} "
                            f"{labels.yolo_w[bi]:.6f} {labels.yolo_h[bi]:.6f}"
                        )
                (output_dir / "labels" / split / f"{stem}.txt").write_text(
                    "\n".join(lines) + ("\n" if lines else ""),
                    encoding="utf-8",
                )
                if split == "val":
                    exported_val += 1
                else:
                    exported_train += 1

    yaml_lines = [
        f"path: {output_dir.resolve().as_posix()}",
        "train: images/train",
        "val: images/val",
        "names:",
    ]
    for cid, cname in enumerate(class_names):
        yaml_lines.append(f"  {cid}: {cname}")
    (output_dir / "data.yaml").write_text("\n".join(yaml_lines) + "\n", encoding="utf-8")

    return {
        "train": exported_train,
        "val": exported_val,
        "classes": class_names,
        "data_yaml": str(output_dir / "data.yaml"),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--samples-root", type=Path, required=True, help="Directory containing <sample_id> folders.")
    parser.add_argument("--output-dir", type=Path, required=True, help="Target YOLO export directory.")
    parser.add_argument("--val-ratio", type=float, default=0.15)
    parser.add_argument("--stride", type=int, default=1)
    parser.add_argument("--include-unlabeled", action="store_true")
    args = parser.parse_args()

    sample_dirs = sorted(p for p in args.samples_root.iterdir() if p.is_dir() and list(p.glob("*.mcap")))
    stats = export_samples_to_yolo(
        sample_dirs=sample_dirs,
        output_dir=args.output_dir,
        val_ratio=args.val_ratio,
        stride=args.stride,
        only_labeled=not args.include_unlabeled,
    )
    print(f"[yolo-export] train={stats['train']} val={stats['val']} yaml={stats['data_yaml']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
