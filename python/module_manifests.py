#!/usr/bin/env python3
"""Generate and validate SkyEngine startup module manifests and Shipping hygiene rules from configs/modules.json."""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
REGISTRY_PATH = ROOT / "configs/modules.json"
SHIPPING_HEADER_REL = "engine/framework/include/framework/application/ShippingHygieneGenerated.h"
SHIPPING_CMAKE_REL = "cmake/shipping_hygiene_generated.cmake"

ALLOWED_ROLES = {
    "metadata",
    "runtime",
    "develop_runtime",
    "builder",
    "editor",
    "exporter",
    "standalone",
}

REQUIRED_SHIPPING_POLICY_KEYS = (
    "forbiddenRoles",
    "forbiddenModulePrefixes",
    "forbiddenModuleSuffixes",
    "forbiddenModuleContains",
    "forbiddenExtraModules",
    "forbiddenThirdPartyBinaryPrefixes",
    "forbiddenTools",
    "devOnlyConfigs",
    "forbiddenScopedManifests",
    "harmonyOsExtraLibExcludes",
)

FORBIDDEN_LAUNCHER_ROLES = {"builder", "editor", "exporter"}
FORBIDDEN_ASSET_TOOL_ROLES = {"runtime", "develop_runtime", "editor"}
FORBIDDEN_AUDIT_ROLES = {"runtime", "develop_runtime", "builder", "editor", "exporter"}

SKY_ADD_MODULE_RE = re.compile(r"\bsky_add_module\s*\(\s*TARGET\s+([A-Za-z0-9_.-]+)")
SKY_ADD_DEP_RE = re.compile(
    r"\bsky_add_dependency\s*\(\s*TARGET\s+([A-Za-z0-9_.-]+)\s+DEPENDENCIES\s+([^)]+)\)"
)


def load_registry(root: Path = ROOT) -> dict:
    return json.loads((root / "configs/modules.json").read_text(encoding="utf-8"))


def _dedup_preserve(items: list[str]) -> list[str]:
    seen: set[str] = set()
    out: list[str] = []
    for item in items:
        if item not in seen:
            seen.add(item)
            out.append(item)
    return out


def _escape_cmake_regex(text: str) -> str:
    special = set(".^$*+?()[]{}|\\")
    return "".join(("\\" + ch) if ch in special else ch for ch in text)


def _escape_cmake_string(text: str) -> str:
    return text.replace("\\", "\\\\").replace('"', '\\"')


def _escape_cpp_string(text: str) -> str:
    return text.replace("\\", "\\\\").replace('"', '\\"')


