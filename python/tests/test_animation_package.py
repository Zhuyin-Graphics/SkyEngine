"""World root collection and real AssetTool product-only dependency audit."""

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid

if __package__:
    from .asset_product_test_helpers import (
        asset_catalog_bytes,
        checksum,
        parse_asset_catalog,
        product_body,
        product_bytes,
        write_valid_shader_distribution,
    )
else:
    from asset_product_test_helpers import (
        asset_catalog_bytes,
        checksum,
        parse_asset_catalog,
        product_body,
        product_bytes,
        write_valid_shader_distribution,
    )

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import package_project as package


def identity():
    return str(uuid.uuid4()).upper()


def binary_uuid(value):
    return uuid.UUID(value).bytes


def string(value):
    data = value.encode('utf-8')
    return struct.pack('<I', len(data)) + data


def world_v3_payload(roots=()):
    body = bytearray()
    body.extend(struct.pack('<I', len(roots)))
    for root_id, root_type in roots:
        body.extend(binary_uuid(root_id))
        body.extend(string(root_type))
        body.append(0)
    body.extend(struct.pack('<III', 0, 0, 0))
    return struct.pack('<III', 0x444C5257, 3, len(body)) + bytes(body)


def envelope(kind, dependencies=(), payload=None):
    dep_bytes = bytearray()
    for value in dependencies:
        dep_id, dep_flags = value if isinstance(value, tuple) else (value, 0)
        dep_bytes.extend(binary_uuid(dep_id))
        dep_bytes.append(dep_flags)
    body_payload = struct.pack('<I', 1) if payload is None else payload
    return (string(kind) + struct.pack('<I', len(dependencies))
            + bytes(dep_bytes)
            + struct.pack('<I', len(body_payload)) + body_payload)


def write_product(bundle, value, kind, dependencies=(), payload=None):
    path = bundle / value[:2] / (value + '.bin')
    path.parent.mkdir(parents=True, exist_ok=True)
    header_body = envelope(kind, dependencies, payload=payload)
    raw = product_bytes(value, header_body)
    path.write_bytes(raw)
    return path, len(header_body), checksum(header_body)


