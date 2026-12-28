"""Encode and check the flat SPRD v3 asset envelope and SCAT v2 binary asset catalog."""

import json
import os
from pathlib import Path
import struct
import uuid
import zlib


REPO_ROOT = Path(__file__).resolve().parents[2]


PRODUCT_MAGIC = 0x44525053
PRODUCT_VERSION = 3
PRODUCT_FLAG_HEADER_COMPRESSED = 1
PRODUCT_CODEC_LZ4 = 0
PRODUCT_HEADER = struct.Struct('<IIII16sQQQQ')


def _lz4_decompress_block(src, expected_size):
    out = bytearray()
    pos = 0
    end = len(src)
    while pos < end:
        token = src[pos]
        pos += 1
        lit_len = token >> 4
        if lit_len == 15:
            while True:
                if pos >= end:
                    raise ValueError('Truncated LZ4 literal length')
                extra = src[pos]
                pos += 1
                lit_len += extra
                if extra != 255:
                    break
        if pos + lit_len > end:
            raise ValueError('Truncated LZ4 literals')
        out.extend(src[pos:pos + lit_len])
        pos += lit_len
        if pos >= end:
            break
        if pos + 2 > end:
            raise ValueError('Truncated LZ4 match offset')
        offset = src[pos] | (src[pos + 1] << 8)
        pos += 2
        if offset == 0 or offset > len(out):
            raise ValueError('Invalid LZ4 match offset')
        match_len = (token & 0x0F) + 4
        if (token & 0x0F) == 15:
            while True:
                if pos >= end:
                    raise ValueError('Truncated LZ4 match length')
                extra = src[pos]
                pos += 1
                match_len += extra
                if extra != 255:
                    break
        start = len(out) - offset
        for i in range(match_len):
            out.append(out[start + i])
    if len(out) != expected_size:
        raise ValueError(f'LZ4 decompressed size mismatch: {len(out)} != {expected_size}')
    return bytes(out)

ASSET_CATALOG_MAGIC = 0x54414353
ASSET_CATALOG_VERSION = 2
ASSET_CATALOG_HEADER = struct.Struct('<IIIIIIIIQQQQ')
ASSET_CATALOG_TYPE_ENTRY = struct.Struct('<II')
ASSET_CATALOG_ASSET_ENTRY = struct.Struct('<16sIIIIIIIIQQQII')
ASSET_CATALOG_PATH_ENTRY = struct.Struct('<QIIII')
ASSET_CATALOG_DEP_ENTRY = struct.Struct('<16sI')


def checksum(body):
    value = 14695981039346656037
    for byte in body:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


def product_bytes(identity, header_body, bulk=b''):
    bulk_sum = checksum(bulk) if bulk else 0
    return (PRODUCT_HEADER.pack(PRODUCT_MAGIC, PRODUCT_VERSION, 0, 0, uuid.UUID(identity).bytes,
                                len(header_body), checksum(header_body), len(bulk), bulk_sum)
            + header_body + bulk)


def product_body(data, expected_identity):
    if len(data) < PRODUCT_HEADER.size:
        raise ValueError('Truncated product envelope')
    magic, version, flags, codec_id, identity, hdr_len, hdr_sum, bulk_len, bulk_sum = PRODUCT_HEADER.unpack_from(data)
    if magic != PRODUCT_MAGIC or version != PRODUCT_VERSION:
        raise ValueError('Unsupported product envelope')
    compressed = (flags & PRODUCT_FLAG_HEADER_COMPRESSED) != 0
    if (flags & ~PRODUCT_FLAG_HEADER_COMPRESSED) != 0:
        raise ValueError('Unsupported product envelope flags')
    if (not compressed and codec_id != 0) or (compressed and codec_id != PRODUCT_CODEC_LZ4):
        raise ValueError('Unsupported product compression codec')
    if identity != uuid.UUID(expected_identity).bytes:
        raise ValueError('Product identity mismatch')
    if PRODUCT_HEADER.size + hdr_len + bulk_len != len(data):
        raise ValueError('Product length mismatch')
    header_body = data[PRODUCT_HEADER.size:PRODUCT_HEADER.size + hdr_len]
    bulk = data[PRODUCT_HEADER.size + hdr_len:]
    if hdr_sum != checksum(header_body):
        raise ValueError('Product header checksum mismatch')
    expected_bulk_sum = checksum(bulk) if bulk else 0
    if bulk_sum != expected_bulk_sum:
        raise ValueError('Product bulk checksum mismatch')
    if compressed:
        if len(header_body) < 4:
            raise ValueError('Truncated compressed product header')
        (raw_size,) = struct.unpack_from('<I', header_body, 0)
        header_body = _lz4_decompress_block(header_body[4:], raw_size)
    return header_body


