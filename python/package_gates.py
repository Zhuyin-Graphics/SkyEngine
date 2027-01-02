"""Unified 6-platform post-package delivery gates and SKYPGK2 manifest validation."""

import json
import os
import re
import shutil
import sys
import zipfile
from pathlib import Path

_PYTHON_DIR = Path(__file__).resolve().parent
if str(_PYTHON_DIR) not in sys.path:
    sys.path.insert(0, str(_PYTHON_DIR))
import module_manifests as _module_manifests

PKG_META_NAME = 'package.meta'
PKG_FORMAT_VERSION = 2

_SHIPPING_HYGIENE = _module_manifests.compute_shipping_hygiene()

FORBIDDEN_SHIPPING_SCOPED_PATHS = frozenset(_SHIPPING_HYGIENE['forbiddenScopedPaths'])
FORBIDDEN_EXTENSIONLESS_TOOLS = frozenset(_SHIPPING_HYGIENE['forbiddenToolsLower'])

BINARY_EXTENSIONS = ('.dll', '.dylib', '.exe', '.pdb', '.lib', '.a', '.so', '.framework')
VERSIONED_SO_RE = re.compile(r'^(.+?)\.so\.[0-9]+(?:\.[0-9]+)*$')
APPLE_BUNDLE_PREFIX_RE = re.compile(r'^(?:payload/)?[^/]+\.app/(?:contents/(?:resources|macos|frameworks)/)?')

HARMONYOS_SHIPPING_LIB_EXCLUDES = list(_SHIPPING_HYGIENE['harmonyOsLibExcludes'])

_FORBIDDEN_MODULES_LOWER = frozenset(_SHIPPING_HYGIENE['forbiddenModulesLower'])
_FORBIDDEN_MODULE_PREFIXES_LOWER = _SHIPPING_HYGIENE['forbiddenModulePrefixesLower']
_FORBIDDEN_MODULE_SUFFIXES_LOWER = _SHIPPING_HYGIENE['forbiddenModuleSuffixesLower']
_FORBIDDEN_MODULE_CONTAINS_LOWER = _SHIPPING_HYGIENE['forbiddenModuleContainsLower']
_FORBIDDEN_THIRD_PARTY_PREFIXES_LOWER = _SHIPPING_HYGIENE['forbiddenThirdPartyBinaryPrefixesLower']
_FORBIDDEN_TOOLS_LOWER = _SHIPPING_HYGIENE['forbiddenToolsLower']


def print_line(text, file=None):
    stream = sys.stdout if file is None else file
    try:
        print(text, file=stream)
    except UnicodeEncodeError:
        encoding = getattr(stream, 'encoding', None) or 'ascii'
        print(text.encode(encoding, errors='replace').decode(encoding), file=stream)


def env_or(value, env_name):
    return os.environ.get(env_name) or value or ''


def is_macos_bundle_subdir(path, subdir):
    path = Path(path)
    return path.name == subdir and path.parent.name == 'Contents' and path.parent.parent.suffix == '.app'


def validate_pkg_preset(preset):
    asset_pkg = preset.get('assetPackaging', 'loose')
    shader_pkg = preset.get('shaderCachePackaging', 'embedded')
    volume_bytes = preset.get('assetPackagingVolumeBytes', 0)
    if asset_pkg not in ('loose', 'pkg'):
        print("pkg: invalid assetPackaging (expected 'loose' or 'pkg')", file=sys.stderr)
        return None
    if shader_pkg not in ('embedded', 'separate', 'none'):
        print("pkg: invalid shaderCachePackaging (expected 'embedded', 'separate', or 'none')", file=sys.stderr)
        return None
    if isinstance(volume_bytes, bool) or not isinstance(volume_bytes, int) or volume_bytes < 0:
        print('pkg: assetPackagingVolumeBytes must be a non-negative integer', file=sys.stderr)
        return None
    return asset_pkg, shader_pkg, volume_bytes


def is_pkg_mode(preset, development=False):
    return not development and preset.get('assetPackaging', 'loose') == 'pkg'


def iter_pkg_files(root):
    root = Path(root)
    if not root.is_dir():
        return []
    files = []
    meta = root / PKG_META_NAME
    if meta.exists() or meta.is_symlink():
        files.append(meta)
    for path in sorted(root.glob('*.pkg')):
        files.append(path)
    return files


def _matches_stem_or_delimited_prefix(stem, base):
    if stem == base:
        return True
    return len(stem) > len(base) and stem.startswith(base) and stem[len(base)] in ('.', '-', '_')


def _is_forbidden_shipping_module_lower(name):
    if name in _FORBIDDEN_MODULES_LOWER:
        return True
    if any(name.startswith(prefix) for prefix in _FORBIDDEN_MODULE_PREFIXES_LOWER):
        return True
    if any(name.endswith(suffix) for suffix in _FORBIDDEN_MODULE_SUFFIXES_LOWER):
        return True
    if any(needle in name for needle in _FORBIDDEN_MODULE_CONTAINS_LOWER):
        return True
    return False


