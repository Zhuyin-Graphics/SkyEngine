"""Stage 3 packaging tests: closure pruning, SCAT v2 catalog.bin pruning via AssetTool, Android multi-ABI & env secrets, Windows export preset."""

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

TESTS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS_DIR))
sys.path.insert(0, str(TESTS_DIR.parent))

import package_project as PACKAGE
from asset_product_test_helpers import asset_catalog_bytes, parse_asset_catalog, product_bytes


class Stage3PackagingTest(unittest.TestCase):
    def test_pack_prunes_unreferenced_products_assigns_chunks_and_passes_audit(self):
        tool = PACKAGE.find_asset_tool(PACKAGE.REPO_ROOT)
        if tool is None:
            self.skipTest('Build AssetTool to test C++ pack and audit')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            project = root / 'project'
            (project / 'assets').mkdir(parents=True)
            (project / 'assets/main.world').write_text(json.dumps({'actors': [], 'assetRoots': []}), encoding='utf-8')
            (project / 'configs').mkdir(parents=True)
            (project / 'configs/modules_game.json').write_text(json.dumps({
                'modules': [{'name': 'Aurora.ShaderCompiler'}, {'name': 'Game'}]
            }), encoding='utf-8')

            kept_world = '11111111-2222-4333-8444-555555555555'
            kept_mesh = '22222222-3333-4444-8555-666666666666'
            dlc_mesh = '44444444-5555-4666-8777-888888888888'
            unused_mesh = '33333333-4444-4555-8666-777777777777'

            import struct
            import uuid as uuid_mod

            def make_envelope(kind, deps=()):
                b = struct.pack('<I', len(kind)) + kind.encode('utf-8') + struct.pack('<I', len(deps))
                for d in deps:
                    b += uuid_mod.UUID(d).bytes + b'\x00'
                if kind == 'World':
                    payload = struct.pack('<IIIIIII', 0x444C5257, 3, 16, 0, 0, 0, 0)
                else:
                    payload = struct.pack('<I', 1)
                return b + struct.pack('<I', len(payload)) + payload

            from asset_product_test_helpers import checksum, write_valid_shader_distribution
            shaders_dir = project / 'Intermediate/shaders/win-pkg'
            write_valid_shader_distribution(shaders_dir, 'windows', ['vulkan'], 'win-pkg')
            cooked_dir = project / 'Intermediate/cooked/windows'
            cat_entries = []
            for uid, kind, path, deps in (
                (kept_world, 'World', 'main.world', [kept_mesh]),
                (kept_mesh, 'TestMesh', 'meshes/hero.glb', []),
                (dlc_mesh, 'TestMesh', 'dlc/boss.glb', []),
                (unused_mesh, 'TestMesh', 'meshes/unused.glb', []),
            ):
                body = make_envelope(kind, deps)
                p = cooked_dir / uid[:2] / f'{uid}.bin'
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(product_bytes(uid, body))
                cat_entries.append({
                    'uuid': uid, 'type': kind, 'path': path,
                    'headerSize': len(body), 'contentChecksum': checksum(body),
                    'dependencies': [(d, 0) for d in deps],
                })
            bulk_gen_dir = cooked_dir / '.bulk_gen'
            bulk_gen_dir.mkdir(parents=True, exist_ok=True)
            (bulk_gen_dir / f'{kept_world}.g1.bin').write_bytes(b'transient-link')
            (cooked_dir / 'catalog.bin').write_bytes(asset_catalog_bytes(cat_entries))

            (project / 'export_presets.json').write_text(json.dumps([{
                'name': 'win-pkg',
                'platform': 'windows',
                'assetPackaging': 'pkg',
                'chunks': [{'name': 'dlc_pack', 'pathPrefixes': ['dlc/']}],
            }]), encoding='utf-8')

            dest = root / 'staged'
            pack_res = subprocess.run([
                str(tool.resolve()), 'pack',
                '--project', str(project),
                '--engine', str(PACKAGE.REPO_ROOT),
                '--preset', 'win-pkg',
                '--shaders', str(shaders_dir),
                '--out', str(dest),
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertEqual(pack_res.returncode, 0, pack_res.stdout + pack_res.stderr)
            self.assertTrue((dest / 'package.meta').is_file())
            meta = json.loads((dest / 'package.meta').read_text(encoding='utf-8'))
            self.assertEqual([g['name'] for g in meta['groups']], ['base', 'dlc_pack'])
            self.assertFalse((dest / 'products').exists())

            # Deep audit mounts SKYPGK2 via CreateBundleFileSystem and validates closure + Shipping hygiene.
            audit_res = subprocess.run([
                str(tool.resolve()), 'audit', '--package', str(dest), '--shipping',
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertEqual(audit_res.returncode, 0, audit_res.stdout + audit_res.stderr)

            # Loose mode verifies pruned catalog & excluded unreferenced product + .bulk_gen.
            loose_dest = root / 'staged-loose'
            loose_res = subprocess.run([
                str(tool.resolve()), 'pack',
                '--project', str(project),
                '--engine', str(PACKAGE.REPO_ROOT),
                '--preset', 'win-pkg',
                '--asset-packaging', 'loose',
                '--out', str(loose_dest),
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertEqual(loose_res.returncode, 0, loose_res.stdout + loose_res.stderr)
            self.assertTrue((loose_dest / 'products' / kept_world[:2] / f'{kept_world}.bin').is_file())
            self.assertTrue((loose_dest / 'products' / kept_mesh[:2] / f'{kept_mesh}.bin').is_file())
            self.assertTrue((loose_dest / 'products' / dlc_mesh[:2] / f'{dlc_mesh}.bin').is_file())
            self.assertFalse((loose_dest / 'products' / unused_mesh[:2] / f'{unused_mesh}.bin').exists())
            self.assertFalse((loose_dest / 'products/.bulk_gen').exists())
            self.assertFalse((loose_dest / 'products/bundles.json').exists())
            self.assertFalse((loose_dest / 'products/asset-closure.json').exists())
            pruned = {e['id']: e['chunkId'] for e in parse_asset_catalog((loose_dest / 'products/catalog.bin').read_bytes())}
            self.assertEqual(pruned, {kept_world.upper(): 0, kept_mesh.upper(): 0, dlc_mesh.upper(): 1})

    def test_real_asset_tool_dump_catalog(self):
        tool = PACKAGE.find_asset_tool(PACKAGE.REPO_ROOT)
        if tool is None:
            self.skipTest('Build AssetTool to test SCAT v2 dump CLI')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            kept_world = '11111111-2222-4333-8444-555555555555'
            kept_mesh = '22222222-3333-4444-8555-666666666666'
            unused_mesh = '33333333-4444-4555-8666-777777777777'

            cat_path = root / 'catalog.bin'
            cat_path.write_bytes(asset_catalog_bytes([
                {'uuid': kept_world, 'type': 'World', 'path': 'main.world', 'dependencies': [(kept_mesh, 0)]},
                {'uuid': kept_mesh, 'type': 'AuroraMesh', 'path': 'meshes/hero.glb'},
                {'uuid': unused_mesh, 'type': 'AuroraMesh', 'path': 'meshes/unused.glb'},
            ]))

            dump_res = subprocess.run([str(tool.resolve()), '--dump-catalog', str(cat_path)], capture_output=True, text=True)
            self.assertEqual(dump_res.returncode, 0, dump_res.stdout + dump_res.stderr)
            self.assertIn('SCAT v2 catalog', dump_res.stdout)
            self.assertIn('3 asset(s)', dump_res.stdout)

            # Retired V2 standalone --prune-catalog is no longer accepted.
            retired_res = subprocess.run([str(tool.resolve()), '--prune-catalog', str(cat_path)], capture_output=True, text=True)
            self.assertNotEqual(retired_res.returncode, 0)

    def test_run_cook_forwards_target_without_moving_products(self):
        with tempfile.TemporaryDirectory() as tmp:
            project = Path(tmp) / 'project'
            project.mkdir()
            preset = {'name': 'android-hd', 'platform': 'android'}
            with mock.patch.object(PACKAGE, 'find_asset_tool', return_value=Path('/engine/AssetTool')), \
                    mock.patch.object(PACKAGE, 'prepare_shader_products', return_value=True) as shaders, \
                    mock.patch.object(PACKAGE.subprocess, 'run', return_value=SimpleNamespace(returncode=0)) as run_mock:
                # Without a preset, run_cook runs standalone AssetTool --cook-all --target android.
                self.assertTrue(PACKAGE.run_cook(PACKAGE.REPO_ROOT, project, 'android', preset=None))
                cmd = run_mock.call_args.args[0]
                self.assertIn('--cook-all', cmd)
                self.assertNotIn('--bundles', cmd)
                self.assertEqual(cmd[-2:], ['--target', 'android'])
                shaders.assert_not_called()

                # With a preset, run_cook chains asset cook + shader emission in one AssetTool spawn via prepare_shader_products.
                run_mock.reset_mock()
                self.assertTrue(PACKAGE.run_cook(PACKAGE.REPO_ROOT, project, 'android', preset=preset))
                run_mock.assert_not_called()
                shaders.assert_called_once_with(PACKAGE.REPO_ROOT, project.resolve(), preset, cook_assets=True)

    def test_android_multi_abi_and_env_signing_credentials(self):
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / 'android'
            descriptor = {'name': 'DemoGame'}
            preset = {
                'name': 'DemoGame-android',
                'platform': 'android',
                'bundleId': 'com.sky.demo',
                'abis': ['arm64-v8a', 'armeabi-v7a'],
                'keystore': 'release',
            }
            credentials = {
                'android': {
                    'release': {
                        'keystorePath': '/tmp/release.jks',
                        'keyAlias': 'releaseKey',
                        'storePassword': 'super-secret-store-pw',
                        'keyPassword': 'super-secret-key-pw',
                    }
                }
            }
            tokens = PACKAGE.build_tokens(descriptor, preset, credentials)
            tokens['{{ANDROID_CMAKE_ARGUMENTS}}'] = "'-DSKY_MODULE_PACKAGING=dynamic'"
            self.assertEqual(tokens['{{ANDROID_ABI}}'], 'arm64-v8a')
            self.assertEqual(tokens['{{ANDROID_ABIS_GROOVY}}'], "'arm64-v8a', 'armeabi-v7a'")

            PACKAGE.instantiate_template(PACKAGE.REPO_ROOT / 'engine/templates/ide/android', out_dir, tokens)
            gradle = (out_dir / 'app/build.gradle').read_text(encoding='utf-8')
            self.assertIn("abiFilters 'arm64-v8a', 'armeabi-v7a'", gradle)
            self.assertIn("System.getenv('SKY_ANDROID_STORE_PASSWORD')", gradle)
            self.assertIn("System.getenv('SKY_ANDROID_KEY_PASSWORD')", gradle)
            self.assertNotIn('super-secret-store-pw', gradle)
            self.assertNotIn('super-secret-key-pw', gradle)

            wrapper = out_dir / PACKAGE.gradle_wrapper_name()
            wrapper.write_text('#!/bin/sh\n', encoding='utf-8')
            apk_dir = out_dir / 'app/build/outputs/apk/release'
            apk_dir.mkdir(parents=True, exist_ok=True)
            (apk_dir / 'app-release.apk').write_bytes(b'apk')

            with mock.patch.object(PACKAGE.subprocess, 'run', return_value=SimpleNamespace(returncode=0)) as run_mock:
                PACKAGE.package_android(out_dir, tokens, 'release')
            env = run_mock.call_args.kwargs['env']
            self.assertEqual(env['SKY_ANDROID_STORE_PASSWORD'], 'super-secret-store-pw')
            self.assertEqual(env['SKY_ANDROID_KEY_PASSWORD'], 'super-secret-key-pw')

    def test_game_template_includes_windows_export_preset(self):
        presets = json.loads((PACKAGE.REPO_ROOT / 'engine/templates/game/export_presets.json').read_text(encoding='utf-8'))
        platforms = {p['platform'] for p in presets}
        self.assertIn('windows', platforms)
        self.assertTrue({'android', 'harmonyos', 'ios', 'macos', 'windows', 'linux'}.issubset(platforms))


if __name__ == '__main__':
    unittest.main()