def compute_shipping_hygiene(registry: dict | None = None, root: Path = ROOT) -> dict:
    if registry is None:
        registry = load_registry(root)
    policy = registry.get("shippingPolicy")
    if not isinstance(policy, dict):
        raise ValueError("configs/modules.json is missing required 'shippingPolicy' object")
    for key in REQUIRED_SHIPPING_POLICY_KEYS:
        val = policy.get(key)
        if not isinstance(val, list) or not all(isinstance(item, str) and item for item in val):
            raise ValueError(f"configs/modules.json shippingPolicy.{key} must be a list of non-empty strings")

    forbidden_roles = set(policy["forbiddenRoles"])
    if not forbidden_roles or not forbidden_roles.issubset(ALLOWED_ROLES):
        raise ValueError(f"configs/modules.json shippingPolicy.forbiddenRoles contains invalid roles: {sorted(forbidden_roles)}")

    role_forbidden_modules = sorted({
        entry["name"]
        for entry in registry.get("modules", [])
        if set(entry.get("roles", [])) & forbidden_roles
    })
    forbidden_modules = sorted(set(role_forbidden_modules) | set(policy["forbiddenExtraModules"]))
    forbidden_module_prefixes = _dedup_preserve(list(policy["forbiddenModulePrefixes"]))
    forbidden_module_suffixes = _dedup_preserve(list(policy["forbiddenModuleSuffixes"]))
    forbidden_module_contains = _dedup_preserve(list(policy["forbiddenModuleContains"]))
    forbidden_third_party_prefixes = _dedup_preserve(list(policy["forbiddenThirdPartyBinaryPrefixes"]))
    forbidden_third_party_targets = [f"3rdParty::{prefix}" for prefix in forbidden_third_party_prefixes]
    forbidden_tools = _dedup_preserve(list(policy["forbiddenTools"]))
    dev_only_configs = _dedup_preserve(list(policy["devOnlyConfigs"]))
    forbidden_scoped_manifests = _dedup_preserve(list(policy["forbiddenScopedManifests"]))
    forbidden_scoped_paths = sorted({p.lower() for p in dev_only_configs} | {p.lower() for p in forbidden_scoped_manifests})

    harmonyos_lib_excludes = _dedup_preserve(
        [f"**/lib{mod}.so" for mod in role_forbidden_modules] + list(policy["harmonyOsExtraLibExcludes"])
    )

    regex_branches: list[str] = []
    for mod in forbidden_modules:
        regex_branches.append(_escape_cmake_regex(mod))
    for prefix in forbidden_module_prefixes:
        regex_branches.append(_escape_cmake_regex(prefix) + ".*")
    for suffix in forbidden_module_suffixes:
        regex_branches.append(".*" + _escape_cmake_regex(suffix))
    for part in forbidden_module_contains:
        regex_branches.append(".*" + _escape_cmake_regex(part) + ".*")
    cmake_forbidden_module_regex = "^(" + "|".join(_dedup_preserve(regex_branches)) + ")$"

    return {
        "forbiddenRoles": sorted(forbidden_roles),
        "roleForbiddenModules": role_forbidden_modules,
        "forbiddenModules": forbidden_modules,
        "forbiddenModulesLower": tuple(sorted({m.lower() for m in forbidden_modules})),
        "forbiddenModulePrefixes": forbidden_module_prefixes,
        "forbiddenModulePrefixesLower": tuple(_dedup_preserve([p.lower() for p in forbidden_module_prefixes])),
        "forbiddenModuleSuffixes": forbidden_module_suffixes,
        "forbiddenModuleSuffixesLower": tuple(_dedup_preserve([s.lower() for s in forbidden_module_suffixes])),
        "forbiddenModuleContains": forbidden_module_contains,
        "forbiddenModuleContainsLower": tuple(_dedup_preserve([c.lower() for c in forbidden_module_contains])),
        "forbiddenThirdPartyBinaryPrefixes": forbidden_third_party_prefixes,
        "forbiddenThirdPartyBinaryPrefixesLower": tuple(_dedup_preserve([p.lower() for p in forbidden_third_party_prefixes])),
        "forbiddenThirdPartyTargets": forbidden_third_party_targets,
        "forbiddenTools": forbidden_tools,
        "forbiddenToolsLower": tuple(_dedup_preserve([t.lower() for t in forbidden_tools])),
        "devOnlyConfigs": dev_only_configs,
        "devOnlyConfigsLower": tuple(_dedup_preserve([c.lower() for c in dev_only_configs])),
        "forbiddenScopedManifests": forbidden_scoped_manifests,
        "forbiddenScopedManifestsLower": tuple(_dedup_preserve([m.lower() for m in forbidden_scoped_manifests])),
        "forbiddenScopedPaths": forbidden_scoped_paths,
        "harmonyOsLibExcludes": harmonyos_lib_excludes,
        "cmakeForbiddenModuleRegex": cmake_forbidden_module_regex,
    }


def _render_cpp_string_array(name: str, values: list[str] | tuple[str, ...]) -> list[str]:
    lines = [f"    inline constexpr std::array<std::string_view, {len(values)}> {name} = {{{{"]
    for item in values:
        lines.append(f'        "{_escape_cpp_string(item)}",')
    lines.append("    }};")
    return lines


