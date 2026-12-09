#!/usr/bin/env python3
"""Assemble a minimal, checksum-verified Windows CUDA + cuDNN compile/link sysroot.

Downloads only the required packages from NVIDIA's official redistributable JSON
manifests and skips multi-hundred-MB runtime DLLs for link-only libraries (cuBLAS,
cuFFT, cuRAND, cuDNN) to keep GitHub Actions disk usage low.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import zipfile


CUDA_BASE_URL = "https://developer.download.nvidia.com/compute/cuda/redist"
CUDNN_BASE_URL = "https://developer.download.nvidia.com/compute/cudnn/redist"

# Packages that need their bin/nvvm tools + headers + libs (compiler & core runtime).
CUDA_FULL_PACKAGES = (
    "cuda_nvcc",
    "cuda_cudart",
    "cuda_cccl",
    "cuda_nvtx",
    "cuda_profiler_api",
    "cuda_cupti",
)

# Packages where only include/ and lib/ (.lib import libraries) are needed for linking.
CUDA_LINK_ONLY_PACKAGES = (
    "cuda_nvrtc",
    "libcublas",
    "libcufft",
    "libcurand",
    "libcusparse",
)


def _download_file(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        "curl.exe",
        "-fSL",
        "--retry",
        "5",
        "--retry-delay",
        "3",
        "--connect-timeout",
        "30",
        "-o",
        str(dest),
        url,
    ]
    subprocess.run(cmd, check=True)


def _verify_sha256(path: Path, expected: str) -> None:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    actual = digest.hexdigest().lower()
    if actual != expected.strip().lower():
        raise RuntimeError(f"SHA-256 mismatch for {path.name}: expected {expected}, got {actual}")


def _strip_first_component(member_name: str) -> str:
    parts = [p for p in member_name.replace("\\", "/").split("/") if p]
    if len(parts) <= 1:
        return ""
    return "/".join(parts[1:])


def _extract_archive(archive: Path, dest_root: Path, link_only: bool) -> None:
    with zipfile.ZipFile(archive) as zf:
        for member in zf.infolist():
            if member.is_dir():
                continue
            rel = _strip_first_component(member.filename)
            if not rel:
                continue
            low = rel.lower()
            if link_only:
                if not (low.startswith("include/") or low.startswith("lib/")):
                    continue
                if low.endswith(".dll") or low.endswith(".pdb"):
                    continue
            else:
                if low.startswith("doc/") or low.startswith("samples/"):
                    continue

            # Flatten nested CUDA version subfolders inside cuDNN (e.g. include/12.8/..., lib/12.8/x64/...).
            parts = rel.split("/")
            if len(parts) >= 3 and parts[0].lower() in {"include", "lib"} and parts[1][0].isdigit():
                rel = "/".join([parts[0], *parts[2:]])

            target = dest_root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            with zf.open(member, "r") as src, target.open("wb") as dst:
                shutil.copyfileobj(src, dst)


def _fetch_json(url: str) -> dict:
    raw = subprocess.check_output(
        ["curl.exe", "-fsSL", "--retry", "5", "--retry-delay", "3", url],
        text=True,
    )
    return json.loads(raw)


def _select_platform_entry(manifest: dict, pkg: str) -> dict:
    entry = manifest[pkg]["windows-x86_64"]
    if "cuda12" in entry:
        return entry["cuda12"]
    return entry


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cuda-version", default="12.8.1")
    parser.add_argument("--cudnn-version", default="9.8.0")
    parser.add_argument("--cuda-root", type=Path, required=True)
    parser.add_argument("--cudnn-root", type=Path, required=True)
    parser.add_argument("--tmp-dir", type=Path, required=True)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    cuda_root = args.cuda_root.resolve()
    cudnn_root = args.cudnn_root.resolve()
    tmp_dir = args.tmp_dir.resolve()
    cuda_root.mkdir(parents=True, exist_ok=True)
    cudnn_root.mkdir(parents=True, exist_ok=True)
    tmp_dir.mkdir(parents=True, exist_ok=True)

    cuda_manifest = _fetch_json(f"{CUDA_BASE_URL}/redistrib_{args.cuda_version}.json")
    for pkg in (*CUDA_FULL_PACKAGES, *CUDA_LINK_ONLY_PACKAGES):
        link_only = pkg in CUDA_LINK_ONLY_PACKAGES
        entry = _select_platform_entry(cuda_manifest, pkg)
        url = f"{CUDA_BASE_URL}/{entry['relative_path']}"
        zip_path = tmp_dir / f"{pkg}.zip"
        size_mib = int(entry["size"]) / (1024 * 1024)
        print(f"Downloading {pkg} ({size_mib:.1f} MiB, link_only={link_only})...")
        _download_file(url, zip_path)
        _verify_sha256(zip_path, entry["sha256"])
        _extract_archive(zip_path, cuda_root, link_only=link_only)
        zip_path.unlink(missing_ok=True)

    cudnn_manifest = _fetch_json(f"{CUDNN_BASE_URL}/redistrib_{args.cudnn_version}.json")
    cudnn_entry = _select_platform_entry(cudnn_manifest, "cudnn")
    cudnn_url = f"{CUDNN_BASE_URL}/{cudnn_entry['relative_path']}"
    cudnn_zip = tmp_dir / "cudnn.zip"
    size_mib = int(cudnn_entry["size"]) / (1024 * 1024)
    print(f"Downloading cudnn ({size_mib:.1f} MiB, link_only=True)...")
    _download_file(cudnn_url, cudnn_zip)
    _verify_sha256(cudnn_zip, cudnn_entry["sha256"])
    _extract_archive(cudnn_zip, cudnn_root, link_only=True)
    cudnn_zip.unlink(missing_ok=True)

    # Ensure CUDNN headers & libs are discoverable both under cudnn_root and cuda_root.
    shutil.copytree(cudnn_root / "include", cuda_root / "include", dirs_exist_ok=True)
    shutil.copytree(cudnn_root / "lib", cuda_root / "lib", dirs_exist_ok=True)

    required_files = [
        cuda_root / "bin" / "nvcc.exe",
        cuda_root / "include" / "cuda_runtime.h",
        cuda_root / "include" / "cublas_v2.h",
        cuda_root / "lib" / "x64" / "cudart.lib",
        cuda_root / "lib" / "x64" / "cudadevrt.lib",
        cuda_root / "lib" / "x64" / "cublas.lib",
        cuda_root / "lib" / "x64" / "cublasLt.lib",
        cuda_root / "lib" / "x64" / "cufft.lib",
        cuda_root / "lib" / "x64" / "curand.lib",
        cuda_root / "lib" / "x64" / "nvrtc.lib",
        cuda_root / "include" / "cusparse.h",
        cudnn_root / "include" / "cudnn.h",
        cudnn_root / "lib" / "x64" / "cudnn.lib",
    ]
    missing = [str(p) for p in required_files if not p.is_file()]
    if missing:
        raise RuntimeError("CUDA/cuDNN sysroot missing required files:\n  " + "\n  ".join(missing))

    print(f"Verified minimal CUDA {args.cuda_version} + cuDNN {args.cudnn_version} sysroot at {cuda_root}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
