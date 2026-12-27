#!/usr/bin/env python3
"""Verify BAAS::AutoFightAuthoringPure and baas_afw_wasm.cpp stay 100% pure for Emscripten WASM."""

import re
import sys
from pathlib import Path


FORBIDDEN_PATTERNS = [
    re.compile(r'#\s*include\s*[<"]filesystem[>"]'),
    re.compile(r'#\s*include\s*[<"]opencv2/'),
    re.compile(r'#\s*include\s*[<"]windows\.h[>"]', re.IGNORECASE),
    re.compile(r'#\s*include\s*[<"]bcrypt\.h[>"]', re.IGNORECASE),
    re.compile(r'#\s*include\s*[<"]httplib\.h[>"]'),
    re.compile(r'#\s*include\s*[<"]BAAS\.h[>"]'),
    re.compile(r'#\s*include\s*[<"]BAASLogger\.h[>"]'),
    re.compile(r'#\s*include\s*[<"](?:log/)?BAASLogSystem\.h[>"]'),
    re.compile(r'#\s*include\s*[<"](?:log/)?BAASModuleLogger\.h[>"]'),
    re.compile(r'#\s*include\s*[<"](?:log/)?BAASLogTypes\.h[>"]'),
    re.compile(r'#\s*include\s*[<"](?:utils/)?BAASTextUtil\.h[>"]'),
    re.compile(r'#\s*include\s*[<"]BAASConfig\.h[>"]'),
]

PURE_FILES = [
    "apps/BAAS/include/module/auto_fight/workflow/AuthoringHash.h",
    "apps/BAAS/src/module/auto_fight/workflow/AuthoringHash.cpp",
    "apps/BAAS/include/module/auto_fight/workflow/Definition.h",
    "apps/BAAS/src/module/auto_fight/workflow/Definition.cpp",
    "apps/BAAS/include/module/auto_fight/workflow/RuleCatalog.h",
    "apps/BAAS/src/module/auto_fight/workflow/RuleCatalog.cpp",
    "apps/BAAS/include/module/auto_fight/workflow/SchemaService.h",
    "apps/BAAS/src/module/auto_fight/workflow/SchemaService.cpp",
    "apps/BAAS/include/module/auto_fight/authoring/Operation.h",
    "apps/BAAS/include/module/auto_fight/authoring/OperationCodec.h",
    "apps/BAAS/src/module/auto_fight/authoring/OperationCodec.cpp",
    "apps/BAAS/include/module/auto_fight/authoring/EditableWorkflow.h",
    "apps/BAAS/src/module/auto_fight/authoring/EditableWorkflow.cpp",
    "apps/BAAS/include/module/auto_fight/authoring/DomainDiff.h",
    "apps/BAAS/src/module/auto_fight/authoring/DomainDiff.cpp",
    "apps/BAAS/include/module/auto_fight/authoring/BatchExecutor.h",
    "apps/BAAS/src/module/auto_fight/authoring/BatchExecutor.cpp",
    "apps/BAAS/include/module/auto_fight/authoring/AuthoringService.h",
    "apps/BAAS/src/module/auto_fight/authoring/AuthoringService.cpp",
    "apps/BAAS/wasm/baas_afw_wasm.h",
    "apps/BAAS/wasm/baas_afw_wasm.cpp",
]


def main():
    root = Path(sys.argv[1]).resolve()
    for rel in PURE_FILES:
        path = root / rel
        assert path.is_file(), f"Missing pure authoring/WASM file: {rel}"
        text = path.read_text(encoding="utf-8")
        assert "#pragma once" not in text, f"#pragma once forbidden in {rel}"
        for pat in FORBIDDEN_PATTERNS:
            match = pat.search(text)
            assert match is None, f"Forbidden non-WASM include '{match.group(0)}' found in {rel}"

    platform_cmake = (root / "cmake/platform.cmake").read_text(encoding="utf-8")
    assert 'CMAKE_SYSTEM_NAME STREQUAL "Emscripten"' in platform_cmake, "Emscripten detection missing in platform.cmake"
    print("Pure Authoring + WASM C ABI dependency boundary verified.")


if __name__ == "__main__":
    main()
