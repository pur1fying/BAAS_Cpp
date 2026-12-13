#!/usr/bin/env python3
"""Sanitize, verify, and manifest single-binary BAAS_APP desktop packages for CI publishing."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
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

CPU_ONLY_FORBIDDEN_FILES = {
    "libonnxruntime_providers_shared.dylib",
    "libonnxruntime_providers_shared.so",
    "onnxruntime_providers_shared.dll",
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

# Libraries statically linked (or header-only) into BAAS_APP must never ship as stray shared libs.
FORBIDDEN_SHARED_LIB_PREFIXES = (
    "avcodec",
    "avutil",
    "libavcodec",
    "libavutil",
    "libopencv",
    "libsimdutf",
    "libspdlog",
    "libswscale",
    "opencv_",
    "simdutf",
    "spdlog",
    "swscale",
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
    parser.add_argument(
        "--static-json",
        type=Path,
        default=None,
        help="Path to static.json defining active OCR models; defaults to <baas-bin>/resource/static.json.",
    )
    return parser.parse_args()


def _resolve_static_json(baas_bin: Path, explicit_path: Path | None) -> Path:
    if explicit_path is not None:
        resolved = explicit_path.resolve()
        if not resolved.is_file():
            raise FileNotFoundError(f"explicit static.json does not exist: {explicit_path}")
        return resolved

    candidates = [
        baas_bin.resolve() / "resource" / "static.json",
        Path(__file__).resolve().parents[3] / "resource" / "static.json",
    ]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(
        "could not locate resource/static.json (checked "
        + ", ".join(str(p) for p in candidates)
        + ")"
    )


def _load_active_ocr_allowlist(static_json: Path) -> tuple[list[str], set[str]]:
    data = json.loads(static_json.read_text(encoding="utf-8"))
    ocr_models = data.get("ocr_model_name", {})
    if not isinstance(ocr_models, dict) or not ocr_models:
        raise RuntimeError(f"no active ocr_model_name entries found in {static_json}")

    active_languages: list[str] = []
    allowed_files: set[str] = set()
    for lang in sorted(ocr_models.keys()):
        entry = ocr_models[lang]
        if not isinstance(entry, dict):
            continue
        active_languages.append(str(lang))
        det_filename = str(entry.get("det") or "").strip()
        if det_filename:
            allowed_files.add(det_filename)
        for field in ("rec", "dict"):
            filename = str(entry.get(field) or "").strip()
            if not filename:
                raise RuntimeError(f"missing OCR '{field}' filename for language '{lang}' in {static_json}")
            allowed_files.add(filename)

    if not active_languages or not allowed_files:
        raise RuntimeError(f"empty OCR allowlist derived from {static_json}")
    return active_languages, allowed_files


def _is_shared_library(path: Path) -> bool:
    lower_name = path.name.lower()
    return (
        lower_name.endswith(".dll")
        or lower_name.endswith(".dylib")
        or lower_name.endswith(".so")
        or ".so." in lower_name
    )


def _is_unversioned_unix_shared_lib(name: str) -> bool:
    lower = name.lower()
    if lower.endswith(".so"):
        return True
    if lower.endswith(".dylib") and not re.search(r"\.[0-9]+.*\.dylib$", lower):
        return True
    return False


def _should_skip_file(path: Path, platform: str) -> bool:
    lower_name = path.name.lower()
    if lower_name in FORBIDDEN_FILE_NAMES:
        return True
    if platform != "windows-x64-cuda" and lower_name in CPU_ONLY_FORBIDDEN_FILES:
        return True
    if any(lower_name.startswith(prefix) for prefix in FORBIDDEN_FILE_PREFIXES):
        return True
    if _is_shared_library(path) and any(
        lower_name.startswith(prefix) for prefix in FORBIDDEN_SHARED_LIB_PREFIXES
    ):
        return True
    if path.suffix.lower() in FORBIDDEN_SUFFIXES:
        return True
    return False


def _has_identical_versioned_sibling(src_file: Path, sibling_names: list[str]) -> bool:
    name = src_file.name
    lower = name.lower()
    if lower.endswith(".so"):
        prefix = lower + "."
        candidates = [
            src_file.parent / sib
            for sib in sibling_names
            if sib != name and sib.lower().startswith(prefix)
        ]
    elif lower.endswith(".dylib"):
        stem = lower[: -len(".dylib")]
        pattern = re.compile(rf"^{re.escape(stem)}\.[0-9]+.*\.dylib$")
        candidates = [
            src_file.parent / sib
            for sib in sibling_names
            if sib != name and pattern.match(sib.lower())
        ]
    else:
        return False

    if not candidates:
        return False
    src_size = src_file.stat().st_size
    src_hash: str | None = None
    for cand in candidates:
        if not cand.is_file() or cand.stat().st_size != src_size:
            continue
        if src_hash is None:
            src_hash = _sha256_file(src_file)
        if _sha256_file(cand) == src_hash:
            return True
    return False


def _clear_destination_preserving_git(dest: Path) -> None:
    dest.mkdir(parents=True, exist_ok=True)
    for child in list(dest.iterdir()):
        if child.name == ".git":
            continue
        if child.is_symlink() or child.is_file():
            child.unlink()
        elif child.is_dir():
            shutil.rmtree(child)


def _copy_tree_sanitized(
    src_root: Path,
    dst_root: Path,
    platform: str,
    allowed_ocr_files: set[str],
) -> None:
    resolved_src_root = src_root.resolve()
    if not resolved_src_root.is_dir():
        raise FileNotFoundError(f"source bin directory does not exist: {src_root}")

    for current_dir, dirnames, filenames in os.walk(resolved_src_root, followlinks=False):
        current_path = Path(current_dir)
        rel_dir = current_path.relative_to(resolved_src_root)
        in_ocr_models = len(rel_dir.parts) >= 2 and rel_dir.parts[:2] == ("resource", "ocr_models")

        # Prune forbidden directories and reject directory symlinks in-place.
        kept_dirs: list[str] = []
        for dname in dirnames:
            candidate = current_path / dname
            if dname.lower() in FORBIDDEN_DIR_NAMES or dname == ".git":
                continue
            if in_ocr_models:
                # Only allow flat allowlisted OCR model/dictionary files under resource/ocr_models/.
                continue
            if candidate.is_symlink():
                raise ValueError(f"refusing directory symbolic link in build output: {candidate}")
            kept_dirs.append(dname)
        dirnames[:] = kept_dirs

        target_dir = dst_root / rel_dir
        target_dir.mkdir(parents=True, exist_ok=True)

        for fname in filenames:
            src_file = current_path / fname
            if _should_skip_file(src_file, platform):
                continue
            if in_ocr_models:
                if len(rel_dir.parts) != 2 or fname not in allowed_ocr_files:
                    continue
            if src_file.is_symlink():
                resolved_target = src_file.resolve()
                if not resolved_target.is_file():
                    raise ValueError(f"broken symbolic link in build output: {src_file}")
                # Skip unversioned compile-time linker symlinks when their versioned target sits beside them.
                if (
                    _is_unversioned_unix_shared_lib(fname)
                    and resolved_target != src_file
                    and resolved_target.parent == src_file.parent
                ):
                    continue
                src_to_copy = resolved_target
            else:
                if _is_unversioned_unix_shared_lib(fname) and _has_identical_versioned_sibling(
                    src_file, filenames
                ):
                    continue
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


def _dir_size_bytes(path: Path) -> int:
    total = 0
    for root_dir, _, filenames in os.walk(path, followlinks=False):
        root_path = Path(root_dir)
        for fname in filenames:
            total += (root_path / fname).stat().st_size
    return total


def _verify_and_write_metadata(
    dest: Path,
    platform: str,
    commit_sha: str,
    active_ocr_languages: list[str],
    allowed_ocr_files: set[str],
) -> tuple[int, int, dict]:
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
            if _should_skip_file(fpath, platform):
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

    ocr_dir = dest / "resource" / "ocr_models"
    staged_ocr_files = {
        p.relative_to(ocr_dir).as_posix()
        for p in ocr_dir.rglob("*")
        if p.is_file()
    }
    missing_ocr = sorted(allowed_ocr_files - staged_ocr_files)
    if missing_ocr:
        raise RuntimeError(
            "Desktop package missing active OCR files declared in static.json: "
            + ", ".join(missing_ocr)
        )
    extra_ocr = sorted(staged_ocr_files - allowed_ocr_files)
    if extra_ocr:
        raise RuntimeError(
            "Desktop package contains unreferenced OCR files not declared in static.json: "
            + ", ".join(extra_ocr)
        )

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
        "ocr_languages": active_ocr_languages,
        "ocr_model_files": sorted(allowed_ocr_files),
    }
    (dest / "baas-prebuild-manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    return file_count, total_size_bytes, manifest


def main() -> int:
    args = parse_args()
    dest = args.dest.resolve()
    static_json = _resolve_static_json(args.baas_bin, args.static_json)
    active_ocr_languages, allowed_ocr_files = _load_active_ocr_allowlist(static_json)
    _clear_destination_preserving_git(dest)
    _copy_tree_sanitized(args.baas_bin, dest, args.platform, allowed_ocr_files)
    _prune_empty_dirs(dest)
    file_count, total_size_bytes, manifest = _verify_and_write_metadata(
        dest,
        args.platform,
        args.commit,
        active_ocr_languages,
        allowed_ocr_files,
    )
    total_mib = total_size_bytes / (1024 * 1024)
    print(
        f"Staged verified single-binary package for {args.platform} at {dest} "
        f"({file_count} files, {total_mib:.2f} MiB)"
    )
    print(f"  ocr_lang {', '.join(active_ocr_languages)} ({len(allowed_ocr_files)} files)")
    for name, info in manifest["binaries"].items():
        print(f"  binary   {name}: {info['size_bytes'] / (1024 * 1024):.2f} MiB ({info['size_bytes']} B)")
    for name, info in manifest["shared_libraries"].items():
        print(f"  shlib    {name}: {info['size_bytes'] / (1024 * 1024):.2f} MiB ({info['size_bytes']} B)")
    resource_root = dest / "resource"
    if resource_root.is_dir():
        for child in sorted(resource_root.iterdir(), key=lambda p: p.name.lower()):
            if child.is_dir():
                size_b = _dir_size_bytes(child)
                print(f"  resource {child.name}/: {size_b / (1024 * 1024):.2f} MiB ({size_b} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