class AnimationPackageTest(unittest.TestCase):
    def test_flat_fixture_has_a_versioned_identity_and_checked_body(self):
        self.assertEqual(checksum(b'hello'), 0xA430D84680AABD0B)
        value = identity()
        body = envelope('TestImage')
        encoded = product_bytes(value, body)
        self.assertEqual(len(encoded) - len(body), 64)
        self.assertEqual(encoded[:8], b'SPRD\x03\x00\x00\x00')
        self.assertEqual(encoded[16:32], binary_uuid(value))
        self.assertEqual(struct.unpack_from('<QQQQ', encoded, 32), (len(body), checksum(body), 0, 0))
        self.assertEqual(product_body(encoded, value), body)
        for offset in (4, 16, 32, 40, len(encoded) - 1):
            corrupt = bytearray(encoded)
            corrupt[offset] ^= 1
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                product_body(corrupt, value)

    def test_build_option_manifest_records_explicit_disabled_feature(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'plugins').mkdir()
            (root / 'plugins/plugins.json').write_text(json.dumps({'plugins': [
                {'name': 'Smoke', 'cmake_var': 'SKY_BUILD_SMOKE', 'enabled': True}
            ]}), encoding='utf-8')
            helper = package.REPO_ROOT / 'cmake/plugin_switches.cmake'
            (root / 'CMakeLists.txt').write_text(
                'cmake_minimum_required(VERSION 3.20)\nproject(Smoke NONE)\n'
                'set(ENGINE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")\n'
                'include("' + helper.as_posix() + '")\n', encoding='utf-8')
            result = subprocess.run(['cmake', '-S', str(root), '-B', str(root / 'build'), '-DSKY_BUILD_SMOKE=OFF'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            header = (root / 'build/generated/framework/BuildOptions.h').read_text()
            self.assertIn('{"SKY_BUILD_SMOKE", false}', header)

    def test_explicit_skin_roots_and_unsafe_world_selection_in_cpp_pack(self):
        tool = package.find_asset_tool(package.REPO_ROOT)
        if tool is None:
            self.skipTest('Build AssetTool for C++ pack closure test')
        with tempfile.TemporaryDirectory() as temp:
            project = Path(temp) / 'project'
            (project / 'assets').mkdir(parents=True)
            world_id = identity()
            dep_ids = [(identity(), kind) for kind in ('TestMesh', 'TestSkin', 'TestSkeleton', 'TestGraph')]
            (project / 'assets/character.world').write_text(json.dumps({
                'actors': [], 'assetRoots': [{'uuid': u, 'type': k} for u, k in dep_ids]
            }), encoding='utf-8')
            cooked = project / 'Intermediate/cooked/windows'
            cat_entries = []
            for u, k in dep_ids:
                _, hdr, s = write_product(cooked, u, k)
                cat_entries.append({'uuid': u, 'type': k, 'headerSize': hdr, 'contentChecksum': s})
            _, whdr, wsum = write_product(cooked, world_id, 'World', [u for u, _ in dep_ids],
                                          payload=world_v3_payload(dep_ids))
            cat_entries.append({
                'uuid': world_id, 'type': 'World', 'path': 'character.world',
                'headerSize': whdr, 'contentChecksum': wsum, 'dependencies': [(u, 0) for u, _ in dep_ids],
            })
            (cooked / 'catalog.bin').write_bytes(asset_catalog_bytes(cat_entries))

            out = Path(temp) / 'out'
            res = subprocess.run([
                str(tool.resolve()), 'pack', '--project', str(project), '--cooked', str(cooked), '--out', str(out)
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            for u, _ in dep_ids:
                self.assertTrue((out / 'products' / u[:2] / f'{u}.bin').is_file())

            bad_res = subprocess.run([
                str(tool.resolve()), 'pack', '--project', str(project), '--cooked', str(cooked),
                '--world', '../outside.world', '--out', str(Path(temp) / 'bad')
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertNotEqual(bad_res.returncode, 0)

    def test_collision_only_mesh_is_checked_by_real_package_audit(self):
        tool = package.find_asset_tool(package.REPO_ROOT)
        if tool is None:
            self.skipTest('Build AssetTool for product-only audit')
        with tempfile.TemporaryDirectory() as temp:
            project = Path(temp) / 'project'
            (project / 'assets').mkdir(parents=True)
            mesh, world = identity(), identity()
            (project / 'assets/collider.world').write_text(json.dumps({
                'actors': [], 'assetRoots': [{'uuid': mesh, 'type': 'TestMesh'}]
            }), encoding='utf-8')
            cooked = project / 'Intermediate/cooked/windows'
            product, mesh_hdr, mesh_sum = write_product(cooked, mesh, 'TestMesh')
            _, world_hdr, world_sum = write_product(
                cooked, world, 'World', [mesh], payload=world_v3_payload([(mesh, 'TestMesh')]))
            (cooked / 'catalog.bin').write_bytes(asset_catalog_bytes([
                {'uuid': world, 'type': 'World', 'path': 'collider.world', 'headerSize': world_hdr,
                 'contentChecksum': world_sum, 'dependencies': [(mesh, 0)]},
                {'uuid': mesh, 'type': 'TestMesh', 'headerSize': mesh_hdr, 'contentChecksum': mesh_sum},
            ]))
            out = Path(temp) / 'package'
            ok = subprocess.run([
                str(tool.resolve()), 'pack', '--project', str(project), '--cooked', str(cooked), '--out', str(out)
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
            product.unlink()
            fail = subprocess.run([
                str(tool.resolve()), 'pack', '--project', str(project), '--cooked', str(cooked), '--out', str(out)
            ], cwd=str(tool.parent), capture_output=True, text=True)
            self.assertNotEqual(fail.returncode, 0)

    def test_real_tool_resolves_flat_dependency_closure_without_sources(self):
        tool = Path(os.environ['SKY_ASSET_TOOL']) if os.environ.get('SKY_ASSET_TOOL') else package.find_asset_tool(package.REPO_ROOT)
        if tool is None:
            self.skipTest('Build AssetTool for product-only pack & audit')
        with tempfile.TemporaryDirectory() as temp:
            bundle = Path(temp) / 'cooked'
            out_dir = Path(temp) / 'staged'
            mesh, skin, rig, graph, clip, material, texture = [identity() for _ in range(7)]
            specs = [
                (mesh, 'TestMesh', [skin, material]),
                (skin, 'TestSkin', [rig]),
                (rig, 'TestSkeleton', []),
                (graph, 'TestGraph', [rig, (clip, 1)]),
                (clip, 'TestClip', []),
                (material, 'TestMaterial', [texture]),
                (texture, 'TestImage', []),
            ]
            catalog_records = {}
            paths = {}
            for uid, kind, deps in specs:
                path, hdr_size, hdr_sum = write_product(bundle, uid, kind, deps)
                paths[uid] = path
                catalog_records[uid] = {
                    'uuid': uid, 'type': kind, 'headerSize': hdr_size, 'contentChecksum': hdr_sum,
                    'dependencies': [d if isinstance(d, tuple) else (d, 0) for d in deps],
                }
            unrelated_id = identity()
            unrelated, u_hdr, u_sum = write_product(bundle, unrelated_id, 'TestImage')
            unrelated.write_bytes(b'not part of the selected dependency closure')
            catalog_records[unrelated_id] = {'uuid': unrelated_id, 'type': 'TestImage', 'headerSize': u_hdr, 'contentChecksum': u_sum}

            def write_catalog():
                (bundle / 'catalog.bin').write_bytes(asset_catalog_bytes(list(catalog_records.values())))

            write_catalog()
            shaders_dir = Path(temp) / 'shaders'
            write_valid_shader_distribution(shaders_dir, 'windows', ['vulkan'], 'shipping')
            extra_roots = [mesh, skin, rig, graph]

            def run_pack():
                cmd = [str(tool.resolve()), 'pack', '--cooked', str(bundle), '--shaders', str(shaders_dir), '--out', str(out_dir)]
                for r in extra_roots:
                    cmd += ['--extra-root', r]
                return subprocess.run(cmd, cwd=tool.parent, capture_output=True, text=True, timeout=30)

            def run_audit():
                return subprocess.run(
                    [str(tool.resolve()), 'audit', '--package', str(out_dir), '--shipping'],
                    cwd=tool.parent, capture_output=True, text=True, timeout=30,
                )

            result = run_pack()
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            audit_res = run_audit()
            self.assertEqual(audit_res.returncode, 0, audit_res.stdout + audit_res.stderr)

            staged = parse_asset_catalog((out_dir / 'products/catalog.bin').read_bytes())
            self.assertEqual({item['id'] for item in staged}, {mesh, skin, rig, graph, clip, material, texture})
            self.assertFalse((out_dir / 'products' / unrelated_id[:2] / f'{unrelated_id}.bin').exists())
            graph_entry = next(item for item in staged if item['id'] == graph)
            self.assertEqual([(d['id'], d['flags']) for d in graph_entry['dependencies']], [(rig, 0), (clip, 1)])
            for item in staged:
                path = out_dir / 'products' / item['id'][:2] / (item['id'] + '.bin')
                self.assertEqual(item['contentChecksum'], checksum(product_body(path.read_bytes(), item['id'])))
                self.assertEqual(item['bulkSize'], 0)

            # One literal-only LZ4 block exercises the actual deployed codec module (SPRD v3 header compression).
            texture_path = paths[texture]
            skin_path = paths[skin]
            plain_tex_header = envelope('TestImage')
            lit_len = len(plain_tex_header)
            lz4_block = bytes([(min(lit_len, 15) << 4)]) + (bytes([lit_len - 15]) if lit_len >= 15 else b'') + plain_tex_header
            compressed_hdr = struct.pack('<I', lit_len) + lz4_block
            compressed_sum = checksum(compressed_hdr)
            hdr_prefix = struct.pack('<IIII16sQQQQ', 0x44525053, 3, 1, 0, binary_uuid(texture),
                                     len(compressed_hdr), compressed_sum, 0, 0)
            texture_path.write_bytes(hdr_prefix + compressed_hdr)
            catalog_records[texture]['headerSize'] = len(compressed_hdr)
            catalog_records[texture]['contentChecksum'] = compressed_sum
            write_catalog()

            result = run_pack()
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(run_audit().returncode, 0)

            valid_texture = texture_path.read_bytes()
            for name, data in (
                    ('unsupported-v2-version', valid_texture[:4] + struct.pack('<I', 2) + valid_texture[8:]),
                    ('bad-checksum', valid_texture[:40] + bytes([valid_texture[40] ^ 1]) + valid_texture[41:]),
                    ('bad-body', valid_texture[:-1] + bytes([valid_texture[-1] ^ 1])),
                    ('truncated', valid_texture[:-1])):
                with self.subTest(name=name):
                    texture_path.write_bytes(data)
                    self.assertNotEqual(run_pack().returncode, 0)

            texture_path.write_bytes(valid_texture)
            texture_path.unlink()
            result = run_pack()
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(texture, result.stderr)

            # Restore texture, then verify catalog type mismatch is caught.
            _, t_hdr, t_sum = write_product(bundle, texture, 'TestImage')
            catalog_records[texture]['headerSize'] = t_hdr
            catalog_records[texture]['contentChecksum'] = t_sum
            catalog_records[skin]['type'] = 'TestSkeleton'
            write_catalog()
            result = run_pack()
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(skin, result.stderr)

            # Restore skin type, then verify corrupt product file fails.
            catalog_records[skin]['type'] = 'TestSkin'
            write_catalog()
            skin_path.write_bytes(b'corrupt')
            result = run_pack()
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(skin, result.stderr)
            self.assertFalse((Path(temp) / 'assets').exists())


if __name__ == '__main__':
    unittest.main()