def render_shipping_hygiene_header(hygiene: dict) -> str:
    lines = [
        "// Generated by python/module_manifests.py --generate from configs/modules.json; do not edit.",
        "",
        "#pragma once",
        "",
        "#include <array>",
        "#include <string_view>",
        "",
        "namespace sky::shipping {",
        "",
        "    namespace detail {",
        "",
        "        constexpr char ToLowerAsciiChar(char c) noexcept",
        "        {",
        "            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;",
        "        }",
        "",
        "        constexpr bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept",
        "        {",
        "            if (a.size() != b.size()) {",
        "                return false;",
        "            }",
        "            for (size_t i = 0; i < a.size(); ++i) {",
        "                if (ToLowerAsciiChar(a[i]) != ToLowerAsciiChar(b[i])) {",
        "                    return false;",
        "                }",
        "            }",
        "            return true;",
        "        }",
        "",
        "        constexpr bool StartsWithIgnoreCaseAscii(std::string_view text, std::string_view prefix) noexcept",
        "        {",
        "            return text.size() >= prefix.size() && EqualsIgnoreCaseAscii(text.substr(0, prefix.size()), prefix);",
        "        }",
        "",
        "        constexpr bool EndsWithIgnoreCaseAscii(std::string_view text, std::string_view suffix) noexcept",
        "        {",
        "            return text.size() >= suffix.size() && EqualsIgnoreCaseAscii(text.substr(text.size() - suffix.size()), suffix);",
        "        }",
        "",
        "        constexpr bool ContainsIgnoreCaseAscii(std::string_view text, std::string_view needle) noexcept",
        "        {",
        "            if (needle.empty()) {",
        "                return true;",
        "            }",
        "            if (text.size() < needle.size()) {",
        "                return false;",
        "            }",
        "            for (size_t i = 0; i + needle.size() <= text.size(); ++i) {",
        "                if (EqualsIgnoreCaseAscii(text.substr(i, needle.size()), needle)) {",
        "                    return true;",
        "                }",
        "            }",
        "            return false;",
        "        }",
        "",
        "        constexpr bool MatchesStemOrDelimitedPrefixIgnoreCaseAscii(std::string_view stem, std::string_view base) noexcept",
        "        {",
        "            if (EqualsIgnoreCaseAscii(stem, base)) {",
        "                return true;",
        "            }",
        "            if (stem.size() <= base.size() || !StartsWithIgnoreCaseAscii(stem, base)) {",
        "                return false;",
        "            }",
        "            const char sep = stem[base.size()];",
        "            return sep == '.' || sep == '-' || sep == '_';",
        "        }",
        "",
        "    } // namespace detail",
        "",
    ]
    lines.extend(_render_cpp_string_array("kForbiddenShippingModules", hygiene["forbiddenModulesLower"]))
    lines.append("")
    lines.extend(_render_cpp_string_array("kForbiddenModulePrefixes", hygiene["forbiddenModulePrefixesLower"]))
    lines.append("")
    lines.extend(_render_cpp_string_array("kForbiddenModuleSuffixes", hygiene["forbiddenModuleSuffixesLower"]))
    lines.append("")
    lines.extend(_render_cpp_string_array("kForbiddenModuleContains", hygiene["forbiddenModuleContainsLower"]))
    lines.append("")
    lines.extend(_render_cpp_string_array("kForbiddenThirdPartyBinaryPrefixes", hygiene["forbiddenThirdPartyBinaryPrefixesLower"]))
    lines.append("")
    lines.extend(_render_cpp_string_array("kForbiddenTools", hygiene["forbiddenToolsLower"]))
    lines.append("")
    lines.extend(_render_cpp_string_array("kDevOnlyConfigs", hygiene["devOnlyConfigsLower"]))
    lines.append("")
    lines.extend(_render_cpp_string_array("kForbiddenScopedManifests", hygiene["forbiddenScopedManifestsLower"]))
    lines.extend([
        "",
        "    inline bool IsForbiddenShippingModule(std::string_view name) noexcept",
        "    {",
        "        for (const std::string_view mod : kForbiddenShippingModules) {",
        "            if (detail::EqualsIgnoreCaseAscii(name, mod)) {",
        "                return true;",
        "            }",
        "        }",
        "        for (const std::string_view prefix : kForbiddenModulePrefixes) {",
        "            if (detail::StartsWithIgnoreCaseAscii(name, prefix)) {",
        "                return true;",
        "            }",
        "        }",
        "        for (const std::string_view suffix : kForbiddenModuleSuffixes) {",
        "            if (detail::EndsWithIgnoreCaseAscii(name, suffix)) {",
        "                return true;",
        "            }",
        "        }",
        "        for (const std::string_view needle : kForbiddenModuleContains) {",
        "            if (detail::ContainsIgnoreCaseAscii(name, needle)) {",
        "                return true;",
        "            }",
        "        }",
        "        return false;",
        "    }",
        "",
        "    inline bool IsShippingDevOnlyConfig(std::string_view relLogical) noexcept",
        "    {",
        "        for (const std::string_view cfg : kDevOnlyConfigs) {",
        "            if (detail::EqualsIgnoreCaseAscii(relLogical, cfg)) {",
        "                return true;",
        "            }",
        "        }",
        "        return false;",
        "    }",
        "",
        "    inline bool IsForbiddenExtensionlessTool(std::string_view name) noexcept",
        "    {",
        "        for (const std::string_view tool : kForbiddenTools) {",
        "            if (detail::EqualsIgnoreCaseAscii(name, tool)) {",
        "                return true;",
        "            }",
        "        }",
        "        return false;",
        "    }",
        "",
        "    inline bool IsForbiddenScopedConfigOrManifest(std::string_view relLogical) noexcept",
        "    {",
        "        if (IsShippingDevOnlyConfig(relLogical)) {",
        "            return true;",
        "        }",
        "        for (const std::string_view manifest : kForbiddenScopedManifests) {",
        "            if (detail::EqualsIgnoreCaseAscii(relLogical, manifest)) {",
        "                return true;",
        "            }",
        "        }",
        "        return false;",
        "    }",
        "",
        "    inline bool IsForbiddenBinaryStem(std::string_view stem) noexcept",
        "    {",
        '        const std::string_view stripped = detail::StartsWithIgnoreCaseAscii(stem, "lib") ? stem.substr(3) : stem;',
        "        if (IsForbiddenShippingModule(stripped)) {",
        "            return true;",
        "        }",
        "        for (const std::string_view mod : kForbiddenShippingModules) {",
        "            if (detail::MatchesStemOrDelimitedPrefixIgnoreCaseAscii(stripped, mod)) {",
        "                return true;",
        "            }",
        "        }",
        "        for (const std::string_view prefix : kForbiddenThirdPartyBinaryPrefixes) {",
        "            if (detail::StartsWithIgnoreCaseAscii(stripped, prefix)) {",
        "                return true;",
        "            }",
        "        }",
        "        for (const std::string_view tool : kForbiddenTools) {",
        "            if (detail::MatchesStemOrDelimitedPrefixIgnoreCaseAscii(stripped, tool)) {",
        "                return true;",
        "            }",
        "        }",
        "        return false;",
        "    }",
        "",
        "} // namespace sky::shipping",
        "",
    ])
    return "\n".join(lines)


