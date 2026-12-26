"""Unit tests for V3 SKYPGK2 packaging (package.meta + <group>NNN.pkg via C++ AssetTool pack) and 6-platform gates.

Run with::

    python3 python/tests/test_pkg_packaging.py
"""

import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zipfile
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parents[1]
sys.path.insert(0, str(TESTS_DIR))
sys.path.insert(0, str(REPO_ROOT / "python"))

import package_project as pp
from asset_product_test_helpers import (
    asset_catalog_bytes,
    checksum,
    parse_skypgk2_volume,
    product_bytes,
    write_valid_shader_distribution,
)


def _write_tree(root, files):
    for rel, payload in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(payload)


def _make_envelope(kind, deps=(), payload=None):
    kind_bytes = kind.encode("utf-8")
    body = bytearray(struct.pack("<I", len(kind_bytes)) + kind_bytes + struct.pack("<I", len(deps)))
    for dep in deps:
        dep_id, dep_flags = dep if isinstance(dep, tuple) else (dep, 0)
        body.extend(uuid.UUID(dep_id).bytes)
        body.append(dep_flags)
    data = struct.pack("<I", 1) if payload is None else payload
    body.extend(struct.pack("<I", len(data)) + data)
    return bytes(body)


def _write_cooked_product(cooked_dir, uid, kind, logical_path="", deps=(), payload=None, bulk=b""):
    header_body = _make_envelope(kind, deps, payload)
    raw = product_bytes(uid, header_body, bulk)
    path = cooked_dir / uid[:2] / f"{uid}.bin"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(raw)
    return path, {
        "uuid": uid,
        "type": kind,
        "path": logical_path,
        "headerSize": len(header_body),
        "bulkSize": len(bulk),
        "contentChecksum": checksum(header_body),
        "dependencies": [d if isinstance(d, tuple) else (d, 0) for d in deps],
    }


def _group_entries(root, meta, group_name):
    group = next(g for g in meta["groups"] if g["name"] == group_name)
    entries = {}
    for vol in group["volumes"]:
        parsed = parse_skypgk2_volume(root / vol["file"])
        assert parsed["count"] == group["volumeCount"]
        assert parsed["packageId"] == int(group["packageId"], 16)
        for rel, payload in parsed["entries"].items():
            assert rel not in entries
            entries[rel] = payload
    return entries