def _is_forbidden_binary_stem(stem):
    lower = stem.lower()
    stripped = lower[3:] if lower.startswith('lib') else lower
    if _is_forbidden_shipping_module_lower(stripped):
        return True
    if any(_matches_stem_or_delimited_prefix(stripped, mod) for mod in _FORBIDDEN_MODULES_LOWER):
        return True
    if any(stripped.startswith(prefix) for prefix in _FORBIDDEN_THIRD_PARTY_PREFIXES_LOWER):
        return True
    if any(_matches_stem_or_delimited_prefix(stripped, tool) for tool in _FORBIDDEN_TOOLS_LOWER):
        return True
    return False


def _strip_binary_extension(lower_name):
    for ext in BINARY_EXTENSIONS:
        if len(lower_name) > len(ext) and lower_name.endswith(ext):
            return lower_name[:-len(ext)]
    match = VERSIONED_SO_RE.match(lower_name)
    if match is not None:
        return match.group(1)
    return None


def _is_forbidden_canonical_rel(lower_rel):
    parts = [p for p in lower_rel.split('/') if p]
    if not parts:
        return False
    for seg in parts:
        if seg == '.bulk_gen':
            return True
        if len(seg) > 10 and seg.endswith('.framework') and _is_forbidden_binary_stem(seg[:-10]):
            return True
    if lower_rel == 'assets/shaders' or lower_rel.startswith('assets/shaders/'):
        return True
    if lower_rel in FORBIDDEN_SHIPPING_SCOPED_PATHS:
        return True
    name = parts[-1]
    stem = _strip_binary_extension(name)
    if stem is not None:
        return _is_forbidden_binary_stem(stem)
    if '.' not in name and name in FORBIDDEN_EXTENSIONLESS_TOOLS:
        return True
    return False


def is_forbidden_shipping_path(rel_posix):
    lower = rel_posix.replace('\\', '/').lstrip('/').lower()
    if not lower:
        return False
    candidates = [lower]
    if lower.startswith('resources/rawfile/'):
        candidates.append(lower[len('resources/rawfile/'):])
    elif lower.startswith('assets/'):
        candidates.append(lower[len('assets/'):])
    match = APPLE_BUNDLE_PREFIX_RE.match(lower)
    if match is not None and match.end() < len(lower):
        candidates.append(lower[match.end():])
    return any(_is_forbidden_canonical_rel(candidate) for candidate in candidates)


def validate_package_meta_bytes(raw_bytes):
    try:
        meta = json.loads(raw_bytes.decode('utf-8'))
    except (UnicodeDecodeError, ValueError) as exc:
        return None, 'invalid package.meta JSON: ' + str(exc)
    if not isinstance(meta, dict) or meta.get('formatVersion') != PKG_FORMAT_VERSION:
        return None, 'package.meta must declare formatVersion == 2 (SKYPGK2)'
    groups = meta.get('groups')
    if not isinstance(groups, list) or not groups:
        return None, 'package.meta must declare at least one group'
    expected_volumes = {}
    for group in groups:
        if not isinstance(group, dict):
            return None, 'malformed group entry in package.meta'
        volumes = group.get('volumes')
        count = group.get('volumeCount')
        if not isinstance(volumes, list) or not volumes or count != len(volumes):
            return None, 'package.meta group volumeCount mismatch'
        for vol in volumes:
            if not isinstance(vol, dict):
                return None, 'malformed volume entry in package.meta'
            fname = vol.get('file')
            fsize = vol.get('size')
            if not isinstance(fname, str) or not fname or '/' in fname or '\\' in fname or fname in ('.', '..'):
                return None, 'invalid volume filename in package.meta: ' + str(fname)
            if isinstance(fsize, bool) or not isinstance(fsize, int) or fsize <= 0:
                return None, 'invalid volume size in package.meta: ' + fname
            expected_volumes[fname] = fsize
    return expected_volumes, ''


def _validate_zip_pkg_entries(archive, prefix, platform_label, names=None):
    meta_entry = prefix + PKG_META_NAME
    if names is None:
        names = set(archive.namelist())
    if meta_entry not in names:
        raise SystemExit('{} is missing SKYPGK2 manifest: {}'.format(platform_label, meta_entry))
    meta_info = archive.getinfo(meta_entry)
    if meta_info.compress_type != zipfile.ZIP_STORED:
        raise SystemExit('{} must store {} uncompressed (ZIP_STORED)'.format(platform_label, meta_entry))
    expected_volumes, err = validate_package_meta_bytes(archive.read(meta_entry))
    if err:
        raise SystemExit('{}: {}'.format(platform_label, err))
    for vol_file, vol_size in expected_volumes.items():
        vol_entry = prefix + vol_file
        if vol_entry not in names:
            raise SystemExit('{} is missing SKYPGK2 volume: {}'.format(platform_label, vol_entry))
        vol_info = archive.getinfo(vol_entry)
        if vol_info.compress_type != zipfile.ZIP_STORED:
            raise SystemExit('{} must store {} uncompressed (ZIP_STORED)'.format(platform_label, vol_entry))
        if vol_info.file_size != vol_size:
            raise SystemExit('{} volume size mismatch for {}'.format(platform_label, vol_entry))


