"""Adversarial V3 hardening tests for AssetTool query, SCAT v2, audit --shipping, package gates, and build contracts."""

import ast
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
import zipfile
import zlib

TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parents[1]
sys.path.insert(0, str(TESTS_DIR))
sys.path.insert(0, str(REPO_ROOT / "python"))

import module_resources as mr
import package_gates as pg
import package_project as pp
from asset_product_test_helpers import (
    ASSET_CATALOG_ASSET_ENTRY,
    ASSET_CATALOG_HEADER,
    ASSET_CATALOG_MAGIC,
    ASSET_CATALOG_VERSION,
    SKYPGK2_HEADER,
    SKYPGK2_MAGIC,
    asset_catalog_bytes,
    checksum,
    default_shader_environment,
    empty_shader_index_bytes,
    parse_skypgk2_volume,
    write_valid_shader_distribution,
)


def _build_skypgk2_volume(entries, package_id=0x123456789ABCDEF0, volume_index=1, volume_count=1):
    """Build a valid aligned SKYPGK2 v2 volume verifiable by both Python and C++ PackageFileSystem."""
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
    header = SKYPGK2_HEADER.pack(
        SKYPGK2_MAGIC,
        2,
        package_id,
        volume_index,
        volume_count,
        len(ordered),
        toc_offset,
        len(toc),
        toc_crc,
    )
    buf[:SKYPGK2_HEADER.size] = header
    return bytes(buf)


def _legacy_scat_v1_empty_catalog_bytes():
    """Build a syntactically valid legacy SCAT v1 (version == 1) catalog.bin that v2 readers must reject."""
    return ASSET_CATALOG_HEADER.pack(
        ASSET_CATALOG_MAGIC,
        1,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
    )


def _write_valid_skypgk2_package(dest_dir, extra_entries=None, include_shaders=True, catalog_override=None):
    """Write a complete valid SKYPGK2 package.meta + base001.pkg directory using SCAT v2."""
    dest = Path(dest_dir)
    dest.mkdir(parents=True, exist_ok=True)
    entries = {
        "configs/modules_game.json": b'{"modules": []}\n',
        "products/catalog.bin": catalog_override if catalog_override is not None else asset_catalog_bytes([]),
    }
    if include_shaders:
        dist = {
            "distribution": "shipping",
            "formatVersion": 2,
            "platform": "windows",
            "targets": ["vulkan"],
            "environments": {"vulkan": default_shader_environment("windows", "vulkan")},
        }
        entries["products/shaders/distribution.json"] = (json.dumps(dist, indent=2) + "\n").encode("utf-8")
        entries["products/shaders/vulkan/index.bin"] = empty_shader_index_bytes()
    if extra_entries:
        entries.update(extra_entries)

    package_id = 0x1122334455667788
    pkg_bytes = _build_skypgk2_volume(entries, package_id=package_id)
    vol_path = dest / "base001.pkg"
    vol_path.write_bytes(pkg_bytes)
    parsed = parse_skypgk2_volume(vol_path)
    assert set(parsed["entries"].keys()) == set(entries.keys())

    meta = {
        "formatVersion": 2,
        "packageId": "TestGame",
        "groups": [
            {
                "name": "base",
                "packageId": f"{package_id:016x}",
                "volumeCount": 1,
                "volumes": [
                    {
                        "index": 1,
                        "file": "base001.pkg",
                        "size": len(pkg_bytes),
                    }
                ],
            }
        ],
    }
    meta_bytes = (json.dumps(meta, indent=2) + "\n").encode("utf-8")
    (dest / pg.PKG_META_NAME).write_bytes(meta_bytes)
    return meta_bytes, pkg_bytes


def _write_valid_loose_package(dest_dir, extra_entries=None, include_shaders=True, catalog_override=None):
    """Write a complete valid loose runtime package directory using SCAT v2."""
    dest = Path(dest_dir)
    (dest / "configs").mkdir(parents=True, exist_ok=True)
    (dest / "products").mkdir(parents=True, exist_ok=True)
    (dest / "configs/modules_game.json").write_bytes(b'{"modules": []}\n')
    (dest / "products/catalog.bin").write_bytes(
        catalog_override if catalog_override is not None else asset_catalog_bytes([])
    )
    if include_shaders:
        write_valid_shader_distribution(dest / "products/shaders", "windows", ["vulkan"], "shipping")
    if extra_entries:
        for rel, payload in extra_entries.items():
            target = dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(payload)


def _resolve_asset_tool():
    env_override = os.environ.get("SKY_ASSET_TOOL")
    if env_override:
        candidate = Path(env_override)
        if candidate.is_file():
            return candidate
    return pp.find_asset_tool(REPO_ROOT)


def _defined_top_level_functions(py_path):
    tree = ast.parse(Path(py_path).read_text(encoding="utf-8"), filename=str(py_path))
    return {node.name for node in tree.body if isinstance(node, ast.FunctionDef)}


