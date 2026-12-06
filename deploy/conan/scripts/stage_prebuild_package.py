#!/usr/bin/env python3
"""Sanitize, verify, and manifest single-binary BAAS_APP desktop packages for CI publishing."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import sys


DESKTOP_PLATFORMS = (
    "windows-x64",
    "windows-x64-cuda",
    "linux-x64",
    "macos-arm64",
)

FORBIDDEN_DIR_NAMES = {
    "config",
    "configs",
    "log",
    "logs",
    "output",
    "platform-tools",
    "test_images",
    "tmp",
}

FORBIDDEN_FILE_NAMES = {
    "adb",
    "adb.exe",
    "adbwinapi.dll",
    "adbwinusbapi.dll",
    "fastboot",
    "fastboot.exe",
}

FORBIDDEN_FILE_PREFIXES = (
    "avdevice",
    "avfilter",
    "avformat",
    "baas_ipc",
    "baas_ocr_server",
    "baas_workflow_check",
    "benchmark",
    "libavdevice",
    "libavfilter",
    "libavformat",
    "libbaas_ipc",
    "libbenchmark",
    "liblz4",
    "libswresample",
    "lz4",
    "swresample",
)

FORBIDDEN_SUFFIXES = {
    ".exp",
    ".ilk",
    ".lib",
    ".obj",
    ".pdb",
}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--platform",
        required=True,
        choices=DESKTOP_PLATFORMS,
    )
    parser.add_argument(
        "--baas-bin",
        type=Path,
        required=True,
        help="Built BAAS_APP bin/ directory.",
    )
    parser.add_argument(
        "--dest",
        type=Path,
        required=True,
        help="Target staging or prebuild git directory.",
    )
    parser.add_argument("--commit", default="", help="Source BAAS_Cpp git commit SHA.")
    return parser.parse_args()


def _should_skip_file(path: Path) -> bool:
    lower_name = path.name.lower()
    if lower_name in FORBIDDEN_FILE_NAMES:
        return True
    if any(lower_name.startswith(prefix) for prefix in FORBIDDEN_FILE_PREFIXES):
        return True
    if path.suffix.lower() in FORBIDDEN_SUFFIXES:
        return True
    return False


def _is_shared_library(path: Path) -> bool:
    lower_name = path.name.lower()
    return (
        lower_name.endswith(".dll")
        or lower_name.endswith(".dylib")
        or lower_name.endswith(".so")
        or ".so." in lower_name
    )


def _clear_destination_preserving_git(dest: Path) -> None:
    dest.mkdir(parents=True, exist_ok=True)
    for child in list(dest.iterdir()):
        if child.name == ".git":
            continue
        if child.is_symlink() or child.is_file():
            child.unlink()
        elif child.is_dir():
            shutil.rmtree(child)


def _copy_tree_sanitized(src_root: Path, dst_root: Path) -> None:
    resolved_src_root = src_root.resolve()
    if not resolved_src_root.is_dir():
        raise FileNotFoundError(f"source bin directory does not exist: {src_root}")

    for current_dir, dirnames, filenames in os.walk(resolved_src_root, followlinks=False):
        current_path = Path(current_dir)
        rel_dir = current_path.relative_to(resolved_src_root)

        # Prune forbidden directories and reject directory symlinks in-place.
        kept_dirs: list[str] = []
        for dname in dirnames:
            candidate = current_path / dname
            if dname.lower() in FORBIDDEN_DIR_NAMES or dname == ".git":
                continue
            if candidate.is_symlink():
                raise ValueError(f"refusing directory symbolic link in build output: {candidate}")
            kept_dirs.append(dname)
        dirnames[:] = kept_dirs

        target_dir = dst_root / rel_dir
        target_dir.mkdir(parents=True, exist_ok=True)

        for fname in filenames:
            src_file = current_path / fname
            if _should_skip_file(src_file):
                continue
            if src_file.is_symlink():
                # Materialize intra-tree SONAME symlinks as regular files so updaters see zero symlinks.
                resolved_target = src_file.resolve()
                if not resolved_target.is_file():
                    raise ValueError(f"broken symbolic link in build output: {src_file}")
                src_to_copy = resolved_target
            else:
                src_to_copy = src_file

            dst_file = target_dir / fname
            if dst_file.is_symlink():
                dst_file.unlink()
            shutil.copy2(src_to_copy, dst_file, follow_symlinks=True)


def _prune_empty_dirs(dest: Path) -> None:
    for current_dir, _, _ in os.walk(dest, topdown=False, followlinks=False):
        current_path = Path(current_dir)
        if current_path == dest or ".git" in current_path.parts:
            continue
        if not any(current_path.iterdir()):
            current_path.rmdir()


def _ensure_executable_bit(path: Path) -> None:
    if os.name != "nt" and path.is_file():
        mode = path.stat().st_mode
        path.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _verify_and_write_metadata(dest: Path, platform: str, commit_sha: str) -> tuple[int, int]:
    file_count = 0
    total_size_bytes = 0

    # Verify zero symlinks and zero forbidden artifacts anywhere in dest (excluding .git).
    for root_dir, dirnames, filenames in os.walk(dest, followlinks=False):
        if ".git" in dirnames:
            dirnames.remove(".git")
        root_path = Path(root_dir)
        for dname in dirnames:
            dpath = root_path / dname
            if dpath.is_symlink():
                raise RuntimeError(f"staged package contains directory symlink: {dpath}")
            if dname.lower() in FORBIDDEN_DIR_NAMES:
                raise RuntimeError(f"staged package contains forbidden directory: {dpath}")
        for fname in filenames:
            fpath = root_path / fname
            if fpath.is_symlink():
                raise RuntimeError(f"staged package contains file symlink: {fpath}")
            if _should_skip_file(fpath):
                raise RuntimeError(f"staged package contains forbidden file: {fpath}")
            file_count += 1
            total_size_bytes += fpath.stat().st_size

    is_win = platform.startswith("windows-")
    exe_suffix = ".exe" if is_win else ""
    required_binaries = [
        dest / f"BAAS_APP{exe_suffix}",
    ]
    for binary in required_binaries:
        if not binary.is_file():
            raise RuntimeError(f"Desktop package missing required executable: {binary}")
        _ensure_executable_bit(binary)

    required_dirs = [
        dest / "resource" / "ocr_models",
        dest / "resource" / "yolo_models",
        dest / "resource" / "image",
        dest / "resource" / "feature",
        dest / "resource" / "procedure",
    ]
    for rdir in required_dirs:
        if not rdir.is_dir():
            raise RuntimeError(f"Desktop package missing required resource directory: {rdir}")

    shared_libraries = {
        child.name: {
            "size_bytes": child.stat().st_size,
            "sha256": _sha256_file(child),
        }
        for child in sorted(dest.iterdir(), key=lambda p: p.name.lower())
        if child.is_file() and _is_shared_library(child)
    }

    manifest = {
        "platform": platform,
        "baas_cpp_commit": commit_sha.strip() or "unknown",
        "file_count": file_count,
        "total_size_bytes": total_size_bytes,
        "binaries": {
            binary.name: {
                "size_bytes": binary.stat().st_size,
                "sha256": _sha256_file(binary),
            }
            for binary in required_binaries
        },
        "shared_libraries": shared_libraries,
    }
    (dest / "baas-prebuild-manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    return file_count, total_size_bytes


def main() -> int:
    args = parse_args()
    dest = args.dest.resolve()
    _clear_destination_preserving_git(dest)
    _copy_tree_sanitized(args.baas_bin, dest)
    _prune_empty_dirs(dest)
    file_count, total_size_bytes = _verify_and_write_metadata(dest, args.platform, args.commit)
    total_mib = total_size_bytes / (1024 * 1024)
    print(
        f"Staged verified single-binary package for {args.platform} at {dest} "
        f"({file_count} files, {total_mib:.2f} MiB)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
