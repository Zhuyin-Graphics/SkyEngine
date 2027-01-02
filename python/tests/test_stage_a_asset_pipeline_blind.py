"""Blind Stage A asset pipeline contract and integration tests.

Covers:
1. CMake target dependency-graph contracts:
   - Aurora.Cook.ImageEncoder.Interface + TexComp.{BC,ASTC}.Static decoupling from AuroraCook.Static
   - Terrain.Core.Static decoupling TerrainBuilder.Static from Terrain.Static with zero shared .cpp files
   - SoftBody.Assets / SoftBody.Assets.Static authoring-free Shipping split, SoftBody.Recipe.Static gating,
     sole reflection ownership in SoftBody.Builder, and modules.json / host manifest parity
   - SkyUsd.Exporter sky_add_module + REGISTER_MODULE_TAGGED static packaging coverage
2. SandboxModule::OpenProject / EditorRenderer::MergeProjectShaderBundle Hub parity contract
3. Live AssetTool --emit-shader-usage custom target + shader.spirv + preset override + malformed fail-closed
"""

import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


TESTS_DIR = Path(__file__).resolve().parent
ROOT = TESTS_DIR.parents[1]
sys.path.insert(0, str(TESTS_DIR))
sys.path.insert(0, str(ROOT / "python"))

import package_project as pp
from asset_product_test_helpers import asset_catalog_bytes, find_asset_tool

_MANIFEST_SPEC = importlib.util.spec_from_file_location("module_manifests", ROOT / "python/module_manifests.py")
MODULE_MANIFESTS = importlib.util.module_from_spec(_MANIFEST_SPEC)
_MANIFEST_SPEC.loader.exec_module(MODULE_MANIFESTS)


def _split_cmake_list(text):
    return [item.strip() for item in text.strip().split(";") if item.strip()]


def _extract_target_links(raw_links):
    """Extract target tokens from CMake LINK_LIBRARIES / INTERFACE_LINK_LIBRARIES strings."""
    tokens = set()
    for item in _split_cmake_list(raw_links):
        # Unwrap simple generator expressions like $<LINK_ONLY:Foo> or $<BUILD_INTERFACE:Foo>.
        cleaned = re.sub(r"\$<[^:>]+:([^>]+)>", r"\1", item)
        for part in cleaned.split(";"):
            part = part.strip()
            if part and not part.startswith("$<"):
                tokens.add(part)
    return tokens


def _normalize_cpp_sources(sources_text, source_dir_text):
    base = Path(source_dir_text.strip())
    result = set()
    for raw in _split_cmake_list(sources_text):
        if raw.startswith("$<"):
            continue
        p = Path(raw)
        if not p.is_absolute():
            p = base / p
        if p.suffix.lower() in {".c", ".cc", ".cpp", ".cxx", ".m", ".mm"}:
            resolved = p.resolve().as_posix()
            if os.name == "nt":
                resolved = resolved.lower()
            result.add(resolved)
    return result


