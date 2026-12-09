from pathlib import Path
import shutil

from conan import ConanFile
from conan.errors import ConanException
from conan.tools.cmake import CMake, CMakeToolchain, cmake_layout
from conan.tools.files import collect_libs, get


class BAASOpenCVConan(ConanFile):
    name = "baas-opencv"
    version = "4.13.0"
    license = "Apache-2.0"
    package_type = "static-library"
    settings = "os", "arch", "compiler", "build_type"
    options = {"with_dnn": [True, False]}
    default_options = {"with_dnn": False}

    def layout(self):
        cmake_layout(self, src_folder="src")

    def source(self):
        source = self.conan_data["sources"][str(self.version)]
        get(self, url=source["url"], sha256=source["sha256"], strip_root=True, destination=self.source_folder)

    def generate(self):
        tc = CMakeToolchain(self)
        for key, value in self._cmake_options().items():
            tc.variables[key] = str(value)
        tc.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def package(self):
        cmake = CMake(self)
        cmake.install()

        package = Path(self.package_folder)
        pkg_lib = package / "lib"
        pkg_lib.mkdir(parents=True, exist_ok=True)

        # Flatten OpenCV 3rdparty static archives (libpng, zlib) into lib/ for deterministic linking.
        for extra_dir in (
            package / "lib" / "opencv4" / "3rdparty",
            package / "staticlib",
        ):
            if extra_dir.is_dir():
                for archive in extra_dir.glob("*"):
                    if archive.is_file() and archive.suffix.lower() in {".a", ".lib"}:
                        dest = pkg_lib / archive.name
                        if not dest.exists():
                            shutil.copy2(archive, dest)

        # Remove unused haar/lbp cascade XML assets installed under etc/ to keep package & cache slim.
        etc_dir = package / "etc"
        if etc_dir.is_dir():
            shutil.rmtree(etc_dir)

        self._check_minimum_package()

    @staticmethod
    def _sort_opencv_libs(libs: list[str]) -> list[str]:
        def rank(name: str) -> tuple[int, str]:
            low = name.lower()
            if "opencv_world" in low:
                return (0, low)
            if "opencv_" in low:
                return (1, low)
            if "png" in low:
                return (3, low)
            if "zlib" in low or low == "z":
                return (4, low)
            return (2, low)

        return sorted(libs, key=rank)

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "baas-opencv")
        self.cpp_info.set_property("cmake_target_name", "BAAS::OpenCV")
        libs = self._sort_opencv_libs(collect_libs(self))
        self.cpp_info.libs = libs
        self.cpp_info.bindirs = ["bin"] if self.options.with_dnn else []
        if not self.options.with_dnn:
            if self.settings.os == "Linux":
                self.cpp_info.system_libs = ["pthread", "dl", "m"]
            elif self.settings.os == "Macos":
                self.cpp_info.system_libs = ["m"]
        if self.options.with_dnn:
            dnn = self.cpp_info.components["dnn"]
            dnn.set_property("cmake_target_name", "BAAS::OpenCVDnn")
            dnn.libs = libs
            dnn.includedirs = ["include"]

    def _cmake_options(self):
        build_key = "opencv_dnn" if self.options.with_dnn else "opencv"
        build = self.conan_data["build"][build_key]
        options = dict(build["cmake_options"])
        if not self.options.with_dnn:
            selected = build.get("cmake_options_by_config", {}).get(str(self.settings.build_type).lower(), {})
            options.update(selected)
        return options

    def _check_minimum_package(self):
        package = Path(self.package_folder)
        if not (package / "include" / "opencv2" / "core.hpp").exists():
            raise ConanException("OpenCV package is missing include/opencv2/core.hpp")
        if self.options.with_dnn and not (package / "include" / "opencv2" / "dnn.hpp").exists():
            raise ConanException("OpenCV DNN package is missing include/opencv2/dnn.hpp")
        if not collect_libs(self):
            raise ConanException("OpenCV package did not produce any library files under lib/")
