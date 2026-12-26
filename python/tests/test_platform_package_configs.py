"""Regression coverage for native platform startup configs without build tools (V3)."""

import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock
import uuid
import xml.etree.ElementTree as ET

TESTS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS_DIR))
from asset_product_test_helpers import asset_catalog_bytes, checksum, product_bytes, write_valid_shader_distribution

SCRIPT = Path(__file__).resolve().parents[1] / "package_project.py"
SPEC = importlib.util.spec_from_file_location("package_project", SCRIPT)
PACKAGE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PACKAGE)


def _write_world_product(cooked_dir, logical_path):
    uid = str(uuid.uuid4()).upper()
    kind = b"World"
    payload = struct.pack("<IIIIIII", 0x444C5257, 3, 16, 0, 0, 0, 0)
    body = struct.pack("<I", len(kind)) + kind + struct.pack("<I", 0) + struct.pack("<I", len(payload)) + payload
    path = cooked_dir / uid[:2] / f"{uid}.bin"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(product_bytes(uid, body))
    return {"uuid": uid, "type": "World", "path": logical_path, "headerSize": len(body), "contentChecksum": checksum(body)}


class PlatformPackageConfigTest(unittest.TestCase):
    def _asset_tool(self):
        tool = PACKAGE.find_asset_tool(PACKAGE.REPO_ROOT)
        if tool is None:
            self.skipTest("Build AssetTool to run C++ pack config staging tests")
        return tool

    def test_install_identity_obeys_each_platform_character_rules(self):
        cases = {
            'android': (['com.example.app', 'com.example.my_app'], ['com.example.my-app', 'com.123.app', 'single']),
            'harmonyos': (['com.example.app', 'com.123.app', 'com.ex_ample.app'],
                         ['com.foo', 'com.foo_.app', 'com.example.my-app', 'com.example.' + 'a' * 117]),
            'ios': (['com.example.my-game', 'com.123.app'], ['com.example.my_app', 'com.example app']),
            'macos': (['com.example.my-game', 'com.123.app'], ['com.example.my_app', 'com.example app']),
        }
        with tempfile.TemporaryDirectory() as temp, mock.patch('builtins.print'):
            PACKAGE.cmd_create(SimpleNamespace(engine=None, dir=temp, name='Identity', force=False))
            project = Path(temp) / 'Identity'
            for platform, (valid, invalid) in cases.items():
                for value in valid + invalid + ['', None, 17]:
                    with self.subTest(platform=platform, value=value):
                        preset = {'name': 'test', 'platform': platform, 'bundleId': value}
                        (project / 'export_presets.json').write_text(json.dumps([preset]), encoding='utf-8')
                        self.assertEqual(PACKAGE._resolve(project, 'test') is not None, value in valid)

    def test_install_ids_are_per_preset_and_java_namespace_survives_rename(self):
        with tempfile.TemporaryDirectory() as temp, mock.patch('builtins.print'):
            PACKAGE.cmd_create(SimpleNamespace(engine=None, dir=temp, name='Identity', force=False))
            project = Path(temp) / 'Identity'
            descriptor = project / 'Identity.skyproj'
            data = json.loads(descriptor.read_text())
            self.assertNotIn('applicationId', data['settings'])
            data['settings']['applicationId'] = 'com.legacy.ignored'
            data['name'] = 'Renamed'
            descriptor.write_text(json.dumps(data), encoding='utf-8')
            presets_path = project / 'export_presets.json'
            presets = json.loads(presets_path.read_text())
            for preset in presets:
                preset['bundleId'] = 'com.example.' + preset['platform']
            presets_path.write_text(json.dumps(presets), encoding='utf-8')
            java = next((project / 'native/android/java').rglob('SkyEngineActivity.java'))
            original = java.read_bytes()
            for platform in ('android', 'harmonyos', 'ios', 'macos'):
                resolved = PACKAGE._resolve(project, 'Identity-' + platform)
                self.assertIsNotNone(resolved)
                tokens = resolved[2]
                self.assertEqual(tokens['{{APPLICATION_ID}}'], 'com.example.' + platform)
                if platform == 'android':
                    self.assertEqual(tokens['{{ANDROID_NAMESPACE}}'], 'com.skyengine.identity')
            self.assertEqual(java.read_bytes(), original)

    def test_missing_install_id_does_not_fall_back_to_descriptor_or_mutate_output(self):
        with tempfile.TemporaryDirectory() as temp, mock.patch('builtins.print'):
            PACKAGE.cmd_create(SimpleNamespace(engine=None, dir=temp, name='Identity', force=False))
            project = Path(temp) / 'Identity'
            (project / 'Identity.skyproj').write_text(
                '{"name":"Identity","settings":{"applicationId":"com.legacy.shared"}}', encoding='utf-8')
            preset = {'name': 'test', 'platform': 'android'}
            for value in (None, '', 'bad id', 17):
                if value is not None:
                    preset['bundleId'] = value
                (project / 'export_presets.json').write_text(json.dumps([preset]), encoding='utf-8')
                with mock.patch.object(PACKAGE, '_prepare') as prepare:
                    self.assertEqual(PACKAGE.cmd_package(SimpleNamespace(engine=None, project=project, preset='test')), 1)
                    prepare.assert_not_called()

    def test_relative_project_paths_survive_external_tool_working_directories(self):
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as temp:
            root = Path(temp)
            engine, project = root / "engine", root / "project"
            (project / "assets").mkdir(parents=True)
            source = project / "assets/main.world"
            source.write_text('{"actors": [], "assetRoots": []}', encoding="utf-8")
            descriptor = project / "Relative.skyproj"
            descriptor.write_text('{"name": "Relative"}', encoding="utf-8")
            (project / "export_presets.json").write_text(json.dumps([
                {"name": "Relative-android", "platform": "android", "bundleId": "com.example.relative"}
            ]), encoding="utf-8")
            launcher = project / 'native/android/java/SkyEngineActivity.java'
            launcher.parent.mkdir(parents=True)
            launcher.write_text('package com.example.launcher;', encoding='utf-8')
            tool = engine / "output/bin/AssetTool"
            tool.parent.mkdir(parents=True)

            def cook(command, cwd):
                argument = Path(command[command.index("--project") + 1])
                self.assertTrue(argument.is_absolute())
                self.assertEqual(argument, project)
                self.assertEqual(Path(cwd), tool.parent)
                self.assertEqual((argument / "assets/main.world").read_bytes(), source.read_bytes())
                return SimpleNamespace(returncode=0)

            for reference in (project, descriptor):
                with self.subTest(reference=reference.name):
                    relative = str(reference.relative_to(Path.cwd()))
                    args = SimpleNamespace(engine=str(engine), project=relative, preset="Relative-android")
                    with mock.patch.object(PACKAGE, "instantiate_template"), \
                            mock.patch.object(PACKAGE, "find_asset_tool", return_value=tool), \
                            mock.patch.object(PACKAGE.subprocess, "run", side_effect=cook) as run, \
                            mock.patch.object(PACKAGE, "prepare_shader_products", return_value=True) as shaders, \
                            mock.patch.object(PACKAGE, "deploy_runtime_resources", return_value=True) as deploy, \
                            mock.patch.object(PACKAGE, "package_android") as build:
                        self.assertEqual(PACKAGE.cmd_generate(args), 0)
                        self.assertEqual(PACKAGE.cmd_package(args), 0)
                        self.assertTrue(PACKAGE.run_cook(engine, Path(relative).parent if reference == descriptor else Path(relative), "android"))
                    self.assertEqual(run.call_count, 1)
                    self.assertEqual(shaders.call_count, 2)
                    self.assertEqual(deploy.call_count, 2)
                    self.assertTrue(all(call.args[1] == project and call.kwargs.get("cook_assets") is True for call in shaders.call_args_list))
                    self.assertTrue(all(call.args[1] == project for call in deploy.call_args_list))
                    self.assertEqual(build.call_args.args[0], project / "build/android")
                    shader_args = SimpleNamespace(engine=str(engine), project=relative, distribution="Relative-android",
                                                  target=["vulkan"], cooked=None, tool=None, platform="android")
                    with mock.patch.object(PACKAGE, "cook_project_shaders", return_value="") as shader_cook:
                        self.assertEqual(PACKAGE.cmd_cook_shaders(shader_args), 0)
                    self.assertEqual(shader_cook.call_args.args[1], project)

    def test_public_create_keeps_the_project_owned_linux_launcher(self):
        with tempfile.TemporaryDirectory() as temp, mock.patch("builtins.print"):
            PACKAGE.cmd_create(SimpleNamespace(engine=None, dir=Path(temp), name="NativeSmoke", force=False))
            launcher = Path(temp) / "NativeSmoke/native/linux"
            template = PACKAGE.REPO_ROOT / "engine/templates/launcher/linux"
            self.assertEqual((launcher / "main.cpp").read_bytes(), (template / "main.cpp").read_bytes())
            cmake = (launcher / "CMakeLists.txt").read_text(encoding="utf-8")
            self.assertIn('OUTPUT_NAME "NativeSmoke"', cmake)
            self.assertNotIn("{{PROJECT_NAME}}", cmake)

    def test_android_create_and_generate_preserve_system_back_navigation(self):
        with tempfile.TemporaryDirectory() as temp, mock.patch("builtins.print"):
            PACKAGE.cmd_create(SimpleNamespace(engine=None, dir=Path(temp), name="BackSmoke", force=False))
            project = Path(temp) / "BackSmoke"
            with mock.patch.object(PACKAGE, "run_cook", return_value=True), \
                    mock.patch.object(PACKAGE, "prepare_shader_products", return_value=True), \
                    mock.patch.object(PACKAGE, "deploy_runtime_resources", return_value=True):
                self.assertEqual(PACKAGE.cmd_generate(SimpleNamespace(
                    engine=None, project=str(project), preset="BackSmoke-android")), 0)

            namespace = "com.skyengine.backsmoke"
            launcher = project / "native/android/java" / namespace.replace(".", "/") / "SkyEngineActivity.java"
            template = PACKAGE.REPO_ROOT / "engine/templates/launcher/android/java/{{ANDROID_NAMESPACE_PATH}}/SkyEngineActivity.java"
            self.assertEqual(launcher.read_text(encoding="utf-8"), template.read_text(encoding="utf-8")
                             .replace("{{ANDROID_NAMESPACE}}", namespace)
                             .replace("{{LAUNCHER_LIB_NAME}}", "BackSmoke"))
            attributes = "{http://schemas.android.com/apk/res/android}"
            manifest = ET.parse(project / "build/android/app/src/main/AndroidManifest.xml").getroot()
            activity = manifest.find("application/activity")
            self.assertEqual(activity.get(attributes + "name"), namespace + ".SkyEngineActivity")
            self.assertEqual(activity.get(attributes + "launchMode"), "singleTask")
            self.assertEqual(activity.get(attributes + "enableOnBackInvokedCallback"), "true")
            self.assertEqual(activity.find("intent-filter/action").get(attributes + "name"),
                             "android.intent.action.MAIN")
            self.assertEqual(activity.find("intent-filter/category").get(attributes + "name"),
                             "android.intent.category.LAUNCHER")

    def test_jolt_notice_is_staged_with_runtime_configs(self):
        tool = self._asset_tool()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            engine, project, destination = root / "engine", root / "project", root / "package"
            (engine / "plugins/jolt").mkdir(parents=True)
            (engine / "plugins/jolt/LICENSE.txt").write_text("Jolt MIT notice", encoding="utf-8")
            (engine / "configs").mkdir(parents=True)
            (engine / "configs/modules_game.json").write_text('{"modules": []}', encoding="utf-8")
            cooked = project / "Intermediate/cooked/windows"
            cooked.mkdir(parents=True)
            (cooked / "catalog.bin").write_bytes(asset_catalog_bytes([]))
            res = subprocess.run([
                str(tool.resolve()), "pack", "--engine", str(engine), "--project", str(project),
                "--cooked", str(cooked), "--out", str(destination),
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual((destination / "configs/licenses/Jolt.txt").read_text(encoding="utf-8"), "Jolt MIT notice")

    def test_default_world_is_published_in_shipping_and_development_startup_config(self):
        tool = self._asset_tool()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            engine, project = root / 'engine', root / 'project'
            (engine / 'configs').mkdir(parents=True)
            (project / 'configs').mkdir(parents=True)
            (project / 'assets/scenes').mkdir(parents=True)
            (project / 'assets/scenes/main.world').write_text('{"actors":[]}', encoding='utf-8')
            (project / 'Scene.skyproj').write_text(json.dumps({'defaultScene': './scenes\\main.world'}), encoding='utf-8')
            (project / 'configs/modules_game.json').write_text(json.dumps({
                'modules': [{'name': 'Aurora.ShaderCompiler'}, {'name': 'Game'}],
                'game': {'width': 640, 'height': 480},
            }), encoding='utf-8')
            cooked = project / 'Intermediate/cooked/windows'
            entry = _write_world_product(cooked, 'scenes/main.world')
            (cooked / 'catalog.bin').write_bytes(asset_catalog_bytes([entry]))
            for development in (False, True):
                destination = root / str(development)
                res = subprocess.run([
                    str(tool.resolve()), 'pack', '--engine', str(engine), '--project', str(project),
                    '--cooked', str(cooked), '--out', str(destination),
                ] + (['--development'] if development else []), cwd=str(tool.parent), capture_output=True, text=True)
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                data = json.loads((destination / 'configs/modules_game.json').read_text(encoding='utf-8'))
                self.assertEqual(data['game'], {'width': 640, 'height': 480, 'defaultScene': 'scenes/main.world'})
                self.assertEqual(any(m['name'] == 'Aurora.ShaderCompiler' for m in data['modules']), development)

    def test_builtin_config_and_project_override_are_staged(self):
        tool = self._asset_tool()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            engine, project, destination = root / "engine", root / "project", root / "assets"
            (engine / "configs").mkdir(parents=True)
            (project / "configs").mkdir(parents=True)
            (engine / "configs/modules_game.json").write_text('{"modules": []}', encoding="utf-8")
            (engine / "configs/default_console.cfg").write_text("builtin", encoding="utf-8")
            (project / "configs/modules_game.json").write_text('{"modules": [{"name": "Game"}]}', encoding="utf-8")
            cooked = project / "Intermediate/cooked/windows"
            cooked.mkdir(parents=True)
            (cooked / "catalog.bin").write_bytes(asset_catalog_bytes([]))
            res = subprocess.run([
                str(tool.resolve()), "pack", "--engine", str(engine), "--project", str(project),
                "--cooked", str(cooked), "--out", str(destination),
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            data = json.loads((destination / "configs/modules_game.json").read_text(encoding="utf-8"))
            self.assertEqual(data["modules"], [{"name": "Game"}])
            self.assertEqual((destination / "configs/default_console.cfg").read_text(encoding="utf-8"), "builtin")
            self.assertFalse((project / "configs/default_console.cfg").exists())

    def test_android_prepare_includes_configs_in_apk_assets(self):
        tool = self._asset_tool()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            engine, project = root / "engine", root / "project"
            (engine / "configs").mkdir(parents=True)
            (engine / "configs/modules_game.json").write_text('{"modules": []}', encoding="utf-8")
            cooked = project / "Intermediate/cooked/android"
            cooked.mkdir(parents=True)
            (cooked / "catalog.bin").write_bytes(asset_catalog_bytes([]))
            write_valid_shader_distribution(project / "Intermediate/shaders/android", "android", ["vulkan"], "android")
            with mock.patch.object(PACKAGE, "instantiate_template"), mock.patch.object(PACKAGE, "run_cook", return_value=True), \
                    mock.patch.object(PACKAGE, "find_asset_tool", return_value=tool), \
                    mock.patch.object(PACKAGE, "package_android") as build:
                self.assertIsNone(PACKAGE._prepare(engine, project, {"platform": "android"}, {}, {}, build=False))
            path = project / "build/android/app/src/main/assets/configs/modules_game.json"
            self.assertTrue(path.is_file())
            self.assertEqual(json.loads(path.read_text(encoding="utf-8")), {"modules": []})
            build.assert_not_called()


if __name__ == "__main__":
    unittest.main()