def _validate_zip_delivery(archive, names, prefix, label, pkg_mode, shipping):
    if shipping:
        for name in sorted(names):
            if is_forbidden_shipping_path(name):
                raise SystemExit('{} contains forbidden shipping artifact: {}'.format(label, name))
    if pkg_mode:
        _validate_zip_pkg_entries(archive, prefix, label, names=names)
    else:
        for resource in ('configs/modules_game.json', 'products/catalog.bin'):
            entry = prefix + resource
            if entry not in names:
                raise SystemExit('{} is missing runtime resource: {}'.format(label, entry))


def validate_android_apk(artifact, pkg_mode=False, shipping=True):
    with zipfile.ZipFile(artifact) as archive:
        _validate_zip_delivery(archive, set(archive.namelist()), 'assets/', 'Android APK', pkg_mode, shipping)


def validate_harmonyos_hap(artifact, launcher, abis, pkg_mode=False, shipping=True):
    with zipfile.ZipFile(artifact) as archive:
        names = set(archive.namelist())
        for abi in abis:
            for library in ('lib' + launcher + '.so', 'libc++_shared.so'):
                name = 'libs/{}/{}'.format(abi, library)
                if name not in names:
                    raise SystemExit('HarmonyOS HAP is missing native library: ' + name)
                with archive.open(name) as stream:
                    header = stream.read(20)
                if len(header) != 20 or header[:6] != b'\x7fELF\x02\x01' or int.from_bytes(header[18:20], 'little') != 183:
                    raise SystemExit('HarmonyOS HAP requires ELF64 AArch64 libraries: ' + name)
        _validate_zip_delivery(archive, names, 'resources/rawfile/', 'HarmonyOS HAP', pkg_mode, shipping)


def validate_directory_delivery(root_dir, resource_dir=None, pkg_mode=False, shipping=True, label='Package'):
    root_dir = Path(root_dir)
    resource_dir = Path(resource_dir) if resource_dir is not None else root_dir
    if shipping:
        for path in sorted(root_dir.rglob('*')):
            rel = path.relative_to(root_dir).as_posix()
            if is_forbidden_shipping_path(rel):
                raise SystemExit('{} contains forbidden shipping artifact: {}'.format(label, rel))
    if pkg_mode:
        meta_path = resource_dir / PKG_META_NAME
        if not meta_path.is_file():
            raise SystemExit('{} is missing SKYPGK2 manifest: {}'.format(label, meta_path))
        expected_volumes, err = validate_package_meta_bytes(meta_path.read_bytes())
        if err:
            raise SystemExit('{}: {}'.format(label, err))
        for vol_file, vol_size in expected_volumes.items():
            vol_path = resource_dir / vol_file
            if not vol_path.is_file() or vol_path.stat().st_size != vol_size:
                raise SystemExit('{} is missing or mismatched SKYPGK2 volume: {}'.format(label, vol_file))
    else:
        for required in ('configs/modules_game.json', 'products/catalog.bin'):
            if not (resource_dir / required).is_file():
                raise SystemExit('{} is missing runtime resource: {}'.format(label, required))


def strip_development_resources(destination, runtime_directory=None):
    """Retire generated development files, compilers, builders, and tools when reusing a shipping dir."""
    destination = Path(destination)
    sources = destination / 'assets/shaders'
    if sources.exists() or sources.is_symlink():
        if not sources.parent.resolve().is_relative_to(destination.resolve()):
            raise SystemExit('Refusing to retire shader sources through an aliased assets directory: ' + str(sources))
        if sources.is_symlink():
            sources.unlink()
        else:
            shutil.rmtree(sources)
    directories = [(destination, destination), (destination / 'Frameworks', destination)]
    if runtime_directory is not None:
        runtime_directory = Path(runtime_directory)
        directories += [(runtime_directory, runtime_directory), (runtime_directory / 'Frameworks', runtime_directory)]
    for directory, owner in directories:
        if not directory.is_dir():
            continue
        if not directory.resolve().is_relative_to(owner.resolve()):
            raise SystemExit('Refusing to retire compiler files through an aliased runtime directory: ' + str(directory))
        for item in list(directory.iterdir()):
            if is_forbidden_shipping_path(item.name):
                if item.is_dir() and not item.is_symlink():
                    shutil.rmtree(item)
                else:
                    item.unlink()
