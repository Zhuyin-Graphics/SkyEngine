"""Blind Stage B asset pipeline contract, Shipping hygiene parity, and live AssetTool CLI tests.

Covers:
1. CMake & source decoupling boundaries:
   - tools/asset_tool/CMakeLists.txt links strictly Framework (no Aurora/Content static libs)
   - Zero #include <aurora/...> or #include <content/...> under tools/asset_tool/
   - Aurora.ShaderSchema.Static isolation and Aurora.Assets.Static linkage
   - Zero hardcoded plugins/jolt license fallback in PackageCommand.cpp; declarative plugins/jolt/plugin.json
   - Zero hardcoded Shipping module regexes in engine/templates/game/native/CMakeLists.txt
   - In-process StageProjectShaderSources in SandboxModule.cpp (zero package_project.py stage-shaders subprocess)
2. Single-source Shipping hygiene parity across configs/modules.json, module_manifests.py --check,
   package_gates.py, ShippingHygieneGenerated.h, and cmake/shipping_hygiene_generated.cmake
   (including TexComp.BC and TexComp.ASTC across Python, C++, and CMake)
3. Live AssetTool CLI tests (cleanly skipped when AssetTool binary is not built):
   - Metadata-driven plugin license staging (real Jolt, custom engine/project plugins, disabled plugins, fail-closed errors)
   - AssetTool audit --shipping blocking TexComp.BC / TexComp.ASTC binaries and modules_game.json entries
   - AssetTool stage-shaders CLI (canonical staging, CRLF->LF, stale retirement, unrelated preservation, fail-closed)
   - Dynamic/static Aurora.Metadata & Content.Metadata hook execution in --emit-shader-usage, pack, and audit
"""

import importlib.util
import inspect
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
import zlib


TESTS_DIR = Path(__file__).resolve().parent
ROOT = TESTS_DIR.parents[1]
sys.path.insert(0, str(TESTS_DIR))
sys.path.insert(0, str(ROOT / "python"))

import package_gates as pg
from asset_product_test_helpers import (
    SKYPGK2_HEADER,
    SKYPGK2_MAGIC,
    asset_catalog_bytes,
    default_shader_environment,
    empty_shader_index_bytes,
    find_asset_tool,
    write_valid_shader_distribution,
    write_world_product,
)

_MANIFEST_SPEC = importlib.util.spec_from_file_location("module_manifests", ROOT / "python/module_manifests.py")
MODULE_MANIFESTS = importlib.util.module_from_spec(_MANIFEST_SPEC)
_MANIFEST_SPEC.loader.exec_module(MODULE_MANIFESTS)


def _strip_cmake_comments(text):
    lines = []
    for line in text.splitlines():
        idx = line.find("#")
        lines.append(line[:idx] if idx >= 0 else line)
    return "\n".join(lines)


def _strip_cpp_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def _split_cmake_list(text):
    return [item.strip() for item in text.strip().split(";") if item.strip()]


def _extract_target_links(raw_links):
    tokens = set()
    for item in _split_cmake_list(raw_links):
        cleaned = re.sub(r"\$<[^:>]+:([^>]+)>", r"\1", item)
        for part in cleaned.split(";"):
            part = part.strip()
            if part and not part.startswith("$<"):
                tokens.add(part)
    return tokens


def _extract_cmake_library_block(cmake_text, target_name):
    cleaned = _strip_cmake_comments(cmake_text)
    pattern = re.compile(r"sky_add_library\s*\(\s*TARGET\s+" + re.escape(target_name) + r"\b")
    match = pattern.search(cleaned)
    if not match:
        return ""
    start = match.end()
    depth = 1
    pos = start
    while pos < len(cleaned) and depth > 0:
        ch = cleaned[pos]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        pos += 1
    return cleaned[start : pos - 1] if depth == 0 else ""


def _build_skypgk2_volume(entries, package_id=0x2233445566778899):
    alignment = 16
    buf = bytearray(SKYPGK2_HEADER.size)
    toc = bytearray()
    ordered = sorted(entries.items(), key=lambda item: item[0])
    for rel, payload in ordered:
        pad = (-len(buf)) % alignment
        if pad:
            buf.extend(b"\x00" * pad)
        offset = len(buf)
        buf.extend(payload)
        rel_bytes = rel.encode("utf-8")
        crc = zlib.crc32(payload) & 0xFFFFFFFF
        toc.extend(struct.pack("<H", len(rel_bytes)))
        toc.extend(rel_bytes)
        toc.extend(struct.pack("<QQQBII", offset, len(payload), len(payload), 0, crc, alignment))
    toc_offset = len(buf)
    buf.extend(toc)
    toc_crc = zlib.crc32(toc) & 0xFFFFFFFF
    buf[:SKYPGK2_HEADER.size] = SKYPGK2_HEADER.pack(
        SKYPGK2_MAGIC, 2, package_id, 1, 1, len(ordered), toc_offset, len(toc), toc_crc
    )
    return bytes(buf)


def _write_pkg_package(dest_dir, extra_entries=None, modules_json=None):
    dest = Path(dest_dir)
    dest.mkdir(parents=True, exist_ok=True)
    dist = {
        "distribution": "shipping",
        "formatVersion": 2,
        "platform": "windows",
        "targets": ["vulkan"],
        "environments": {"vulkan": default_shader_environment("windows", "vulkan")},
    }
    entries = {
        "configs/modules_game.json": (modules_json or '{"modules": []}\n').encode("utf-8"),
        "products/catalog.bin": asset_catalog_bytes([]),
        "products/shaders/distribution.json": (json.dumps(dist, indent=2) + "\n").encode("utf-8"),
        "products/shaders/vulkan/index.bin": empty_shader_index_bytes(),
    }
    if extra_entries:
        entries.update(extra_entries)
    package_id = 0x1122334455667788
    pkg_bytes = _build_skypgk2_volume(entries, package_id=package_id)
    (dest / "base001.pkg").write_bytes(pkg_bytes)
    meta = {
        "formatVersion": 2,
        "packageId": "StageBGame",
        "groups": [
            {
                "name": "base",
                "packageId": f"{package_id:016x}",
                "volumeCount": 1,
                "volumes": [{"index": 1, "file": "base001.pkg", "size": len(pkg_bytes)}],
            }
        ],
    }
    meta_bytes = (json.dumps(meta, indent=2) + "\n").encode("utf-8")
    (dest / pg.PKG_META_NAME).write_bytes(meta_bytes)
    return meta_bytes, pkg_bytes


