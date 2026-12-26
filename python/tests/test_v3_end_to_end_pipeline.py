"""End-to-end V3 asset pipeline integration test.

Exercises the complete V3 shipping chain without mocks:
  1. `AssetTool --cook-all --target <platform>` -> `Intermediate/cooked/<target>/catalog.bin` + `SPRD v3` + `cache/ddc/v1/`
  2. `AssetTool --emit-shader-usage` (+ `ShaderCookTool --ddc` when built) -> `Intermediate/shaders/<dist>/`
  3. `package_project.deploy_runtime_resources` -> `AssetTool pack --asset-packaging pkg --shader-packaging separate --verify-payloads`
     + `AssetTool audit --package --verify-payloads --shipping`
  4. `package_project.validate_directory_delivery(..., pkg_mode=True, shipping=True)`
  5. Cross-process C++ runtime verification via `CoreTest --gtest_filter=PackageFileSystemTest.ReadsPythonFixture`
"""

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parents[1]
sys.path.insert(0, str(TESTS_DIR))
sys.path.insert(0, str(REPO_ROOT / 'python'))

import package_project as pp
from asset_product_test_helpers import parse_skypgk2_volume, write_valid_shader_distribution


def _png_1x1_rgba():
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xFFFFFFFF)

    return (
        b'\x89PNG\r\n\x1a\n'
        + chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 6, 0, 0, 0))
        + chunk(b'IDAT', zlib.compress(b'\x00\xff\x80\x40\xff'))
        + chunk(b'IEND', b'')
    )