class PkgPackagingTest(unittest.TestCase):
    UID_WORLD = "11111111-2222-4333-8444-555555555555"
    UID_AA = "AAAAAAAA-2222-4333-8444-555555555555"
    UID_BB = "BBBBBBBB-2222-4333-8444-555555555555"

    def setUp(self):
        self.tool = pp.find_asset_tool(REPO_ROOT)
        if self.tool is None:
            self.skipTest("Build AssetTool to run SKYPGK2 packaging tests")
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp_root = Path(self._tmp.name)
        self.project = self.tmp_root / "project"
        self.cooked = self.project / "Intermediate/cooked/windows"
        self.root = self.tmp_root / "out"
        self.root.mkdir(parents=True, exist_ok=True)
        self._seed_tree()

    def tearDown(self):
        self._tmp.cleanup()

    def _seed_tree(self, extra_products=()):
        if self.project.exists():
            shutil.rmtree(self.project)
        (self.project / "configs").mkdir(parents=True, exist_ok=True)
        (self.project / "configs/modules_game.json").write_text('{"modules": []}\n', encoding="utf-8")
        (self.project / "assets").mkdir(parents=True, exist_ok=True)
        (self.project / "assets/main.world").write_text('{"actors":[],"assetRoots":[]}', encoding="utf-8")

        deps = [self.UID_AA, self.UID_BB] + [uid for uid, _ in extra_products]
        world_payload = struct.pack("<IIIIIII", 0x444C5257, 3, 16, 0, 0, 0, 0)
        self.aa_path, rec_aa = _write_cooked_product(self.cooked, self.UID_AA, "TestMesh", "meshes/a.bin", bulk=bytes(range(64)))
        self.bb_path, rec_bb = _write_cooked_product(self.cooked, self.UID_BB, "TestMesh", "meshes/b.bin", bulk=bytes([7]) * 300)
        self.world_path, rec_world = _write_cooked_product(
            self.cooked, self.UID_WORLD, "World", "main.world", deps=deps, payload=world_payload
        )
        records = [rec_world, rec_aa, rec_bb]
        for uid, bulk in extra_products:
            _, rec = _write_cooked_product(self.cooked, uid, "TestMesh", f"meshes/{uid}.bin", bulk=bulk)
            records.append(rec)
        (self.cooked / "catalog.bin").write_bytes(asset_catalog_bytes(records))

    def _run_pack(self, mode="pkg", volume_bytes=0, shader_packaging="embedded", shaders_dir=None, development=False):
        cmd = [
            str(self.tool.resolve()), "pack",
            "--project", str(self.project),
            "--cooked", str(self.cooked),
            "--out", str(self.root),
            "--package-id", "TestGame",
            "--platform", "windows",
            "--asset-packaging", mode,
            "--shader-packaging", shader_packaging,
            "--volume-bytes", str(volume_bytes),
        ]
        if shaders_dir is not None:
            cmd += ["--shaders", str(shaders_dir)]
        if development:
            cmd.append("--development")
        return subprocess.run(cmd, cwd=str(self.tool.parent), capture_output=True, text=True)

    def _pack(self, volume_bytes=0, shader_packaging="embedded", shaders_dir=None):
        res = self._run_pack("pkg", volume_bytes=volume_bytes, shader_packaging=shader_packaging, shaders_dir=shaders_dir)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        return json.loads((self.root / pp.PKG_META_NAME).read_text(encoding="utf-8"))

    def test_single_volume(self):
        meta = self._pack(0)
        self.assertEqual(meta["formatVersion"], 2)
        self.assertEqual(len(meta["groups"]), 1)
        base = meta["groups"][0]
        self.assertEqual(base["name"], "base")
        self.assertEqual(base["volumeCount"], 1)
        volume = parse_skypgk2_volume(self.root / base["volumes"][0]["file"])
        self.assertEqual(volume["count"], 1)
        self.assertEqual(volume["index"], 1)
        self.assertEqual(json.loads(volume["entries"]["configs/modules_game.json"].decode("utf-8")), {"modules": []})
        bb_rel = f"products/{self.UID_BB[:2]}/{self.UID_BB}.bin"
        self.assertEqual(volume["entries"][bb_rel], self.bb_path.read_bytes())
        self.assertFalse((self.root / "configs").exists())
        self.assertFalse((self.root / "products").exists())

    def test_split_by_size(self):
        meta = self._pack(256)
        base = meta["groups"][0]
        self.assertGreater(base["volumeCount"], 1)
        seen = _group_entries(self.root, meta, "base")
        self.assertEqual(set(seen), {
            "configs/modules_game.json",
            "products/catalog.bin",
            f"products/{self.UID_WORLD[:2]}/{self.UID_WORLD}.bin",
            f"products/{self.UID_AA[:2]}/{self.UID_AA}.bin",
            f"products/{self.UID_BB[:2]}/{self.UID_BB}.bin",
        })

    def test_oversized_entry_gets_own_volume(self):
        big_id = "CCCCCCCC-2222-4333-8444-555555555555"
        self._seed_tree(extra_products=[(big_id, bytes(1024))])
        meta = self._pack(256)
        big_rel = f"products/{big_id[:2]}/{big_id}.bin"
        found = False
        for volume in meta["groups"][0]["volumes"]:
            parsed = parse_skypgk2_volume(self.root / volume["file"])
            if big_rel in parsed["entries"]:
                found = True
                self.assertEqual(len(parsed["entries"]), 1, "oversized entry must be alone")
        self.assertTrue(found)

    def test_deterministic(self):
        first = self._pack(256)
        first_meta = (self.root / pp.PKG_META_NAME).read_bytes()
        first_volumes = {v["file"]: (self.root / v["file"]).read_bytes() for v in first["groups"][0]["volumes"]}

        second = self._pack(256)
        self.assertEqual((self.root / pp.PKG_META_NAME).read_bytes(), first_meta)
        self.assertEqual(set(first_volumes), {v["file"] for v in second["groups"][0]["volumes"]})
        for name, payload in first_volumes.items():
            self.assertEqual((self.root / name).read_bytes(), payload)

    def test_stale_output_removed(self):
        (self.root / "base009.pkg").write_bytes(b"stale")
        (self.root / "resource001.pkg").write_bytes(b"legacy-stale")
        (self.root / pp.PKG_META_NAME).write_text("{}", encoding="utf-8")
        meta = self._pack(0)
        self.assertFalse((self.root / "base009.pkg").exists())
        self.assertFalse((self.root / "resource001.pkg").exists())
        self.assertEqual(meta["groups"][0]["volumeCount"], 1)
        self.assertTrue((self.root / "base001.pkg").exists())

    def test_loose_and_development_modes_remove_stale_pkg(self):
        # loose (default): nothing is packed and loose files stay
        self.assertEqual(self._run_pack("loose").returncode, 0)
        self.assertTrue((self.root / "configs").is_dir())
        self.assertFalse((self.root / pp.PKG_META_NAME).exists())

        # pkg mode: packed and loose removed
        self.assertEqual(self._run_pack("pkg").returncode, 0)
        self.assertTrue((self.root / pp.PKG_META_NAME).exists())
        self.assertTrue((self.root / "base001.pkg").exists())
        self.assertFalse((self.root / "configs").exists())
        self.assertFalse((self.root / "products").exists())

        # switching back to loose removes stale pkg and meta so runtime does not mount old pkg
        self.assertEqual(self._run_pack("loose").returncode, 0)
        self.assertFalse((self.root / pp.PKG_META_NAME).exists())
        self.assertFalse((self.root / "base001.pkg").exists())
        self.assertTrue((self.root / "configs/modules_game.json").is_file())

        # development: pkg mode is ignored and stale pkg is cleaned up
        (self.root / pp.PKG_META_NAME).write_text("{}", encoding="utf-8")
        (self.root / "base001.pkg").write_bytes(b"stale")
        self.assertEqual(self._run_pack("pkg", development=True).returncode, 0)
        self.assertFalse((self.root / pp.PKG_META_NAME).exists())
        self.assertFalse((self.root / "base001.pkg").exists())

    def test_invalid_preset_values_are_rejected(self):
        for bad_preset in (
            {"assetPackaging": "zip"},
            {"assetPackaging": "PKG"},
            {"assetPackaging": 1},
            {"shaderCachePackaging": "split"},
            {"shaderCachePackaging": None},
            {"assetPackaging": "pkg", "assetPackagingVolumeBytes": -1},
            {"assetPackaging": "pkg", "assetPackagingVolumeBytes": True},
            {"assetPackaging": "pkg", "assetPackagingVolumeBytes": "500"},
            {"assetPackaging": "pkg", "assetPackagingVolumeBytes": None},
        ):
            with self.subTest(preset=bad_preset):
                self.assertIsNone(pp.validate_pkg_preset(bad_preset))

    def test_volume_limit_exceeding_999_fails_without_leaving_manifest(self):
        extra = [(str(uuid.uuid4()).upper(), b"x" * 64) for _ in range(1000)]
        self._seed_tree(extra_products=extra)
        res = self._run_pack("pkg", volume_bytes=100)
        self.assertNotEqual(res.returncode, 0)
        self.assertFalse((self.root / pp.PKG_META_NAME).exists())
        self.assertEqual(list(self.root.glob("*.pkg")), [])

    @unittest.skipIf(os.name == "nt", "requires unprivileged symlink creation")
    def test_symlink_in_staged_tree_is_rejected(self):
        external = self.tmp_root / "secret.txt"
        external.write_text("secret", encoding="utf-8")
        (self.project / "configs/link.txt").symlink_to(external)
        res = self._run_pack("pkg")
        self.assertNotEqual(res.returncode, 0)
        self.assertFalse((self.root / pp.PKG_META_NAME).exists())

    def test_separate_shader_cache_group(self):
        shaders_dir = self.tmp_root / "shaders"
        write_valid_shader_distribution(shaders_dir, "windows", ["vulkan"], "default")
        meta = self._pack(0, "separate", shaders_dir=shaders_dir)
        self.assertTrue((self.root / "package.meta").is_file())
        self.assertFalse((self.root / "shader.meta").exists())
        self.assertEqual([g["name"] for g in meta["groups"]], ["base", "shaders"])
        self.assertFalse((self.root / "configs").exists())
        self.assertFalse((self.root / "products").exists())

        base = _group_entries(self.root, meta, "base")
        shaders = _group_entries(self.root, meta, "shaders")
        self.assertFalse(any(path.startswith("products/shaders/") for path in base))
        self.assertEqual(set(shaders), {"products/shaders/distribution.json", "products/shaders/vulkan/index.bin"})
        self.assertIn("configs/modules_game.json", base)

    def test_six_platform_delivery_gates_enforce_zip_stored_and_zero_leaks(self):
        self._pack(0)
        inventory = pp.apple_resource_inventory(self.root)
        self.assertIsNotNone(inventory)
        self.assertIn("package.meta", inventory)
        self.assertIn("base001.pkg", inventory)

        elf = b"\x7fELF\x02\x01" + bytes(12) + (183).to_bytes(2, "little")
        meta_bytes = (self.root / "package.meta").read_bytes()
        pkg_bytes = (self.root / "base001.pkg").read_bytes()

        # Valid ZIP_STORED HarmonyOS HAP and Android APK pass.
        hap = self.root / "valid.hap"
        with zipfile.ZipFile(hap, "w", compression=zipfile.ZIP_STORED) as archive:
            archive.writestr("libs/arm64-v8a/libDemo.so", elf)
            archive.writestr("libs/arm64-v8a/libc++_shared.so", elf)
            archive.writestr("resources/rawfile/package.meta", meta_bytes)
            archive.writestr("resources/rawfile/base001.pkg", pkg_bytes)
        pp.validate_harmonyos_hap(hap, "Demo", ["arm64-v8a"], pkg_mode=True)

        apk = self.root / "valid.apk"
        with zipfile.ZipFile(apk, "w", compression=zipfile.ZIP_STORED) as archive:
            archive.writestr("assets/package.meta", meta_bytes)
            archive.writestr("assets/base001.pkg", pkg_bytes)
        pp.validate_android_apk(apk, pkg_mode=True)

        # Compressed (ZIP_DEFLATED) .pkg is rejected on both Android and HarmonyOS.
        deflated_apk = self.root / "deflated.apk"
        with zipfile.ZipFile(deflated_apk, "w", compression=zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("assets/package.meta", meta_bytes, compress_type=zipfile.ZIP_STORED)
            archive.writestr("assets/base001.pkg", pkg_bytes, compress_type=zipfile.ZIP_DEFLATED)
        with self.assertRaisesRegex(SystemExit, "ZIP_STORED"):
            pp.validate_android_apk(deflated_apk, pkg_mode=True)

        deflated_hap = self.root / "deflated.hap"
        with zipfile.ZipFile(deflated_hap, "w", compression=zipfile.ZIP_STORED) as archive:
            archive.writestr("libs/arm64-v8a/libDemo.so", elf)
            archive.writestr("libs/arm64-v8a/libc++_shared.so", elf)
            archive.writestr("resources/rawfile/package.meta", meta_bytes, compress_type=zipfile.ZIP_DEFLATED)
            archive.writestr("resources/rawfile/base001.pkg", pkg_bytes, compress_type=zipfile.ZIP_STORED)
        with self.assertRaisesRegex(SystemExit, "ZIP_STORED"):
            pp.validate_harmonyos_hap(deflated_hap, "Demo", ["arm64-v8a"], pkg_mode=True)

        # Missing volume & legacy v1 manifest are rejected.
        bad_hap = self.root / "bad.hap"
        with zipfile.ZipFile(bad_hap, "w", compression=zipfile.ZIP_STORED) as archive:
            archive.writestr("libs/arm64-v8a/libDemo.so", elf)
            archive.writestr("libs/arm64-v8a/libc++_shared.so", elf)
            archive.writestr("resources/rawfile/package.meta", meta_bytes)
        with self.assertRaisesRegex(SystemExit, "missing SKYPGK2 volume"):
            pp.validate_harmonyos_hap(bad_hap, "Demo", ["arm64-v8a"], pkg_mode=True)

        v1_hap = self.root / "v1.hap"
        with zipfile.ZipFile(v1_hap, "w", compression=zipfile.ZIP_STORED) as archive:
            archive.writestr("libs/arm64-v8a/libDemo.so", elf)
            archive.writestr("libs/arm64-v8a/libc++_shared.so", elf)
            archive.writestr("resources/rawfile/package.meta", b'{"formatVersion":1,"groups":[]}')
        with self.assertRaisesRegex(SystemExit, "formatVersion == 2"):
            pp.validate_harmonyos_hap(v1_hap, "Demo", ["arm64-v8a"], pkg_mode=True)

        # Compiler/builder/shader-source leaks fail directory & APK/HAP Shipping gates.
        for bad_name in ("dxcompiler.dll", "libslang.so", "libAurora.Cook.dylib", "ShaderCookTool", "libJoltPhysics.Builder.so",
                         "assets/shaders/main.slang", "products/bundles.json", "products/.bulk_gen/x.bin"):
            with self.subTest(bad_name=bad_name):
                self.assertTrue(pp.is_forbidden_shipping_path(bad_name))

        leak_apk = self.root / "leak.apk"
        with zipfile.ZipFile(leak_apk, "w", compression=zipfile.ZIP_STORED) as archive:
            archive.writestr("assets/package.meta", meta_bytes)
            archive.writestr("assets/base001.pkg", pkg_bytes)
            archive.writestr("lib/arm64-v8a/libslang.so", b"leaked")
        with self.assertRaisesRegex(SystemExit, "forbidden shipping artifact"):
            pp.validate_android_apk(leak_apk, pkg_mode=True, shipping=True)

        leak_dir = self.root / "desktop_out"
        _write_tree(leak_dir, {
            "package.meta": meta_bytes,
            "base001.pkg": pkg_bytes,
            "dxcompiler.dll": b"leaked",
        })
        with self.assertRaisesRegex(SystemExit, "forbidden shipping artifact"):
            pp.validate_directory_delivery(leak_dir, pkg_mode=True, shipping=True, label="Desktop windows")

    def test_desktop_prepare_rejects_invalid_variant(self):
        result = pp._prepare(
            REPO_ROOT, self.root, {"platform": "linux", "variant": "profile"}, {}, {}, build=False
        )
        self.assertEqual(result, 1)


if __name__ == "__main__":
    unittest.main()
