import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import zipfile

from conan import ConanFile
from conan.errors import ConanException, ConanInvalidConfiguration
from conan.tools.files import copy, download, get, unzip


class BAASOnnxRuntimeConan(ConanFile):
    name = "baas-onnxruntime"
    version = "1.22.1-slim1"
    license = "MIT"
    package_type = "shared-library"
    settings = "os", "arch", "compiler", "build_type"
    options = {"provider": ["cpu", "cuda"]}
    default_options = {"provider": "cpu"}

    def validate(self):
        platform_key = self._platform_key()
        if platform_key not in self.conan_data["sources"][str(self.version)]:
            raise ConanInvalidConfiguration(
                f"baas-onnxruntime {self.version} does not have locked metadata for "
                f"{self.settings.os}/{self.settings.arch} provider={self.options.provider}"
            )

    def source(self):
        pass

    def _platform_key(self):
        provider = str(self.options.provider)
        os_name = str(self.settings.os)
        arch = str(self.settings.arch)
        if provider == "cuda":
            if os_name == "Windows" and arch == "x86_64":
                return "windows-x86_64-cuda"
            return f"{os_name.lower()}-{arch}-cuda"
        if os_name == "Windows" and arch == "x86_64":
            return "windows-x86_64"
        if os_name == "Linux" and arch == "x86_64":
            return "linux-x86_64"
        if os_name == "Macos" and arch == "armv8":
            return "macos-armv8"
        if os_name == "Android" and arch in {"armv8", "x86_64"}:
            return "android"
        return f"{os_name.lower()}-{arch}"

    def _android_abi(self):
        arch = str(self.settings.arch)
        if arch == "armv8":
            return "arm64-v8a"
        if arch == "x86_64":
            return "x86_64"
        raise ConanInvalidConfiguration(f"Unsupported Android arch for ONNX Runtime: {arch}")

    def _verify_sha512(self, archive: Path, expected_sha512: str) -> None:
        digest = hashlib.sha512()
        with archive.open("rb") as handle:
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                digest.update(chunk)
        actual = digest.hexdigest().lower()
        if actual != expected_sha512.strip().lower():
            raise ConanException(
                f"SHA-512 mismatch for {archive.name}: expected {expected_sha512}, got {actual}"
            )

    def _extract_nupkg(self, archive: Path, rid: str, root: Path) -> None:
        include_dir = root / "include"
        lib_dir = root / "lib"
        include_dir.mkdir(parents=True, exist_ok=True)
        lib_dir.mkdir(parents=True, exist_ok=True)

        include_prefixes = ("build/native/include/", "buildTransitive/native/include/")
        native_prefix = f"runtimes/{rid}/native/"

        with zipfile.ZipFile(archive) as zf:
            for member in zf.infolist():
                if member.is_dir():
                    continue
                name = member.filename
                target: Path | None = None
                for prefix in include_prefixes:
                    if name.startswith(prefix):
                        rel = name[len(prefix):]
                        if rel:
                            target = include_dir / rel
                        break
                if target is None and name.startswith(native_prefix):
                    rel = name[len(native_prefix):]
                    if rel:
                        # Skip TensorRT provider binaries not used by BAAS_APP.
                        if "tensorrt" in Path(rel).name.lower():
                            continue
                        target = lib_dir / rel
                if target is None:
                    continue
                target.parent.mkdir(parents=True, exist_ok=True)
                with zf.open(member, "r") as src, target.open("wb") as dst:
                    shutil.copyfileobj(src, dst)

    def _prebuilt_root(self):
        source = self.conan_data["sources"][str(self.version)][self._platform_key()]
        root = Path(self.build_folder) / "prebuilt" / self._platform_key()
        if root.exists():
            shutil.rmtree(root)
        archive_type = source.get("archive_type", "")
        if archive_type == "aar":
            archive = Path(self.build_folder) / "onnxruntime-android.aar"
            download(self, source["url"], str(archive), sha256=source["sha256"])
            unzip(self, str(archive), destination=str(root))
            return root
        if archive_type == "nupkg":
            archive = Path(self.build_folder) / f"onnxruntime-{self._platform_key()}.nupkg"
            download(self, source["url"], str(archive), sha256=source.get("sha256"))
            if source.get("sha512"):
                self._verify_sha512(archive, source["sha512"])
            self._extract_nupkg(archive, source["nupkg_rid"], root)
            return root
        get(
            self,
            url=source["url"],
            sha256=source["sha256"],
            strip_root=source.get("strip_root", True),
            destination=str(root),
        )
        return root

    def _normalize_linux_soname(self, lib_dir: Path) -> None:
        lib_so = lib_dir / "libonnxruntime.so"
        if not lib_so.is_file() or lib_so.is_symlink():
            return
        proc = subprocess.run(
            ["readelf", "-d", str(lib_so)],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            return
        match = re.search(r"\(SONAME\).*\[([^\]]+)\]", proc.stdout)
        if not match:
            return
        soname = match.group(1).strip()
        if soname and soname != lib_so.name:
            versioned = lib_dir / soname
            if not versioned.exists():
                lib_so.rename(versioned)
                os.symlink(soname, lib_so)

    def _normalize_macos_dylib(self, lib_dir: Path) -> None:
        lib_dylib = lib_dir / "libonnxruntime.dylib"
        if not lib_dylib.is_file() or lib_dylib.is_symlink():
            return
        proc = subprocess.run(
            ["otool", "-D", str(lib_dylib)],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            return
        lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
        if len(lines) < 2:
            return
        install_id = lines[1]
        id_name = Path(install_id).name
        target_file = lib_dylib
        if id_name and id_name != lib_dylib.name:
            versioned = lib_dir / id_name
            if not versioned.exists():
                lib_dylib.rename(versioned)
                os.symlink(id_name, lib_dylib)
            target_file = versioned
        if not install_id.startswith("@rpath/"):
            subprocess.run(
                ["install_name_tool", "-id", f"@rpath/{target_file.name}", str(target_file)],
                check=True,
            )
            subprocess.run(
                ["codesign", "--force", "--sign", "-", str(target_file)],
                check=True,
            )

    def package(self):
        root = self._prebuilt_root()
        package = Path(self.package_folder)
        if self.settings.os == "Android":
            copy(self, "*", str(root / "headers"), str(package / "include"))
            copy(self, "*", str(root / "headers"), str(package / "include" / "onnxruntime"))
            copy(self, "libonnxruntime.so", str(root / "jni" / self._android_abi()), str(package / "lib"))
            copy(self, "libonnxruntime.so", str(root / "jni" / self._android_abi()), str(package / "bin"))
        else:
            copy(self, "*", str(root / "include"), str(package / "include"))
            copy(self, "*", str(root / "include"), str(package / "include" / "onnxruntime"))
            copy(self, "*.lib", str(root / "lib"), str(package / "lib"))
            copy(self, "*.dll", str(root / "lib"), str(package / "bin"))
            copy(self, "*.so*", str(root / "lib"), str(package / "lib"))
            copy(self, "*.dylib*", str(root / "lib"), str(package / "lib"))
            if self.settings.os == "Linux":
                self._normalize_linux_soname(package / "lib")
            elif self.settings.os == "Macos":
                self._normalize_macos_dylib(package / "lib")
        self._check_minimum_package()

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "baas-onnxruntime")
        self.cpp_info.set_property("cmake_target_name", "BAAS::ONNXRuntime")
        self.cpp_info.libs = ["onnxruntime"]
        self.cpp_info.bindirs = ["bin"] if self.settings.os == "Windows" else ["lib", "bin"]
        if str(self.options.provider) == "cuda":
            provider = self.cpp_info.components["cuda_provider"]
            provider.set_property("cmake_target_name", "BAAS::ONNXRuntimeCUDAProvider")
            provider.libs = ["onnxruntime", "onnxruntime_providers_cuda", "onnxruntime_providers_shared"]
            provider.libdirs = ["lib"]
            provider.bindirs = ["bin"]

    def _check_minimum_package(self):
        package = Path(self.package_folder)
        if self.settings.os == "Windows":
            library = package / "lib" / "onnxruntime.lib"
            runtime = package / "bin" / "onnxruntime.dll"
        elif self.settings.os == "Macos":
            library = package / "lib" / "libonnxruntime.dylib"
            runtime = library
        else:
            library = package / "lib" / "libonnxruntime.so"
            runtime = library
        required = [
            package / "include" / "onnxruntime" / "onnxruntime_cxx_api.h",
            library,
            runtime,
        ]
        if str(self.options.provider) == "cuda":
            required.extend(
                [
                    package / "lib" / "onnxruntime_providers_cuda.lib",
                    package / "lib" / "onnxruntime_providers_shared.lib",
                ]
            )
        missing = [str(path.relative_to(package)) for path in required if not path.exists()]
        if missing:
            raise ConanException("ONNX Runtime package is missing required files: " + ", ".join(missing))
