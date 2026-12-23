from pathlib import Path

from conan import ConanFile
from conan.tools.files import copy, get


class BAASMcapConan(ConanFile):
    name = "baas-mcap"
    version = "2.2.0"
    license = "MIT"
    package_type = "header-library"

    def package_id(self):
        self.info.clear()

    def source(self):
        source = self.conan_data["sources"][str(self.version)]
        get(self, url=source["url"], sha256=source["sha256"], strip_root=True, destination=self.source_folder)

    def package(self):
        mcap_root = Path(self.source_folder) / "cpp" / "mcap"
        copy(self, "LICENSE", str(mcap_root), str(Path(self.package_folder) / "licenses"))
        copy(self, "*", str(mcap_root / "include" / "mcap"), str(Path(self.package_folder) / "include" / "mcap"))

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "baas-mcap")
        self.cpp_info.set_property("cmake_target_name", "BAAS::MCAP")
        self.cpp_info.defines = ["MCAP_COMPRESSION_NO_LZ4", "MCAP_COMPRESSION_NO_ZSTD"]
        self.cpp_info.bindirs = []
        self.cpp_info.libdirs = []
