"""Blind Round 2 packaging tests for DLC chunk world auto-discovery exclusion and bidirectional --out containment."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parents[1]
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

from asset_product_test_helpers import (
    asset_catalog_bytes,
    find_asset_tool,
    parse_asset_catalog,
    parse_skypgk2_volume,
    write_cooked_product,
    write_valid_shader_distribution,
    write_world_product,
)


def _product_rel_path(uid):
    upper = uid.upper()
    return f"products/{upper[:2]}/{upper}.bin"


def _collect_group_entries(out_dir, meta, group_name):
    matching = [g for g in meta["groups"] if g["name"] == group_name]
    if len(matching) != 1:
        raise AssertionError(f"Expected group {group_name!r} once in {meta['groups']!r}")
    group = matching[0]
    entries = {}
    for vol in group["volumes"]:
        parsed = parse_skypgk2_volume(Path(out_dir) / vol["file"])
        assert parsed["count"] == group["volumeCount"]
        assert parsed["packageId"] == int(group["packageId"], 16)
        for rel, payload in parsed["entries"].items():
            assert rel not in entries, f"Duplicate entry {rel} in group {group_name}"
            entries[rel] = payload
    return entries


def _snapshot_tree_bytes(root):
    base = Path(root)
    snap = {}
    if not base.exists():
        return snap
    for item in sorted(base.rglob("*")):
        if item.is_file():
            snap[item.relative_to(base).as_posix()] = item.read_bytes()
    return snap


class Round2PackagingBlindTest(unittest.TestCase):
    UID_MAIN_WORLD = "10101010-1111-4111-8111-111111111111"
    UID_DLC_WORLD = "20202020-2222-4222-8222-222222222222"
    UID_SECRET_WORLD = "30303030-3333-4333-8333-333333333333"
    UID_MAIN_PROP = "40404040-4444-4444-8444-444444444444"
    UID_DLC_PROP = "50505050-5555-4555-8555-555555555555"
    UID_SECRET_PROP = "60606060-6666-4666-8666-666666666666"
    UID_SHARED_TEX = "70707070-7777-4777-8777-777777777777"

    def setUp(self):
        self.tool = find_asset_tool(
            REPO_ROOT,
            allow_env_override=True,
            test_case=self,
            skip_reason="Build AssetTool to run Round 2 packaging blind tests",
        )

    def _run_pack(self, args):
        return subprocess.run(
            [str(self.tool.resolve()), "pack"] + list(args),
            cwd=str(self.tool.parent),
            capture_output=True,
            text=True,
        )

    def _seed_dlc_workspace(self, root, *, secret_root_token=None, dlc_prefix="dlc_area"):
        project = root / "project"
        assets = project / "assets"
        configs = project / "configs"
        cooked = project / "Intermediate/cooked/windows"

        (assets / "levels").mkdir(parents=True, exist_ok=True)
        (assets / "dlc_area").mkdir(parents=True, exist_ok=True)
        (assets / "bonus").mkdir(parents=True, exist_ok=True)
        configs.mkdir(parents=True, exist_ok=True)
        cooked.mkdir(parents=True, exist_ok=True)

        (project / "project.skyproj").write_text(
            json.dumps(
                {
                    "id": "r2-dlc-pack",
                    "name": "R2DlcPack",
                    "defaultScene": "levels/main.world",
                    "modules": [],
                    "plugins": [],
                },
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )
        (configs / "modules_game.json").write_text('{"modules": []}\n', encoding="utf-8")

        world_json = json.dumps({"actors": [], "subSystems": [], "assetRoots": []}) + "\n"
        (assets / "levels/main.world").write_text(world_json, encoding="utf-8")
        (assets / "dlc_area/zone1.world").write_text(world_json, encoding="utf-8")
        (assets / "bonus/secret.world").write_text(world_json, encoding="utf-8")

        _, rec_main_prop = write_cooked_product(
            cooked, self.UID_MAIN_PROP, "TestMesh", logical_path="meshes/main_prop.glb", bulk=b"main_prop"
        )
        _, rec_dlc_prop = write_cooked_product(
            cooked, self.UID_DLC_PROP, "TestMesh", logical_path="dlc_area/props/arch.glb", bulk=b"dlc_prop"
        )
        _, rec_secret_prop = write_cooked_product(
            cooked, self.UID_SECRET_PROP, "TestMesh", logical_path="props/secret_relic.glb", bulk=b"secret_prop"
        )
        _, rec_shared_tex = write_cooked_product(
            cooked, self.UID_SHARED_TEX, "TestTex", logical_path="textures/shared.png", bulk=b"shared_tex"
        )

        rec_main_world = write_world_product(
            cooked,
            "levels/main.world",
            uid=self.UID_MAIN_WORLD,
            deps=[self.UID_MAIN_PROP, self.UID_SHARED_TEX],
        )
        rec_dlc_world = write_world_product(
            cooked,
            "dlc_area/zone1.world",
            uid=self.UID_DLC_WORLD,
            deps=[self.UID_DLC_PROP, self.UID_SHARED_TEX],
        )
        rec_secret_world = write_world_product(
            cooked,
            "bonus/secret.world",
            uid=self.UID_SECRET_WORLD,
            deps=[self.UID_SECRET_PROP],
        )

        (cooked / "catalog.bin").write_bytes(
            asset_catalog_bytes(
                [
                    rec_main_world,
                    rec_dlc_world,
                    rec_secret_world,
                    rec_main_prop,
                    rec_dlc_prop,
                    rec_secret_prop,
                    rec_shared_tex,
                ]
            )
        )

        preset = {
            "name": "ship-dlc",
            "platform": "windows",
            "bundleId": "com.skyengine.r2dlc",
            "assetPackaging": "pkg",
            "shaderCachePackaging": "none",
            "chunks": [
                {"name": "dlc", "roots": [], "pathPrefixes": [dlc_prefix]},
                {
                    "name": "secret",
                    "roots": [secret_root_token if secret_root_token is not None else self.UID_SECRET_WORLD],
                    "pathPrefixes": [],
                },
            ],
        }
        (project / "export_presets.json").write_text(json.dumps([preset], indent=2) + "\n", encoding="utf-8")
        return project, cooked

    def _assert_dlc_and_secret_chunk_routing(self, out_dir):
        meta_path = Path(out_dir) / "package.meta"
        self.assertTrue(meta_path.is_file(), "Expected package.meta in output directory")
        meta = json.loads(meta_path.read_text(encoding="utf-8"))
        self.assertEqual(meta.get("formatVersion"), 2)

        group_names = [g["name"] for g in meta["groups"]]
        self.assertEqual(group_names, ["base", "dlc", "secret"])

        base_entries = _collect_group_entries(out_dir, meta, "base")
        dlc_entries = _collect_group_entries(out_dir, meta, "dlc")
        secret_entries = _collect_group_entries(out_dir, meta, "secret")

        self.assertIn("products/catalog.bin", base_entries)
        catalog = parse_asset_catalog(base_entries["products/catalog.bin"])
        by_path = {entry["path"]: entry for entry in catalog}
        by_id = {entry["id"]: entry for entry in catalog}

        self.assertEqual(by_path["levels/main.world"]["chunkId"], 0)
        self.assertEqual(by_path["dlc_area/zone1.world"]["chunkId"], 1)
        self.assertEqual(by_path["bonus/secret.world"]["chunkId"], 2)

        self.assertEqual(by_id[self.UID_MAIN_PROP]["chunkId"], 0)
        self.assertEqual(by_id[self.UID_SHARED_TEX]["chunkId"], 0)
        self.assertEqual(by_id[self.UID_DLC_PROP]["chunkId"], 1)
        self.assertEqual(by_id[self.UID_SECRET_PROP]["chunkId"], 2)

        main_rel = _product_rel_path(self.UID_MAIN_WORLD)
        dlc_rel = _product_rel_path(self.UID_DLC_WORLD)
        secret_rel = _product_rel_path(self.UID_SECRET_WORLD)
        dlc_prop_rel = _product_rel_path(self.UID_DLC_PROP)
        secret_prop_rel = _product_rel_path(self.UID_SECRET_PROP)

        self.assertIn(main_rel, base_entries)
        self.assertNotIn(main_rel, dlc_entries)
        self.assertNotIn(main_rel, secret_entries)

        self.assertIn(dlc_rel, dlc_entries)
        self.assertIn(dlc_prop_rel, dlc_entries)
        self.assertNotIn(dlc_rel, base_entries)
        self.assertNotIn(dlc_rel, secret_entries)
        self.assertNotIn(dlc_prop_rel, base_entries)

        self.assertIn(secret_rel, secret_entries)
        self.assertIn(secret_prop_rel, secret_entries)
        self.assertNotIn(secret_rel, base_entries)
        self.assertNotIn(secret_rel, dlc_entries)
        self.assertNotIn(secret_prop_rel, base_entries)

    def test_dlc_chunk_world_autodiscovery_excludes_path_prefixes_and_uuid_roots(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            project, cooked = self._seed_dlc_workspace(root)
            out_dir = root / "packed_out"

            res = self._run_pack(
                [
                    "--project",
                    str(project),
                    "--engine",
                    str(REPO_ROOT),
                    "--cooked",
                    str(cooked),
                    "--preset",
                    "ship-dlc",
                    "--out",
                    str(out_dir),
                ]
            )
            self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            self._assert_dlc_and_secret_chunk_routing(out_dir)

            audit_res = subprocess.run(
                [
                    str(self.tool.resolve()),
                    "audit",
                    "--package",
                    str(out_dir),
                    "--shipping",
                    "--allow-no-shaders",
                ],
                cwd=str(self.tool.parent),
                capture_output=True,
                text=True,
            )
            self.assertEqual(audit_res.returncode, 0, f"stdout:\n{audit_res.stdout}\nstderr:\n{audit_res.stderr}")

    def test_dlc_chunk_world_autodiscovery_accepts_lowercase_uuid_and_trailing_slash_prefix(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            project, cooked = self._seed_dlc_workspace(
                root,
                secret_root_token=self.UID_SECRET_WORLD.lower(),
                dlc_prefix="dlc_area/",
            )
            out_dir = root / "packed_out_lower"

            res = self._run_pack(
                [
                    "--project",
                    str(project),
                    "--engine",
                    str(REPO_ROOT),
                    "--cooked",
                    str(cooked),
                    "--preset",
                    "ship-dlc",
                    "--out",
                    str(out_dir),
                ]
            )
            self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            self._assert_dlc_and_secret_chunk_routing(out_dir)

    def test_bidirectional_out_containment_and_aliasing_rejected_while_permitting_build_dist_subdirs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            project_parent = root / "proj_box"
            engine_parent = root / "engine_box"
            cooked_parent = root / "cooked_box"
            shaders_parent = root / "shaders_box"

            project = project_parent / "project"
            engine = engine_parent / "engine"
            cooked = cooked_parent / "cooked_win"
            shaders = shaders_parent / "shaders_win"

            (project / "assets/levels").mkdir(parents=True, exist_ok=True)
            (project / "configs").mkdir(parents=True, exist_ok=True)
            (engine / "assets/builtin").mkdir(parents=True, exist_ok=True)
            (engine / "configs").mkdir(parents=True, exist_ok=True)
            cooked.mkdir(parents=True, exist_ok=True)

            (project / "project.skyproj").write_text(
                json.dumps({"id": "r2-contain", "name": "R2Contain", "defaultScene": "levels/main.world"}) + "\n",
                encoding="utf-8",
            )
            (project / "configs/modules_game.json").write_text('{"modules": []}\n', encoding="utf-8")
            (project / "assets/levels/main.world").write_text('{"actors":[],"assetRoots":[]}\n', encoding="utf-8")

            (engine / "configs/cook_targets.jsonc").write_text(
                (REPO_ROOT / "configs/cook_targets.jsonc").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (engine / "configs/modules_game.json").write_text('{"modules": []}\n', encoding="utf-8")
            (engine / "assets/builtin/engine_sentinel.txt").write_text("keep-engine-asset", encoding="utf-8")

            rec_world = write_world_product(cooked, "levels/main.world", uid=self.UID_MAIN_WORLD)
            (cooked / "catalog.bin").write_bytes(asset_catalog_bytes([rec_world]))
            (cooked / "keep_sentinel.bin").write_bytes(b"cooked-sentinel-intact")

            write_valid_shader_distribution(shaders, "windows", ["vulkan"], "ship-contain")
            (shaders / "shader_sentinel.bin").write_bytes(b"shader-sentinel-intact")

            (project_parent / "parent_proj_sentinel.txt").write_text("keep-proj-parent", encoding="utf-8")
            (engine_parent / "parent_engine_sentinel.txt").write_text("keep-engine-parent", encoding="utf-8")
            (cooked_parent / "parent_cooked_sentinel.txt").write_text("keep-cooked-parent", encoding="utf-8")
            (shaders_parent / "parent_shaders_sentinel.txt").write_text("keep-shaders-parent", encoding="utf-8")

            expected_project = _snapshot_tree_bytes(project_parent)
            expected_engine = _snapshot_tree_bytes(engine_parent)
            expected_cooked = _snapshot_tree_bytes(cooked_parent)
            expected_shaders = _snapshot_tree_bytes(shaders_parent)
            expected_proj_assets = _snapshot_tree_bytes(project / "assets")
            expected_proj_configs = _snapshot_tree_bytes(project / "configs")
            expected_engine_assets = _snapshot_tree_bytes(engine / "assets")
            expected_engine_configs = _snapshot_tree_bytes(engine / "configs")

            base_pack_args = [
                "--project",
                str(project),
                "--engine",
                str(engine),
                "--cooked",
                str(cooked),
                "--shaders",
                str(shaders),
                "--package-id",
                "R2Contain",
                "--platform",
                "windows",
                "--asset-packaging",
                "pkg",
                "--shader-packaging",
                "separate",
            ]

            forbidden_outs = [
                # Aliasing --project, --engine, --cooked, or --shaders
                ("alias_project", project),
                ("alias_engine", engine),
                ("alias_cooked", cooked),
                ("alias_shaders", shaders),
                # Containing (ancestor of) --project, --engine, --cooked, or --shaders
                ("contains_project", project_parent),
                ("contains_engine", engine_parent),
                ("contains_cooked", cooked_parent),
                ("contains_shaders", shaders_parent),
                # Residing inside input directories (--cooked, --shaders, <project>/{assets,configs}, <engine>/{assets,configs})
                ("nested_in_cooked", cooked / "nested_out"),
                ("nested_in_shaders", shaders / "nested_out"),
                ("nested_in_project_assets", project / "assets" / "nested_out"),
                ("nested_in_project_configs", project / "configs" / "nested_out"),
                ("nested_in_engine_assets", engine / "assets" / "nested_out"),
                ("nested_in_engine_configs", engine / "configs" / "nested_out"),
            ]

            for label, bad_out in forbidden_outs:
                with self.subTest(forbidden=label, out=str(bad_out)):
                    res = self._run_pack(base_pack_args + ["--out", str(bad_out)])
                    self.assertNotEqual(
                        res.returncode,
                        0,
                        f"Expected AssetTool pack to reject --out ({label}: {bad_out}); stdout={res.stdout}",
                    )
                    self.assertEqual(_snapshot_tree_bytes(cooked_parent), expected_cooked)
                    self.assertEqual(_snapshot_tree_bytes(shaders_parent), expected_shaders)
                    self.assertEqual(_snapshot_tree_bytes(project_parent), expected_project)
                    self.assertEqual(_snapshot_tree_bytes(engine_parent), expected_engine)

            # Build or distribution subdirectories under --project and --engine MUST succeed cleanly.
            permitted_outs = [
                ("project_build_out", project / "build" / "out"),
                ("project_dist_out", project / "dist" / "out"),
                ("engine_build_out", engine / "build" / "out"),
            ]
            for label, good_out in permitted_outs:
                with self.subTest(permitted=label, out=str(good_out)):
                    res = self._run_pack(base_pack_args + ["--out", str(good_out)])
                    self.assertEqual(
                        res.returncode,
                        0,
                        f"Expected AssetTool pack to allow {label} ({good_out}); stdout={res.stdout}\nstderr={res.stderr}",
                    )
                    meta_path = good_out / "package.meta"
                    self.assertTrue(meta_path.is_file())
                    meta = json.loads(meta_path.read_text(encoding="utf-8"))
                    self.assertEqual(meta.get("formatVersion"), 2)
                    self.assertEqual([g["name"] for g in meta["groups"]], ["base", "shaders"])
                    base_entries = _collect_group_entries(good_out, meta, "base")
                    self.assertIn(_product_rel_path(self.UID_MAIN_WORLD), base_entries)
                    self.assertEqual(_snapshot_tree_bytes(cooked_parent), expected_cooked)
                    self.assertEqual(_snapshot_tree_bytes(shaders_parent), expected_shaders)
                    self.assertEqual(_snapshot_tree_bytes(project / "assets"), expected_proj_assets)
                    self.assertEqual(_snapshot_tree_bytes(project / "configs"), expected_proj_configs)
                    self.assertEqual(_snapshot_tree_bytes(engine / "assets"), expected_engine_assets)
                    self.assertEqual(_snapshot_tree_bytes(engine / "configs"), expected_engine_configs)


if __name__ == "__main__":
    unittest.main()