class SingleSourceDeduplicationAndContractsTest(unittest.TestCase):
    def test_scat_v2_helper_contract(self):
        self.assertEqual(ASSET_CATALOG_VERSION, 2)
        self.assertEqual(ASSET_CATALOG_ASSET_ENTRY.size, 80)
        raw = asset_catalog_bytes([])
        magic, version = struct.unpack_from("<II", raw, 0)
        self.assertEqual(magic, ASSET_CATALOG_MAGIC)
        self.assertEqual(version, 2)

    def test_python_packaging_modules_eliminate_duplicate_parsers_and_discovery(self):
        mr_funcs = _defined_top_level_functions(REPO_ROOT / "python/module_resources.py")
        pp_funcs = _defined_top_level_functions(REPO_ROOT / "python/package_project.py")

        self.assertNotIn("project_modules", mr_funcs)
        self.assertFalse(hasattr(mr, "project_modules"))

        for removed in ("project_modules", "load_cook_targets", "_strip_jsonc", "_deep_merge_dict", "_parse_json5"):
            with self.subTest(removed=removed):
                self.assertNotIn(removed, pp_funcs, f"package_project.py must not define duplicate {removed}")
                self.assertFalse(hasattr(pp, removed), f"package_project module must not expose {removed}")

    def test_ios_cmake_presets_inherit_static_module_packaging(self):
        presets_path = REPO_ROOT / "engine/templates/game/native/CMakePresets.json"
        data = json.loads(presets_path.read_text(encoding="utf-8"))
        by_name = {entry["name"]: entry for entry in data["configurePresets"]}

        self.assertIn("ios", by_name)
        self.assertIn("ios-simulator", by_name)
        self.assertIn("ios-develop", by_name)

        ios_vars = by_name["ios"].get("cacheVariables", {})
        self.assertEqual(ios_vars.get("SKY_MODULE_PACKAGING"), "static")

        def resolve_cache_vars(preset_name):
            visited = set()
            merged = {}

            def walk(name):
                self.assertNotIn(name, visited)
                visited.add(name)
                entry = by_name[name]
                inherits = entry.get("inherits", [])
                if isinstance(inherits, str):
                    inherits = [inherits]
                for parent in inherits:
                    walk(parent)
                merged.update(entry.get("cacheVariables", {}))

            walk(preset_name)
            return merged

        for name in ("ios", "ios-simulator", "ios-develop"):
            with self.subTest(preset=name):
                resolved = resolve_cache_vars(name)
                self.assertEqual(resolved.get("SKY_MODULE_PACKAGING"), "static")

        # ios-develop and ios-simulator must inherit SKY_MODULE_PACKAGING from ios without overriding it.
        self.assertNotIn("SKY_MODULE_PACKAGING", by_name["ios-simulator"].get("cacheVariables", {}))
        self.assertNotIn("SKY_MODULE_PACKAGING", by_name["ios-develop"].get("cacheVariables", {}))

    def test_export_preset_schema_and_validation_support_shader_cache_packaging_none(self):
        schema_path = REPO_ROOT / "configs/export_preset.schema.json"
        schema = json.loads(schema_path.read_text(encoding="utf-8"))
        self.assertIn("shaderCachePackaging", schema.get("keys", []))

        for valid_mode in ("embedded", "separate", "none"):
            with self.subTest(valid_mode=valid_mode):
                preset = {"assetPackaging": "pkg", "shaderCachePackaging": valid_mode}
                self.assertIsNotNone(pp.validate_pkg_preset(preset))

        for bad_mode in ("split", "NONE", "None", "", None, 0, True):
            with self.subTest(bad_mode=bad_mode):
                preset = {"assetPackaging": "pkg", "shaderCachePackaging": bad_mode}
                self.assertIsNone(pp.validate_pkg_preset(preset))