def _write_loose_package(dest_dir, extra_entries=None, modules_json=None):
    dest = Path(dest_dir)
    (dest / "configs").mkdir(parents=True, exist_ok=True)
    (dest / "products").mkdir(parents=True, exist_ok=True)
    (dest / "configs/modules_game.json").write_text(modules_json or '{"modules": []}\n', encoding="utf-8")
    (dest / "products/catalog.bin").write_bytes(asset_catalog_bytes([]))
    write_valid_shader_distribution(dest / "products/shaders", "windows", ["vulkan"], "shipping")
    if extra_entries:
        for rel, payload in extra_entries.items():
            target = dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(payload)


def _call_compute_shipping_hygiene(modules_doc):
    fn = getattr(MODULE_MANIFESTS, "compute_shipping_hygiene", None)
    if fn is None:
        return None
    sig = inspect.signature(fn)
    params = list(sig.parameters.values())
    if not params:
        return fn()
    return fn(modules_doc)


class StageBCmakeAndSourceBoundaryBlindTest(unittest.TestCase):
    def test_asset_tool_cmake_links_only_framework_and_zero_domain_includes(self):
        cmake_path = ROOT / "tools/asset_tool/CMakeLists.txt"
        cmake_text = _strip_cmake_comments(cmake_path.read_text(encoding="utf-8"))

        self.assertIn("Framework", cmake_text)
        for forbidden_lib in (
            "Aurora.Pipeline.Static",
            "Aurora.Core.Static",
            "Aurora.Assets.Static",
            "Content.Assets.Static",
        ):
            self.assertNotIn(
                forbidden_lib,
                cmake_text,
                f"tools/asset_tool/CMakeLists.txt must not link {forbidden_lib}",
            )

        include_re = re.compile(r'^\s*#\s*include\s*[<"]\s*(aurora|content)/', flags=re.MULTILINE)
        tool_dir = ROOT / "tools/asset_tool"
        checked_files = 0
        for path in sorted(tool_dir.rglob("*")):
            if path.is_file() and path.suffix.lower() in {".h", ".hpp", ".c", ".cc", ".cpp", ".cxx"}:
                checked_files += 1
                stripped = _strip_cpp_comments(path.read_text(encoding="utf-8"))
                match = include_re.search(stripped)
                self.assertIsNone(
                    match,
                    f"Forbidden domain include in {path.relative_to(ROOT)}: {match.group(0) if match else ''}",
                )
        self.assertGreater(checked_files, 0, "Expected C/C++ files under tools/asset_tool/")

    def test_domain_agnostic_extension_registries_and_zero_legacy_hooks_or_domain_emitters(self):
        ext_hdr = ROOT / "engine/framework/include/framework/asset/AssetToolExtensions.h"
        self.assertTrue(ext_hdr.is_file(), "AssetToolExtensions.h must exist in Framework")
        ext_text = ext_hdr.read_bytes().decode("ascii")
        ext_stripped = _strip_cpp_comments(ext_text)
        for symbol in (
            "IAssetToolCommand",
            "AssetToolCommandRegistry",
            "IPackageContributor",
            "PackageContributorRegistry",
        ):
            self.assertIn(symbol, ext_stripped)
        self.assertIsNone(
            re.search(r"shader|scene", ext_stripped, flags=re.IGNORECASE),
            "AssetToolExtensions.h must contain zero Shader or Scene domain types or identifiers",
        )

        # Legacy domain-named hook files and AssetTool ShaderUsageEmitter must be deleted.
        for obsolete in (
            "engine/framework/include/framework/asset/AssetPackagingHooks.h",
            "engine/framework/src/asset/AssetPackagingHooks.cpp",
            "engine/aurora/adaptor/include/aurora/adaptor/assets/AuroraShaderPackagingHook.h",
            "engine/aurora/adaptor/src/assets/AuroraShaderPackagingHook.cpp",
            "engine/content/assets/include/content/assets/ContentScenePackagingHook.h",
            "engine/content/assets/src/ContentScenePackagingHook.cpp",
            "tools/asset_tool/ShaderUsageEmitter.h",
            "tools/asset_tool/ShaderUsageEmitter.cpp",
        ):
            self.assertFalse((ROOT / obsolete).exists(), f"Obsolete Stage B file must be removed: {obsolete}")

        # Domain extension headers must live in Aurora and Content respectively.
        self.assertTrue(
            (ROOT / "engine/aurora/adaptor/include/aurora/adaptor/assets/AuroraAssetToolExtensions.h").is_file(),
            "AuroraAssetToolExtensions.h must exist in Aurora.Assets.Static",
        )
        self.assertTrue(
            (ROOT / "engine/content/assets/include/content/assets/ContentAssetToolExtensions.h").is_file(),
            "ContentAssetToolExtensions.h must exist in Content.Assets.Static",
        )

        # tools/asset_tool/main.cpp must not hardcode RunSceneExport or EmitShaderUsage.
        main_cpp = _strip_cpp_comments((ROOT / "tools/asset_tool/main.cpp").read_text(encoding="utf-8"))
        self.assertNotIn("RunSceneExport", main_cpp)
        self.assertNotIn("EmitShaderUsage", main_cpp)

    def test_aurora_shader_schema_split_and_assets_isolation(self):
        core_cmake = (ROOT / "engine/aurora/core/CMakeLists.txt").read_text(encoding="utf-8")
        schema_block = _extract_cmake_library_block(core_cmake, "Aurora.ShaderSchema.Static")
        self.assertTrue(schema_block, "Aurora.ShaderSchema.Static target must be defined in engine/aurora/core/CMakeLists.txt")
        self.assertIn("STATIC", schema_block)

        for forbidden in ("Aurora.RHI.Static", "Aurora.FrameBackend.Static", "Aurora.Pipeline.Static", "Aurora.Core.Static"):
            self.assertNotIn(
                forbidden,
                schema_block,
                f"Aurora.ShaderSchema.Static must not link {forbidden}",
            )
        for required in ("Core", "Aurora.ResourceData.Static", "Aurora.RHI.Data.Static", "3rdParty::rapidjson"):
            self.assertIn(required, schema_block, f"Aurora.ShaderSchema.Static must link {required}")

        expected_schema_tus = (
            "ShaderRef.cpp",
            "ShaderVariant.cpp",
            "ShaderSourceBundle.cpp",
            "ShaderCompanion.cpp",
            "ShaderDistribution.cpp",
            "ShaderCacheCodec.cpp",
            "ShaderCacheStore.cpp",
            "ShaderFileSystem.cpp",
            "ShaderUsage.cpp",
            "GlobalVariantLayout.cpp",
        )
        cleaned_core = _strip_cmake_comments(core_cmake)
        for tu in expected_schema_tus:
            self.assertIn(tu, cleaned_core, f"Expected {tu} to be partitioned into Aurora.ShaderSchema.Static")

        core_block = _extract_cmake_library_block(core_cmake, "Aurora.Core.Static")
        self.assertIn("Aurora.ShaderSchema.Static", core_block, "Aurora.Core.Static must link Aurora.ShaderSchema.Static")

        # Configure engine/aurora/adaptor in isolation with stub targets to verify real evaluated LINK_LIBRARIES.
        with tempfile.TemporaryDirectory(prefix="sky-stageb-adaptor-cmake-") as tmp:
            src = Path(tmp).resolve()
            build = src / "build"
            (src / "CMakeLists.txt").write_text(
                f'''cmake_minimum_required(VERSION 3.19)
project(StageBAdaptorBoundary LANGUAGES CXX)
set(ENGINE_ROOT "{ROOT.as_posix()}")
set(SKY_BUILD_TEST OFF)
include("{ROOT.as_posix()}/cmake/functions.cmake")
foreach(dep Core Framework Aurora.ResourceData.Static Aurora.RHI.Data.Static Aurora.ShaderSchema.Static
            Aurora.WorldBridge.Interface Aurora.Core.Static Aurora.Pipeline.Static Aurora.RHI.Static
            Aurora.FrameBackend.Static)
    add_library(${{dep}} INTERFACE)
endforeach()
add_subdirectory("{ROOT.as_posix()}/engine/aurora/adaptor" adaptor)
get_target_property(assets_links Aurora.Assets.Static LINK_LIBRARIES)
file(WRITE "${{CMAKE_BINARY_DIR}}/assets_links.txt" "${{assets_links}}")
''',
                encoding="utf-8",
            )
            res = subprocess.run(
                ["cmake", "-S", str(src), "-B", str(build)],
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            links = _extract_target_links((build / "assets_links.txt").read_text(encoding="utf-8"))
            self.assertIn("Aurora.ShaderSchema.Static", links)
            for forbidden in ("Aurora.Core.Static", "Aurora.Pipeline.Static", "Aurora.RHI.Static", "Aurora.FrameBackend.Static"):
                self.assertNotIn(forbidden, links, f"Aurora.Assets.Static must not link {forbidden}")

    def test_package_command_removes_hardcoded_jolt_and_jolt_plugin_declares_license(self):
        pkg_cmd_text = _strip_cpp_comments((ROOT / "tools/asset_tool/PackageCommand.cpp").read_text(encoding="utf-8"))
        self.assertNotIn("plugins/jolt", pkg_cmd_text)
        self.assertNotIn("Jolt.txt", pkg_cmd_text)
        self.assertNotRegex(pkg_cmd_text, r'"jolt"', "PackageCommand.cpp must not hardcode jolt plugin")

        jolt_json_path = ROOT / "plugins/jolt/plugin.json"
        jolt_doc = json.loads(jolt_json_path.read_text(encoding="utf-8"))
        licenses = jolt_doc.get("licenses")
        self.assertIsInstance(licenses, list, "plugins/jolt/plugin.json must declare a licenses array")
        self.assertIn({"source": "LICENSE.txt", "target": "Jolt.txt"}, licenses)
        self.assertTrue((ROOT / "plugins/jolt/LICENSE.txt").is_file())

    def test_game_native_cmake_uses_generated_shipping_hygiene_variables(self):
        functions_cmake = _strip_cmake_comments((ROOT / "cmake/functions.cmake").read_text(encoding="utf-8"))
        self.assertIn("shipping_hygiene_generated.cmake", functions_cmake)

        template_cmake = _strip_cmake_comments(
            (ROOT / "engine/templates/game/native/CMakeLists.txt").read_text(encoding="utf-8")
        )
        self.assertIn("SKY_SHIPPING_FORBIDDEN_MODULE_REGEX", template_cmake)
        self.assertIn("SKY_SHIPPING_FORBIDDEN_3RD_TARGETS", template_cmake)
        self.assertNotRegex(
            template_cmake,
            r"Aurora\\\.ShaderCompiler|Aurora\\\.Cook",
            "engine/templates/game/native/CMakeLists.txt must not hardcode module blacklist regexes",
        )

    def test_sandbox_module_uses_in_process_shader_stager_without_python_subprocess(self):
        sandbox_hdr = (ROOT / "engine/sandbox/module/include/editor/sandbox/SandboxModule.h").read_text(encoding="utf-8")
        self.assertIn("StageProjectShaderBundle", sandbox_hdr)

        sandbox_cpp = _strip_cpp_comments(
            (ROOT / "engine/sandbox/module/src/SandboxModule.cpp").read_text(encoding="utf-8")
        )
        self.assertIn("StageProjectShaderSources", sandbox_cpp)
        self.assertNotIn("stage-shaders", sandbox_cpp)


class StageBSingleSourceShippingHygieneParityBlindTest(unittest.TestCase):
    def test_modules_json_shipping_policy_and_module_manifests_check(self):
        modules_doc = json.loads((ROOT / "configs/modules.json").read_text(encoding="utf-8"))
        policy = modules_doc.get("shippingPolicy")
        self.assertIsInstance(policy, dict, "configs/modules.json must define shippingPolicy")
        for key in (
            "forbiddenRoles",
            "forbiddenModulePrefixes",
            "forbiddenModuleSuffixes",
            "forbiddenModuleContains",
            "forbiddenExtraModules",
            "forbiddenThirdPartyBinaryPrefixes",
            "forbiddenTools",
            "devOnlyConfigs",
            "forbiddenScopedManifests",
            "harmonyOsExtraLibExcludes",
        ):
            self.assertIn(key, policy, f"shippingPolicy missing required key: {key}")

        self.assertEqual(
            set(policy["forbiddenRoles"]),
            {"develop_runtime", "builder", "editor", "exporter"},
        )

        check = subprocess.run(
            [sys.executable, str(ROOT / "python/module_manifests.py"), "--check"],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(check.returncode, 0, check.stdout + check.stderr)

    def test_python_cpp_and_cmake_shipping_hygiene_exact_parity_across_all_modules(self):
        modules_doc = json.loads((ROOT / "configs/modules.json").read_text(encoding="utf-8"))
        policy = modules_doc["shippingPolicy"]
        forbidden_roles = set(policy["forbiddenRoles"])

        hygiene = _call_compute_shipping_hygiene(modules_doc)
        self.assertIsNotNone(hygiene, "module_manifests.py must expose compute_shipping_hygiene()")

        expected_forbidden = set()
        expected_allowed = set()
        for entry in modules_doc["modules"]:
            name = entry["name"]
            roles = set(entry.get("roles", []))
            if roles & forbidden_roles:
                expected_forbidden.add(name)
            elif roles <= {"metadata", "runtime"}:
                expected_allowed.add(name)

        # Explicitly verify TexComp.BC, TexComp.ASTC, and key forbidden modules are present.
        for must_forbid in (
            "TexComp.BC",
            "TexComp.ASTC",
            "Aurora.ShaderCompiler",
            "Aurora.Cook",
            "SkyUsd.Metadata",
            "SkyUsd.Exporter",
            "SkyUsd.Editor",
            "McpModule",
            "McpEditorModule",
            "SandboxModule",
        ):
            self.assertIn(must_forbid, expected_forbidden)

        # 1. Python package_gates.py parity on every module, user assets, and delivery gates.
        for mod in sorted(expected_forbidden):
            with self.subTest(python_forbidden_module=mod):
                for rel in (f"{mod}.dll", f"lib{mod}.so", f"lib{mod}.so.1", f"lib{mod}.dylib"):
                    self.assertTrue(pg.is_forbidden_shipping_path(rel), f"package_gates must block {rel}")

        for mod in sorted(expected_allowed):
            with self.subTest(python_allowed_module=mod):
                for rel in (f"{mod}.dll", f"lib{mod}.so", f"lib{mod}.dylib"):
                    self.assertFalse(pg.is_forbidden_shipping_path(rel), f"package_gates must allow {rel}")

        for user_asset in (
            "assets/ui/modules.json",
            "assets/scenes/sandbox.world",
            "assets/textures/mcp_logo.png",
            "configs/modules_game.json",
            "configs/licenses/Jolt.txt",
            "DemoGame.exe",
        ):
            self.assertFalse(pg.is_forbidden_shipping_path(user_asset), f"Must allow user/runtime asset: {user_asset}")

        # Verify HarmonyOS excludes cover TexComp.BC and TexComp.ASTC and HarmonyOS HAP gate catches them.
        harmony_excludes_lower = [item.lower() for item in pg.HARMONYOS_SHIPPING_LIB_EXCLUDES]
        self.assertTrue(harmony_excludes_lower, "HARMONYOS_SHIPPING_LIB_EXCLUDES must be non-empty")
        for must_exclude in ("texcomp.bc", "texcomp.astc", "aurora.shadercompiler", "aurora.cook"):
            self.assertTrue(
                any(must_exclude in entry for entry in harmony_excludes_lower),
                f"HARMONYOS_SHIPPING_LIB_EXCLUDES missing {must_exclude}",
            )

        with tempfile.TemporaryDirectory(prefix="sky-stageb-gates-") as tmp:
            root = Path(tmp)
            meta_bytes, pkg_bytes = _write_pkg_package(root / "clean_pkg")
            elf = b"\x7fELF\x02\x01" + bytes(12) + (183).to_bytes(2, "little")
            for bad_lib in ("libTexComp.BC.so", "libTexComp.ASTC.so"):
                hap = root / f"leak_{bad_lib}.hap"
                with zipfile.ZipFile(hap, "w", compression=zipfile.ZIP_STORED) as zf:
                    zf.writestr("libs/arm64-v8a/libDemo.so", elf)
                    zf.writestr("libs/arm64-v8a/libc++_shared.so", elf)
                    zf.writestr(f"libs/arm64-v8a/{bad_lib}", elf)
                    zf.writestr("resources/rawfile/package.meta", meta_bytes)
                    zf.writestr("resources/rawfile/base001.pkg", pkg_bytes)
                with self.assertRaisesRegex(SystemExit, "forbidden shipping artifact"):
                    pg.validate_harmonyos_hap(hap, "Demo", ["arm64-v8a"], pkg_mode=True, shipping=True)

        # 2. Generated C++ ShippingHygieneGenerated.h parity & ASCII invariant.
        cpp_header_path = ROOT / "engine/framework/include/framework/application/ShippingHygieneGenerated.h"
        self.assertTrue(cpp_header_path.is_file(), "ShippingHygieneGenerated.h must exist")
        cpp_raw = cpp_header_path.read_bytes()
        cpp_text = cpp_raw.decode("ascii")  # enforces ASCII-only C++ header invariant
        for helper in (
            "IsForbiddenShippingModule",
            "IsShippingDevOnlyConfig",
            "IsForbiddenBinaryStem",
            "IsForbiddenExtensionlessTool",
            "IsForbiddenScopedConfigOrManifest",
        ):
            self.assertIn(helper, cpp_text)
        cpp_lower = cpp_text.lower()
        for mod in ("texcomp.bc", "texcomp.astc", "aurora.shadercompiler", "aurora.cook", "skyusd.exporter", "mcpmodule", "sandboxmodule"):
            self.assertIn(mod, cpp_lower, f"ShippingHygieneGenerated.h must reference {mod}")

        # 3. Generated CMake shipping_hygiene_generated.cmake parity via real cmake -P execution.
        cmake_gen_path = ROOT / "cmake/shipping_hygiene_generated.cmake"
        self.assertTrue(cmake_gen_path.is_file(), "cmake/shipping_hygiene_generated.cmake must exist")
        all_checked_modules = sorted(expected_forbidden | expected_allowed)
        with tempfile.TemporaryDirectory(prefix="sky-stageb-cmake-hygiene-") as tmp:
            script = Path(tmp) / "check_hygiene.cmake"
            out_file = Path(tmp) / "results.txt"
            mods_cmake = ";".join(all_checked_modules)
            script.write_text(
                f'''include("{cmake_gen_path.as_posix()}")
if(NOT SKY_SHIPPING_FORBIDDEN_MODULES)
    message(FATAL_ERROR "SKY_SHIPPING_FORBIDDEN_MODULES is empty")
endif()
if(NOT SKY_SHIPPING_FORBIDDEN_MODULE_REGEX)
    message(FATAL_ERROR "SKY_SHIPPING_FORBIDDEN_MODULE_REGEX is empty")
endif()
if(NOT SKY_SHIPPING_FORBIDDEN_3RD_TARGETS)
    message(FATAL_ERROR "SKY_SHIPPING_FORBIDDEN_3RD_TARGETS is empty")
endif()
set(lines "")
foreach(mod IN ITEMS {mods_cmake})
    if(mod MATCHES "${{SKY_SHIPPING_FORBIDDEN_MODULE_REGEX}}")
        list(APPEND lines "${{mod}}=FORBIDDEN")
    else()
        list(APPEND lines "${{mod}}=ALLOWED")
    endif()
endforeach()
string(REPLACE ";" "\\n" content "${{lines}}")
file(WRITE "{out_file.as_posix()}" "${{content}}\\n")
file(WRITE "{(Path(tmp) / "3rd.txt").as_posix()}" "${{SKY_SHIPPING_FORBIDDEN_3RD_TARGETS}}")
''',
                encoding="utf-8",
            )
            res = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            verdicts = {}
            for line in out_file.read_text(encoding="utf-8").splitlines():
                if "=" in line:
                    k, v = line.split("=", 1)
                    verdicts[k] = v
            for mod in expected_forbidden:
                self.assertEqual(verdicts.get(mod), "FORBIDDEN", f"CMake regex must block {mod}")
            for mod in expected_allowed:
                self.assertEqual(verdicts.get(mod), "ALLOWED", f"CMake regex must allow {mod}")
            third_party = (Path(tmp) / "3rd.txt").read_text(encoding="utf-8").lower()
            self.assertIn("slang", third_party)


class StageBLiveAssetToolBlindTest(unittest.TestCase):
    def _run_tool(self, tool, args):
        return subprocess.run(
            [str(tool.resolve())] + list(args),
            cwd=str(tool.parent),
            capture_output=True,
            text=True,
            timeout=120,
        )

    def _setup_minimal_pack_inputs(self, root):
        engine = root / "engine"
        project = root / "project"
        cooked = project / "Intermediate/cooked/windows"
        (engine / "configs").mkdir(parents=True, exist_ok=True)
        (project / "configs").mkdir(parents=True, exist_ok=True)
        cooked.mkdir(parents=True, exist_ok=True)
        (engine / "configs/modules_game.json").write_text('{"modules": []}\n', encoding="utf-8")
        (cooked / "catalog.bin").write_bytes(asset_catalog_bytes([]))
        return engine, project, cooked

    def test_pack_stages_plugin_licenses_from_metadata_and_skips_disabled(self):
        tool = find_asset_tool(allow_env_override=True, test_case=self)
        with tempfile.TemporaryDirectory(prefix="sky-stageb-licenses-ok-") as tmp:
            root = Path(tmp)
            engine, project, cooked = self._setup_minimal_pack_inputs(root)

            # 1. Real repo Jolt plugin metadata & LICENSE.txt.
            (engine / "plugins/jolt").mkdir(parents=True)
            jolt_license_bytes = (ROOT / "plugins/jolt/LICENSE.txt").read_bytes()
            (engine / "plugins/jolt/LICENSE.txt").write_bytes(jolt_license_bytes)
            (engine / "plugins/jolt/plugin.json").write_bytes((ROOT / "plugins/jolt/plugin.json").read_bytes())

            # 2. Custom engine plugin with nested source notice.
            (engine / "plugins/acme/notices").mkdir(parents=True)
            (engine / "plugins/acme/notices/ACME.txt").write_text("Acme Engine Notice\n", encoding="utf-8")
            (engine / "plugins/acme/plugin.json").write_text(
                json.dumps({"licenses": [{"source": "notices/ACME.txt", "target": "AcmeNotice.txt"}]}),
                encoding="utf-8",
            )

            # 3. Custom project plugin with nested target path under configs/licenses/.
            (project / "plugins/proj_plug").mkdir(parents=True)
            (project / "plugins/proj_plug/LIC.txt").write_text("Project Plugin Notice\n", encoding="utf-8")
            (project / "plugins/proj_plug/plugin.json").write_text(
                json.dumps({"licenses": [{"source": "LIC.txt", "target": "thirdparty/ProjPlug.txt"}]}),
                encoding="utf-8",
            )
            (project / "Demo.skyproj").write_text(json.dumps({"name": "Demo", "plugins": []}), encoding="utf-8")

            out_enabled = root / "out_enabled"
            res = self._run_tool(
                tool,
                [
                    "pack",
                    "--engine", str(engine),
                    "--project", str(project),
                    "--cooked", str(cooked),
                    "--out", str(out_enabled),
                ],
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual((out_enabled / "configs/licenses/Jolt.txt").read_bytes(), jolt_license_bytes)
            self.assertEqual((out_enabled / "configs/licenses/AcmeNotice.txt").read_text(encoding="utf-8"), "Acme Engine Notice\n")
            self.assertEqual(
                (out_enabled / "configs/licenses/thirdparty/ProjPlug.txt").read_text(encoding="utf-8"),
                "Project Plugin Notice\n",
            )

            # 4. Disabling jolt and acme in .skyproj skips their licenses while preserving proj_plug.
            (project / "Demo.skyproj").write_text(
                json.dumps({
                    "name": "Demo",
                    "plugins": [
                        {"id": "jolt", "enabled": False},
                        {"id": "acme", "enabled": False},
                    ],
                }),
                encoding="utf-8",
            )
            out_disabled = root / "out_disabled"
            res_dis = self._run_tool(
                tool,
                [
                    "pack",
                    "--engine", str(engine),
                    "--project", str(project),
                    "--cooked", str(cooked),
                    "--out", str(out_disabled),
                ],
            )
            self.assertEqual(res_dis.returncode, 0, res_dis.stdout + res_dis.stderr)
            self.assertFalse((out_disabled / "configs/licenses/Jolt.txt").exists())
            self.assertFalse((out_disabled / "configs/licenses/AcmeNotice.txt").exists())
            self.assertTrue((out_disabled / "configs/licenses/thirdparty/ProjPlug.txt").is_file())

    def test_pack_rejects_malformed_missing_escaping_symlinked_and_conflicting_licenses(self):
        tool = find_asset_tool(allow_env_override=True, test_case=self)
        with tempfile.TemporaryDirectory(prefix="sky-stageb-licenses-bad-") as tmp:
            root = Path(tmp)
            (root / "outside_secret.txt").write_text("secret\n", encoding="utf-8")

            bad_cases = [
                ("non_array", {"licenses": "not-a-list"}),
                ("missing_fields", {"licenses": [{}]}),
                ("empty_source", {"licenses": [{"source": "", "target": "A.txt"}]}),
                ("empty_target", {"licenses": [{"source": "LIC.txt", "target": ""}]}),
                ("non_string_source", {"licenses": [{"source": 42, "target": "A.txt"}]}),
                ("escaping_source", {"licenses": [{"source": "../../../outside_secret.txt", "target": "A.txt"}]}),
                ("escaping_target", {"licenses": [{"source": "LIC.txt", "target": "../escape.txt"}]}),
                ("missing_source", {"licenses": [{"source": "NO_SUCH_FILE.txt", "target": "A.txt"}]}),
            ]

            for label, payload in bad_cases:
                with self.subTest(bad_license=label):
                    case_root = root / f"case_{label}"
                    engine, project, cooked = self._setup_minimal_pack_inputs(case_root)
                    plug = engine / "plugins/badplug"
                    plug.mkdir(parents=True)
                    (plug / "LIC.txt").write_text("valid text\n", encoding="utf-8")
                    (plug / "plugin.json").write_text(json.dumps(payload), encoding="utf-8")
                    out_dir = case_root / "out"
                    res = self._run_tool(
                        tool,
                        [
                            "pack",
                            "--engine", str(engine),
                            "--project", str(project),
                            "--cooked", str(cooked),
                            "--out", str(out_dir),
                        ],
                    )
                    self.assertNotEqual(res.returncode, 0, f"Case {label} must fail pack closed")

            # Conflicting duplicate targets across two enabled plugins fail closed.
            conflict_root = root / "case_conflict"
            engine, project, cooked = self._setup_minimal_pack_inputs(conflict_root)
            for name, text in (("plug_a", "Notice A\n"), ("plug_b", "Notice B\n")):
                p = engine / "plugins" / name
                p.mkdir(parents=True)
                (p / "LIC.txt").write_text(text, encoding="utf-8")
                (p / "plugin.json").write_text(
                    json.dumps({"licenses": [{"source": "LIC.txt", "target": "Shared.txt"}]}),
                    encoding="utf-8",
                )
            res_conflict = self._run_tool(
                tool,
                [
                    "pack",
                    "--engine", str(engine),
                    "--project", str(project),
                    "--cooked", str(cooked),
                    "--out", str(conflict_root / "out"),
                ],
            )
            self.assertNotEqual(res_conflict.returncode, 0, "Conflicting duplicate license targets must fail closed")

            # Symlinked license source fails closed (skipped cleanly if OS denies symlink creation).
            sym_root = root / "case_symlink"
            engine, project, cooked = self._setup_minimal_pack_inputs(sym_root)
            plug = engine / "plugins/symplug"
            plug.mkdir(parents=True)
            target_file = sym_root / "real_license.txt"
            target_file.write_text("external\n", encoding="utf-8")
            try:
                os.symlink(target_file, plug / "LINK.txt")
            except OSError:
                pass
            else:
                (plug / "plugin.json").write_text(
                    json.dumps({"licenses": [{"source": "LINK.txt", "target": "Sym.txt"}]}),
                    encoding="utf-8",
                )
                res_sym = self._run_tool(
                    tool,
                    [
                        "pack",
                        "--engine", str(engine),
                        "--project", str(project),
                        "--cooked", str(cooked),
                        "--out", str(sym_root / "out"),
                    ],
                )
                self.assertNotEqual(res_sym.returncode, 0, "Symlinked license source must fail closed")

    def test_audit_shipping_blocks_texcomp_bc_and_astc_binaries_and_manifests(self):
        tool = find_asset_tool(allow_env_override=True, test_case=self)
        with tempfile.TemporaryDirectory(prefix="sky-stageb-audit-texcomp-") as tmp:
            root = Path(tmp)

            # Clean runtime/metadata package passes in both loose and pkg modes.
            clean_modules = json.dumps({
                "modules": [
                    {"name": "Aurora.Metadata"},
                    {"name": "Aurora.Render"},
                    {"name": "JoltPhysics.Metadata"},
                    {"name": "JoltPhysicsModule"},
                ]
            })
            for mode, writer in (("loose", _write_loose_package), ("pkg", _write_pkg_package)):
                clean_dir = root / f"clean_{mode}"
                writer(clean_dir, modules_json=clean_modules)
                ok_res = self._run_tool(tool, ["audit", "--package", str(clean_dir), "--shipping"])
                self.assertEqual(ok_res.returncode, 0, ok_res.stdout + ok_res.stderr)

            # TexComp.BC and TexComp.ASTC binaries blocked in both loose and pkg modes.
            forbidden_bins = (
                "TexComp.BC.dll",
                "libTexComp.BC.so",
                "TexComp.ASTC.dll",
                "libTexComp.ASTC.so",
                "libTexComp.ASTC.dylib",
            )
            for mode, writer in (("loose", _write_loose_package), ("pkg", _write_pkg_package)):
                for idx, rel in enumerate(forbidden_bins):
                    with self.subTest(mode=mode, binary=rel):
                        bad_dir = root / f"bad_bin_{mode}_{idx}"
                        writer(bad_dir, extra_entries={rel: b"leaked-texcomp"})
                        res = self._run_tool(tool, ["audit", "--package", str(bad_dir), "--shipping"])
                        self.assertNotEqual(res.returncode, 0, f"audit --shipping ({mode}) must reject {rel}")

            # modules_game.json containing TexComp.BC or TexComp.ASTC blocked in both loose and pkg modes.
            for mode, writer in (("loose", _write_loose_package), ("pkg", _write_pkg_package)):
                for mod in ("TexComp.BC", "TexComp.ASTC"):
                    with self.subTest(mode=mode, manifest_module=mod):
                        bad_dir = root / f"bad_mod_{mode}_{mod}"
                        bad_manifest = json.dumps({"modules": [{"name": "Aurora.Render"}, {"name": mod}]})
                        writer(bad_dir, modules_json=bad_manifest)
                        res = self._run_tool(tool, ["audit", "--package", str(bad_dir), "--shipping"])
                        self.assertNotEqual(res.returncode, 0, f"audit --shipping ({mode}) must reject manifest module {mod}")

    def test_stage_shaders_cli_stages_canonical_retires_stale_and_fails_closed(self):
        tool = find_asset_tool(allow_env_override=True, test_case=self)
        with tempfile.TemporaryDirectory(prefix="sky-stageb-stage-cli-") as tmp:
            root = Path(tmp)
            engine = root / "engine"
            project = root / "project"
            dest = root / "staged_shaders"

            (engine / "engine/aurora/assets/shaders/aurora").mkdir(parents=True)
            (engine / "engine/aurora/assets/shaders/aurora/Core.slang").write_bytes(b"// core\r\n")
            (engine / "engine/aurora/resources.json").write_text(
                json.dumps({"resources": {"owner": "aurora", "roots": [{"kind": "shader", "path": "assets/shaders"}]}}),
                encoding="utf-8",
            )

            (project / "mod_game/assets/shaders/game").mkdir(parents=True)
            (project / "mod_game/assets/shaders/game/Toon.slang").write_bytes(b"// toon\r\n")
            (project / "mod_game/resources.json").write_text(
                json.dumps({
                    "resources": {
                        "owner": "game",
                        "roots": [{"kind": "shader", "path": "assets/shaders", "dependencies": ["aurora"]}],
                    }
                }),
                encoding="utf-8",
            )

            (project / "mod_extra/assets/shaders/extra").mkdir(parents=True)
            (project / "mod_extra/assets/shaders/extra/Spark.slang").write_bytes(b"// spark\r\n")
            (project / "mod_extra/resources.json").write_text(
                json.dumps({
                    "resources": {
                        "owner": "extra",
                        "roots": [{"kind": "shader", "path": "assets/shaders", "dependencies": ["aurora"]}],
                    }
                }),
                encoding="utf-8",
            )

            (project / "Demo.skyproj").write_text(
                json.dumps({
                    "name": "Demo",
                    "resourceModules": ["mod_game/resources.json", "mod_extra/resources.json"],
                }),
                encoding="utf-8",
            )

            res = self._run_tool(
                tool,
                [
                    "stage-shaders",
                    "--engine", str(engine),
                    "--project", str(project),
                    "--destination", str(dest),
                ],
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual((dest / "aurora/Core.slang").read_bytes(), b"// core\n")
            self.assertEqual((dest / "game/Toon.slang").read_bytes(), b"// toon\n")
            self.assertEqual((dest / "extra/Spark.slang").read_bytes(), b"// spark\n")
            manifest = json.loads((dest / "shader-sources.json").read_text(encoding="utf-8"))
            self.assertEqual(manifest["version"], 1)
            self.assertEqual([m["owner"] for m in manifest["modules"]], ["aurora", "extra", "game"])

            # Retire mod_extra while preserving an unrelated file in destination.
            (dest / "unrelated.note").write_text("preserve-me", encoding="utf-8")
            (project / "Demo.skyproj").write_text(
                json.dumps({"name": "Demo", "resourceModules": ["mod_game/resources.json"]}),
                encoding="utf-8",
            )
            res2 = self._run_tool(
                tool,
                [
                    "stage-shaders",
                    "--engine", str(engine),
                    "--project", str(project),
                    "--destination", str(dest),
                ],
            )
            self.assertEqual(res2.returncode, 0, res2.stdout + res2.stderr)
            self.assertFalse((dest / "extra/Spark.slang").exists())
            self.assertEqual((dest / "unrelated.note").read_text(encoding="utf-8"), "preserve-me")
            manifest_before_fail = (dest / "shader-sources.json").read_bytes()

            # Invalid shader module (.h header) fails closed and leaves previous destination intact.
            (project / "mod_bad/assets/shaders/bad").mkdir(parents=True)
            (project / "mod_bad/assets/shaders/bad/Bad.h").write_text("struct Bad {};\n", encoding="utf-8")
            (project / "mod_bad/resources.json").write_text(
                json.dumps({"resources": {"owner": "bad", "roots": [{"kind": "shader", "path": "assets/shaders"}]}}),
                encoding="utf-8",
            )
            (project / "Demo.skyproj").write_text(
                json.dumps({
                    "name": "Demo",
                    "resourceModules": ["mod_game/resources.json", "mod_bad/resources.json"],
                }),
                encoding="utf-8",
            )
            res_bad = self._run_tool(
                tool,
                [
                    "stage-shaders",
                    "--engine", str(engine),
                    "--project", str(project),
                    "--destination", str(dest),
                ],
            )
            self.assertNotEqual(res_bad.returncode, 0, "Invalid shader module must fail stage-shaders closed")
            self.assertEqual((dest / "shader-sources.json").read_bytes(), manifest_before_fail)
            self.assertFalse((dest / "bad").exists())

    def test_metadata_hooks_execute_end_to_end_across_emit_pack_and_audit(self):
        tool = find_asset_tool(allow_env_override=True, test_case=self)
        with tempfile.TemporaryDirectory(prefix="sky-stageb-hooks-e2e-") as tmp:
            root = Path(tmp)
            project = root / "HookDemo"
            (project / "configs").mkdir(parents=True)
            (project / "assets/scenes/layers/main").mkdir(parents=True)
            (project / "HookDemo.skyproj").write_text(
                json.dumps({"name": "HookDemo", "defaultScene": "scenes/main.world", "plugins": []}),
                encoding="utf-8",
            )
            (project / "configs/modules_game.json").write_text('{"modules": []}\n', encoding="utf-8")
            (project / "assets/scenes/main.world").write_text('{"actors": []}\n', encoding="utf-8")
            (project / "assets/scenes/layers/main/base.layer.world").write_text('{"skySceneVersion": 1}\n', encoding="utf-8")

            # 1. Stage real engine shaders using AssetTool stage-shaders, then emit usage via Aurora.Metadata hook.
            sources_dir = root / "shader_sources"
            stage_res = self._run_tool(
                tool,
                [
                    "stage-shaders",
                    "--engine", str(ROOT),
                    "--project", str(project),
                    "--destination", str(sources_dir),
                ],
            )
            self.assertEqual(stage_res.returncode, 0, stage_res.stdout + stage_res.stderr)

            cooked_dir = root / "cooked"
            cooked_dir.mkdir(parents=True)
            world_entry = write_world_product(cooked_dir, "scenes/main.world")
            (cooked_dir / "catalog.bin").write_bytes(asset_catalog_bytes([world_entry]))

            usage_out = root / "usage.json"
            dist_out = root / "dist.json"
            emit_res = self._run_tool(
                tool,
                [
                    "--emit-shader-usage", str(usage_out),
                    "--distribution-out", str(dist_out),
                    "--project", str(project),
                    "--engine", str(ROOT),
                    "--cooked", str(cooked_dir),
                    "--shader-sources", str(sources_dir),
                    "--platform", "windows",
                    "--shader-target", "vulkan",
                ],
            )
            self.assertEqual(emit_res.returncode, 0, emit_res.stdout + emit_res.stderr)
            usage_doc = json.loads(usage_out.read_text(encoding="utf-8"))
            self.assertEqual(usage_doc["formatVersion"], 3)
            self.assertTrue(usage_doc["entries"])
            dist_doc = json.loads(dist_out.read_text(encoding="utf-8"))
            self.assertEqual(dist_doc["formatVersion"], 2)
            self.assertEqual(dist_doc["platform"], "windows")

            # 2. Pack with valid shaders (Aurora.Metadata ValidateShaderDistribution + Content.Metadata hook).
            shaders_dir = root / "shaders_out"
            write_valid_shader_distribution(shaders_dir, "windows", ["vulkan"], "shipping")
            pkg_out = root / "packaged"
            pack_res = self._run_tool(
                tool,
                [
                    "pack",
                    "--engine", str(ROOT),
                    "--project", str(project),
                    "--cooked", str(cooked_dir),
                    "--shaders", str(shaders_dir),
                    "--platform", "windows",
                    "--out", str(pkg_out),
                ],
            )
            self.assertEqual(pack_res.returncode, 0, pack_res.stdout + pack_res.stderr)
            self.assertTrue((pkg_out / "products/shaders/vulkan/index.bin").is_file())

            # 3. Audit --shipping passes on valid packed output and fails closed if shader index is corrupted.
            audit_ok = self._run_tool(tool, ["audit", "--package", str(pkg_out), "--shipping"])
            self.assertEqual(audit_ok.returncode, 0, audit_ok.stdout + audit_ok.stderr)

            (pkg_out / "products/shaders/vulkan/index.bin").write_bytes(b"\x01\x00")
            audit_bad = self._run_tool(tool, ["audit", "--package", str(pkg_out), "--shipping"])
            self.assertNotEqual(audit_bad.returncode, 0, "Corrupt shader index.bin must fail audit --shipping")

    def test_unknown_cli_flags_rejected_fail_closed(self):
        tool = find_asset_tool(allow_env_override=True, test_case=self)
        with tempfile.TemporaryDirectory(prefix="sky-stageb-unknown-flags-") as tmp:
            root = Path(tmp)
            cases = [
                ["--nonexistent-stage-b-flag"],
                ["--emit-shader-usage", str(root / "u.json"), "--bogus-stage-b-flag"],
                ["--export-scene", str(root / "a.world"), "--output", str(root / "a.usda"), "--bogus-stage-b-flag"],
            ]
            for args in cases:
                with self.subTest(args=args):
                    res = self._run_tool(tool, args)
                    self.assertNotEqual(res.returncode, 0, f"Expected non-zero exit for unknown flags: {args}")


if __name__ == "__main__":
    unittest.main()
