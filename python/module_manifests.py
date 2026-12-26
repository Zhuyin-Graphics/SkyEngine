#!/usr/bin/env python3
"""Generate and validate SkyEngine startup module manifests from configs/modules.json."""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
REGISTRY_PATH = ROOT / "configs/modules.json"

ALLOWED_ROLES = {
    "metadata",
    "runtime",
    "develop_runtime",
    "builder",
    "editor",
    "exporter",
    "standalone",
}

FORBIDDEN_LAUNCHER_ROLES = {"builder", "editor", "exporter"}
FORBIDDEN_ASSET_TOOL_ROLES = {"runtime", "develop_runtime", "editor"}
FORBIDDEN_AUDIT_ROLES = {"runtime", "develop_runtime", "builder", "editor", "exporter"}

SKY_ADD_MODULE_RE = re.compile(r"\bsky_add_module\s*\(\s*TARGET\s+([A-Za-z0-9_.-]+)")
SKY_ADD_DEP_RE = re.compile(
    r"\bsky_add_dependency\s*\(\s*TARGET\s+([A-Za-z0-9_.-]+)\s+DEPENDENCIES\s+([^)]+)\)"
)


def load_registry(root: Path = ROOT) -> dict:
    return json.loads((root / "configs/modules.json").read_text(encoding="utf-8"))


def render_manifest_payload(registry: dict, manifest_spec: dict) -> dict:
    allowed_roles = set(manifest_spec["roles"])
    modules = []
    for entry in registry["modules"]:
        if not (set(entry["roles"]) & allowed_roles):
            continue
        item: dict = {"name": entry["name"]}
        if "buildOption" in entry:
            item["buildOption"] = entry["buildOption"]
        item["dependencies"] = list(entry.get("dependencies", []))
        if entry.get("optionalDependencies"):
            item["optionalDependencies"] = list(entry["optionalDependencies"])
        modules.append(item)
    for extra in manifest_spec.get("extraModules", []):
        modules.append(extra)
    return {"modules": modules}


def serialize_manifest(payload: dict) -> str:
    return json.dumps(payload, indent=2) + "\n"


def discover_cmake_modules(root: Path = ROOT) -> dict[str, Path]:
    found: dict[str, Path] = {}
    for base in ("engine", "plugins"):
        for cmake_file in sorted((root / base).rglob("CMakeLists.txt")):
            if "templates/" in cmake_file.as_posix():
                continue
            text = cmake_file.read_text(encoding="utf-8", errors="ignore")
            for match in SKY_ADD_MODULE_RE.finditer(text):
                name = match.group(1)
                if "{{" in name or "${" in name:
                    continue
                found[name] = cmake_file
    return found


def discover_plugin_json_targets(root: Path = ROOT) -> dict[str, set[str]]:
    consumers: dict[str, set[str]] = {}
    for plugin_json in sorted((root / "plugins").rglob("plugin.json")):
        data = json.loads(plugin_json.read_text(encoding="utf-8"))
        for target in data.get("targets", []):
            name = target["name"]
            consumers.setdefault(name, set()).update(target.get("dependencies", []))
    return consumers


def discover_cmake_target_dependencies(root: Path = ROOT) -> dict[str, set[str]]:
    consumers: dict[str, set[str]] = {}
    for base in ("engine", "plugins"):
        for cmake_file in sorted((root / base).rglob("CMakeLists.txt")):
            if "templates/" in cmake_file.as_posix():
                continue
            text = cmake_file.read_text(encoding="utf-8", errors="ignore")
            for match in SKY_ADD_DEP_RE.finditer(text):
                name = match.group(1)
                deps = match.group(2).split()
                consumers.setdefault(name, set()).update(deps)
    return consumers


