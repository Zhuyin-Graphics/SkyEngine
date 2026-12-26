#!/usr/bin/env python3
"""Exercise batch cooking of images, binary World products and unsupported sources.

Requires the real AssetTool and its deployed builder modules. Builds/downloads
nothing. Fixtures and process logs are kept in --work-dir (a temporary directory
by default). Engine assets are isolated from the project fixtures.
"""

import argparse
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import uuid
import zlib

if __package__:
    from .asset_product_test_helpers import (
        asset_catalog_bytes,
        parse_asset_catalog,
        product_body,
        write_valid_shader_distribution,
    )
else:
    from asset_product_test_helpers import (
        asset_catalog_bytes,
        parse_asset_catalog,
        product_body,
        write_valid_shader_distribution,
    )

REPOSITORY = Path(__file__).resolve().parents[2]


def png_chunk(kind, data):
    return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))


def find_asset_tool():
    name = 'AssetTool.exe' if os.name == 'nt' else 'AssetTool'
    for configuration in ('Develop', 'Debug', 'Release', ''):
        candidate = REPOSITORY / 'output/bin' / configuration / name
        if candidate.is_file():
            return candidate
    return None


def write_world(path, actors=None):
    path.write_text(json.dumps({'actors': actors or [], 'subSystems': [], 'assetRoots': []}), encoding='utf-8')


def cooked_dir(project, target):
    return project / 'Intermediate/cooked' / target


def check_world_product(project, target, diagnostic):
    out_dir = cooked_dir(project, target)
    products = []
    for product in out_dir.glob('*/*.bin'):
        data = product.read_bytes()
        try:
            body = product_body(data, product.stem)
        except ValueError as error:
            raise RuntimeError(f'Invalid flat product {product}: {error}; {diagnostic}') from error
        if len(body) < 4:
            raise RuntimeError(f'Truncated product type: {product}; {diagnostic}')
        length = struct.unpack_from('<I', body)[0]
        if length > len(body) - 4:
            raise RuntimeError(f'Invalid product type length: {product}; {diagnostic}')
        if body[4:4 + length] == b'World':
            products.append((product, body))
    if len(products) != 1 or not (out_dir / 'catalog.bin').is_file():
        raise RuntimeError(f'World was not published as an indexed binary product: {diagnostic}')
    if b'"actors"' in products[0][1] or b'"subSystems"' in products[0][1]:
        raise RuntimeError(f'World product retained authoring JSON instead of a binary payload: {diagnostic}')
    return products[0][0]