def asset_catalog_bytes(entries):
    """Build a SCAT v2 catalog.bin from dicts or (path, uuid) tuples."""
    normalized = []
    for item in entries:
        if isinstance(item, tuple):
            path, identity = item
            rec = {
                'uuid': identity,
                'type': 'Asset',
                'path': path,
                'chunkId': 0,
                'flags': 0,
                'headerSize': 0,
                'bulkSize': 0,
                'contentChecksum': 0,
                'cookKey': '',
                'dependencies': [],
            }
        else:
            rec = {
                'uuid': item['uuid'],
                'type': item.get('type', 'Asset'),
                'path': item.get('path', ''),
                'chunkId': item.get('chunkId', 0),
                'flags': item.get('flags', 0),
                'headerSize': item.get('headerSize', 0),
                'bulkSize': item.get('bulkSize', 0),
                'contentChecksum': item.get('contentChecksum', 0),
                'cookKey': item.get('cookKey', ''),
                'dependencies': item.get('dependencies', []),
            }
        rec['uuid_bytes'] = uuid.UUID(rec['uuid']).bytes
        normalized.append(rec)

    normalized.sort(key=lambda r: r['uuid_bytes'])
    type_names = sorted({r['type'] for r in normalized})
    type_index_map = {}
    string_table = bytearray()
    type_table = bytearray()
    for idx, type_name in enumerate(type_names):
        encoded = type_name.encode('utf-8')
        off = len(string_table)
        string_table.extend(encoded)
        type_table.extend(ASSET_CATALOG_TYPE_ENTRY.pack(off, len(encoded)))
        type_index_map[type_name] = idx

    cook_key_intern = {}
    asset_table = bytearray()
    path_items = []
    dep_pool = bytearray()
    dep_count = 0
    for asset_idx, rec in enumerate(normalized):
        dep_off = dep_count
        deps = rec['dependencies']
        for dep in deps:
            dep_id, dep_flags = dep if isinstance(dep, tuple) else (dep, 0)
            dep_pool.extend(ASSET_CATALOG_DEP_ENTRY.pack(uuid.UUID(dep_id).bytes, dep_flags))
            dep_count += 1
        path_str = rec['path']
        if path_str:
            encoded_path = path_str.encode('utf-8')
            path_off = len(string_table)
            string_table.extend(encoded_path)
            path_len = len(encoded_path)
            path_items.append((checksum(encoded_path), encoded_path, path_off, path_len, asset_idx))
        else:
            path_off = 0
            path_len = 0
        cook_key = rec['cookKey']
        if cook_key:
            if cook_key not in cook_key_intern:
                encoded_key = cook_key.encode('utf-8')
                ck_off = len(string_table)
                string_table.extend(encoded_key)
                cook_key_intern[cook_key] = (ck_off, len(encoded_key))
            cook_key_off, cook_key_len = cook_key_intern[cook_key]
        else:
            cook_key_off = 0
            cook_key_len = 0
        asset_table.extend(ASSET_CATALOG_ASSET_ENTRY.pack(
            rec['uuid_bytes'],
            type_index_map[rec['type']],
            rec['chunkId'],
            rec['flags'],
            dep_off,
            len(deps),
            path_off,
            path_len,
            0,
            rec['headerSize'],
            rec['bulkSize'],
            rec['contentChecksum'],
            cook_key_off,
            cook_key_len,
        ))

    path_items.sort(key=lambda p: (p[0], p[1]))
    path_table = bytearray()
    for path_hash, _, path_off, path_len, asset_idx in path_items:
        path_table.extend(ASSET_CATALOG_PATH_ENTRY.pack(path_hash, path_off, path_len, asset_idx, 0))

    body = bytes(type_table) + bytes(asset_table) + bytes(path_table) + bytes(dep_pool) + bytes(string_table)
    body_sum = checksum(body) if body else 0
    header = ASSET_CATALOG_HEADER.pack(
        ASSET_CATALOG_MAGIC,
        ASSET_CATALOG_VERSION,
        0,
        len(normalized),
        len(path_items),
        dep_count,
        len(type_names),
        0,
        len(string_table),
        len(body),
        body_sum,
        0,
    )
    return header + body


