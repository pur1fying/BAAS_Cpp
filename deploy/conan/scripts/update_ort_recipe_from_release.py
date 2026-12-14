#!/usr/bin/env python3
"""Sync `baas-onnxruntime` Conan recipe and default profile from a slim ORT release.

Consumes a `SHA256SUMS.txt` file (local path or GitHub Release URL) produced by
`.github/workflows/build_slim_onnxruntime.yaml` and atomically updates:
- `deploy/conan/recipes/baas-onnxruntime/versions/<package_version>.yml`
- `deploy/conan/recipes/baas-onnxruntime/conandata.yml`
- `deploy/conan/recipes/baas-onnxruntime/conanfile.py`
- `deploy/conan/profiles/dependency-versions-default`
- `deploy/conan/recipes/baas-onnxruntime/required_operators.config` (optional `--ops-config`)
"""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import sys
import urllib.request
import yaml


PLATFORM_ARCHIVE_SPEC: tuple[tuple[str, str, str], ...] = (
    ("windows-x86_64", "windows-x64.zip", "zip"),
    ("windows-x86_64-cuda", "windows-x64-cuda.zip", "zip"),
    ("linux-x86_64", "linux-x64.tar.gz", "tar.gz"),
    ("macos-armv8", "macos-arm64.tar.gz", "tar.gz"),
)

KNOWN_ANDROID_SOURCES: dict[str, dict[str, str]] = {
    "1.32.0": {
        "url": "https://repo1.maven.org/maven2/com/microsoft/onnxruntime/onnxruntime-android/1.32.0/onnxruntime-android-1.32.0.aar",
        "sha256": "8e8dbb412ed4939675a157702f0c1e3621b436a645af7f7244536ac20bfad628",
        "archive_type": "aar",
    },
    "1.22.1": {
        "url": "https://repo1.maven.org/maven2/com/microsoft/onnxruntime/onnxruntime-android/1.22.0/onnxruntime-android-1.22.0.aar",
        "sha256": "04a4617a9c797cf49225595e45b5546081cb34c86ac817581141577d3b7dbfe2",
        "archive_type": "aar",
    },
}

DEFAULT_ANDROID_SOURCE = KNOWN_ANDROID_SOURCES["1.32.0"]


def _read_text_source(source: str) -> str:
    if source.startswith(("http://", "https://")):
        with urllib.request.urlopen(source, timeout=60) as resp:
            return resp.read().decode("utf-8")
    return Path(source).read_text(encoding="utf-8")


def _parse_sha256sums(text: str) -> dict[str, str]:
    result: dict[str, str] = {}
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) < 2:
            continue
        digest = parts[0].strip().lower()
        filename = parts[-1].lstrip("*").strip()
        if not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise ValueError(f"Invalid SHA-256 digest in SHA256SUMS.txt: {line}")
        result[filename] = digest
    return result


def _load_existing_android_source(recipe_dir: Path, package_version: str) -> dict[str, str]:
    base_ver = package_version.split("-", 1)[0].strip()
    if base_ver in KNOWN_ANDROID_SOURCES:
        return dict(KNOWN_ANDROID_SOURCES[base_ver])
    conandata_path = recipe_dir / "conandata.yml"
    if not conandata_path.is_file():
        return dict(DEFAULT_ANDROID_SOURCE)
    data = yaml.safe_load(conandata_path.read_text(encoding="utf-8")) or {}
    sources = data.get("sources", {})
    for ver_map in sources.values():
        if isinstance(ver_map, dict) and isinstance(ver_map.get("android"), dict):
            return dict(ver_map["android"])
    return dict(DEFAULT_ANDROID_SOURCE)


def _render_version_yaml(
    package_version: str,
    release_tag: str,
    repo: str,
    checksums: dict[str, str],
    android_source: dict[str, str],
) -> str:
    base_url = f"https://github.com/{repo}/releases/download/{release_tag}"
    lines: list[str] = [
        "sources:",
        f'  "{package_version}":',
    ]
    for platform_key, suffix, archive_type in PLATFORM_ARCHIVE_SPEC:
        filename = f"baas-onnxruntime-{package_version}-{suffix}"
        if filename not in checksums:
            raise KeyError(f"Missing expected archive {filename!r} in SHA256SUMS.txt")
        lines.extend(
            [
                f"    {platform_key}:",
                f'      url: "{base_url}/{filename}"',
                f'      sha256: "{checksums[filename]}"',
                f'      archive_type: "{archive_type}"',
                "      strip_root: true",
            ]
        )

    lines.extend(
        [
            "    android:",
            f'      url: "{android_source["url"]}"',
            f'      sha256: "{android_source["sha256"]}"',
            f'      archive_type: "{android_source.get("archive_type", "aar")}"',
            "staging:",
            "  copy:",
            '    - from: "include"',
            '      to: "include"',
            '    - from: "include"',
            '      to: "include/onnxruntime"',
            '    - from: "lib/*.lib"',
            '      to: "lib"',
            '    - from: "lib/*.dll"',
            '      to: "bin"',
        ]
    )
    return "\n".join(lines) + "\n"


