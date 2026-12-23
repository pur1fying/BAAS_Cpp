from pathlib import Path

from conan import ConanFile
from conan.tools.cmake import CMake, CMakeToolchain, cmake_layout
from conan.tools.files import copy, get, rmdir
from conan.tools.microsoft import is_msvc


class BAASProtobufConan(ConanFile):
    name = "baas-protobuf"
    version = "3.21.12"
    license = "BSD-3-Clause"
    package_type = "static-library"
    settings = "os", "arch", "compiler", "build_type"

    def layout(self):
        cmake_layout(self, src_folder="src")

    def source(self):
        source = self.conan_data["sources"][str(self.version)]
        get(self, url=source["url"], sha256=source["sha256"], strip_root=True, destination=self.source_folder)

    def generate(self):
        tc = CMakeToolchain(self)
        tc.cache_variables["CMAKE_POLICY_VERSION_MINIMUM"] = "3.5"
        for key, value in self.conan_data["build"]["cmake_options"].items():
            tc.cache_variables[key] = str(value)
        if is_msvc(self) or (self.settings.compiler == "clang" and self.settings.os == "Windows"):
            runtime = self.settings.get_safe("compiler.runtime")
            if runtime:
                tc.cache_variables["protobuf_MSVC_STATIC_RUNTIME"] = (runtime == "static")
        tc.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def package(self):
        copy(self, "LICENSE", self.source_folder, str(Path(self.package_folder) / "licenses"))
        cmake = CMake(self)
        cmake.install()
        rmdir(self, str(Path(self.package_folder) / "lib" / "pkgconfig"))
        rmdir(self, str(Path(self.package_folder) / "lib" / "cmake"))

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "baas-protobuf")
        self.cpp_info.set_property("cmake_target_name", "BAAS::Protobuf")
        self.cpp_info.includedirs = ["include"]
        self.cpp_info.bindirs = ["bin"]

        is_win_msvc = is_msvc(self) or (self.settings.compiler == "clang" and self.settings.os == "Windows")
        lib_prefix = "lib" if is_win_msvc else ""
        lib_suffix = "d" if str(self.settings.build_type) == "Debug" else ""
        self.cpp_info.libs = [f"{lib_prefix}protobuf{lib_suffix}"]
        if self.settings.os in ["Linux", "FreeBSD"]:
            self.cpp_info.system_libs = ["m", "pthread"]