def parse_asset_catalog(data):
    if len(data) < ASSET_CATALOG_HEADER.size:
        raise ValueError('Truncated asset catalog')
    (magic, version, flags, asset_count, path_count, dep_count, type_count, reserved,
     str_size, body_size, body_sum, reserved64) = ASSET_CATALOG_HEADER.unpack_from(data)
    if magic != ASSET_CATALOG_MAGIC or version != ASSET_CATALOG_VERSION or flags != 0 or reserved != 0 or reserved64 != 0:
        raise ValueError('Unsupported asset catalog')
    type_bytes = type_count * ASSET_CATALOG_TYPE_ENTRY.size
    asset_bytes = asset_count * ASSET_CATALOG_ASSET_ENTRY.size
    path_bytes = path_count * ASSET_CATALOG_PATH_ENTRY.size
    dep_bytes = dep_count * ASSET_CATALOG_DEP_ENTRY.size
    if type_bytes + asset_bytes + path_bytes + dep_bytes + str_size != body_size:
        raise ValueError('Asset catalog body size mismatch')
    if ASSET_CATALOG_HEADER.size + body_size != len(data):
        raise ValueError('Asset catalog total size mismatch')
    body = data[ASSET_CATALOG_HEADER.size:]
    expected_sum = checksum(body) if body else 0
    if body_sum != expected_sum:
        raise ValueError('Asset catalog checksum mismatch')

    type_off = ASSET_CATALOG_HEADER.size
    asset_off = type_off + type_bytes
    path_off = asset_off + asset_bytes
    dep_off = path_off + path_bytes
    str_base = dep_off + dep_bytes

    types = []
    for i in range(type_count):
        off, length = ASSET_CATALOG_TYPE_ENTRY.unpack_from(data, type_off + i * ASSET_CATALOG_TYPE_ENTRY.size)
        types.append(data[str_base + off:str_base + off + length].decode('utf-8'))

    result = []
    for i in range(asset_count):
        (id_bytes, type_idx, chunk_id, entry_flags, d_off, d_cnt, p_off, p_len, _,
         hdr_size, bulk_size, content_sum, ck_off, ck_len) = ASSET_CATALOG_ASSET_ENTRY.unpack_from(
            data, asset_off + i * ASSET_CATALOG_ASSET_ENTRY.size)
        path = data[str_base + p_off:str_base + p_off + p_len].decode('utf-8') if p_len else ''
        cook_key = data[str_base + ck_off:str_base + ck_off + ck_len].decode('utf-8') if ck_len else ''
        deps = []
        for d in range(d_cnt):
            dep_id_bytes, dep_flags = ASSET_CATALOG_DEP_ENTRY.unpack_from(
                data, dep_off + (d_off + d) * ASSET_CATALOG_DEP_ENTRY.size)
            deps.append({'id': str(uuid.UUID(bytes=dep_id_bytes)).upper(), 'flags': dep_flags})
        result.append({
            'id': str(uuid.UUID(bytes=id_bytes)).upper(),
            'type': types[type_idx],
            'path': path,
            'chunkId': chunk_id,
            'flags': entry_flags,
            'headerSize': hdr_size,
            'bulkSize': bulk_size,
            'contentChecksum': content_sum,
            'cookKey': cook_key,
            'dependencies': deps,
        })
    return result