class StageACmakeAndManifestContractsBlindTest(unittest.TestCase):
    def configure(self, body):
        temporary = tempfile.TemporaryDirectory(prefix="sky-stagea-cmake-")
        self.addCleanup(temporary.cleanup)
        source = Path(temporary.name).resolve()
        (source / "CMakeLists.txt").write_text(
            f'''cmake_minimum_required(VERSION 3.19)
project(StageAContracts LANGUAGES CXX)
enable_testing()
set(ENGINE_ROOT "{ROOT.as_posix()}")
include("{ROOT.as_posix()}/cmake/functions.cmake")
{body}
''',
            encoding="utf-8",
        )
        build = source / "build"
        result = subprocess.run(
            ["cmake", "-S", str(source), "-B", str(build)],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=120,
        )
        return result, build

    def test_texcomp_plugins_link_image_encoder_interface_not_aurora_cook(self):
        # 1. Full configure with engine/aurora/cook + plugins/texcomp/{bc,astc}.
        result, build = self.configure(
            f'''
set(SKY_DEVELOP ON)
set(SKY_MOBILE OFF)
set(SKY_BUILD_TEST OFF)
set(SKY_MODULE_PACKAGING static)
function(sky_find_3rd)
endfunction()
foreach(dep Core Framework Aurora.Assets.Static Aurora.RHI.Data.Static Animation.Authoring.Static Animation.Assets.Static Physics.SoftBody.Interface)
    add_library(${{dep}} INTERFACE)
endforeach()
foreach(tp 3rdParty::stb 3rdParty::assimp 3rdParty::meshoptimizer 3rdParty::bc7enc_rdo 3rdParty::astc)
    add_library(${{tp}} INTERFACE IMPORTED)
endforeach()
add_subdirectory("{ROOT.as_posix()}/engine/aurora/cook" aurora_cook)
add_subdirectory("{ROOT.as_posix()}/plugins/texcomp/bc" texcomp_bc)
add_subdirectory("{ROOT.as_posix()}/plugins/texcomp/astc" texcomp_astc)

foreach(tgt Aurora.Cook.ImageEncoder.Interface AuroraCook.Static TexComp.BC.Static TexComp.BC TexComp.ASTC.Static TexComp.ASTC)
    if(TARGET ${{tgt}})
        get_target_property(t_type ${{tgt}} TYPE)
        get_target_property(t_links ${{tgt}} LINK_LIBRARIES)
        get_target_property(t_ilinks ${{tgt}} INTERFACE_LINK_LIBRARIES)
        get_target_property(t_iincs ${{tgt}} INTERFACE_INCLUDE_DIRECTORIES)
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.type" "${{t_type}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.links" "${{t_links}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.ilinks" "${{t_ilinks}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.iincs" "${{t_iincs}}")
    endif()
endforeach()
'''
        )
        self.assertEqual(result.returncode, 0, result.stdout)

        # Aurora.Cook.ImageEncoder.Interface is a Core-only INTERFACE target exposing image/include.
        self.assertEqual((build / "Aurora.Cook.ImageEncoder.Interface.type").read_text().strip(), "INTERFACE_LIBRARY")
        iface_links = _extract_target_links((build / "Aurora.Cook.ImageEncoder.Interface.ilinks").read_text())
        self.assertIn("Core", iface_links)
        for forbidden in (
            "AuroraCook.Static",
            "Framework",
            "3rdParty::stb",
            "3rdParty::assimp",
            "3rdParty::meshoptimizer",
            "Animation.Assets.Static",
            "Physics.SoftBody.Interface",
        ):
            self.assertNotIn(forbidden, iface_links)
        iface_incs = (build / "Aurora.Cook.ImageEncoder.Interface.iincs").read_text().replace("\\", "/")
        self.assertIn("engine/aurora/cook/image/include", iface_incs)

        # AuroraCook.Static links Aurora.Cook.ImageEncoder.Interface.
        cook_links = _extract_target_links((build / "AuroraCook.Static.links").read_text()) | _extract_target_links(
            (build / "AuroraCook.Static.ilinks").read_text()
        )
        self.assertIn("Aurora.Cook.ImageEncoder.Interface", cook_links)

        # TexComp.BC.Static and TexComp.ASTC.Static link Aurora.Cook.ImageEncoder.Interface and NEVER AuroraCook.Static.
        for plugin_static, codec_lib in (("TexComp.BC.Static", "3rdParty::bc7enc_rdo"), ("TexComp.ASTC.Static", "3rdParty::astc")):
            links = _extract_target_links((build / f"{plugin_static}.links").read_text())
            ilinks = _extract_target_links((build / f"{plugin_static}.ilinks").read_text())
            all_links = links | ilinks
            self.assertIn("Aurora.Cook.ImageEncoder.Interface", all_links, f"{plugin_static}: {all_links}")
            self.assertIn("Core", all_links, f"{plugin_static}: {all_links}")
            self.assertIn(codec_lib, all_links, f"{plugin_static}: {all_links}")
            self.assertNotIn("AuroraCook.Static", all_links, f"{plugin_static} must not link AuroraCook.Static")

        for plugin_mod, plugin_static in (("TexComp.BC", "TexComp.BC.Static"), ("TexComp.ASTC", "TexComp.ASTC.Static")):
            all_links = _extract_target_links((build / f"{plugin_mod}.links").read_text()) | _extract_target_links(
                (build / f"{plugin_mod}.ilinks").read_text()
            )
            self.assertIn(plugin_static, all_links)
            self.assertIn("Framework", all_links)
            self.assertNotIn("AuroraCook.Static", all_links)

        # 2. Ultimate isolation proof: TexComp.{BC,ASTC} configure cleanly WITHOUT AuroraCook.Static existing at all.
        isolated, _ = self.configure(
            f'''
set(SKY_DEVELOP ON)
set(SKY_MOBILE OFF)
set(SKY_BUILD_TEST OFF)
set(SKY_MODULE_PACKAGING static)
function(sky_find_3rd)
endfunction()
foreach(dep Core Framework Aurora.Cook.ImageEncoder.Interface)
    add_library(${{dep}} INTERFACE)
endforeach()
foreach(tp 3rdParty::bc7enc_rdo 3rdParty::astc)
    add_library(${{tp}} INTERFACE IMPORTED)
endforeach()
add_subdirectory("{ROOT.as_posix()}/plugins/texcomp/bc" texcomp_bc)
add_subdirectory("{ROOT.as_posix()}/plugins/texcomp/astc" texcomp_astc)
'''
        )
        self.assertEqual(isolated.returncode, 0, isolated.stdout)

    def test_terrain_builder_links_terrain_core_not_runtime_and_zero_shared_cpp(self):
        for develop in (True, False):
            with self.subTest(develop=develop):
                result, build = self.configure(
                    f'''
set(SKY_DEVELOP {"ON" if develop else "OFF"})
set(SKY_MOBILE OFF)
set(SKY_BUILD_TEST OFF)
set(SKY_MODULE_PACKAGING static)
foreach(dep Core Framework Terrain Navigation Physics Water Water.Interface Aurora.Core.Static Aurora.Pipeline.Static Aurora.WorldBridge.Interface)
    add_library(${{dep}} INTERFACE)
endforeach()
add_subdirectory("{ROOT.as_posix()}/plugins/terrain" terrain)

foreach(tgt Terrain.Core.Static Terrain.Static TerrainBuilder.Static)
    if(TARGET ${{tgt}})
        get_target_property(t_type ${{tgt}} TYPE)
        get_target_property(t_pic ${{tgt}} POSITION_INDEPENDENT_CODE)
        get_target_property(t_links ${{tgt}} LINK_LIBRARIES)
        get_target_property(t_ilinks ${{tgt}} INTERFACE_LINK_LIBRARIES)
        get_target_property(t_srcs ${{tgt}} SOURCES)
        get_target_property(t_sdir ${{tgt}} SOURCE_DIR)
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.type" "${{t_type}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.pic" "${{t_pic}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.links" "${{t_links}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.ilinks" "${{t_ilinks}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.srcs" "${{t_srcs}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.sdir" "${{t_sdir}}")
    endif()
endforeach()
'''
                )
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertEqual((build / "Terrain.Core.Static.type").read_text().strip(), "STATIC_LIBRARY")
                self.assertIn((build / "Terrain.Core.Static.pic").read_text().strip().upper(), {"ON", "1", "TRUE"})

                core_links = _extract_target_links((build / "Terrain.Core.Static.links").read_text()) | _extract_target_links(
                    (build / "Terrain.Core.Static.ilinks").read_text()
                )
                for req in ("Terrain", "Terrain.Assets.Static", "Framework", "Core"):
                    self.assertIn(req, core_links)
                self.assertNotIn("Terrain.Static", core_links)

                runtime_links = _extract_target_links((build / "Terrain.Static.links").read_text()) | _extract_target_links(
                    (build / "Terrain.Static.ilinks").read_text()
                )
                self.assertIn("Terrain.Core.Static", runtime_links)

                core_cpps = _normalize_cpp_sources(
                    (build / "Terrain.Core.Static.srcs").read_text(),
                    (build / "Terrain.Core.Static.sdir").read_text(),
                )
                runtime_cpps = _normalize_cpp_sources(
                    (build / "Terrain.Static.srcs").read_text(),
                    (build / "Terrain.Static.sdir").read_text(),
                )
                self.assertEqual(core_cpps & runtime_cpps, set(), "Terrain.Static and Terrain.Core.Static must share zero .cpp files")

                core_basenames = {Path(p).name for p in core_cpps}
                runtime_basenames = {Path(p).name for p in runtime_cpps}
                for expected_core in ("terrainsource.cpp", "terraingenerator.cpp", "terrainassetbuilder.cpp"):
                    self.assertIn(expected_core, {b.lower() for b in core_basenames})
                    self.assertNotIn(expected_core, {b.lower() for b in runtime_basenames})

                if develop:
                    self.assertTrue((build / "TerrainBuilder.Static.links").exists())
                    builder_links = _extract_target_links((build / "TerrainBuilder.Static.links").read_text()) | _extract_target_links(
                        (build / "TerrainBuilder.Static.ilinks").read_text()
                    )
                    self.assertIn("Terrain.Core.Static", builder_links)
                    self.assertIn("Terrain.Assets.Static", builder_links)
                    self.assertIn("Navigation", builder_links)
                    self.assertIn("Framework", builder_links)
                    self.assertNotIn("Terrain.Static", builder_links, "TerrainBuilder.Static must not link runtime Terrain.Static")
                else:
                    self.assertFalse((build / "TerrainBuilder.Static.links").exists())

    def test_softbody_assets_authoring_free_split_recipe_ownership_and_manifests(self):
        profiles = (
            ("shipping", False, False, False),
            ("develop_editor", True, False, True),
            ("test_only", False, True, False),
        )
        for label, develop, tests, sandbox in profiles:
            with self.subTest(profile=label):
                result, build = self.configure(
                    f'''
set(SKY_BUILD_ANIMATION ON)
set(SKY_DEVELOP {"ON" if develop else "OFF"})
set(SKY_BUILD_TEST {"ON" if tests else "OFF"})
set(SKY_BUILD_SANDBOX {"ON" if sandbox else "OFF"})
set(SKY_MOBILE OFF)
set(SKY_MODULE_PACKAGING static)
foreach(dep Core Framework Physics.SoftBody.Interface Animation EditorCore Aurora.Render.Editor.Contract AuroraCook.Static)
    add_library(${{dep}} INTERFACE)
endforeach()
add_library(3rdParty::googletest INTERFACE IMPORTED)
add_subdirectory("{ROOT.as_posix()}/plugins/softbody" softbody)

foreach(tgt SoftBody.Assets.Static SoftBody.Assets SoftBody.Recipe.Static SoftBody.Builder.Static SoftBody.Editor.Static SoftBody.AssetsTest)
    if(TARGET ${{tgt}})
        get_target_property(t_links ${{tgt}} LINK_LIBRARIES)
        get_target_property(t_ilinks ${{tgt}} INTERFACE_LINK_LIBRARIES)
        get_target_property(t_srcs ${{tgt}} SOURCES)
        get_target_property(t_sdir ${{tgt}} SOURCE_DIR)
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.links" "${{t_links}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.ilinks" "${{t_ilinks}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.srcs" "${{t_srcs}}")
        file(WRITE "${{CMAKE_BINARY_DIR}}/${{tgt}}.sdir" "${{t_sdir}}")
    endif()
endforeach()
'''
                )
                self.assertEqual(result.returncode, 0, result.stdout)

                # SoftBody.Assets.Static and SoftBody.Assets NEVER link SoftBody.Authoring.Static or SoftBody.Recipe.Static.
                for runtime_tgt in ("SoftBody.Assets.Static", "SoftBody.Assets"):
                    all_links = _extract_target_links((build / f"{runtime_tgt}.links").read_text()) | _extract_target_links(
                        (build / f"{runtime_tgt}.ilinks").read_text()
                    )
                    self.assertNotIn("SoftBody.Authoring.Static", all_links, f"{label}:{runtime_tgt}")
                    self.assertNotIn("SoftBody.Recipe.Static", all_links, f"{label}:{runtime_tgt}")

                assets_cpps = _normalize_cpp_sources(
                    (build / "SoftBody.Assets.Static.srcs").read_text(),
                    (build / "SoftBody.Assets.Static.sdir").read_text(),
                )
                self.assertNotIn("softbodyrecipe.cpp", {Path(p).name.lower() for p in assets_cpps})

                expect_recipe = develop or tests or sandbox
                self.assertEqual((build / "SoftBody.Recipe.Static.links").exists(), expect_recipe, label)
                if expect_recipe:
                    recipe_links = _extract_target_links((build / "SoftBody.Recipe.Static.links").read_text()) | _extract_target_links(
                        (build / "SoftBody.Recipe.Static.ilinks").read_text()
                    )
                    self.assertIn("SoftBody.Assets.Static", recipe_links)
                    self.assertIn("SoftBody.Authoring.Static", recipe_links)
                    self.assertIn("Framework", recipe_links)
                    recipe_cpps = _normalize_cpp_sources(
                        (build / "SoftBody.Recipe.Static.srcs").read_text(),
                        (build / "SoftBody.Recipe.Static.sdir").read_text(),
                    )
                    self.assertIn("softbodyrecipe.cpp", {Path(p).name.lower() for p in recipe_cpps})
                    self.assertEqual(assets_cpps & recipe_cpps, set())

                if develop:
                    builder_links = _extract_target_links((build / "SoftBody.Builder.Static.links").read_text()) | _extract_target_links(
                        (build / "SoftBody.Builder.Static.ilinks").read_text()
                    )
                    self.assertIn("SoftBody.Recipe.Static", builder_links)
                if sandbox:
                    editor_links = _extract_target_links((build / "SoftBody.Editor.Static.links").read_text()) | _extract_target_links(
                        (build / "SoftBody.Editor.Static.ilinks").read_text()
                    )
                    self.assertIn("SoftBody.Recipe.Static", editor_links)
                if tests:
                    test_links = _extract_target_links((build / "SoftBody.AssetsTest.links").read_text()) | _extract_target_links(
                        (build / "SoftBody.AssetsTest.ilinks").read_text()
                    )
                    self.assertIn("SoftBody.Recipe.Static", test_links)

        # Sole reflection ownership check in module source files.
        assets_mod_cpp = (ROOT / "plugins/softbody/core/assets/module/SoftBodyAssetsModule.cpp").read_text(encoding="utf-8")
        builder_mod_cpp = (ROOT / "plugins/softbody/builder/module/SoftBodyBuilderModule.cpp").read_text(encoding="utf-8")
        self.assertNotIn("RegisterSoftBodyRecipeTypes", assets_mod_cpp)
        self.assertIn("RegisterSoftBodyRecipeTypes", builder_mod_cpp)

        # Manifest registry parity and SoftBody.Builder placement.
        self.assertEqual(MODULE_MANIFESTS.validate_registry_and_manifests(ROOT), [])

        for rel in ("configs/modules.json", "configs/modules_editor.json"):
            entries = {m["name"]: m for m in json.loads((ROOT / rel).read_text(encoding="utf-8"))["modules"]}
            self.assertIn("SoftBody.Builder", entries["SoftBody.Editor"].get("dependencies", []), rel)

        for rel in ("configs/modules_game.json", "engine/templates/game/configs/modules_game.json", "configs/modules_asset_audit.json"):
            entries = json.loads((ROOT / rel).read_text(encoding="utf-8"))["modules"]
            names = {m["name"] for m in entries}
            referenced = names | {
                dep for m in entries for field in ("dependencies", "optionalDependencies") for dep in m.get(field, [])
            }
            self.assertNotIn("SoftBody.Builder", referenced, rel)

    def test_sky_usd_exporter_uses_sky_add_module_and_register_module_tagged(self):
        # 1. Static packaging registers SkyUsd.Exporter in SKY_STATIC_MODULE_TARGETS and generates its factory.
        result, build = self.configure(
            f'''
set(SKY_DEVELOP ON)
set(SKY_MOBILE OFF)
set(SKY_BUILD_TEST OFF)
set(SKY_MODULE_PACKAGING static)
foreach(dep SkyUsd.Core Content.Assets.Static Aurora.Assets.Static Animation.Assets.Static Framework Core)
    add_library(${{dep}} INTERFACE)
endforeach()
add_subdirectory("{ROOT.as_posix()}/plugins/usd/exporter" usd_exporter)
get_property(static_targets GLOBAL PROPERTY SKY_STATIC_MODULE_TARGETS)
file(WRITE "${{CMAKE_BINARY_DIR}}/static-targets.txt" "${{static_targets}}")
sky_generate_static_modules("${{CMAKE_BINARY_DIR}}/RegisterStaticModules.cpp")
'''
        )
        self.assertEqual(result.returncode, 0, result.stdout)
        static_targets = _split_cmake_list((build / "static-targets.txt").read_text(encoding="utf-8"))
        self.assertIn("SkyUsd.Exporter", static_targets)
        generated = (build / "RegisterStaticModules.cpp").read_text(encoding="utf-8")
        self.assertIn('"SkyUsd.Exporter"', generated)
        self.assertIn("sky_module_create_SkyUsd_Exporter", generated)

        # 2. Dynamic packaging still builds SkyUsd.Exporter cleanly as a SHARED module.
        dyn_res, dyn_build = self.configure(
            f'''
set(SKY_DEVELOP ON)
set(SKY_MOBILE OFF)
set(SKY_BUILD_TEST OFF)
set(SKY_MODULE_PACKAGING dynamic)
foreach(dep SkyUsd.Core Content.Assets.Static Aurora.Assets.Static Animation.Assets.Static Framework Core)
    add_library(${{dep}} INTERFACE)
endforeach()
add_subdirectory("{ROOT.as_posix()}/plugins/usd/exporter" usd_exporter)
get_target_property(t_type SkyUsd.Exporter TYPE)
file(WRITE "${{CMAKE_BINARY_DIR}}/dyn-type.txt" "${{t_type}}")
'''
        )
        self.assertEqual(dyn_res.returncode, 0, dyn_res.stdout)
        self.assertEqual((dyn_build / "dyn-type.txt").read_text(encoding="utf-8").strip(), "SHARED_LIBRARY")

        # 3. UsdExporterModule.cpp uses REGISTER_MODULE_TAGGED(sky::usd::UsdExporterModule) and NOT raw REGISTER_MODULE(.
        exporter_cpp = (ROOT / "plugins/usd/exporter/module/UsdExporterModule.cpp").read_text(encoding="utf-8")
        self.assertIn("REGISTER_MODULE_TAGGED(sky::usd::UsdExporterModule)", exporter_cpp)
        self.assertIsNone(re.search(r"\bREGISTER_MODULE\s*\(", exporter_cpp))

    def test_sandbox_open_project_and_editor_renderer_hub_shader_merge_contract(self):
        renderer_h = (ROOT / "engine/sandbox/render/include/editor/render/EditorRenderer.h").read_text(encoding="utf-8")
        self.assertRegex(
            renderer_h,
            r"bool\s+MergeProjectShaderBundle\s*\(\s*const\s+FileSystemPtr\s*&\s*\w+\s*,\s*std::string\s*&\s*\w+\s*\)",
        )

        sandbox_cpp = (ROOT / "engine/sandbox/module/src/SandboxModule.cpp").read_text(encoding="utf-8")
        open_idx = sandbox_cpp.find("void SandboxModule::OpenProject(")
        self.assertNotEqual(open_idx, -1)
        # Inspect OpenProject function body up to the next SandboxModule:: method definition.
        next_method_idx = sandbox_cpp.find("void SandboxModule::", open_idx + 32)
        self.assertNotEqual(next_method_idx, -1)
        open_body = sandbox_cpp[open_idx:next_method_idx]

        self.assertIn("project.resourceModules", open_body)
        self.assertIn("StageProjectShaderBundle", open_body)
        self.assertIn("MergeProjectShaderBundle", open_body)
        self.assertIn("BuildEditor", open_body)
        self.assertLess(
            open_body.find("StageProjectShaderBundle"),
            open_body.find("BuildEditor"),
            "StageProjectShaderBundle must run before BuildEditor in SandboxModule::OpenProject",
        )
        self.assertLess(
            open_body.find("MergeProjectShaderBundle"),
            open_body.find("BuildEditor"),
            "MergeProjectShaderBundle must run before BuildEditor in SandboxModule::OpenProject",
        )