def _write_crlf(path: Path, text: str) -> None:
    normalized = text.replace("\r\n", "\n")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(normalized.replace("\n", "\r\n").encode("utf-8"))


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package-version", required=True, help="e.g. 1.22.1-slim2")
    parser.add_argument("--release-tag", default="", help="Defaults to prebuilt-ort-<package-version>")
    parser.add_argument("--repo", default="pur1fying/BAAS_Cpp", help="GitHub owner/repo hosting the release")
    parser.add_argument(
        "--sha256sums",
        default="",
        help="Path or URL to SHA256SUMS.txt (defaults to GitHub Release download URL).",
    )
    parser.add_argument(
        "--ops-config",
        type=Path,
        default=None,
        help="Optional generated required_operators.config to sync into the recipe directory.",
    )
    parser.add_argument(
        "--only-version-file",
        type=Path,
        default=None,
        help="If set, only write the version YAML to this path without mutating repository files.",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    repo_root = Path(__file__).resolve().parents[3]
    recipe_dir = repo_root / "deploy" / "conan" / "recipes" / "baas-onnxruntime"
    profile_path = repo_root / "deploy" / "conan" / "profiles" / "dependency-versions-default"

    release_tag = args.release_tag.strip() or f"prebuilt-ort-{args.package_version}"
    sha_source = (
        args.sha256sums.strip()
        or f"https://github.com/{args.repo}/releases/download/{release_tag}/SHA256SUMS.txt"
    )
    checksums = _parse_sha256sums(_read_text_source(sha_source))
    android_source = _load_existing_android_source(recipe_dir, args.package_version)
    version_yaml = _render_version_yaml(
        args.package_version,
        release_tag,
        args.repo,
        checksums,
        android_source,
    )
    # Validate rendered YAML parses cleanly before writing.
    yaml.safe_load(version_yaml)

    if args.only_version_file is not None:
        args.only_version_file.parent.mkdir(parents=True, exist_ok=True)
        args.only_version_file.write_text(version_yaml, encoding="utf-8", newline="\n")
        print(f"Wrote standalone version metadata to {args.only_version_file}")
        return 0

    version_file = recipe_dir / "versions" / f"{args.package_version}.yml"
    conandata_file = recipe_dir / "conandata.yml"
    conanfile_path = recipe_dir / "conanfile.py"

    _write_crlf(version_file, version_yaml)
    _write_crlf(conandata_file, version_yaml)

    conanfile_text = conanfile_path.read_text(encoding="utf-8")
    updated_conanfile, count = re.subn(
        r'^(\s*version\s*=\s*)["\'][^"\']+["\']',
        lambda m: f'{m.group(1)}"{args.package_version}"',
        conanfile_text,
        count=1,
        flags=re.MULTILINE,
    )
    if count != 1:
        raise RuntimeError(f"Could not update version attribute in {conanfile_path}")
    _write_crlf(conanfile_path, updated_conanfile)

    profile_text = profile_path.read_text(encoding="utf-8")
    updated_profile, pcount = re.subn(
        r"^(user\.baas\.dependencies:onnxruntime_version=).*$",
        lambda m: f"{m.group(1)}{args.package_version}",
        profile_text,
        count=1,
        flags=re.MULTILINE,
    )
    if pcount != 1:
        raise RuntimeError(f"Could not update onnxruntime_version in {profile_path}")
    _write_crlf(profile_path, updated_profile)

    if args.ops_config is not None:
        ops_dst = recipe_dir / "required_operators.config"
        _write_crlf(ops_dst, args.ops_config.read_text(encoding="utf-8"))

    print(f"Synced baas-onnxruntime recipe and default profile to {args.package_version} ({release_tag})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