SHADER_CACHE_INDEX_VERSION = 12
SKYPGK2_MAGIC = b'SKYPGK2\x00'
SKYPGK2_HEADER = struct.Struct('<8sIQIIIQII')


def empty_shader_index_bytes():
    """Return a valid empty Aurora ShaderCacheIndex binary (formatVersion == 12)."""
    return struct.pack('<II', SHADER_CACHE_INDEX_VERSION, 0)


def default_shader_environment(platform, target):
    """Canonical default ShaderTargetEnvironment dict matching C++ DefaultShaderEnvironment."""
    platform_ids = {
        'windows': 1, 'macos': 2, 'ios': 3, 'android': 4, 'linux': 5, 'harmonyos': 6,
    }
    target_ids = {'vulkan': 0, 'metal': 1, 'd3d12': 2}
    pid = platform_ids[platform]
    tid = target_ids[target]
    if target == 'vulkan':
        is_android = platform == 'android'
        return {
            'target': tid,
            'platform': pid,
            'codeFormat': 1,
            'profile': 'spirv_1_3' if is_android else 'spirv_1_5',
            'minimumVersion': 10300 if is_android else 10500,
            'requiredCapabilities': 0,
            'matrixLayout': 0,
            'options': [],
        }
    if target == 'metal':
        return {
            'target': tid,
            'platform': pid,
            'codeFormat': 2,
            'profile': 'metallib_2_3',
            'minimumVersion': 20300,
            'requiredCapabilities': 0,
            'matrixLayout': 0,
            'options': [],
        }
    return {
        'target': tid,
        'platform': pid,
        'codeFormat': 3,
        'profile': 'sm_6_5',
        'minimumVersion': 60500,
        'requiredCapabilities': 0,
        'matrixLayout': 0,
        'options': [],
    }