class V3EndToEndPipelineTest(unittest.TestCase):
    def test_cook_emit_shaders_pack_skypgk2_audit_and_cpp_mount(self):
        asset_tool = pp.find_asset_tool(REPO_ROOT)
        if asset_tool is None:
            self.skipTest('Build AssetTool to run V3 end-to-end pipeline test')

        platform = 'macos' if sys.platform == 'darwin' else 'windows' if os.name == 'nt' else 'linux'
        shader_target = 'metal' if platform == 'macos' else 'vulkan'

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            project = root / 'V3Demo'
            (project / 'assets/scenes').mkdir(parents=True)
            (project / 'assets/textures').mkdir(parents=True)
            (project / 'configs').mkdir(parents=True)

            # Minimal clean project descriptor + cook target override + Shipping SKYPGK2 preset.
            (project / 'V3Demo.skyproj').write_text(json.dumps({
                'id': 'v3demo',
                'name': 'V3Demo',
                'defaultScene': 'scenes/demo.world',
                'modules': [],
                'plugins': [],
            }, indent=2), encoding='utf-8')
            (project / 'configs/cook_targets.jsonc').write_text(json.dumps({
                'targets': {
                    platform: {
                        'image': {'encode': 'NONE', 'srgb': False, 'maxSize': 16, 'generateMip': False},
                    }
                }
            }, indent=2), encoding='utf-8')
            (project / 'assets/scenes/demo.world').write_text(json.dumps({
                'actors': [],
                'subSystems': [],
                'assetRoots': [],
            }), encoding='utf-8')
            (project / 'assets/textures/pixel.png').write_bytes(_png_1x1_rgba())

            preset = {
                'name': 'v3demo-shipping',
                'platform': platform,
                'bundleId': 'com.skyengine.v3demo',
                'assetPackaging': 'pkg',
                'shaderCachePackaging': 'separate',
                'assetPackagingVolumeBytes': 0,
                'shaderTargets': [shader_target],
                'extraRoots': ['textures/pixel.png'],
            }
            (project / 'export_presets.json').write_text(json.dumps([preset], indent=2), encoding='utf-8')

            # 1. Real AssetTool --cook-all (produces Intermediate/cooked/<platform>/catalog.bin + SPRD v3 + cache/ddc/v1).
            self.assertTrue(pp.run_cook(REPO_ROOT, project, platform, preset=None))
            cooked_dir = project / 'Intermediate/cooked' / platform
            self.assertTrue((cooked_dir / 'catalog.bin').is_file())
            self.assertTrue((project / 'cache/ddc/v1').is_dir())
            self.assertGreaterEqual(len(list(cooked_dir.glob('*/*.bin'))), 2)

            # 2. Emit shader usage (and cook shaders if ShaderCookTool is built).
            shader_tool = pp.shader_cook_tool(REPO_ROOT)
            shader_dist_dir = pp.cooked_shader_dir(project, preset['name'])
            if shader_tool.is_file():
                self.assertTrue(pp.prepare_shader_products(REPO_ROOT, project, preset))
            else:
                # Still verify real C++ --emit-shader-usage directly, then write valid empty index.bin.
                usage_out = root / 'usage.json'
                sources_dir = root / 'shader_sources'
                query, err = pp.query_project(REPO_ROOT, project, asset_tool=asset_tool)
                self.assertEqual(err, '')
                configs = [Path(p) for p in query['resourceConfigs']]
                self.assertEqual(pp.stage_module_sources(configs, sources_dir), '')
                emit_res = subprocess.run([
                    str(asset_tool.resolve()),
                    '--emit-shader-usage', str(usage_out),
                    '--project', str(project),
                    '--engine', str(REPO_ROOT),
                    '--cooked', str(cooked_dir),
                    '--shader-sources', str(sources_dir),
                    '--platform', platform,
                    '--preset', preset['name'],
                    '--shader-target', shader_target,
                ], cwd=str(asset_tool.parent), capture_output=True, text=True)
                self.assertEqual(emit_res.returncode, 0, emit_res.stdout + emit_res.stderr)
                self.assertEqual(json.loads(usage_out.read_text(encoding='utf-8'))['formatVersion'], 3)
                write_valid_shader_distribution(shader_dist_dir, platform, [shader_target], preset['name'])

            # 3. Real deploy_runtime_resources -> AssetTool pack (--verify-payloads) + AssetTool audit (--verify-payloads --shipping).
            ship_dir = root / 'shipped_bundle'
            self.assertTrue(pp.deploy_runtime_resources(
                REPO_ROOT, project, preset, ship_dir, 'V3Demo', development=False))

            # 4. Verify SKYPGK2 container structure, Shipping hygiene, and unified delivery gate.
            self.assertTrue((ship_dir / 'package.meta').is_file())
            self.assertFalse((ship_dir / 'configs').exists())
            self.assertFalse((ship_dir / 'products').exists())
            meta = json.loads((ship_dir / 'package.meta').read_text(encoding='utf-8'))
            self.assertEqual(meta['formatVersion'], 2)
            self.assertEqual([g['name'] for g in meta['groups']], ['base', 'shaders'])

            base_vol = parse_skypgk2_volume(ship_dir / meta['groups'][0]['volumes'][0]['file'])
            self.assertIn('configs/modules_game.json', base_vol['entries'])
            self.assertIn('products/catalog.bin', base_vol['entries'])
            self.assertNotIn('products/bundles.json', base_vol['entries'])
            modules_cfg = json.loads(base_vol['entries']['configs/modules_game.json'].decode('utf-8'))
            self.assertEqual(modules_cfg['game']['defaultScene'], 'scenes/demo.world')
            self.assertFalse(any(m['name'] == 'Aurora.ShaderCompiler' for m in modules_cfg['modules']))

            pp.validate_directory_delivery(ship_dir, pkg_mode=True, shipping=True, label='V3Demo E2E')

            # 5. Cross-process C++ CoreTest reads the packed SKYPGK2 base001.pkg volume.
            core_test = asset_tool.parent / ('CoreTest.exe' if os.name == 'nt' else 'CoreTest')
            if core_test.is_file():
                env = os.environ.copy()
                env['SKY_PKG_FIXTURE'] = str(ship_dir)
                env['SKY_PKG_VOLUME'] = meta['groups'][0]['volumes'][0]['file']
                env['SKY_PKG_ENTRY'] = 'configs/modules_game.json'
                cpp_res = subprocess.run(
                    [str(core_test), '--gtest_filter=PackageFileSystemTest.ReadsPythonFixture'],
                    cwd=str(core_test.parent), env=env, capture_output=True, text=True,
                )
                self.assertEqual(cpp_res.returncode, 0, cpp_res.stdout + cpp_res.stderr)


if __name__ == '__main__':
    unittest.main()