def run_case(tool, root, engine, logs, valid):
    name = 'positive' if valid else 'negative'
    project = root / name
    (project / 'assets').mkdir(parents=True)
    (project / 'configs').mkdir()
    # Project cook_targets.jsonc deep-merges over engine defaults (overriding android image settings).
    (project / 'configs/cook_targets.jsonc').write_text(json.dumps({
        'targets': {
            'android': {
                'image': {'encode': 'NONE', 'srgb': False, 'maxSize': 1, 'generateMip': False},
            },
        },
    }), encoding='utf-8')
    image = (b'\x89PNG\r\n\x1a\n'
             + png_chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 6, 0, 0, 0))
             + png_chunk(b'IDAT', zlib.compress(b'\x00\xff\x00\x00\xff'))
             + png_chunk(b'IEND', b''))
    (project / 'assets/pixel.png').write_bytes(image if valid else b'not a PNG image')
    write_world(project / 'assets/lighting.world')
    command = [str(tool), '--project', str(project), '--engine', str(engine),
               '--cook-all', '--target', 'android']
    result = subprocess.run(command, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    log = result.stdout + result.stderr
    path = logs / f'asset-tool-batch-{name}.log'
    path.write_text(log, encoding='utf-8')
    diagnostic = f'exit {result.returncode}; {path}'
    if 'config: encode=NONE srgb=0' not in log or 'maxSize=1 generateMip=0' not in log:
        raise RuntimeError(f'Project cook_targets.jsonc overlay was not applied: {diagnostic}')
    if valid:
        if result.returncode != 0 or "cook-all: 2 product(s), 0 failed for target 'android'" not in log:
            raise RuntimeError(f'Valid source did not produce a successful batch: {diagnostic}')
        if not list(cooked_dir(project, 'android').glob('*/*.bin')):
            raise RuntimeError(f'Successful batch did not write a product: {diagnostic}')
        if not (project / 'cache/ddc/v1').is_dir():
            raise RuntimeError(f'Successful batch did not populate cache/ddc/v1: {diagnostic}')
    elif (result.returncode != 1
          or "cook-all: 1 product(s), 1 failed for target 'android'" not in log
          or "cook-all: failed 'pixel.png' target 'android'" not in log):
        raise RuntimeError(f'Rejected source did not report a failed batch and nonzero exit code: {diagnostic}')
    check_world_product(project, 'android', diagnostic)
    return {'name': name, 'exitCode': result.returncode, 'command': command, 'log': str(path)}


def run_document_case(tool, root, engine, logs, missing_builder):
    name = 'missing-builder' if missing_builder else 'world-only'
    project = root / name
    (project / 'assets').mkdir(parents=True)
    (project / 'configs').mkdir()
    write_world(project / 'assets/lighting.world')
    if missing_builder:
        (project / 'assets/unsupported.source').write_bytes(b'unsupported asset')
        (project / 'assets/assets.jsonl').write_text(
            json.dumps({'file': 'unsupported.source', 'id': '11111111-2222-4333-8444-555555555555'}) + '\n',
            encoding='utf-8')
    command = [str(tool), '--project', str(project), '--engine', str(engine),
               '--cook-all', '--target', 'ios']
    result = subprocess.run(command, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    log = result.stdout + result.stderr
    path = logs / f'asset-tool-batch-{name}.log'
    path.write_text(log, encoding='utf-8')
    diagnostic = f'exit {result.returncode}; {path}'
    if missing_builder:
        if (result.returncode != 1
                or "no builder for extension '.source'" not in log
                or "cook-all: 1 product(s), 1 failed for target 'ios'" not in log):
            raise RuntimeError(f'Unsupported source was not rejected: {diagnostic}')
    elif result.returncode != 0 or "cook-all: 1 product(s), 0 failed for target 'ios'" not in log:
        raise RuntimeError(f'World-only project did not produce a cooked World: {diagnostic}')
    check_world_product(project, 'ios', diagnostic)
    return {'name': name, 'exitCode': result.returncode, 'command': command, 'log': str(path)}


def run_invalid_world_case(tool, root, engine, logs, unknown_component):
    name = 'unknown-world-component' if unknown_component else 'invalid-world-document'
    project = root / name
    (project / 'assets').mkdir(parents=True)
    (project / 'configs').mkdir()
    world = project / 'assets/rejected.world'
    if unknown_component:
        write_world(world, [{
            'uuid': '11111111-2222-4333-8444-555555555555', 'name': 'Rejected',
            'components': [{'type': '22222222-3333-4444-8555-666666666666', 'data': {}}],
        }])
    else:
        world.write_text('{"actors": "invalid", "subSystems": [], "assetRoots": []}', encoding='utf-8')
    command = [str(tool), '--project', str(project), '--engine', str(engine), '--cook-all', '--target', 'ios']
    result = subprocess.run(command, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    log = result.stdout + result.stderr
    path = logs / f'asset-tool-batch-{name}.log'
    path.write_text(log, encoding='utf-8')
    diagnostic = f'exit {result.returncode}; {path}'
    if (result.returncode != 1 or "cook-all: 0 product(s), 1 failed for target 'ios'" not in log
            or "cook-all: failed 'rejected.world' target 'ios'" not in log):
        raise RuntimeError(f'Invalid World was silently accepted: {diagnostic}')
    if list(cooked_dir(project, 'ios').glob('*/*.bin')):
        raise RuntimeError(f'Invalid World published a product: {diagnostic}')
    return {'name': name, 'exitCode': result.returncode, 'command': command, 'log': str(path)}


def run_physics_world_case(tool, root, engine, logs, platform, rejection=None):
    name = f'physics-world-{platform}' + (f'-{rejection}' if rejection else '')
    project = root / name
    (project / 'assets').mkdir(parents=True)
    (project / 'configs').mkdir()
    world = json.loads((REPOSITORY / 'python/tests/fixtures/jolt_physics.world').read_text(encoding='utf-8'))
    physics = world['actors'][0]['components'][1]
    if rejection == 'invalid-config':
        world['subSystems'][0]['config']['elements']['deterministic'] = True
    elif rejection == 'missing-field':
        del physics['data']['elements']['shapeSource']
    (project / 'assets/physics.world').write_text(json.dumps(world), encoding='utf-8')
    command = [str(tool), '--project', str(project), '--engine', str(engine), '--cook-all', '--target', platform]
    result = subprocess.run(command, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    text = result.stdout + result.stderr
    log = logs / f'asset-tool-batch-{name}.log'
    log.write_text(text, encoding='utf-8')
    diagnostic = f'exit {result.returncode}; {log}'
    if rejection:
        reason = ('Deterministic physics is not supported' if rejection == 'invalid-config'
                  else 'Missing required World field or invalid persistence default')
        if result.returncode != 1 or reason not in text or f"cook-all: 0 product(s), 1 failed for target '{platform}'" not in text:
            raise RuntimeError(f'Invalid physics World did not fail through its registered schema: {diagnostic}')
        if list(cooked_dir(project, platform).glob('*/*.bin')):
            raise RuntimeError(f'Invalid physics World published a product: {diagnostic}')
    else:
        if (result.returncode != 0 or f"cook-all: 1 product(s), 0 failed for target '{platform}'" not in text
                or 'JoltPhysics.Metadata' not in text or 'JoltPhysicsModule' in text):
            raise RuntimeError(f'Physics World did not cook through its existing metadata owner: {diagnostic}')
        product = check_world_product(project, platform, diagnostic)
        body = product_body(product.read_bytes(), product.stem)
        offset = 4 + struct.unpack_from('<I', body)[0]
        dependencies = struct.unpack_from('<I', body, offset)[0]
        offset += 4 + dependencies * 17
        payload_bytes = struct.unpack_from('<I', body, offset)[0]
        offset += 4
        payload = body[offset:offset + payload_bytes]
        if len(payload) != payload_bytes or payload[:4] != b'WRLD':
            raise RuntimeError(f'Physics World was not encoded as a complete WRLD payload: {diagnostic}')
        for identity in (physics['type'], physics['data']['classId'], world['subSystems'][0]['config']['classId']):
            if uuid.UUID(identity).bytes not in payload:
                raise RuntimeError(f'Cooked World omitted a physics component/config schema: {diagnostic}')
    return {'name': name, 'exitCode': result.returncode, 'command': command, 'log': str(log)}


def run_symlink_world_case(tool, root, engine, logs):
    project = root / 'internal-world-symlink'
    (project / 'assets/shared').mkdir(parents=True)
    (project / 'assets/scenes').mkdir()
    (project / 'configs').mkdir()
    write_world(project / 'assets/shared/template.source')
    logical_path = 'scenes/start.world'
    try:
        (project / 'assets' / logical_path).symlink_to('../shared/template.source')
    except OSError as error:
        raise RuntimeError(f'Cannot create the internal World symlink fixture: {error}') from error
    command = [str(tool), '--project', str(project), '--engine', str(engine), '--cook-all', '--target', 'ios']
    result = subprocess.run(command, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    log = logs / 'asset-tool-batch-internal-world-symlink.log'
    output = result.stdout + result.stderr
    log.write_text(output, encoding='utf-8')
    diagnostic = f'exit {result.returncode}; {log}'
    if result.returncode != 0 or "cook-all: 1 product(s), 0 failed for target 'ios'" not in output:
        raise RuntimeError(f'Internal World symlink did not cook successfully: {diagnostic}')
    check_world_product(project, 'ios', diagnostic)
    catalog = cooked_dir(project, 'ios') / 'catalog.bin'
    entries = parse_asset_catalog(catalog.read_bytes())
    if [entry.get('path') for entry in entries] != [logical_path]:
        raise RuntimeError(f'World product catalog lost the logical symlink identity: {diagnostic}; {entries}')
    cases = [{'name': 'internal-world-symlink-cook', 'exitCode': result.returncode, 'command': command, 'log': str(log)}]
    out_dir = project / 'staged-symlink'
    shaders_dir = project / 'Intermediate/shaders/ios'
    write_valid_shader_distribution(shaders_dir, 'ios', ['metal'], 'ios')
    pack_cmd = [str(tool), 'pack', '--project', str(project), '--engine', str(engine),
                '--cooked', str(cooked_dir(project, 'ios')), '--shaders', str(shaders_dir),
                '--world', logical_path, '--out', str(out_dir)]
    pack_res = subprocess.run(pack_cmd, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    log = logs / 'asset-tool-pack-internal-world-symlink.log'
    log.write_text(pack_res.stdout + pack_res.stderr, encoding='utf-8')
    if pack_res.returncode != 0:
        raise RuntimeError(f'Cooked World could not be packed by its logical symlink path: exit {pack_res.returncode}; {log}')
    staged_entries = parse_asset_catalog((out_dir / 'products/catalog.bin').read_bytes())
    if [entry.get('path') for entry in staged_entries] != [logical_path]:
        raise RuntimeError(f'Staged catalog lost the logical symlink identity: {log}; {staged_entries}')
    cases.append({'name': 'internal-world-symlink-pack', 'exitCode': pack_res.returncode, 'command': pack_cmd, 'log': str(log)})
    audit_cmd = [str(tool), 'audit', '--package', str(out_dir), '--verify-payloads', '--shipping']
    audit_res = subprocess.run(audit_cmd, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    log = logs / 'asset-tool-audit-internal-world-symlink.log'
    log.write_text(audit_res.stdout + audit_res.stderr, encoding='utf-8')
    if audit_res.returncode != 0:
        raise RuntimeError(f'Packed World could not be audited by its logical symlink path: exit {audit_res.returncode}; {log}')
    cases.append({'name': 'internal-world-symlink-audit', 'exitCode': audit_res.returncode, 'command': audit_cmd, 'log': str(log)})
    return cases


def run_world_audit_cases(tool, project, engine, logs):
    cooked = cooked_dir(project, 'ios')
    catalog_path = cooked / 'catalog.bin'
    original_catalog = catalog_path.read_bytes()
    world_product = check_world_product(project, 'ios', 'before package audit')
    original = world_product.read_bytes()
    cases = []

    shaders_dir = project / 'Intermediate/shaders/ios'
    write_valid_shader_distribution(shaders_dir, 'ios', ['metal'], 'ios')

    def run_pack(case_name, world_arg, valid):
        out_dir = project / f'pack-case-{case_name}'
        if out_dir.exists():
            shutil.rmtree(out_dir)
        command = [str(tool), 'pack', '--project', str(project), '--engine', str(engine),
                   '--cooked', str(cooked), '--shaders', str(shaders_dir),
                   '--world', world_arg, '--out', str(out_dir)]
        result = subprocess.run(command, cwd=tool.parent, capture_output=True, text=True, timeout=120)
        log = logs / f'asset-tool-pack-{case_name}.log'
        log.write_text(result.stdout + result.stderr, encoding='utf-8')
        if result.returncode != (0 if valid else 1):
            raise RuntimeError(f'World product pack {case_name} returned {result.returncode}; {log}')
        cases.append({'name': case_name, 'exitCode': result.returncode, 'command': command, 'log': str(log)})
        return out_dir, log

    # Valid pack + deep audit + packaged checksum integrity verification.
    valid_out, valid_log = run_pack('world-path', 'lighting.world', True)
    staged_entries = parse_asset_catalog((valid_out / 'products/catalog.bin').read_bytes())
    expected_checksum = struct.unpack_from('<Q', original, 40)[0]
    if len(staged_entries) != 1 or staged_entries[0]['path'] != 'lighting.world' or staged_entries[0]['contentChecksum'] != expected_checksum:
        raise RuntimeError(f'Packed World catalog omitted verified envelope identity: {valid_log}')

    audit_cmd = [str(tool), 'audit', '--package', str(valid_out), '--verify-payloads', '--shipping']
    audit_res = subprocess.run(audit_cmd, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    audit_log = logs / 'asset-tool-audit-world-path.log'
    audit_log.write_text(audit_res.stdout + audit_res.stderr, encoding='utf-8')
    if audit_res.returncode != 0:
        raise RuntimeError(f'Valid packed World failed deep audit: exit {audit_res.returncode}; {audit_log}')
    cases.append({'name': 'world-path-audit', 'exitCode': audit_res.returncode, 'command': audit_cmd, 'log': str(audit_log)})

    # Corrupting a staged product in the package must fail deep audit.
    staged_product = valid_out / 'products' / world_product.parent.name / world_product.name
    staged_product.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
    bad_audit = subprocess.run(audit_cmd, cwd=tool.parent, capture_output=True, text=True, timeout=120)
    bad_audit_log = logs / 'asset-tool-audit-corrupt-packaged-world.log'
    bad_audit_log.write_text(bad_audit.stdout + bad_audit.stderr, encoding='utf-8')
    if bad_audit.returncode != 1:
        raise RuntimeError(f'Corrupt packaged World was accepted by audit: exit {bad_audit.returncode}; {bad_audit_log}')
    cases.append({'name': 'corrupt-packaged-world-audit', 'exitCode': bad_audit.returncode, 'command': audit_cmd, 'log': str(bad_audit_log)})

    # Invalid world path selections.
    for case_name, world_arg in (
        ('missing-world-path', 'missing.world'),
        ('unsafe-world-path', '../lighting.world'),
    ):
        run_pack(case_name, world_arg, False)

    # Type mismatch in catalog.bin for lighting.world.
    mismatched_entries = parse_asset_catalog(original_catalog)
    mismatched_entries[0]['uuid'] = mismatched_entries[0]['id']
    mismatched_entries[0]['type'] = 'AuroraMesh'
    mismatched_entries[0]['dependencies'] = [(d['id'], d['flags']) for d in mismatched_entries[0]['dependencies']]
    catalog_path.write_bytes(asset_catalog_bytes(mismatched_entries))
    try:
        run_pack('world-type-mismatch', 'lighting.world', False)
    finally:
        catalog_path.write_bytes(original_catalog)

    # Malformed and missing cooked product payloads.
    malformed = (
        ('unsupported-product-version', original[:4] + struct.pack('<I', 2) + original[8:]),
        ('bad-product-checksum', original[:40] + bytes([original[40] ^ 1]) + original[41:]),
        ('bad-product-body', original[:-1] + bytes([original[-1] ^ 1])),
    )
    try:
        for case_name, payload in malformed:
            world_product.write_bytes(payload)
            run_pack(case_name, 'lighting.world', False)
        world_product.unlink()
        run_pack('missing-world-product', 'lighting.world', False)
    finally:
        world_product.write_bytes(original)
    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--asset-tool', type=Path, help='Built AssetTool executable; default: repository output/bin')
    parser.add_argument('--work-dir', type=Path, help='Keep generated fixtures and process logs here')
    parser.add_argument('--with-jolt', action='store_true', help='Also require real physics World cooking through deployed Jolt modules')
    args = parser.parse_args()
    tool = args.asset_tool or find_asset_tool()
    if tool is None or not tool.is_file():
        parser.error('Build AssetTool with its builder modules first, or pass --asset-tool')
    tool = tool.resolve()
    logs = (args.work_dir or Path(tempfile.mkdtemp(prefix='skyengine-assettool-integration-'))).resolve()
    logs.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix='fixtures-', dir=logs))
    engine = root / 'engine'
    shutil.copytree(REPOSITORY / 'configs', engine / 'configs')
    (engine / 'assets').mkdir()
    print(f'Artifacts: {logs}', flush=True)
    report = {'tool': str(tool), 'fixtures': str(root), 'cases': []}
    try:
        for valid in (True, False):
            report['cases'].append(run_case(tool, root, engine, logs, valid))
        for missing_builder in (False, True):
            report['cases'].append(run_document_case(tool, root, engine, logs, missing_builder))
        report['cases'].extend(run_world_audit_cases(tool, root / 'world-only', engine, logs))
        report['cases'].extend(run_symlink_world_case(tool, root, engine, logs))
        for unknown_component in (False, True):
            report['cases'].append(run_invalid_world_case(tool, root, engine, logs, unknown_component))
        if args.with_jolt:
            for platform in ('ios', 'android'):
                report['cases'].append(run_physics_world_case(tool, root, engine, logs, platform))
            for rejection in ('invalid-config', 'missing-field'):
                report['cases'].append(run_physics_world_case(tool, root, engine, logs, 'android', rejection))
    except (RuntimeError, subprocess.SubprocessError) as error:
        parser.exit(1, str(error) + '\n')
    (logs / 'asset-tool-batch-integration.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(report, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