def write_valid_shader_distribution(dest_dir, platform, targets, distribution='default'):
    """Write a valid v2 distribution.json and valid empty index.bin for each target."""
    dest = Path(dest_dir)
    dest.mkdir(parents=True, exist_ok=True)
    envs = {t: default_shader_environment(platform, t) for t in targets}
    manifest = {
        'distribution': distribution,
        'formatVersion': 2,
        'platform': platform,
        'targets': list(targets),
        'environments': envs,
    }
    (dest / 'distribution.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    for t in targets:
        tdir = dest / t
        tdir.mkdir(parents=True, exist_ok=True)
        (tdir / 'index.bin').write_bytes(empty_shader_index_bytes())
    return manifest


def parse_skypgk2_volume(path):
    """Parse and CRC-verify a SKYPGK2 .pkg volume."""
    data = path.read_bytes()
    magic, version, package_id, index, count, entry_count, toc_offset, toc_size, toc_crc = SKYPGK2_HEADER.unpack_from(data, 0)
    assert magic == SKYPGK2_MAGIC, f'bad magic: {magic!r}'
    assert version == 2, f'bad version: {version}'
    toc_bytes = data[toc_offset:toc_offset + toc_size]
    assert len(toc_bytes) == toc_size
    assert (zlib.crc32(toc_bytes) & 0xFFFFFFFF) == toc_crc
    assert toc_offset + toc_size == len(data)
    entries = {}
    pos = toc_offset
    for _ in range(entry_count):
        (length,) = struct.unpack_from('<H', data, pos)
        pos += 2
        rel = data[pos:pos + length].decode('utf-8')
        pos += length
        offset, size, usize, compression, crc, alignment = struct.unpack_from('<QQQBII', data, pos)
        pos += 8 + 8 + 8 + 1 + 4 + 4
        assert size == usize
        assert compression == 0
        assert offset % alignment == 0
        payload = data[offset:offset + size]
        assert (zlib.crc32(payload) & 0xFFFFFFFF) == crc
        entries[rel] = payload
    assert pos == len(data)
    return {
        'version': version,
        'packageId': package_id,
        'index': index,
        'count': count,
        'entries': entries,
    }


def find_asset_tool(repo_root=None, *, allow_env_override=False, test_case=None, skip_reason=None):
    """Locate built AssetTool via optional SKY_ASSET_TOOL, SKY_HOST_TOOLS_DIR, or output/bin/<config>."""
    name = 'AssetTool.exe' if os.name == 'nt' else 'AssetTool'
    tool = None
    if allow_env_override:
        env_override = os.environ.get('SKY_ASSET_TOOL')
        if env_override:
            candidate = Path(env_override)
            if candidate.is_file():
                tool = candidate
    if tool is None:
        host_tools_dir = os.environ.get('SKY_HOST_TOOLS_DIR')
        if host_tools_dir:
            candidate = Path(host_tools_dir).expanduser().resolve() / name
            tool = candidate if candidate.is_file() else None
        else:
            root = Path(repo_root) if repo_root is not None else REPO_ROOT
            for sub in ('Develop', 'Debug', 'Release', 'RelWithDebInfo', ''):
                candidate = root / 'output' / 'bin' / sub / name if sub else root / 'output' / 'bin' / name
                if candidate.is_file():
                    tool = candidate
                    break
    if tool is None and test_case is not None:
        test_case.skipTest(skip_reason or 'Build AssetTool (or set SKY_ASSET_TOOL) to run C++ AssetTool tests')
    return tool


def world_v3_payload(roots=()):
    """Encode a binary WRLD v3 payload with optional (uuid, type) asset roots."""
    body = bytearray(struct.pack('<I', len(roots)))
    for root_id, root_type in roots:
        encoded = root_type.encode('utf-8')
        body.extend(uuid.UUID(root_id).bytes)
        body.extend(struct.pack('<I', len(encoded)) + encoded)
        body.append(0)
    body.extend(struct.pack('<III', 0, 0, 0))
    return struct.pack('<III', 0x444C5257, 3, len(body)) + bytes(body)


def product_envelope(kind, deps=(), payload=None):
    """Encode the SPRD v3 header body (type, dependency list, payload)."""
    kind_bytes = kind.encode('utf-8')
    body = bytearray(struct.pack('<I', len(kind_bytes)) + kind_bytes + struct.pack('<I', len(deps)))
    for dep in deps:
        dep_id, dep_flags = dep if isinstance(dep, tuple) else (dep, 0)
        body.extend(uuid.UUID(dep_id).bytes)
        body.append(dep_flags)
    if payload is None:
        data = world_v3_payload() if kind == 'World' else struct.pack('<I', 1)
    else:
        data = payload
    body.extend(struct.pack('<I', len(data)) + data)
    return bytes(body)


def write_cooked_product(cooked_dir, uid, kind, logical_path='', deps=(), payload=None, bulk=b''):
    """Write a SPRD v3 cooked product .bin and return (path, catalog_record)."""
    header_body = product_envelope(kind, deps, payload)
    path = Path(cooked_dir) / uid[:2] / f'{uid}.bin'
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(product_bytes(uid, header_body, bulk))
    return path, {
        'uuid': uid,
        'type': kind,
        'path': logical_path,
        'headerSize': len(header_body),
        'bulkSize': len(bulk),
        'contentChecksum': checksum(header_body),
        'dependencies': [d if isinstance(d, tuple) else (d, 0) for d in deps],
    }


def write_world_product(cooked_dir, logical_path, uid=None, deps=(), roots=()):
    """Write a SPRD v3 World product .bin and return its SCAT v2 catalog record."""
    uid = (uid or str(uuid.uuid4())).upper()
    _, record = write_cooked_product(
        cooked_dir, uid, 'World', logical_path=logical_path, deps=deps, payload=world_v3_payload(roots))
    return record


def png_1x1_rgba(rgba=(255, 128, 64, 255)):
    """Return a valid 1x1 8-bit RGBA PNG byte string."""
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xFFFFFFFF)

    return (
        b'\x89PNG\r\n\x1a\n'
        + chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 6, 0, 0, 0))
        + chunk(b'IDAT', zlib.compress(b'\x00' + bytes(rgba)))
        + chunk(b'IEND', b'')
    )