class DirectoryDeliveryAndShippingGateHardeningTest(unittest.TestCase):
    def test_is_forbidden_shipping_path_enforces_path_and_extension_scoped_rules(self):
        forbidden_paths = [
            # Path-scoped dev configs and legacy manifests
            "configs/modules_editor.json",
            "configs/modules_asset_tool.json",
            "configs/modules_asset_audit.json",
            "configs/modules.json",
            "configs/cook_targets.jsonc",
            "configs/export_preset.schema.json",
            "configs/shader_requirements.json",
            "products/bundles.json",
            "products/asset-roots.json",
            "products/asset-closure.json",
            "products/shaders/requirements.json",
            "resource.meta",
            "shader.meta",
            # Directory-segment bans
            "products/.bulk_gen/deadbeef.bin",
            "nested/.bulk_gen/snapshot.bin",
            "assets/shaders/foo.slang",
            "assets/shaders/aurora/Main.slang",
            # Extension-scoped binaries / shared libraries and exact tool executables
            "bin/McpModule.dll",
            "McpModule.dll",
            "libMcpModule.so",
            "libMcpModule.so.1",
            "libMcpModule.dylib",
            "McpEditorModule.dll",
            "SkyMcpBridge",
            "SkyMcpBridge.exe",
            "SkyUsd.Exporter.dll",
            "libSkyUsd.Exporter.so",
            "libSkyUsd.Metadata.dylib",
            "SkyUsd.Editor.dll",
            "SandboxEditor",
            "SandboxEditor.exe",
            "SandboxModule.dll",
            "libSandboxModule.so",
            "libSandboxModule.dylib",
            "AssetTool",
            "AssetTool.exe",
            "tools/AssetTool",
            "ShaderCookTool",
            "ShaderCookTool.exe",
            "ShaderHeaderTool",
            "slangc",
            "dxc",
            "libslang.so",
            "libslang.so.0",
            "libslang.so.2025",
            "slang.dll",
            "dxcompiler.dll",
            "dxil.dll",
            "Aurora.ShaderCompiler.dll",
            "libAurora.ShaderCompiler.so",
            "Aurora.Cook.dll",
            "libAurora.Cook.so",
            "libTerrain.Builder.so",
            "SkyVegetation.Builder.dll",
            "Aurora.Render.Editor.dll",
            "libAurora.Render.Editor.so",
            "libAnimation.Editor.dylib",
            "Content.Editor.dll",
            "Particle.Editor.dll",
            "Weather.Editor.dll",
            "RecastNavigation.Editor.dll",
            "SoftBody.Editor.dll",
        ]
        for rel in forbidden_paths:
            with self.subTest(forbidden=rel):
                self.assertTrue(pg.is_forbidden_shipping_path(rel), f"expected forbidden: {rel}")

        # Legitimate user assets and shipping runtime files must NEVER false-positive.
        allowed_paths = [
            "assets/ui/modules.json",
            "assets/scenes/sandbox.world",
            "assets/textures/mcp_logo.png",
            "assets/docs/editor_guide.txt",
            "assets/audio/slang_voice.ogg",
            "assets/prefabs/assettool_prop.prefab.world",
            "configs/modules_game.json",
            "configs/licenses/Jolt.txt",
            "configs/default_console.cfg",
            "DemoGame.exe",
            "libAurora.Render.so",
            "libTerrain.Metadata.dylib",
            "package.meta",
            "base001.pkg",
        ]
        for rel in allowed_paths:
            with self.subTest(allowed=rel):
                self.assertFalse(pg.is_forbidden_shipping_path(rel), f"must not flag valid shipping path: {rel}")

    def test_validate_directory_delivery_fails_closed_on_missing_dirs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            missing = root / "does_not_exist"
            for pkg_mode in (False, True):
                with self.subTest(pkg_mode=pkg_mode):
                    with self.assertRaises(SystemExit):
                        pg.validate_directory_delivery(missing, pkg_mode=pkg_mode, shipping=True, label="Desktop windows")

            existing = root / "existing"
            existing.mkdir()
            with self.assertRaises(SystemExit):
                pg.validate_directory_delivery(
                    existing, resource_dir=root / "missing_res", pkg_mode=True, shipping=True, label="Desktop windows"
                )

    def test_desktop_prepare_fails_closed_when_bin_dir_missing(self):
        with tempfile.TemporaryDirectory() as tmp:
            project = Path(tmp) / "Proj"
            project.mkdir()
            for platform in ("windows", "linux"):
                with self.subTest(platform=platform):
                    preset = {"name": f"ship-{platform}", "platform": platform, "assetPackaging": "pkg"}
                    with mock.patch.object(pp, "run_cook", return_value=True), \
                            mock.patch.object(pp, "prepare_shader_products", return_value=True), \
                            mock.patch.object(pp, "deploy_runtime_resources", return_value=True), \
                            mock.patch.object(pp, "run_cmake_preset"):
                        failed = False
                        try:
                            ret = pp._prepare(
                                REPO_ROOT, project, preset, {"{{PROJECT_NAME}}": "Demo"}, {}, build=True
                            )
                            failed = ret not in (None, 0)
                        except SystemExit as exc:
                            failed = exc.code not in (None, 0)
                        self.assertTrue(failed, f"missing bin_dir must fail closed on {platform}")

    def test_desktop_prepare_supports_windows_multiconfig_bin_release_when_variant_omitted(self):
        with tempfile.TemporaryDirectory() as tmp:
            project = Path(tmp) / "WinProj"
            project.mkdir()
            preset = {"name": "win-ship", "platform": "windows", "assetPackaging": "pkg"}
            release_dir = project / "build/windows/bin/Release"

            def fake_cmake_build(*args, **kwargs):
                _write_valid_skypgk2_package(release_dir)
                (release_dir / "Demo.exe").write_bytes(b"MZ")

            with mock.patch.object(pp, "run_cook", return_value=True), \
                    mock.patch.object(pp, "prepare_shader_products", return_value=True), \
                    mock.patch.object(pp, "deploy_runtime_resources", return_value=True), \
                    mock.patch.object(pp, "run_cmake_preset", side_effect=fake_cmake_build):
                ret = pp._prepare(REPO_ROOT, project, preset, {"{{PROJECT_NAME}}": "Demo"}, {}, build=True)
                self.assertIn(ret, (None, 0))

            # Planting a forbidden Shipping binary inside bin/Release must fail validation.
            (release_dir / "McpModule.dll").write_bytes(b"leaked")
            with mock.patch.object(pp, "run_cook", return_value=True), \
                    mock.patch.object(pp, "prepare_shader_products", return_value=True), \
                    mock.patch.object(pp, "deploy_runtime_resources", return_value=True), \
                    mock.patch.object(pp, "run_cmake_preset"):
                failed = False
                try:
                    ret = pp._prepare(REPO_ROOT, project, preset, {"{{PROJECT_NAME}}": "Demo"}, {}, build=True)
                    failed = ret not in (None, 0)
                except SystemExit as exc:
                    failed = exc.code not in (None, 0)
                self.assertTrue(failed, "leaked forbidden artifact in bin/Release must fail delivery gate")

    def test_delivery_gates_allow_legitimate_user_assets_and_reject_leaks(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            # Legitimate user assets in a shipping directory pass validation.
            clean_dir = root / "clean_dir"
            _write_valid_skypgk2_package(clean_dir)
            for ok_rel in ("assets/ui/modules.json", "assets/scenes/sandbox.world", "assets/textures/mcp_logo.png"):
                p = clean_dir / ok_rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b"user-content")
            pg.validate_directory_delivery(clean_dir, pkg_mode=True, shipping=True, label="Desktop windows")

            # Directory delivery gate catches each forbidden category.
            for idx, bad_rel in enumerate((
                "bin/McpModule.dll",
                "libslang.so.0",
                "SkyUsd.Exporter.dll",
                "SandboxEditor.exe",
                "AssetTool.exe",
                "Aurora.Render.Editor.dll",
                "configs/modules_editor.json",
                "configs/modules_asset_tool.json",
                "configs/modules_asset_audit.json",
                "assets/shaders/foo.slang",
            )):
                with self.subTest(dir_leak=bad_rel):
                    out_dir = root / f"dir_leak_{idx}"
                    _write_valid_skypgk2_package(out_dir)
                    bad_file = out_dir / bad_rel
                    bad_file.parent.mkdir(parents=True, exist_ok=True)
                    bad_file.write_bytes(b"leaked")
                    with self.assertRaisesRegex(SystemExit, "forbidden shipping artifact"):
                        pg.validate_directory_delivery(out_dir, pkg_mode=True, shipping=True, label="Desktop windows")

            # APK and HAP Shipping gates allow legitimate user assets and catch leaked artifacts.
            pkg_src = root / "clean_pkg"
            meta_bytes, pkg_bytes = _write_valid_skypgk2_package(pkg_src)
            elf = b"\x7fELF\x02\x01" + bytes(12) + (183).to_bytes(2, "little")

            clean_apk = root / "clean.apk"
            with zipfile.ZipFile(clean_apk, "w", compression=zipfile.ZIP_STORED) as zf:
                zf.writestr("assets/package.meta", meta_bytes)
                zf.writestr("assets/base001.pkg", pkg_bytes)
                zf.writestr("assets/ui/modules.json", b"{}")
                zf.writestr("assets/textures/mcp_logo.png", b"png")
            pg.validate_android_apk(clean_apk, pkg_mode=True, shipping=True)

            for idx, apk_entry in enumerate((
                "lib/arm64-v8a/libMcpModule.so",
                "lib/arm64-v8a/libslang.so.0",
                "lib/arm64-v8a/libAurora.Render.Editor.so",
                "assets/configs/modules_editor.json",
            )):
                with self.subTest(apk_leak=apk_entry):
                    apk = root / f"leak_{idx}.apk"
                    with zipfile.ZipFile(apk, "w", compression=zipfile.ZIP_STORED) as zf:
                        zf.writestr("assets/package.meta", meta_bytes)
                        zf.writestr("assets/base001.pkg", pkg_bytes)
                        zf.writestr(apk_entry, b"leaked")
                    with self.assertRaisesRegex(SystemExit, "forbidden shipping artifact"):
                        pg.validate_android_apk(apk, pkg_mode=True, shipping=True)

            hap = root / "leak.hap"
            with zipfile.ZipFile(hap, "w", compression=zipfile.ZIP_STORED) as zf:
                zf.writestr("libs/arm64-v8a/libDemo.so", elf)
                zf.writestr("libs/arm64-v8a/libc++_shared.so", elf)
                zf.writestr("libs/arm64-v8a/libSkyUsd.Exporter.so", elf)
                zf.writestr("resources/rawfile/package.meta", meta_bytes)
                zf.writestr("resources/rawfile/base001.pkg", pkg_bytes)
            with self.assertRaisesRegex(SystemExit, "forbidden shipping artifact"):
                pg.validate_harmonyos_hap(hap, "Demo", ["arm64-v8a"], pkg_mode=True, shipping=True)


