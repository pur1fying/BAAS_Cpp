#!/usr/bin/env python3
"""Smoke-test, strip, normalize, and archive self-built slim ONNX Runtime packages."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile


PUBLIC_HEADERS = (
    "include/onnxruntime/core/session/onnxruntime_c_api.h",
    "include/onnxruntime/core/session/onnxruntime_cxx_api.h",
    "include/onnxruntime/core/session/onnxruntime_cxx_inline.h",
    "include/onnxruntime/core/session/onnxruntime_float16.h",
    "include/onnxruntime/core/session/onnxruntime_lite_custom_op.h",
    "include/onnxruntime/core/session/onnxruntime_run_options_config_keys.h",
    "include/onnxruntime/core/session/onnxruntime_session_options_config_keys.h",
    "include/onnxruntime/core/providers/cpu/cpu_provider_factory.h",
    "include/onnxruntime/core/framework/provider_options.h",
)

OPTIONAL_PUBLIC_HEADER_DIRS = (
    "include/onnxruntime/core/session",
)

SMOKE_TEST_CPP = r"""
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::vector<int64_t> make_smoke_shape(const std::string& filename, const std::vector<int64_t>& raw_shape) {
    std::vector<int64_t> shape = raw_shape;
    if (shape.empty()) {
        return {1, 3, 48, 192};
    }
    const bool is_yolo = (filename.find("best") != std::string::npos);
    const bool is_det = (filename.find("_det_") != std::string::npos);
    const int64_t default_h = is_yolo ? 640 : (is_det ? 64 : 48);
    const int64_t default_w = is_yolo ? 640 : (is_det ? 64 : 192);
    for (size_t i = 0; i < shape.size(); ++i) {
        if (shape[i] <= 0) {
            if (i == 0) {
                shape[i] = 1;
            } else if (i == 1) {
                shape[i] = 3;
            } else if (i == 2) {
                shape[i] = default_h;
            } else {
                shape[i] = default_w;
            }
        }
    }
    return shape;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: verify_slim_ort <models_root_or_onnx_file>...\n";
        return 2;
    }

    std::vector<fs::path> models;
    for (int argi = 1; argi < argc; ++argi) {
        const fs::path target(argv[argi]);
        if (fs::is_regular_file(target)) {
            if (target.extension() == ".onnx") {
                models.push_back(target);
            }
        } else if (fs::is_directory(target)) {
            for (const auto& entry : fs::recursive_directory_iterator(target)) {
                if (entry.is_regular_file() && entry.path().extension() == ".onnx") {
                    models.push_back(entry.path());
                }
            }
        } else {
            std::cerr << "error: model target does not exist: " << target << std::endl;
            return 2;
        }
    }
    if (models.empty()) {
        std::cerr << "error: no .onnx models found from provided arguments" << std::endl;
        return 2;
    }
    std::sort(models.begin(), models.end());
    models.erase(std::unique(models.begin(), models.end()), models.end());

    Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "verify_slim_ort");
    Ort::AllocatorWithDefaultOptions allocator;
    Ort::MemoryInfo mem_info = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

    int passed = 0;
    for (const auto& model_path : models) {
        const std::string fname = model_path.filename().string();
        try {
            Ort::SessionOptions opts;
            opts.SetIntraOpNumThreads(2);
            opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

#ifdef _WIN32
            Ort::Session session(env, model_path.wstring().c_str(), opts);
#else
            Ort::Session session(env, model_path.c_str(), opts);
#endif

            const size_t in_count = session.GetInputCount();
            const size_t out_count = session.GetOutputCount();
            std::vector<Ort::AllocatedStringPtr> in_ptrs;
            std::vector<const char*> in_names;
            std::vector<Ort::AllocatedStringPtr> out_ptrs;
            std::vector<const char*> out_names;
            std::vector<Ort::Value> in_tensors;
            std::vector<std::vector<float>> fp32_buffers;
            std::vector<std::vector<Ort::Float16_t>> fp16_buffers;
            std::vector<std::vector<uint8_t>> u8_buffers;
            std::vector<std::vector<int8_t>> i8_buffers;
            fp32_buffers.reserve(in_count);
            fp16_buffers.reserve(in_count);
            u8_buffers.reserve(in_count);
            i8_buffers.reserve(in_count);

            for (size_t i = 0; i < in_count; ++i) {
                in_ptrs.push_back(session.GetInputNameAllocated(i, allocator));
                in_names.push_back(in_ptrs.back().get());
                // Keep owning Ort::TypeInfo alive while reading ConstTensorTypeAndShapeInfo.
                Ort::TypeInfo type_info = session.GetInputTypeInfo(i);
                auto info = type_info.GetTensorTypeAndShapeInfo();
                const auto elem_type = info.GetElementType();
                const auto shape = make_smoke_shape(fname, info.GetShape());
                size_t count = 1;
                for (int64_t d : shape) {
                    count *= static_cast<size_t>(d);
                }
                if (elem_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                    fp32_buffers.emplace_back(count, 0.25f);
                    in_tensors.push_back(Ort::Value::CreateTensor<float>(
                        mem_info, fp32_buffers.back().data(), count, shape.data(), shape.size()));
                } else if (elem_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
                    fp16_buffers.emplace_back(count, Ort::Float16_t::FromBits(static_cast<uint16_t>(0x3400)));
                    in_tensors.push_back(Ort::Value::CreateTensor<Ort::Float16_t>(
                        mem_info, fp16_buffers.back().data(), count, shape.data(), shape.size()));
                } else if (elem_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8) {
                    u8_buffers.emplace_back(count, static_cast<uint8_t>(64));
                    in_tensors.push_back(Ort::Value::CreateTensor<uint8_t>(
                        mem_info, u8_buffers.back().data(), count, shape.data(), shape.size()));
                } else if (elem_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8) {
                    i8_buffers.emplace_back(count, static_cast<int8_t>(16));
                    in_tensors.push_back(Ort::Value::CreateTensor<int8_t>(
                        mem_info, i8_buffers.back().data(), count, shape.data(), shape.size()));
                } else {
                    std::cerr << "error: unsupported smoke input dtype " << elem_type << " in " << fname << std::endl;
                    return 3;
                }
            }

            for (size_t i = 0; i < out_count; ++i) {
                out_ptrs.push_back(session.GetOutputNameAllocated(i, allocator));
                out_names.push_back(out_ptrs.back().get());
            }

            auto outputs = session.Run(
                Ort::RunOptions{nullptr},
                in_names.data(),
                in_tensors.data(),
                in_tensors.size(),
                out_names.data(),
                out_names.size()
            );
            if (outputs.size() != out_count) {
                std::cerr << "error: output count mismatch for " << fname << std::endl;
                return 4;
            }
            std::cout << "PASS " << fname << " (inputs=" << in_count << ", outputs=" << out_count << ")" << std::endl;
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << fname << ": " << e.what() << std::endl;
            return 5;
        }
    }

    std::cout << "All " << passed << " ONNX models loaded and executed cleanly under ORT_ENABLE_ALL." << std::endl;
    return 0;
}
"""


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _copy_headers(ort_src: Path, include_dir: Path) -> None:
    include_dir.mkdir(parents=True, exist_ok=True)
    for rel in PUBLIC_HEADERS:
        src = ort_src / rel
        if not src.is_file():
            raise FileNotFoundError(f"missing ONNX Runtime public header: {src}")
        shutil.copy2(src, include_dir / src.name)
    # Copy additional session headers/includes introduced in newer ORT versions
    # (e.g. onnxruntime_error_code.h, onnxruntime_ep_c_api.h, *.inc in v1.32+).
    for rel_dir in OPTIONAL_PUBLIC_HEADER_DIRS:
        src_dir = ort_src / rel_dir
        if not src_dir.is_dir():
            continue
        for item in sorted(src_dir.iterdir()):
            if item.is_file() and item.suffix in {".h", ".inc"}:
                if "training" in item.name.lower():
                    continue
                dst = include_dir / item.name
                if not dst.exists():
                    shutil.copy2(item, dst)


def _stage_windows(build_out: Path, lib_dir: Path, is_cuda: bool) -> None:
    lib_dir.mkdir(parents=True, exist_ok=True)
    required = ["onnxruntime.dll", "onnxruntime.lib"]
    if is_cuda:
        required.extend(
            [
                "onnxruntime_providers_shared.dll",
                "onnxruntime_providers_shared.lib",
                "onnxruntime_providers_cuda.dll",
                "onnxruntime_providers_cuda.lib",
            ]
        )
    for name in required:
        candidates = [build_out / name, build_out / "Release" / name]
        src = next((c for c in candidates if c.is_file()), None)
        if src is None:
            raise FileNotFoundError(f"missing built Windows binary {name} under {build_out}")
        shutil.copy2(src, lib_dir / name)


def _stage_linux(build_out: Path, lib_dir: Path) -> None:
    lib_dir.mkdir(parents=True, exist_ok=True)
    candidates = sorted(
        p for p in build_out.glob("libonnxruntime.so*") if p.is_file() and not p.is_symlink()
    )
    if not candidates:
        raise FileNotFoundError(f"missing libonnxruntime.so* under {build_out}")
    real_so = candidates[-1]

    proc = subprocess.run(["readelf", "-d", str(real_so)], capture_output=True, text=True, check=True)
    match = re.search(r"\(SONAME\).*\[([^\]]+)\]", proc.stdout)
    soname = match.group(1).strip() if match else real_so.name
    dst_real = lib_dir / soname
    shutil.copy2(real_so, dst_real)
    subprocess.run(["strip", "--strip-unneeded", str(dst_real)], check=True)

    link_path = lib_dir / "libonnxruntime.so"
    if link_path.exists() or link_path.is_symlink():
        link_path.unlink()
    if soname != "libonnxruntime.so":
        os.symlink(soname, link_path)


def _stage_macos(build_out: Path, lib_dir: Path) -> None:
    lib_dir.mkdir(parents=True, exist_ok=True)
    candidates = sorted(
        p for p in build_out.glob("libonnxruntime*.dylib") if p.is_file() and not p.is_symlink()
    )
    if not candidates:
        raise FileNotFoundError(f"missing libonnxruntime*.dylib under {build_out}")
    real_dylib = candidates[-1]

    proc = subprocess.run(["otool", "-D", str(real_dylib)], capture_output=True, text=True, check=True)
    lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
    id_name = Path(lines[1]).name if len(lines) >= 2 else real_dylib.name
    dst_real = lib_dir / id_name
    shutil.copy2(real_dylib, dst_real)
    subprocess.run(["install_name_tool", "-id", f"@rpath/{id_name}", str(dst_real)], check=True)
    subprocess.run(["strip", "-x", str(dst_real)], check=True)
    subprocess.run(["codesign", "--force", "--sign", "-", str(dst_real)], check=True)

    link_path = lib_dir / "libonnxruntime.dylib"
    if link_path.exists() or link_path.is_symlink():
        link_path.unlink()
    if id_name != "libonnxruntime.dylib":
        os.symlink(id_name, link_path)


def _load_active_model_names(static_json: Path) -> set[str]:
    data = json.loads(static_json.read_text(encoding="utf-8"))
    active: set[str] = set()
    for entry in data.get("ocr_model_name", {}).values():
        if isinstance(entry, dict):
            for key in ("det", "rec"):
                name = str(entry.get(key) or "").strip()
                if name.endswith(".onnx"):
                    active.add(name)
    yolo_models = data.get("BAAS", {}).get("auto_fight", {}).get("yolo", {}).get("models", {})
    if isinstance(yolo_models, dict):
        for name in yolo_models.keys():
            if str(name).endswith(".onnx"):
                active.add(str(name))
    if not active:
        raise RuntimeError(f"no active .onnx model names discovered in {static_json}")
    return active


def _resolve_smoke_targets(models_root: Path, static_json: Path | None) -> list[str]:
    if static_json is None:
        return [str(models_root)]
    active_names = _load_active_model_names(static_json.resolve())
    matched = sorted(
        p for p in models_root.rglob("*.onnx") if p.is_file() and p.name in active_names
    )
    found_names = {p.name for p in matched}
    missing = sorted(active_names - found_names)
    if missing:
        raise FileNotFoundError(
            "active models referenced by static.json were not found under --models-root: "
            + ", ".join(missing)
        )
    return [str(p) for p in matched]


def _run_smoke_test(platform: str, pkg_root: Path, smoke_targets: list[str], work_dir: Path) -> None:
    work_dir.mkdir(parents=True, exist_ok=True)
    cpp_path = work_dir / "verify_slim_ort.cpp"
    cpp_path.write_text(SMOKE_TEST_CPP, encoding="utf-8", newline="\n")
    inc_dir = pkg_root / "include"
    lib_dir = pkg_root / "lib"

    if platform.startswith("windows-"):
        exe_path = work_dir / "verify_slim_ort.exe"
        subprocess.run(
            [
                "cl",
                "/nologo",
                "/EHsc",
                "/std:c++20",
                f"/I{inc_dir}",
                str(cpp_path),
                str(lib_dir / "onnxruntime.lib"),
                f"/Fe:{exe_path}",
            ],
            cwd=str(work_dir),
            check=True,
        )
        shutil.copy2(lib_dir / "onnxruntime.dll", work_dir / "onnxruntime.dll")
        subprocess.run([str(exe_path), *smoke_targets], cwd=str(work_dir), check=True)
        if platform == "windows-x64-cuda":
            cuda_dll = lib_dir / "onnxruntime_providers_cuda.dll"
            print("=== dumpbin /headers onnxruntime_providers_cuda.dll (section summary) ===")
            subprocess.run(["dumpbin", "/summary", str(cuda_dll)], check=True)
            print("=== dumpbin /dependents onnxruntime_providers_cuda.dll ===")
            subprocess.run(["dumpbin", "/dependents", str(cuda_dll)], check=True)
    elif platform == "linux-x64":
        exe_path = work_dir / "verify_slim_ort"
        cxx = shutil.which("g++-13") or shutil.which("g++") or "c++"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                f"-I{inc_dir}",
                str(cpp_path),
                f"-L{lib_dir}",
                "-lonnxruntime",
                f"-Wl,-rpath,{lib_dir}",
                "-o",
                str(exe_path),
            ],
            cwd=str(work_dir),
            check=True,
        )
        subprocess.run([str(exe_path), *smoke_targets], cwd=str(work_dir), check=True)
    elif platform == "macos-arm64":
        exe_path = work_dir / "verify_slim_ort"
        subprocess.run(
            [
                "clang++",
                "-std=c++20",
                f"-I{inc_dir}",
                str(cpp_path),
                f"-L{lib_dir}",
                "-lonnxruntime",
                f"-Wl,-rpath,{lib_dir}",
                "-o",
                str(exe_path),
            ],
            cwd=str(work_dir),
            check=True,
        )
        subprocess.run([str(exe_path), *smoke_targets], cwd=str(work_dir), check=True)


def _create_archive(platform: str, pkg_root: Path, out_archive: Path) -> None:
    out_archive.parent.mkdir(parents=True, exist_ok=True)
    top_name = pkg_root.name
    if platform.startswith("windows-"):
        with zipfile.ZipFile(out_archive, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            for item in sorted(pkg_root.rglob("*")):
                if item.is_file():
                    arc = f"{top_name}/{item.relative_to(pkg_root).as_posix()}"
                    zf.write(item, arc)
    else:
        with tarfile.open(out_archive, "w:gz") as tf:
            tf.add(pkg_root, arcname=top_name, recursive=True)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--platform",
        required=True,
        choices=("windows-x64", "windows-x64-cuda", "linux-x64", "macos-arm64"),
    )
    parser.add_argument("--ort-src", type=Path, required=True)
    parser.add_argument("--build-out", type=Path, required=True)
    parser.add_argument("--models-root", type=Path, required=True)
    parser.add_argument(
        "--static-json",
        type=Path,
        default=None,
        help="Optional resource/static.json to verify only active shipped models.",
    )
    parser.add_argument("--package-name", required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    out_dir = args.output_dir.resolve()
    stage_root = out_dir / "stage" / args.package_name
    if stage_root.exists():
        shutil.rmtree(stage_root)

    _copy_headers(args.ort_src.resolve(), stage_root / "include")
    if args.platform.startswith("windows-"):
        _stage_windows(args.build_out.resolve(), stage_root / "lib", is_cuda=(args.platform == "windows-x64-cuda"))
    elif args.platform == "linux-x64":
        _stage_linux(args.build_out.resolve(), stage_root / "lib")
    elif args.platform == "macos-arm64":
        _stage_macos(args.build_out.resolve(), stage_root / "lib")

    smoke_targets = _resolve_smoke_targets(args.models_root.resolve(), args.static_json)
    _run_smoke_test(args.platform, stage_root, smoke_targets, out_dir / "smoke")

    ext = ".zip" if args.platform.startswith("windows-") else ".tar.gz"
    archive_path = out_dir / f"{args.package_name}{ext}"
    _create_archive(args.platform, stage_root, archive_path)
    sha256 = _sha256_file(archive_path)

    print(f"\n=== PACKAGED SLIM ONNX RUNTIME ({args.platform}) ===")
    for item in sorted((stage_root / "lib").iterdir(), key=lambda p: p.name.lower()):
        if item.is_symlink():
            print(f"  symlink  {item.name} -> {os.readlink(item)}")
        elif item.is_file():
            print(f"  lib      {item.name}: {item.stat().st_size / (1024 * 1024):.2f} MiB ({item.stat().st_size} B)")
    print(f"  archive  {archive_path.name}: {archive_path.stat().st_size / (1024 * 1024):.2f} MiB ({archive_path.stat().st_size} B)")
    print(f"  sha256   {sha256}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
