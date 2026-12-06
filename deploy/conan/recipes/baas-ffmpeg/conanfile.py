import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess

from conan import ConanFile
from conan.errors import ConanException, ConanInvalidConfiguration
from conan.tools.files import copy, get


class BAASFfmpegConan(ConanFile):
    name = "baas-ffmpeg"
    version = "6.1-abi60"
    license = "LGPL-2.1-or-later"
    package_type = "shared-library"
    settings = "os", "arch", "compiler", "build_type"
    options = {"provider": ["source", "system"]}
    default_options = {"provider": "source"}

    def validate(self):
        os_name = str(self.settings.os)
        if os_name == "Windows" and str(self.options.provider) != "source":
            raise ConanInvalidConfiguration("baas-ffmpeg on Windows requires provider=source")
        if os_name not in {"Windows", "Linux", "Macos"}:
            raise ConanInvalidConfiguration(f"baas-ffmpeg does not support target OS: {os_name}")

    def _macos_system_prefix(self) -> Path | None:
        env_prefix = os.environ.get("BAAS_FFMPEG_PREFIX", "").strip()
        candidates = []
        if env_prefix:
            candidates.append(Path(env_prefix))
        candidates.extend(
            [
                Path("/opt/homebrew/opt/ffmpeg@6"),
                Path("/opt/homebrew/opt/ffmpeg"),
                Path("/usr/local/opt/ffmpeg@6"),
                Path("/usr/local/opt/ffmpeg"),
            ]
        )
        for candidate in candidates:
            if (candidate / "include" / "libavcodec" / "avcodec.h").is_file():
                return candidate
        return None

    def _find_windows_msys2_root(self) -> Path:
        candidates: list[Path] = []
        env_root = os.environ.get("BAAS_MSYS2_ROOT", "").strip()
        if env_root:
            candidates.append(Path(env_root))
        candidates.extend(
            [
                Path("C:/msys64"),
                Path("D:/msys2"),
                Path("C:/msys2"),
                Path("D:/msys64"),
            ]
        )
        for candidate in candidates:
            usr_bin = candidate / "usr" / "bin"
            if (usr_bin / "bash.exe").is_file() and (usr_bin / "make.exe").is_file():
                return candidate
        raise ConanException(
            "Building minimal H.264 FFmpeg on Windows requires MSYS2 with bash and make. "
            "Install MSYS2 (with 'make' and 'diffutils') or set BAAS_MSYS2_ROOT."
        )

    def _find_windows_nasm_dir(self, msys_root: Path) -> Path | None:
        in_path = shutil.which("nasm") or shutil.which("yasm")
        if in_path:
            return Path(in_path).parent
        candidates = [
            msys_root / "ucrt64" / "bin",
            msys_root / "mingw64" / "bin",
            msys_root / "usr" / "bin",
            Path("C:/Program Files/NASM"),
            Path("C:/Program Files (x86)/NASM"),
        ]
        for folder in candidates:
            if (folder / "nasm.exe").is_file() or (folder / "yasm.exe").is_file():
                return folder
        return None

    def source(self):
        source = self.conan_data["sources"][str(self.version)]["source"]
        get(
            self,
            url=source["url"],
            sha256=source["sha256"],
            strip_root=True,
            destination=self.source_folder,
        )

    def _stage_dir(self) -> Path:
        return Path(self.build_folder) / "stage"

    def _configure_args(self, stage_dir: Path, has_x86asm: bool) -> list[str]:
        args = [
            f"--prefix={stage_dir.as_posix()}",
            *self.conan_data["build"]["configure_flags"],
        ]

        is_debug = str(self.settings.build_type) == "Debug"
        if is_debug:
            args.extend(["--enable-debug", "--disable-stripping"])
        else:
            args.extend(["--disable-debug", "--enable-stripping"])

        os_name = str(self.settings.os)
        arch = str(self.settings.arch)
        if os_name == "Windows":
            args.append("--toolchain=msvc")
            args.append("--target-os=win64" if arch == "x86_64" else "--target-os=win32")
            args.append(f"--arch={'x86_64' if arch == 'x86_64' else 'x86'}")
            crt_flag = "-MDd" if is_debug else "-MD"
            args.append(f"--extra-cflags={crt_flag}")
            if not has_x86asm:
                args.append("--disable-x86asm")
        elif os_name == "Linux":
            args.append("--enable-pic")
            if arch in {"x86", "x86_64"} and not has_x86asm:
                args.append("--disable-x86asm")
        elif os_name == "Macos":
            args.append("--enable-pic")
            if arch == "armv8":
                args.append("--arch=arm64")
            elif arch in {"x86", "x86_64"} and not has_x86asm:
                args.append("--disable-x86asm")
        return args

    def _run_checked(self, cmd: list[str], cwd: Path, env: dict[str, str]) -> None:
        self.output.info("Running: " + " ".join(cmd))
        result = subprocess.run(cmd, cwd=str(cwd), env=env)
        if result.returncode != 0:
            raise ConanException(f"FFmpeg build command failed with exit code {result.returncode}")

    def build(self):
        if str(self.options.provider) == "system":
            return

        build_dir = Path(self.build_folder)
        source_dir = Path(self.source_folder)
        stage_dir = self._stage_dir()
        if stage_dir.exists():
            shutil.rmtree(stage_dir)
        tmp_dir = build_dir / "tmp"
        tmp_dir.mkdir(parents=True, exist_ok=True)

        jobs = max(1, os.cpu_count() or 4)
        env = os.environ.copy()
        env["TMPDIR"] = tmp_dir.as_posix()

        if str(self.settings.os) == "Windows":
            msys_root = self._find_windows_msys2_root()
            usr_bin = msys_root / "usr" / "bin"
            bash_exe = usr_bin / "bash.exe"
            nasm_dir = self._find_windows_nasm_dir(msys_root)
            has_x86asm = nasm_dir is not None

            # Ensure MSYS2 usr/bin is strictly AFTER MSVC so /usr/bin/link.exe never shadows MSVC link.exe.
            existing_entries = [p for p in env.get("PATH", "").split(os.pathsep) if p]
            usr_bin_norm = os.path.normcase(os.path.normpath(str(usr_bin)))
            filtered_entries = [
                p for p in existing_entries if os.path.normcase(os.path.normpath(p)) != usr_bin_norm
            ]
            extra_paths = [str(usr_bin)]
            if nasm_dir is not None and os.path.normcase(os.path.normpath(str(nasm_dir))) != usr_bin_norm:
                extra_paths.append(str(nasm_dir))
            env["PATH"] = os.pathsep.join(filtered_entries + extra_paths)
            env["MSYS2_PATH_TYPE"] = "inherit"
            env["VSLANG"] = "1033"

            configure_args = self._configure_args(stage_dir, has_x86asm=has_x86asm)
            configure_cmd = " ".join(
                [shlex.quote((source_dir / "configure").as_posix()), *[shlex.quote(arg) for arg in configure_args]]
            )
            configure_script = (
                "set -euo pipefail; "
                "echo \"cl=$(command -v cl)\"; "
                "echo \"link=$(command -v link)\"; "
                "echo \"nasm=$(command -v nasm || echo none)\"; "
                f"{configure_cmd}"
            )
            self._run_checked([str(bash_exe), "-c", configure_script], cwd=build_dir, env=env)

            config_h = build_dir / "config.h"
            if config_h.is_file():
                text = config_h.read_text(encoding="utf-8", errors="replace")
                text = re.sub(r"^#define CC_IDENT .*$", '#define CC_IDENT "msvc"', text, flags=re.MULTILINE)
                config_h.write_text(text, encoding="utf-8", newline="\n")

            config_mak = build_dir / "ffbuild" / "config.mak"
            if config_mak.is_file():
                text = config_mak.read_text(encoding="utf-8", errors="replace")
                text = re.sub(
                    r"^(CCDEP|CXXDEP|ASDEP|HOSTCCDEP)=.*$",
                    r"\1=",
                    text,
                    flags=re.MULTILINE,
                )
                config_mak.write_text(text, encoding="utf-8", newline="\n")

            build_script = f"set -euo pipefail; make -j{jobs}; make install"
            self._run_checked([str(bash_exe), "-c", build_script], cwd=build_dir, env=env)
            return

        has_x86asm = bool(shutil.which("nasm") or shutil.which("yasm"))
        configure_args = self._configure_args(stage_dir, has_x86asm=has_x86asm)
        self._run_checked([str(source_dir / "configure"), *configure_args], cwd=build_dir, env=env)
        self._run_checked(["make", f"-j{jobs}"], cwd=build_dir, env=env)
        self._run_checked(["make", "install"], cwd=build_dir, env=env)

    def _fix_macos_install_names(self, lib_dir: Path, stage_lib_dir: Path) -> None:
        dylibs = sorted(
            path for path in lib_dir.glob("*.dylib") if path.is_file() and not path.is_symlink()
        )
        old_prefix = stage_lib_dir.as_posix().rstrip("/")
        for dylib in dylibs:
            parts = dylib.name.split(".")
            soname = f"{parts[0]}.{parts[1]}.dylib" if len(parts) >= 3 and parts[1].isdigit() else dylib.name
            self._run_checked(
                ["install_name_tool", "-id", f"@rpath/{soname}", str(dylib)],
                cwd=lib_dir,
                env=os.environ.copy(),
            )
            otool = subprocess.run(
                ["otool", "-L", str(dylib)],
                capture_output=True,
                text=True,
                check=True,
            )
            for line in otool.stdout.splitlines()[1:]:
                dep = line.strip().split(" ", 1)[0]
                if dep.startswith(old_prefix + "/"):
                    dep_name = Path(dep).name
                    self._run_checked(
                        ["install_name_tool", "-change", dep, f"@rpath/{dep_name}", str(dylib)],
                        cwd=lib_dir,
                        env=os.environ.copy(),
                    )
            self._run_checked(
                ["codesign", "--force", "--sign", "-", str(dylib)],
                cwd=lib_dir,
                env=os.environ.copy(),
            )

    def package(self):
        if str(self.options.provider) == "system":
            return

        stage = self._stage_dir()
        package = Path(self.package_folder)
        for header_dir in ("libavcodec", "libavutil", "libswscale"):
            copy(self, "*", str(stage / "include" / header_dir), str(package / "include" / header_dir))

        if self.settings.os == "Windows":
            for lib_name in ("avcodec", "avutil", "swscale"):
                copy(self, f"{lib_name}.lib", str(stage / "bin"), str(package / "lib"))
                copy(self, f"{lib_name}.lib", str(stage / "lib"), str(package / "lib"))
                copy(self, f"{lib_name}-*.dll", str(stage / "bin"), str(package / "bin"))
        elif self.settings.os == "Linux":
            for lib_name in ("libavcodec", "libavutil", "libswscale"):
                copy(self, f"{lib_name}.so*", str(stage / "lib"), str(package / "lib"))
        elif self.settings.os == "Macos":
            for lib_name in ("libavcodec", "libavutil", "libswscale"):
                copy(self, f"{lib_name}*.dylib", str(stage / "lib"), str(package / "lib"))
            self._fix_macos_install_names(package / "lib", stage / "lib")

        self._check_minimum_package()

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "baas-ffmpeg")
        self.cpp_info.set_property("cmake_target_name", "BAAS::FFmpeg")
        self.cpp_info.libs = ["avcodec", "avutil", "swscale"]
        self.cpp_info.bindirs = ["bin"] if self.settings.os == "Windows" else ["lib", "bin"]
        if str(self.options.provider) == "system":
            self.cpp_info.includedirs = []
            self.cpp_info.libdirs = []
            self.cpp_info.bindirs = []
            if self.settings.os == "Macos":
                prefix = self._macos_system_prefix()
                if prefix is not None:
                    inc_dir = prefix / "include"
                    lib_dir = prefix / "lib"
                    self.cpp_info.cflags = [f"-isystem{inc_dir}"]
                    self.cpp_info.cxxflags = [f"-isystem{inc_dir}"]
                    link_flags = [f"-L{lib_dir}", f"-Wl,-rpath,{lib_dir}"]
                    self.cpp_info.sharedlinkflags = link_flags
                    self.cpp_info.exelinkflags = link_flags
            self.cpp_info.system_libs = self.cpp_info.libs
            self.cpp_info.libs = []

    def _check_minimum_package(self):
        package = Path(self.package_folder)
        required = [
            package / "include" / "libavcodec" / "avcodec.h",
            package / "include" / "libswscale" / "swscale.h",
        ]
        if self.settings.os == "Windows":
            required.extend(
                [
                    package / "lib" / "avcodec.lib",
                    package / "lib" / "avutil.lib",
                    package / "lib" / "swscale.lib",
                    package / "bin" / "avcodec-60.dll",
                    package / "bin" / "avutil-58.dll",
                    package / "bin" / "swscale-7.dll",
                ]
            )
        elif self.settings.os == "Linux":
            required.extend(
                [
                    package / "lib" / "libavcodec.so",
                    package / "lib" / "libavutil.so",
                    package / "lib" / "libswscale.so",
                ]
            )
        elif self.settings.os == "Macos":
            required.extend(
                [
                    package / "lib" / "libavcodec.dylib",
                    package / "lib" / "libavutil.dylib",
                    package / "lib" / "libswscale.dylib",
                ]
            )
        missing = [str(path.relative_to(package)) for path in required if not path.exists()]
        if missing:
            raise ConanException("FFmpeg package is missing required files: " + ", ".join(missing))