class StageAAssetToolShaderUsageBlindTest(unittest.TestCase):
    def _run_emit(self, asset_tool, project_dir, cooked_dir, shader_sources_dir, usage_out, dist_out, extra_args):
        cmd = [
            str(asset_tool.resolve()),
            "--emit-shader-usage",
            str(usage_out),
            "--distribution-out",
            str(dist_out),
            "--project",
            str(project_dir),
            "--engine",
            str(ROOT),
            "--cooked",
            str(cooked_dir),
            "--shader-sources",
            str(shader_sources_dir),
            *extra_args,
        ]
        return subprocess.run(cmd, cwd=str(asset_tool.parent), capture_output=True, text=True, timeout=120)

    def test_emit_shader_usage_custom_target_spirv_preset_override_and_malformed_rejection(self):
        asset_tool = find_asset_tool(
            test_case=self,
            skip_reason="Build AssetTool to run Stage A --emit-shader-usage integration tests",
        )

        with tempfile.TemporaryDirectory(prefix="sky-stagea-shader-usage-") as tmp:
            root = Path(tmp)
            project = root / "StageAShaderProj"
            (project / "configs").mkdir(parents=True)
            (project / "assets").mkdir(parents=True)
            cooked_dir = root / "cooked"
            cooked_dir.mkdir(parents=True)
            (cooked_dir / "catalog.bin").write_bytes(asset_catalog_bytes([]))

            (project / "StageAShaderProj.skyproj").write_text(
                json.dumps(
                    {
                        "id": "stagea_shader_proj",
                        "name": "StageAShaderProj",
                        "modules": [],
                        "plugins": [],
                    },
                    indent=2,
                ),
                encoding="utf-8",
            )

            cook_targets = {
                "targets": {
                    "android_vk14": {
                        "extends": "android",
                        "shader": {"targets": ["vulkan"], "spirv": "1.4"},
                    },
                    "android_vk16": {
                        "extends": "android",
                        "shader": {"targets": ["vulkan"], "spirv": "1.6"},
                    },
                }
            }
            (project / "configs/cook_targets.jsonc").write_text(json.dumps(cook_targets, indent=2), encoding="utf-8")

            presets = [
                {
                    "name": "android_vk14_preset_override",
                    "platform": "android",
                    "cookTarget": "android_vk14",
                    "shaderTargets": ["vulkan"],
                    "shaderEnvironments": {
                        "vulkan": {
                            "profile": "spirv_1_5",
                            "minimumVersion": 10500,
                        }
                    },
                }
            ]
            (project / "export_presets.json").write_text(json.dumps(presets, indent=2), encoding="utf-8")

            sources_dir = root / "shader_sources"
            query, err = pp.query_project(ROOT, project, asset_tool=asset_tool)
            self.assertEqual(err, "", f"query_project failed: {err}")
            configs = [Path(p) for p in query["resourceConfigs"]]
            self.assertEqual(pp.stage_module_sources(configs, sources_dir), "")

            # 1. Custom target extending android with shader.spirv = "1.4" (explicit --target + --platform).
            usage_14 = root / "usage_14.json"
            dist_14 = root / "dist_14.json"
            res = self._run_emit(
                asset_tool, project, cooked_dir, sources_dir, usage_14, dist_14,
                ["--target", "android_vk14", "--platform", "android"],
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            dist_doc = json.loads(dist_14.read_text(encoding="utf-8"))
            self.assertEqual(dist_doc["platform"], "android")
            self.assertEqual(dist_doc["environments"]["vulkan"]["profile"], "spirv_1_4")
            self.assertEqual(dist_doc["environments"]["vulkan"]["minimumVersion"], 10400)

            usage_doc = json.loads(usage_14.read_text(encoding="utf-8"))
            self.assertEqual(usage_doc["formatVersion"], 3)
            self.assertTrue(usage_doc["entries"], "Expected non-empty shader usage entries")
            for entry in usage_doc["entries"]:
                env = entry["environment"]
                self.assertEqual(env["profile"], "spirv_1_4")
                self.assertEqual(env["minimumVersion"], 10400)

            # 2. Custom target via --target alone (platform inferred from extends: "android").
            usage_14_inferred = root / "usage_14_inferred.json"
            dist_14_inferred = root / "dist_14_inferred.json"
            res = self._run_emit(
                asset_tool, project, cooked_dir, sources_dir, usage_14_inferred, dist_14_inferred,
                ["--target", "android_vk14"],
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            dist_inf_doc = json.loads(dist_14_inferred.read_text(encoding="utf-8"))
            self.assertEqual(dist_inf_doc["platform"], "android")
            self.assertEqual(dist_inf_doc["environments"]["vulkan"]["profile"], "spirv_1_4")
            self.assertEqual(dist_inf_doc["environments"]["vulkan"]["minimumVersion"], 10400)

            # 3. Second custom target with shader.spirv = "1.6" -> spirv_1_6 / 10600.
            usage_16 = root / "usage_16.json"
            dist_16 = root / "dist_16.json"
            res = self._run_emit(
                asset_tool, project, cooked_dir, sources_dir, usage_16, dist_16,
                ["--target", "android_vk16", "--platform", "android"],
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            dist_16_doc = json.loads(dist_16.read_text(encoding="utf-8"))
            self.assertEqual(dist_16_doc["environments"]["vulkan"]["profile"], "spirv_1_6")
            self.assertEqual(dist_16_doc["environments"]["vulkan"]["minimumVersion"], 10600)

            # 4. Preset shaderEnvironments override takes precedence over cook_targets.jsonc shader.spirv.
            usage_ov = root / "usage_ov.json"
            dist_ov = root / "dist_ov.json"
            res = self._run_emit(
                asset_tool, project, cooked_dir, sources_dir, usage_ov, dist_ov,
                ["--target", "android_vk14", "--platform", "android", "--preset", "android_vk14_preset_override"],
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            dist_ov_doc = json.loads(dist_ov.read_text(encoding="utf-8"))
            self.assertEqual(dist_ov_doc["environments"]["vulkan"]["profile"], "spirv_1_5")
            self.assertEqual(dist_ov_doc["environments"]["vulkan"]["minimumVersion"], 10500)

            # 5. Regression: --platform windows without --target continues working cleanly.
            usage_win = root / "usage_win.json"
            dist_win = root / "dist_win.json"
            res = self._run_emit(
                asset_tool, project, cooked_dir, sources_dir, usage_win, dist_win,
                ["--platform", "windows", "--shader-target", "vulkan"],
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            dist_win_doc = json.loads(dist_win.read_text(encoding="utf-8"))
            self.assertEqual(dist_win_doc["platform"], "windows")
            self.assertEqual(dist_win_doc["environments"]["vulkan"]["profile"], "spirv_1_5")
            self.assertEqual(dist_win_doc["environments"]["vulkan"]["minimumVersion"], 10500)

            # 6. Malformed shader.spirv values fail closed with non-zero exit code.
            for idx, bad_spirv in enumerate(("bad", "1", "1.2.3", "1.a", ".4", "1.", "-1.4", "1.4 ")):
                with self.subTest(bad_spirv=bad_spirv):
                    bad_targets = {
                        "targets": {
                            "android_bad": {
                                "extends": "android",
                                "shader": {"targets": ["vulkan"], "spirv": bad_spirv},
                            }
                        }
                    }
                    (project / "configs/cook_targets.jsonc").write_text(json.dumps(bad_targets, indent=2), encoding="utf-8")
                    bad_usage = root / f"usage_bad_{idx}.json"
                    bad_dist = root / f"dist_bad_{idx}.json"
                    res = self._run_emit(
                        asset_tool, project, cooked_dir, sources_dir, bad_usage, bad_dist,
                        ["--target", "android_bad", "--platform", "android"],
                    )
                    self.assertNotEqual(res.returncode, 0, f"Malformed spirv {bad_spirv!r} unexpectedly succeeded")
                    self.assertFalse(bad_dist.exists(), f"Malformed spirv {bad_spirv!r} must not emit distribution.json")


if __name__ == "__main__":
    unittest.main()