class AssetToolQueryHardeningTest(unittest.TestCase):
    def _tool(self):
        tool = _resolve_asset_tool()
        if tool is None:
            self.skipTest("Build AssetTool (or set SKY_ASSET_TOOL) to run AssetTool query tests")
        return tool

    def _run_query(self, args):
        tool = self._tool()
        res = subprocess.run(
            [str(tool.resolve()), "query"] + list(args),
            cwd=str(tool.parent),
            capture_output=True,
            text=True,
        )
        return res

    def _query_json(self, args):
        res = self._run_query(args)
        self.assertEqual(res.returncode, 0, f"AssetTool query failed: stdout={res.stdout}\nstderr={res.stderr}")
        data = json.loads(res.stdout)
        self.assertEqual(data.get("schemaVersion"), 1)
        self.assertIsInstance(data.get("project"), dict)
        self.assertIsInstance(data.get("target"), dict)
        self.assertIsInstance(data.get("resourceConfigs"), list)
        self.assertIsInstance(data.get("cookTargets"), dict)
        return data

    def _make_custom_target_project(self, root):
        project = root / "DemoProj"
        (project / "configs").mkdir(parents=True)
        (project / "assets").mkdir(parents=True)
        (project / "DemoProj.skyproj").write_text(
            json.dumps({"name": "DemoProj", "plugins": []}), encoding="utf-8"
        )
        (project / "configs/cook_targets.jsonc").write_text(
            """{
              // Project overlay with mixed-case custom concrete targets
              "targets": {
                "AndroidLow": {
                  "extends": "android",
                  "image": { "maxSize": 512 }
                },
                "WinInherited": {
                  "extends": "windows"
                },
                "WinVkOnly": {
                  "extends": "windows",
                  "shader": { "targets": ["vulkan"] }
                }
              }
            }
            """,
            encoding="utf-8",
        )
        return project

    def _write_synthetic_shader_plugin(self, plugin_dir, owner, target_names, deps=None):
        shader_file = plugin_dir / "assets/shaders" / owner / "Main.slang"
        shader_file.parent.mkdir(parents=True, exist_ok=True)
        shader_file.write_text("void main() {}\n", encoding="utf-8")
        cfg = plugin_dir / "plugin.json"
        cfg.write_text(
            json.dumps({
                "resources": {
                    "owner": owner,
                    "roots": [
                        {
                            "kind": "shader",
                            "path": "assets/shaders",
                            "dependencies": deps or [],
                            "exports": [],
                        }
                    ],
                },
                "targets": [{"name": t, "dependencies": ["Launcher"]} for t in target_names],
            }),
            encoding="utf-8",
        )
        return cfg

    def test_query_canonical_target_casing_and_windows_default_shader_targets(self):
        with tempfile.TemporaryDirectory() as tmp:
            project = self._make_custom_target_project(Path(tmp))

            # Canonical target casing preserved regardless of requested case.
            for raw_target, expected_canonical, expected_platform, expected_shaders, expected_spirv in (
                ("androidlow", "AndroidLow", "android", ["vulkan"], "1.3"),
                ("ANDROIDLOW", "AndroidLow", "android", ["vulkan"], "1.3"),
                ("AndroidLow", "AndroidLow", "android", ["vulkan"], "1.3"),
                ("WINDOWS", "windows", "windows", ["vulkan", "d3d12"], ""),
                ("Windows", "windows", "windows", ["vulkan", "d3d12"], ""),
                ("wininherited", "WinInherited", "windows", ["vulkan", "d3d12"], ""),
                ("winvkonly", "WinVkOnly", "windows", ["vulkan"], ""),
                ("macos", "macos", "macos", ["metal"], ""),
                ("linux", "linux", "linux", ["vulkan"], ""),
                ("ios", "ios", "ios", ["metal"], ""),
                ("harmonyos", "harmonyos", "harmonyos", ["vulkan"], "1.5"),
            ):
                with self.subTest(raw_target=raw_target):
                    data = self._query_json([
                        "--engine", str(REPO_ROOT),
                        "--project", str(project),
                        "--target", raw_target,
                    ])
                    target = data["target"]
                    self.assertEqual(target["canonical"], expected_canonical)
                    self.assertEqual(target["platform"], expected_platform)
                    self.assertTrue(target["isConcrete"])
                    self.assertEqual(target["shaderTargets"], expected_shaders)
                    if expected_spirv:
                        self.assertEqual(target["spirv"], expected_spirv)
                    self.assertIn(expected_canonical, data["cookTargets"])

            # Platform-only Windows query also resolves ["vulkan", "d3d12"].
            win_by_platform = self._query_json([
                "--engine", str(REPO_ROOT),
                "--project", str(project),
                "--platform", "windows",
            ])
            self.assertEqual(win_by_platform["target"]["canonical"], "windows")
            self.assertEqual(win_by_platform["target"]["shaderTargets"], ["vulkan", "d3d12"])

    def test_query_excludes_disabled_plugins_and_honors_lean_modules_game_without_plugins_json_bleed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            # 1. Real repo: default engine modules_game.json includes terrain & vegetation; enabled:false excludes terrain.
            proj_disabled = root / "ProjDisabled"
            proj_disabled.mkdir()
            (proj_disabled / "ProjDisabled.skyproj").write_text(
                json.dumps({
                    "name": "ProjDisabled",
                    "plugins": [{"id": "terrain", "enabled": False}],
                }),
                encoding="utf-8",
            )
            disabled_data = self._query_json([
                "--engine", str(REPO_ROOT),
                "--project", str(proj_disabled),
                "--target", "windows",
            ])
            disabled_cfgs = [Path(p).resolve() for p in disabled_data["resourceConfigs"]]
            self.assertEqual(len(disabled_cfgs), len(set(disabled_cfgs)))
            self.assertNotIn((REPO_ROOT / "plugins/terrain/plugin.json").resolve(), disabled_cfgs)
            self.assertIn((REPO_ROOT / "plugins/vegetation/plugin.json").resolve(), disabled_cfgs)
            self.assertIn((REPO_ROOT / "engine/aurora/resources.json").resolve(), disabled_cfgs)

            # 2. Real repo: lean project configs/modules_game.json omitting terrain excludes terrain shaders.
            proj_lean = root / "ProjLean"
            (proj_lean / "configs").mkdir(parents=True)
            (proj_lean / "ProjLean.skyproj").write_text(
                json.dumps({"name": "ProjLean", "plugins": []}), encoding="utf-8"
            )
            (proj_lean / "configs/modules_game.json").write_text(
                json.dumps({
                    "modules": [
                        {"name": "Aurora.Metadata", "dependencies": []},
                        {"name": "Aurora.Render", "dependencies": ["Aurora.Metadata"]},
                        {"name": "Vegetation.Metadata", "dependencies": []},
                        {"name": "VegetationRender", "dependencies": ["Vegetation.Metadata"]},
                        {"name": "Vegetation.AuroraRender", "dependencies": ["VegetationRender", "Aurora.Render"]},
                    ]
                }),
                encoding="utf-8",
            )
            lean_data = self._query_json([
                "--engine", str(REPO_ROOT),
                "--project", str(proj_lean),
                "--target", "windows",
            ])
            lean_cfgs = [Path(p).resolve() for p in lean_data["resourceConfigs"]]
            self.assertNotIn((REPO_ROOT / "plugins/terrain/plugin.json").resolve(), lean_cfgs)
            self.assertIn((REPO_ROOT / "plugins/vegetation/plugin.json").resolve(), lean_cfgs)
            self.assertIn((REPO_ROOT / "engine/aurora/resources.json").resolve(), lean_cfgs)

            # 3. Synthetic engine WITH plugins/plugins.json marking terrain enabled:true must STILL obey modules_game.json!
            syn_engine = root / "SynEngine"
            syn_proj = root / "SynProj"
            (syn_engine / "configs").mkdir(parents=True)
            (syn_engine / "engine/aurora/assets/shaders/aurora").mkdir(parents=True)
            (syn_engine / "engine/aurora/assets/shaders/aurora/Core.slang").write_text("// core\n", encoding="utf-8")
            (syn_engine / "engine/aurora/resources.json").write_text(
                json.dumps({"resources": {"owner": "aurora", "roots": [{"kind": "shader", "path": "assets/shaders"}]}}),
                encoding="utf-8",
            )
            (syn_engine / "configs/cook_targets.jsonc").write_text(
                (REPO_ROOT / "configs/cook_targets.jsonc").read_text(encoding="utf-8"), encoding="utf-8"
            )
            (syn_engine / "configs/modules_game.json").write_text(
                json.dumps({"modules": [{"name": "Terrain.AuroraRender"}, {"name": "Vegetation.AuroraRender"}]}),
                encoding="utf-8",
            )
            terrain_cfg = self._write_synthetic_shader_plugin(
                syn_engine / "plugins/terrain", "terrain", ["Terrain.AuroraRender"], deps=["aurora"]
            )
            veg_cfg = self._write_synthetic_shader_plugin(
                syn_engine / "plugins/vegetation", "vegetation", ["Vegetation.AuroraRender"], deps=["aurora"]
            )
            # Legacy plugins/plugins.json must NOT force terrain into a lean project.
            (syn_engine / "plugins/plugins.json").write_text(
                json.dumps({
                    "plugins": [
                        {"name": "terrain", "dir": "terrain", "enabled": True},
                        {"name": "vegetation", "dir": "vegetation", "enabled": True},
                    ]
                }),
                encoding="utf-8",
            )

            (syn_proj / "configs").mkdir(parents=True)
            (syn_proj / "SynProj.skyproj").write_text(json.dumps({"name": "SynProj", "plugins": []}), encoding="utf-8")
            (syn_proj / "configs/modules_game.json").write_text(
                json.dumps({"modules": [{"name": "Vegetation.AuroraRender"}]}), encoding="utf-8"
            )

            syn_data = self._query_json([
                "--engine", str(syn_engine),
                "--project", str(syn_proj),
                "--target", "windows",
            ])
            syn_cfgs = [Path(p).resolve() for p in syn_data["resourceConfigs"]]
            self.assertNotIn(terrain_cfg.resolve(), syn_cfgs)
            self.assertIn(veg_cfg.resolve(), syn_cfgs)

            # Explicit --modules-manifest overrides project modules_game.json cleanly.
            alt_manifest = root / "alt_modules.json"
            alt_manifest.write_text(json.dumps({"modules": [{"name": "Terrain.AuroraRender"}]}), encoding="utf-8")
            alt_data = self._query_json([
                "--engine", str(syn_engine),
                "--project", str(syn_proj),
                "--modules-manifest", str(alt_manifest),
                "--target", "windows",
            ])
            alt_cfgs = [Path(p).resolve() for p in alt_data["resourceConfigs"]]
            self.assertIn(terrain_cfg.resolve(), alt_cfgs)
            self.assertNotIn(veg_cfg.resolve(), alt_cfgs)

    def test_query_fails_closed_on_malformed_manifests_skyproj_and_cyclic_cook_targets(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            # 1. Malformed <project>/configs/modules_game.json.
            p_bad_mod = root / "BadMod"
            (p_bad_mod / "configs").mkdir(parents=True)
            (p_bad_mod / "BadMod.skyproj").write_text('{"name":"BadMod"}', encoding="utf-8")
            (p_bad_mod / "configs/modules_game.json").write_text('{"modules": [truncated', encoding="utf-8")
            res = self._run_query(["--engine", str(REPO_ROOT), "--project", str(p_bad_mod), "--target", "windows"])
            self.assertNotEqual(res.returncode, 0, "malformed modules_game.json must fail closed")

            # 2. Malformed project.skyproj (corrupt JSON, array root, missing id, non-bool enabled).
            bad_skyprojs = (
                ("corrupt_json", '{"name": "Broken", '),
                ("array_root", "[1, 2, 3]"),
                ("legacy_name_no_id", json.dumps({"name": "Broken", "plugins": [{"name": "terrain", "enabled": False}]})),
                ("non_bool_enabled", json.dumps({"name": "Broken", "plugins": [{"id": "terrain", "enabled": "false"}]})),
                ("int_plugin_entry", json.dumps({"name": "Broken", "plugins": [42]})),
            )
            for label, payload in bad_skyprojs:
                with self.subTest(bad_skyproj=label):
                    proj = root / f"Skyproj_{label}"
                    proj.mkdir()
                    (proj / "Broken.skyproj").write_text(payload, encoding="utf-8")
                    bad_res = self._run_query(["--engine", str(REPO_ROOT), "--project", str(proj), "--target", "windows"])
                    self.assertNotEqual(bad_res.returncode, 0, f"malformed skyproj ({label}) must fail closed")

            # 3. Cyclic configs/cook_targets.jsonc.
            p_cycle = root / "CyclicTargets"
            (p_cycle / "configs").mkdir(parents=True)
            (p_cycle / "CyclicTargets.skyproj").write_text('{"name":"CyclicTargets"}', encoding="utf-8")
            (p_cycle / "configs/cook_targets.jsonc").write_text(
                json.dumps({
                    "targets": {
                        "CycleA": {"extends": "CycleB"},
                        "CycleB": {"extends": "CycleA"},
                    }
                }),
                encoding="utf-8",
            )
            cyc_res = self._run_query(["--engine", str(REPO_ROOT), "--project", str(p_cycle), "--target", "CycleA"])
            self.assertNotEqual(cyc_res.returncode, 0, "cyclic cook_targets.jsonc must fail closed")

            # 4. Unknown flag to query subcommand.
            flag_res = self._run_query(["--engine", str(REPO_ROOT), "--bogus-query-flag"])
            self.assertNotEqual(flag_res.returncode, 0)


class AssetToolCliAndAuditHardeningTest(unittest.TestCase):
    def _tool(self):
        tool = _resolve_asset_tool()
        if tool is None:
            self.skipTest("Build AssetTool (or set SKY_ASSET_TOOL) to run AssetTool CLI hardening tests")
        return tool

    def _run(self, tool, args):
        return subprocess.run(
            [str(tool.resolve())] + list(args),
            cwd=str(tool.parent),
            capture_output=True,
            text=True,
        )

    def test_unknown_cli_flags_rejected_with_nonzero_exit(self):
        tool = self._tool()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cases = [
                ["--completely-unknown-flag"],
                ["-Z"],
                ["query", "--engine", str(REPO_ROOT), "--bogus-query-flag"],
                ["--cook-all", "--project", str(root), "--bogus-cook-flag"],
                ["pack", "--project", str(root), "--out", str(root / "out"), "--bogus-pack-flag"],
                ["audit", "--package", str(root), "--bogus-audit-flag"],
                ["--emit-shader-usage", str(root / "u.json"), "--bogus-emit-flag"],
            ]
            for args in cases:
                with self.subTest(args=args):
                    res = self._run(tool, args)
                    self.assertNotEqual(res.returncode, 0, f"expected nonzero exit for {args}; stdout={res.stdout}")

    def test_corrupt_skyproj_rejected_fail_closed(self):
        tool = self._tool()
        corrupt_payloads = [
            ("truncated", '{ "name": "Broken", "defaultScene": '),
            ("garbage", "<<<not-json>>>"),
            ("array_root", "[1, 2, 3]"),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for label, text in corrupt_payloads:
                with self.subTest(corrupt=label):
                    project = root / f"proj_{label}"
                    cooked = project / "Intermediate/cooked/windows"
                    cooked.mkdir(parents=True)
                    (project / "configs").mkdir(parents=True)
                    (project / "configs/modules_game.json").write_text('{"modules": []}\n', encoding="utf-8")
                    (cooked / "catalog.bin").write_bytes(asset_catalog_bytes([]))
                    (project / "Broken.skyproj").write_text(text, encoding="utf-8")

                    out_dir = root / f"out_{label}"
                    pack_res = self._run(
                        tool,
                        [
                            "pack",
                            "--project", str(project),
                            "--engine", str(REPO_ROOT),
                            "--cooked", str(cooked),
                            "--out", str(out_dir),
                        ],
                    )
                    self.assertNotEqual(pack_res.returncode, 0, pack_res.stdout + pack_res.stderr)
                    self.assertFalse((out_dir / pg.PKG_META_NAME).exists())

                    cook_res = self._run(
                        tool,
                        [
                            "--cook-all",
                            "--project", str(project),
                            "--engine", str(REPO_ROOT),
                            "--target", "windows",
                        ],
                    )
                    self.assertNotEqual(cook_res.returncode, 0, cook_res.stdout + cook_res.stderr)

    def test_pack_rejects_out_aliasing_project_or_inputs_without_deleting_configs(self):
        tool = self._tool()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            project = root / "MyGame"
            mock_engine = root / "MockEngine"
            cooked = project / "Intermediate/cooked/windows"
            shaders = project / "Intermediate/shaders/win"
            (project / "configs").mkdir(parents=True)
            (mock_engine / "configs").mkdir(parents=True)
            cooked.mkdir(parents=True)

            sentinel_modules = b'{"modules": [{"name": "KeepMe"}]}\n'
            sentinel_custom = b'{"keep": true}\n'
            engine_sentinel = b'{"modules": []}\n'
            (project / "MyGame.skyproj").write_text('{"name": "MyGame"}\n', encoding="utf-8")
            (project / "configs/modules_game.json").write_bytes(sentinel_modules)
            (project / "configs/precious_sentinel.json").write_bytes(sentinel_custom)
            (mock_engine / "configs/modules_game.json").write_bytes(engine_sentinel)
            catalog_bytes = asset_catalog_bytes([])
            (cooked / "catalog.bin").write_bytes(catalog_bytes)
            write_valid_shader_distribution(shaders, "windows", ["vulkan"], "win")
            dist_bytes = (shaders / "distribution.json").read_bytes()

            alias_cases = [
                ("exact_project", str(project)),
                ("dot_project", str(project / ".")),
                ("cooked_dir", str(cooked)),
                ("shaders_dir", str(shaders)),
                ("engine_dir", str(mock_engine)),
            ]
            for label, out_arg in alias_cases:
                with self.subTest(alias=label):
                    res = self._run(
                        tool,
                        [
                            "pack",
                            "--project", str(project),
                            "--engine", str(mock_engine),
                            "--cooked", str(cooked),
                            "--shaders", str(shaders),
                            "--platform", "windows",
                            "--asset-packaging", "pkg",
                            "--out", out_arg,
                        ],
                    )
                    self.assertNotEqual(res.returncode, 0, f"{label} must be rejected; stdout={res.stdout}")
                    self.assertEqual((project / "configs/modules_game.json").read_bytes(), sentinel_modules)
                    self.assertEqual((project / "configs/precious_sentinel.json").read_bytes(), sentinel_custom)
                    self.assertEqual((cooked / "catalog.bin").read_bytes(), catalog_bytes)
                    self.assertEqual((shaders / "distribution.json").read_bytes(), dist_bytes)
                    self.assertEqual((mock_engine / "configs/modules_game.json").read_bytes(), engine_sentinel)

    def test_audit_shipping_shader_opt_out_mutual_exclusion_and_scat_v1_rejection(self):
        tool = self._tool()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            # Both pkg and loose packages without products/shaders/distribution.json fail under --shipping.
            for mode, writer in (("pkg", _write_valid_skypgk2_package), ("loose", _write_valid_loose_package)):
                with self.subTest(mode=mode):
                    no_shader_dir = root / f"no_shaders_{mode}"
                    writer(no_shader_dir, include_shaders=False)

                    fail_res = self._run(tool, ["audit", "--package", str(no_shader_dir), "--shipping"])
                    self.assertNotEqual(fail_res.returncode, 0, f"missing shaders must fail --shipping ({mode})")

                    ok_res = self._run(
                        tool, ["audit", "--package", str(no_shader_dir), "--shipping", "--allow-no-shaders"]
                    )
                    self.assertEqual(ok_res.returncode, 0, ok_res.stdout + ok_res.stderr)

                    # --require-shaders and --allow-no-shaders together must be rejected.
                    conflict_res = self._run(
                        tool,
                        ["audit", "--package", str(no_shader_dir), "--shipping", "--require-shaders", "--allow-no-shaders"],
                    )
                    self.assertNotEqual(conflict_res.returncode, 0, "--require-shaders + --allow-no-shaders must fail")

                    # Even with --allow-no-shaders, a present but corrupt distribution.json must fail closed.
                    corrupt_shader_dir = root / f"corrupt_shaders_{mode}"
                    writer(
                        corrupt_shader_dir,
                        include_shaders=False,
                        extra_entries={"products/shaders/distribution.json": b"{corrupt"},
                    )
                    corrupt_res = self._run(
                        tool, ["audit", "--package", str(corrupt_shader_dir), "--shipping", "--allow-no-shaders"]
                    )
                    self.assertNotEqual(corrupt_res.returncode, 0, f"corrupt shaders must still fail ({mode})")

                    # Legacy SCAT v1 catalog.bin must be rejected fail-closed.
                    v1_dir = root / f"scat_v1_{mode}"
                    writer(v1_dir, include_shaders=True, catalog_override=_legacy_scat_v1_empty_catalog_bytes())
                    v1_res = self._run(tool, ["audit", "--package", str(v1_dir), "--shipping"])
                    self.assertNotEqual(v1_res.returncode, 0, f"legacy SCAT v1 catalog must fail ({mode})")

    def test_audit_shipping_allows_legitimate_user_assets_and_rejects_forbidden_artifacts(self):
        tool = self._tool()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            legitimate_assets = {
                "assets/ui/modules.json": b'{"layout": "hud"}\n',
                "assets/scenes/sandbox.world": b'{"actors": []}\n',
                "assets/textures/mcp_logo.png": b"\x89PNG\r\n\x1a\n",
            }
            for mode, writer in (("pkg", _write_valid_skypgk2_package), ("loose", _write_valid_loose_package)):
                with self.subTest(allowed_mode=mode):
                    clean_dir = root / f"clean_user_assets_{mode}"
                    writer(clean_dir, extra_entries=legitimate_assets, include_shaders=True)
                    clean_res = self._run(tool, ["audit", "--package", str(clean_dir), "--shipping"])
                    self.assertEqual(clean_res.returncode, 0, clean_res.stdout + clean_res.stderr)

            forbidden_entries = [
                "configs/modules_editor.json",
                "configs/modules_asset_tool.json",
                "configs/modules_asset_audit.json",
                "configs/modules.json",
                "configs/cook_targets.jsonc",
                "bin/McpModule.dll",
                "SkyUsd.Exporter.dll",
                "SandboxEditor.exe",
                "AssetTool.exe",
                "libslang.so.0",
                "Aurora.Render.Editor.dll",
                "assets/shaders/foo.slang",
                "products/.bulk_gen/deadbeef.bin",
            ]
            for mode, writer in (("pkg", _write_valid_skypgk2_package), ("loose", _write_valid_loose_package)):
                for idx, bad_entry in enumerate(forbidden_entries):
                    with self.subTest(mode=mode, bad_entry=bad_entry):
                        tainted_dir = root / f"tainted_{mode}_{idx}"
                        writer(tainted_dir, extra_entries={bad_entry: b"forbidden"}, include_shaders=True)
                        res = self._run(tool, ["audit", "--package", str(tainted_dir), "--shipping"])
                        self.assertNotEqual(res.returncode, 0, f"audit --shipping ({mode}) must reject {bad_entry}")


if __name__ == "__main__":
    unittest.main()