def validate_registry_and_manifests(root: Path = ROOT) -> list[str]:
    errors: list[str] = []
    registry = load_registry(root)
    modules_by_name: dict[str, dict] = {}
    for entry in registry.get("modules", []):
        name = entry["name"]
        if name in modules_by_name:
            errors.append(f"Duplicate module declaration in configs/modules.json: {name}")
            continue
        roles = set(entry.get("roles", []))
        if not roles or not roles.issubset(ALLOWED_ROLES):
            errors.append(f"Invalid roles {sorted(roles)} for module {name}")
        modules_by_name[name] = entry

    # Verify every sky_add_module target and plugin.json module is declared in configs/modules.json.
    cmake_modules = discover_cmake_modules(root)
    for name, path in sorted(cmake_modules.items()):
        if name not in modules_by_name:
            errors.append(f"Module target {name} ({path.relative_to(root).as_posix()}) missing from configs/modules.json")

    plugin_consumers = discover_plugin_json_targets(root)
    cmake_consumers = discover_cmake_target_dependencies(root)
    all_consumers: dict[str, set[str]] = {}
    for src in (plugin_consumers, cmake_consumers):
        for name, deps in src.items():
            all_consumers.setdefault(name, set()).update(deps)

    for name, entry in modules_by_name.items():
        roles = set(entry["roles"])
        deps = all_consumers.get(name, set())
        if (roles & FORBIDDEN_LAUNCHER_ROLES) and "Launcher" in deps:
            errors.append(f"Module {name} with roles {sorted(roles)} must not depend on Launcher")
        if roles == {"metadata"} and "AssetTool" not in deps:
            errors.append(f"Metadata module {name} must attach to AssetTool")

    # Verify generated manifest parity and role/dependency invariants.
    for rel_path, spec in registry.get("manifests", {}).items():
        expected_payload = render_manifest_payload(registry, spec)
        expected_text = serialize_manifest(expected_payload)
        manifest_path = root / rel_path
        if not manifest_path.is_file():
            errors.append(f"Missing generated manifest: {rel_path}")
        else:
            actual_text = manifest_path.read_text(encoding="utf-8")
            if actual_text != expected_text:
                errors.append(f"Manifest {rel_path} drifted from configs/modules.json (run python/module_manifests.py --generate)")

        declared = {item["name"] for item in expected_payload["modules"]}
        for item in expected_payload["modules"]:
            mod_name = item["name"]
            for field in ("dependencies", "optionalDependencies"):
                for dep in item.get(field, []):
                    if dep not in declared:
                        errors.append(f"{rel_path}: {mod_name} references undeclared {field[:-1]} {dep}")
            if mod_name in modules_by_name:
                roles = set(modules_by_name[mod_name]["roles"])
                if rel_path.endswith("modules_game.json") and (roles & FORBIDDEN_LAUNCHER_ROLES):
                    errors.append(f"{rel_path} must not contain non-game module {mod_name} (roles={sorted(roles)})")
                if rel_path == "configs/modules_asset_tool.json" and (roles & FORBIDDEN_ASSET_TOOL_ROLES):
                    errors.append(f"{rel_path} must not contain runtime/editor module {mod_name} (roles={sorted(roles)})")
                if rel_path == "configs/modules_asset_audit.json" and (roles & FORBIDDEN_AUDIT_ROLES):
                    errors.append(f"{rel_path} must contain only metadata modules; found {mod_name} (roles={sorted(roles)})")

    return errors


def generate_manifests(root: Path = ROOT) -> list[Path]:
    registry = load_registry(root)
    written: list[Path] = []
    for rel_path, spec in registry.get("manifests", {}).items():
        payload = render_manifest_payload(registry, spec)
        out_path = root / rel_path
        out_path.write_text(serialize_manifest(payload), encoding="utf-8")
        written.append(out_path)
    return written


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate or verify SkyEngine module manifests from configs/modules.json.")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--generate", action="store_true", help="Regenerate all derived module manifests from configs/modules.json.")
    mode.add_argument("--check", action="store_true", help="Validate configs/modules.json and verify all manifests match.")
    args = parser.parse_args(argv)

    if args.generate:
        written = generate_manifests(ROOT)
        for path in written:
            print(f"Generated {path.relative_to(ROOT).as_posix()}")
    errors = validate_registry_and_manifests(ROOT)
    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1
    print("Module manifests OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
