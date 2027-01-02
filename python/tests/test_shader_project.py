"""Unit and C++ AssetTool --emit-shader-usage tests for shader inventory & target environments (V3)."""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parents[1]
sys.path.insert(0, str(TESTS_DIR))
sys.path.insert(0, str(REPO_ROOT / "python"))

from module_resources import collect, stage as stage_module_sources
import package_project as pp
from asset_product_test_helpers import asset_catalog_bytes, find_asset_tool, write_valid_shader_distribution


class ShaderProjectTest(unittest.TestCase):
    def _emit(self, project, engine, sources, platform, targets, preset_name=None, dist_out=None):
        tool = find_asset_tool(test_case=self)
        usage_out = project / "usage.json"
        cmd = [
            str(tool.resolve()),
            "--emit-shader-usage", str(usage_out),
            "--project", str(project),
            "--engine", str(engine),
            "--shader-sources", str(sources),
            "--platform", platform,
            "--distribution", "test-dist",
        ]
        if dist_out is not None:
            cmd += ["--distribution-out", str(dist_out)]
        if preset_name is not None:
            cmd += ["--preset", preset_name]
        for t in targets:
            cmd += ["--shader-target", t]
        res = subprocess.run(cmd, cwd=str(tool.parent), capture_output=True, text=True)
        return res, usage_out

    def _write_staged_sources(self, sources_dir, files, owner="toon"):
        sources_dir.mkdir(parents=True, exist_ok=True)
        for rel, body in files.items():
            path = sources_dir / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(body)
        manifest = {
            "version": 1,
            "modules": [{
                "owner": owner,
                "dependencies": [],
                "includeRoots": [],
                "files": sorted(files.keys()),
            }],
        }
        (sources_dir / "shader-sources.json").write_text(json.dumps(manifest), encoding="utf-8")

    def test_selected_plugin_collects_resource_dependencies(self):
        tool = find_asset_tool(test_case=self)
        with tempfile.TemporaryDirectory() as temporary:
            engine, project = Path(temporary) / "engine", Path(temporary) / "project"
            config = engine / "engine/aurora/resources.json"
            config.parent.mkdir(parents=True)
            config.write_text(json.dumps({"resources": {"owner": "aurora", "roots": []}}), encoding="utf-8")
            project.mkdir(parents=True)
            (project / "Demo.skyproj").write_text(json.dumps({"plugins": [{"id": "toon"}]}), encoding="utf-8")
            for owner, dependencies in [("toon", ["shared"]), ("shared", ["aurora"])]:
                config = project / "plugins" / owner / "plugin.json"
                config.parent.mkdir(parents=True)
                config.write_text(json.dumps({"resources": {"owner": owner, "roots": [
                    {"kind": "shader", "dependencies": dependencies}]}}), encoding="utf-8")
            query, error = pp.query_project(engine, project, asset_tool=tool)
            self.assertEqual(error, "")
            configs = [Path(p) for p in query["resourceConfigs"]]
            self.assertEqual(len(configs), 3)
            self.assertEqual(configs[-1].parent.name, "shared")

    def test_engine_resource_declarations_are_discovered_without_a_parallel_owner_list(self):
        tool = find_asset_tool(test_case=self)
        with tempfile.TemporaryDirectory() as temporary:
            engine = Path(temporary)
            expected = []
            for owner in ("aurora", "particle", "weather", "new_subsystem"):
                config = engine / "engine" / owner / "resources.json"
                config.parent.mkdir(parents=True)
                config.write_text(json.dumps({"resources": {"owner": owner, "roots": []}}), encoding="utf-8")
                expected.append(config.resolve())
            nested = engine / "engine/aurora/pipeline/test/resources.json"
            nested.parent.mkdir(parents=True)
            nested.write_text(json.dumps({"resources": {"owner": "test", "roots": []}}), encoding="utf-8")
            query, error = pp.query_project(engine, asset_tool=tool)
            self.assertEqual(error, "")
            configs = [Path(p).resolve() for p in query["resourceConfigs"]]
            self.assertEqual(configs, sorted(expected))
            self.assertNotIn(nested.resolve(), configs)

    def test_weather_and_particle_inventories_emit_entries_for_each_target(self):
        tool = find_asset_tool(test_case=self)
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            project = root / "project"
            sources = root / "sources"
            project.mkdir()
            (project / "Demo.skyproj").write_text(json.dumps({"plugins": []}), encoding="utf-8")
            query, error = pp.query_project(REPO_ROOT, project, asset_tool=tool)
            self.assertEqual(error, "")
            configs = [Path(p).resolve() for p in query["resourceConfigs"]]
            self.assertIn((REPO_ROOT / "engine/particle/resources.json").resolve(), configs)
            self.assertIn((REPO_ROOT / "engine/weather/resources.json").resolve(), configs)
            self.assertEqual(stage_module_sources(configs, sources), "")

            dist_out = root / "distribution.json"
            res, usage_out = self._emit(project, REPO_ROOT, sources, "windows", ["vulkan", "d3d12"], dist_out=dist_out)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            usage = json.loads(usage_out.read_text(encoding="utf-8"))
            self.assertEqual(usage["formatVersion"], 3)
            weather_reqs = [e for e in usage["entries"] if e["path"] == "weather/Environment.slang"]
            self.assertEqual(len(weather_reqs), 10)
            for target in (0, 2):
                self.assertEqual(
                    {(e["entry"], e["stage"]) for e in weather_reqs if e["target"] == target},
                    {("VSMain", 1), ("FSMain", 2), ("FSIntegrate", 2), ("FSResolve", 2), ("FSReactive", 2)},
                )
            dist = json.loads(dist_out.read_text(encoding="utf-8"))
            self.assertEqual(dist["formatVersion"], 2)
            self.assertEqual(dist["platform"], "windows")
            self.assertEqual(dist["targets"], ["vulkan", "d3d12"])
            self.assertEqual(dist["environments"]["vulkan"]["profile"], "spirv_1_5")
            self.assertEqual(dist["environments"]["d3d12"]["profile"], "sm_6_5")

    def test_variants_typed_options_and_invalid_program_validation(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine, project, sources = root / "engine", root / "project", root / "sources"
            (engine / "engine").mkdir(parents=True)
            (project / "configs").mkdir(parents=True)
            self._write_staged_sources(sources, {"toon/Main.slang": b"// shader\n"})

            # Typed variants (int32, bool, uint32) preserved and identical requirements deduplicated.
            (project / "configs/shader_requirements.json").write_text(json.dumps({
                "programs": [
                    {
                        "path": "toon/Main.slang",
                        "entries": [{"stage": "compute", "name": "Main"}],
                        "variants": [{"SIGNED": -3, "ON": True, "UINT": 7}, {"SIGNED": -3, "ON": True, "UINT": 7}],
                    }
                ]
            }), encoding="utf-8")
            res, usage_out = self._emit(project, engine, sources, "macos", ["vulkan", "metal"])
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            usage = json.loads(usage_out.read_text(encoding="utf-8"))
            self.assertEqual(len(usage["entries"]), 2)
            values = usage["entries"][0]["variant"]
            self.assertEqual(values, {
                "SIGNED": {"type": 1, "value": 0xFFFFFFFD},
                "ON": {"type": 2, "value": 1},
                "UINT": {"type": 0, "value": 7},
            })

            # Missing shader source and out-of-range / invalid bool variants fail explicitly.
            for bad_prog in (
                {"path": "toon/Missing.slang", "entries": [{"stage": "compute", "name": "Main"}]},
                {"path": "toon/Main.slang", "entries": [{"stage": "compute", "name": "Main"}],
                 "variants": [{"MODE": -0x80000001}]},
                {"path": "toon/Main.slang", "entries": [{"stage": "compute", "name": "Main"}],
                 "variants": [{"ON": {"type": 2, "value": 2}}]},
            ):
                (project / "configs/shader_requirements.json").write_text(json.dumps({"programs": [bad_prog]}), encoding="utf-8")
                bad_res, _ = self._emit(project, engine, sources, "macos", ["vulkan"])
                self.assertNotEqual(bad_res.returncode, 0)

    def test_material_stage_projection_editor_bundle_filter_and_duplicate_rejection(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine, project, sources = root / "engine", root / "project", root / "sources"
            (engine / "engine").mkdir(parents=True)
            (project / "assets").mkdir(parents=True)
            (project / "Demo.skyproj").write_text(json.dumps({"name": "Demo", "resourceModules": ["resources.json"]}), encoding="utf-8")
            # Editor bundle program must be skipped while material shaders are collected.
            (project / "resources.json").write_text(json.dumps({"resources": {"owner": "toon", "roots": [{
                "kind": "shader",
                "bundle": "editor",
                "programs": [{"path": "toon/Editor.slang", "entries": [{"stage": "compute", "name": "EditorMain"}]}],
            }]}}), encoding="utf-8")
            self._write_staged_sources(sources, {
                "toon/Editor.slang": b"",
                "toon/V.slang": b"",
                "toon/F.slang": b"",
                "toon/V.slang.json": json.dumps({"sources": [], "variants": []}).encode("utf-8"),
                "toon/F.slang.json": json.dumps({
                    "sources": [{"name": "shader", "width": 1}],
                    "variants": [{"key": "TEXTURED", "source": "shader", "type": "bool"}],
                }).encode("utf-8"),
            })
            material = {
                "techniques": [{
                    "tag": "opaque",
                    "program": {
                        "vertex": {"relativePath": "toon/V.slang", "entry": "Main"},
                        "fragment": {"relativePath": "toon/F.slang", "entry": "Main"},
                    },
                }],
                "properties": [{"name": "TEXTURED", "type": 10, "value": {"index": 7, "value": True}}],
            }
            mat_path = project / "assets/custom.mat"
            mat_path.write_text(json.dumps(material), encoding="utf-8")

            res, usage_out = self._emit(project, engine, sources, "macos", ["vulkan"])
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            usage = json.loads(usage_out.read_text(encoding="utf-8"))
            self.assertEqual(usage["formatVersion"], 3)
            self.assertEqual(len(usage["entries"]), 2)
            by_stage = {e["stage"]: e["variant"] for e in usage["entries"]}
            self.assertEqual(by_stage[1], {})
            self.assertEqual(by_stage[2], {"TEXTURED": {"type": 2, "value": 1}})

            # Duplicate option between program.variant and properties fails.
            material["techniques"][0]["program"]["variant"] = {"TEXTURED": False}
            mat_path.write_text(json.dumps(material), encoding="utf-8")
            dup_res, _ = self._emit(project, engine, sources, "macos", ["vulkan"])
            self.assertNotEqual(dup_res.returncode, 0)
            self.assertIn("duplicate", dup_res.stderr.lower())

            # Unknown option in program.variant fails.
            material["techniques"][0]["program"]["variant"] = {"TYPO": True}
            mat_path.write_text(json.dumps(material), encoding="utf-8")
            unk_res, _ = self._emit(project, engine, sources, "macos", ["vulkan"])
            self.assertNotEqual(unk_res.returncode, 0)
            self.assertIn("unknown", unk_res.stderr.lower())

    def test_platform_target_compatibility_and_environment_baselines(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine, project, sources = root / "engine", root / "project", root / "sources"
            (engine / "engine").mkdir(parents=True)
            (project / "configs").mkdir(parents=True)
            self._write_staged_sources(sources, {"toon/Main.slang": b""})
            (project / "configs/shader_requirements.json").write_text(json.dumps({
                "programs": [{"path": "toon/Main.slang", "entries": [{"stage": "compute", "name": "Main"}]}]
            }), encoding="utf-8")

            # Incompatible platform/target combos rejected.
            for platform, targets in [("ios", ["vulkan"]), ("android", ["metal"]), ("linux", ["d3d12"]), ("harmonyos", ["metal"])]:
                res, _ = self._emit(project, engine, sources, platform, targets)
                self.assertNotEqual(res.returncode, 0, f"expected reject for {platform}/{targets}")

            # Android uses spirv_1_3 (10300); HarmonyOS & Linux use spirv_1_5 (10500) with distinct platform IDs.
            platforms_seen = {}
            for platform, target, expected_profile, expected_ver, expected_pid in (
                ("android", "vulkan", "spirv_1_3", 10300, 4),
                ("harmonyos", "vulkan", "spirv_1_5", 10500, 6),
                ("linux", "vulkan", "spirv_1_5", 10500, 5),
                ("macos", "metal", "metallib_2_3", 20300, 2),
                ("ios", "metal", "metallib_2_3", 20300, 3),
            ):
                dist_out = root / f"dist_{platform}.json"
                res, usage_out = self._emit(project, engine, sources, platform, [target], dist_out=dist_out)
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                env = json.loads(dist_out.read_text(encoding="utf-8"))["environments"][target]
                self.assertEqual(env["profile"], expected_profile)
                self.assertEqual(env["minimumVersion"], expected_ver)
                self.assertEqual(env["platform"], expected_pid)
                platforms_seen[platform] = env

            self.assertNotEqual(platforms_seen["macos"], platforms_seen["ios"])

            # Preset shaderEnvironments overrides canonicalize & sort options.
            (project / "export_presets.json").write_text(json.dumps([{
                "name": "ios-custom",
                "platform": "ios",
                "shaderTargets": ["metal"],
                "shaderEnvironments": {
                    "metal": {
                        "minimumVersion": 20300,
                        "requiredCapabilities": 9,
                        "matrixLayout": 1,
                        "options": ["b", "a", "a"],
                    },
                },
            }]), encoding="utf-8")
            dist_out = root / "dist_ios_custom.json"
            res, _ = self._emit(project, engine, sources, "ios", ["metal"], preset_name="ios-custom", dist_out=dist_out)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            env = json.loads(dist_out.read_text(encoding="utf-8"))["environments"]["metal"]
            self.assertEqual(env["options"], ["a", "b"])
            self.assertEqual(env["requiredCapabilities"], 9)
            self.assertEqual(env["matrixLayout"], 1)

    def test_pack_rejects_previous_or_other_platform_shader_products(self):
        tool = find_asset_tool(test_case=self)
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            cooked = root / "cooked"
            cooked.mkdir()
            (cooked / "catalog.bin").write_bytes(asset_catalog_bytes([]))
            shaders = root / "shaders"
            stage = root / "stage"

            # Legacy v1 distribution.json rejected.
            (shaders / "metal").mkdir(parents=True)
            (shaders / "distribution.json").write_text(json.dumps({"targets": ["metal"]}), encoding="utf-8")
            res = subprocess.run([
                str(tool.resolve()), "pack", "--cooked", str(cooked), "--shaders", str(shaders),
                "--platform", "ios", "--out", str(stage),
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertNotEqual(res.returncode, 0)

            # Valid iOS distribution rejected when packing for macOS.
            write_valid_shader_distribution(shaders, "ios", ["metal"], "shipping")
            res = subprocess.run([
                str(tool.resolve()), "pack", "--cooked", str(cooked), "--shaders", str(shaders),
                "--platform", "macos", "--out", str(stage),
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertNotEqual(res.returncode, 0)
            self.assertFalse((stage / "products/shaders").exists())

            # Matching iOS platform succeeds.
            res = subprocess.run([
                str(tool.resolve()), "pack", "--cooked", str(cooked), "--shaders", str(shaders),
                "--platform", "ios", "--out", str(stage),
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertTrue((stage / "products/shaders/metal/index.bin").is_file())

    def test_water_resources_dxil_omits_tile_local_read_true_while_spirv_and_msl_keep_all_four(self):
        tool = find_asset_tool(test_case=self)
        variant_int = lambda e, k: int((e.get("variant") or {}).get(k, {}).get("value", 0)) if isinstance((e.get("variant") or {}).get(k), dict) else int((e.get("variant") or {}).get(k, 0))
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            project = root / "project"
            sources = root / "sources"
            project.mkdir()
            (project / "Demo.skyproj").write_text(json.dumps({"plugins": []}), encoding="utf-8")

            query, error = pp.query_project(REPO_ROOT, project, asset_tool=tool)
            self.assertEqual(error, "")
            configs = [Path(p).resolve() for p in query["resourceConfigs"]]
            self.assertIn((REPO_ROOT / "engine/water/resources.json").resolve(), configs)
            self.assertEqual(stage_module_sources(configs, sources), "")

            win_res, win_usage_path = self._emit(project, REPO_ROOT, sources, "windows", ["vulkan", "d3d12"])
            self.assertEqual(win_res.returncode, 0, win_res.stdout + win_res.stderr)
            win_usage = json.loads(win_usage_path.read_text(encoding="utf-8"))

            mac_res, mac_usage_path = self._emit(project, REPO_ROOT, sources, "macos", ["metal"])
            self.assertEqual(mac_res.returncode, 0, mac_res.stdout + mac_res.stderr)
            mac_usage = json.loads(mac_usage_path.read_text(encoding="utf-8"))

            all_dxil = [e for e in win_usage["entries"] if e["target"] == 2]
            self.assertGreater(len(all_dxil), 0)
            for entry in all_dxil:
                self.assertEqual(variant_int(entry, "AURORA_TILE_LOCAL_READ"), 0, entry)
                self.assertEqual(variant_int(entry, "AURORA_TILE_DEPTH_LOCAL_READ"), 0, entry)

            vk_water = [e for e in win_usage["entries"] if e["path"] == "water/WaterSurface.slang" and e["target"] == 0]
            dx_water = [e for e in win_usage["entries"] if e["path"] == "water/WaterSurface.slang" and e["target"] == 2]
            mtl_water = [e for e in mac_usage["entries"] if e["path"] == "water/WaterSurface.slang" and e["target"] == 1]
            self.assertEqual(len(vk_water), 16)
            self.assertEqual(len(mtl_water), 16)
            self.assertEqual(len(dx_water), 8)

            expected_eps = {("VSMain", 1), ("VSReactive", 1), ("FSMain", 2), ("FSReactive", 2)}
            for entries, expected_combos in (
                (vk_water, {(0, 0), (0, 1), (1, 0), (1, 1)}),
                (mtl_water, {(0, 0), (0, 1), (1, 0), (1, 1)}),
                (dx_water, {(0, 0), (0, 1)}),
            ):
                by_ep = {}
                for e in entries:
                    by_ep.setdefault((e["entry"], e["stage"]), set()).add(
                        (variant_int(e, "AURORA_TILE_LOCAL_READ"), variant_int(e, "WATER_DEBUG_VIEW"))
                    )
                self.assertEqual(set(by_ep.keys()), expected_eps)
                for combos in by_ep.values():
                    self.assertEqual(combos, expected_combos)

    def test_dxil_filters_tile_depth_local_read_and_material_variants(self):
        find_asset_tool(test_case=self)
        variant_int = lambda e, k: int((e.get("variant") or {}).get(k, {}).get("value", 0)) if isinstance((e.get("variant") or {}).get(k), dict) else int((e.get("variant") or {}).get(k, 0))
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine, project, sources = root / "engine", root / "project", root / "sources"
            (engine / "engine").mkdir(parents=True)
            (project / "configs").mkdir(parents=True)
            (project / "assets").mkdir(parents=True)
            (project / "Demo.skyproj").write_text(json.dumps({"name": "Demo", "plugins": []}), encoding="utf-8")

            tile_mat_companion = {
                "entries": ["VSMain", "FSMain"],
                "sources": [{"name": "shader", "width": 3}],
                "variants": [
                    {"key": "AURORA_TILE_LOCAL_READ", "source": "shader", "type": "bool", "default": False},
                    {"key": "AURORA_TILE_DEPTH_LOCAL_READ", "source": "shader", "type": "bool", "default": False},
                    {"key": "MAT_FLAG", "source": "shader", "type": "bool", "default": False},
                ],
            }
            self._write_staged_sources(sources, {
                "custom/TilePass.slang": b"// synthetic pass\n",
                "custom/TileMat.slang": b"// synthetic material\n",
                "custom/TileMat.slang.json": json.dumps(tile_mat_companion).encode("utf-8"),
            }, owner="custom")

            (project / "configs/shader_requirements.json").write_text(json.dumps({
                "programs": [{
                    "path": "custom/TilePass.slang",
                    "entries": [{"stage": "vertex", "name": "VSMain"}, {"stage": "fragment", "name": "FSMain"}],
                    "variants": [
                        {},
                        {"AURORA_TILE_LOCAL_READ": False, "AURORA_TILE_DEPTH_LOCAL_READ": False, "EXTRA_FLAG": True},
                        {"AURORA_TILE_LOCAL_READ": False, "EXTRA_FLAG": False},
                        {"AURORA_TILE_LOCAL_READ": True, "AURORA_TILE_DEPTH_LOCAL_READ": False},
                        {"AURORA_TILE_LOCAL_READ": False, "AURORA_TILE_DEPTH_LOCAL_READ": True},
                        {"AURORA_TILE_LOCAL_READ": True, "AURORA_TILE_DEPTH_LOCAL_READ": True},
                        {"AURORA_TILE_LOCAL_READ": 1},
                        {"AURORA_TILE_DEPTH_LOCAL_READ": 1},
                    ],
                }]
            }), encoding="utf-8")

            for filename, variant_map in (
                ("mat_tile_off.mat", {"AURORA_TILE_LOCAL_READ": False, "AURORA_TILE_DEPTH_LOCAL_READ": False, "MAT_FLAG": True}),
                ("mat_tile_on.mat", {"AURORA_TILE_LOCAL_READ": True, "MAT_FLAG": False}),
                ("mat_depth_on.mat", {"AURORA_TILE_DEPTH_LOCAL_READ": True, "MAT_FLAG": True}),
                ("mat_both_on.mat", {"AURORA_TILE_LOCAL_READ": True, "AURORA_TILE_DEPTH_LOCAL_READ": True}),
            ):
                (project / "assets" / filename).write_text(json.dumps({
                    "techniques": [{
                        "tag": "opaque",
                        "program": {
                            "vertex": {"relativePath": "custom/TileMat.slang", "entry": "VSMain"},
                            "fragment": {"relativePath": "custom/TileMat.slang", "entry": "FSMain"},
                            "variant": variant_map,
                        },
                    }],
                    "properties": [],
                }), encoding="utf-8")

            win_res, win_usage_path = self._emit(project, engine, sources, "windows", ["vulkan", "d3d12"])
            self.assertEqual(win_res.returncode, 0, win_res.stdout + win_res.stderr)
            win_usage = json.loads(win_usage_path.read_text(encoding="utf-8"))

            mac_res, mac_usage_path = self._emit(project, engine, sources, "macos", ["metal"])
            self.assertEqual(mac_res.returncode, 0, mac_res.stdout + mac_res.stderr)
            mac_usage = json.loads(mac_usage_path.read_text(encoding="utf-8"))

            self.assertEqual(len([e for e in win_usage["entries"] if e["path"] == "custom/TilePass.slang" and e["target"] == 0]), 16)
            self.assertEqual(len([e for e in mac_usage["entries"] if e["path"] == "custom/TilePass.slang" and e["target"] == 1]), 16)
            dx_pass = [e for e in win_usage["entries"] if e["path"] == "custom/TilePass.slang" and e["target"] == 2]
            self.assertEqual(len(dx_pass), 6)
            for e in dx_pass:
                self.assertEqual(variant_int(e, "AURORA_TILE_LOCAL_READ"), 0, e)
                self.assertEqual(variant_int(e, "AURORA_TILE_DEPTH_LOCAL_READ"), 0, e)

            self.assertEqual(len([e for e in win_usage["entries"] if e["path"] == "custom/TileMat.slang" and e["target"] == 0]), 8)
            self.assertEqual(len([e for e in mac_usage["entries"] if e["path"] == "custom/TileMat.slang" and e["target"] == 1]), 8)
            dx_mat = [e for e in win_usage["entries"] if e["path"] == "custom/TileMat.slang" and e["target"] == 2]
            self.assertEqual(len(dx_mat), 2)
            for e in dx_mat:
                self.assertEqual(variant_int(e, "AURORA_TILE_LOCAL_READ"), 0, e)
                self.assertEqual(variant_int(e, "AURORA_TILE_DEPTH_LOCAL_READ"), 0, e)
                self.assertEqual(variant_int(e, "MAT_FLAG"), 1, e)

    def test_water_surface_cooks_cleanly_for_host_targets_with_shader_cook_tool(self):
        asset_tool = find_asset_tool(test_case=self)
        exe_name = "ShaderCookTool.exe" if os.name == "nt" else "ShaderCookTool"
        cook_tool = asset_tool.resolve().parent / exe_name
        if not cook_tool.is_file():
            candidate = pp.shader_cook_tool(REPO_ROOT)
            cook_tool = candidate if candidate is not None and candidate.is_file() else None
        if cook_tool is None:
            self.skipTest("Build ShaderCookTool alongside AssetTool to run WaterSurface cook test")

        if os.name == "nt":
            platform, targets = "windows", ["vulkan", "d3d12"]
        elif sys.platform == "darwin":
            platform, targets = "macos", ["metal"]
        else:
            platform, targets = "linux", ["vulkan"]

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            project, sources, products, ddc = root / "project", root / "sources", root / "products", root / "ddc"
            for d in (project, products, ddc):
                d.mkdir()
            (project / "Demo.skyproj").write_text(json.dumps({"plugins": []}), encoding="utf-8")

            query, error = pp.query_project(REPO_ROOT, project, asset_tool=asset_tool)
            self.assertEqual(error, "")
            configs = [Path(p).resolve() for p in query["resourceConfigs"]]
            self.assertEqual(stage_module_sources(configs, sources), "")

            emit_res, full_usage_path = self._emit(project, REPO_ROOT, sources, platform, targets, dist_out=products / "distribution.json")
            self.assertEqual(emit_res.returncode, 0, emit_res.stdout + emit_res.stderr)
            full_usage = json.loads(full_usage_path.read_text(encoding="utf-8"))
            water_entries = [e for e in full_usage["entries"] if e["path"] == "water/WaterSurface.slang"]
            self.assertGreater(len(water_entries), 0)

            filtered_path = root / "water_surface_usage.json"
            filtered_path.write_text(json.dumps({**full_usage, "entries": water_entries}, indent=2), encoding="utf-8")
            cook_res = subprocess.run(
                [str(cook_tool.resolve()), "--ddc", str(ddc), str(filtered_path), str(sources), str(products)],
                cwd=str(cook_tool.parent), capture_output=True, text=True,
            )
            self.assertEqual(cook_res.returncode, 0, cook_res.stdout + cook_res.stderr)
            for target in targets:
                idx = products / target / "index.bin"
                self.assertTrue(idx.is_file(), f"missing {idx}")
                self.assertGreater(idx.stat().st_size, 8)


if __name__ == "__main__":
    unittest.main()