def render_shipping_hygiene_cmake(hygiene: dict) -> str:
    lines = [
        "# Generated by python/module_manifests.py --generate from configs/modules.json; do not edit.",
        "",
        "set(SKY_SHIPPING_FORBIDDEN_MODULES",
    ]
    for mod in hygiene["forbiddenModules"]:
        lines.append(f'    "{_escape_cmake_string(mod)}"')
    lines.extend([
        ")",
        "",
        f'set(SKY_SHIPPING_FORBIDDEN_MODULE_REGEX "{_escape_cmake_string(hygiene["cmakeForbiddenModuleRegex"])}")',
        "",
        "set(SKY_SHIPPING_FORBIDDEN_3RD_TARGETS",
    ])
    for target in hygiene["forbiddenThirdPartyTargets"]:
        lines.append(f'    "{_escape_cmake_string(target)}"')
    lines.extend([
        ")",
        "",
    ])
    return "\n".join(lines)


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


def _iter_cmake_files(root: Path):
    for base in ("engine", "plugins"):
        for cmake_file in sorted((root / base).rglob("CMakeLists.txt")):
            if "templates/" in cmake_file.as_posix():
                continue
            yield cmake_file, cmake_file.read_text(encoding="utf-8", errors="ignore")


def discover_cmake_modules(root: Path = ROOT) -> dict[str, Path]:
    found: dict[str, Path] = {}
    for cmake_file, text in _iter_cmake_files(root):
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
    for _, text in _iter_cmake_files(root):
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

    # Verify Shipping hygiene policy and generated C++ / CMake artifacts.
    try:
        hygiene = compute_shipping_hygiene(registry, root)
    except ValueError as exc:
        errors.append(str(exc))
    else:
        for rel_path, expected_text in (
            (SHIPPING_HEADER_REL, render_shipping_hygiene_header(hygiene)),
            (SHIPPING_CMAKE_REL, render_shipping_hygiene_cmake(hygiene)),
        ):
            artifact_path = root / rel_path
            if not artifact_path.is_file():
                errors.append(f"Missing generated shipping hygiene artifact: {rel_path}")
            else:
                actual_text = artifact_path.read_text(encoding="utf-8")
                if actual_text != expected_text:
                    errors.append(
                        f"Shipping hygiene artifact {rel_path} drifted from configs/modules.json "
                        "(run python/module_manifests.py --generate)"
                    )

    return errors


def generate_manifests(root: Path = ROOT) -> list[Path]:
    registry = load_registry(root)
    written: list[Path] = []
    for rel_path, spec in registry.get("manifests", {}).items():
        payload = render_manifest_payload(registry, spec)
        out_path = root / rel_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(serialize_manifest(payload), encoding="utf-8")
        written.append(out_path)

    hygiene = compute_shipping_hygiene(registry, root)
    for rel_path, content in (
        (SHIPPING_HEADER_REL, render_shipping_hygiene_header(hygiene)),
        (SHIPPING_CMAKE_REL, render_shipping_hygiene_cmake(hygiene)),
    ):
        out_path = root / rel_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(content, encoding="utf-8")
        written.append(out_path)

    return written


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate or verify SkyEngine module manifests and Shipping hygiene artifacts from configs/modules.json."
    )
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--generate", action="store_true", help="Regenerate all derived manifests and Shipping hygiene artifacts.")
    mode.add_argument("--check", action="store_true", help="Validate configs/modules.json and verify all generated artifacts match.")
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
