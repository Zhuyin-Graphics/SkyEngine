"""Apple (macOS / iOS) bundle metadata, archiving, code-signing verification, and export."""

import hashlib
import json
import os
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import zipfile
from pathlib import Path

from package_gates import (
    PKG_META_NAME,
    is_pkg_mode,
    iter_pkg_files,
    validate_directory_delivery,
    validate_package_meta_bytes,
)

IOS_ORIENTATIONS = {
    'landscape': ['UIInterfaceOrientationLandscapeLeft'],
    'portrait': ['UIInterfaceOrientationPortrait'],
    'auto_rotation': ['UIInterfaceOrientationPortrait', 'UIInterfaceOrientationPortraitUpsideDown',
                      'UIInterfaceOrientationLandscapeLeft', 'UIInterfaceOrientationLandscapeRight'],
    'auto_rotation_landscape': ['UIInterfaceOrientationLandscapeLeft', 'UIInterfaceOrientationLandscapeRight'],
    'auto_rotation_portrait': ['UIInterfaceOrientationPortrait', 'UIInterfaceOrientationPortraitUpsideDown'],
}

ENV_APPLE = {
    'teamId': 'SKY_APPLE_TEAM_ID',
    'signingIdentity': 'SKY_APPLE_SIGNING_IDENTITY',
    'provisioningProfile': 'SKY_APPLE_PROVISIONING_PROFILE',
}


def _env_or(value, env_name):
    return os.environ.get(env_name) or value or ''


def apple_credentials(credentials):
    apple = credentials.get('apple') or {}
    return {field: _env_or(apple.get(field), env) for field, env in ENV_APPLE.items()}


def apple_cmake_args(preset, credentials, default_bundle_id, preset_cmake_args_fn):
    args = []
    bundle_id = preset.get('bundleId') or default_bundle_id
    if bundle_id:
        args.append('-DSKY_BUNDLE_ID=' + str(bundle_id))
    if preset.get('platform') == 'macos' and preset.get('bundle'):
        args.append('-DSKY_MACOS_BUNDLE=ON')
    args.append('-DSKY_MODULE_PACKAGING=' + str(preset.get('packing', 'dynamic')))
    args.append('-DSKY_SHADER_DISTRIBUTION=' + str(preset.get('name') or preset.get('platform', 'macos')))

    apple = apple_credentials(credentials)
    team = preset.get('team') or apple['teamId']
    identity = preset.get('signingIdentity') or apple['signingIdentity']
    profile = preset.get('provisioningProfile') or apple['provisioningProfile']
    args += ['-DSKY_APPLE_TEAM_ID=' + team, '-DSKY_APPLE_SIGNING_IDENTITY=' + identity,
             '-DSKY_APPLE_PROVISIONING_PROFILE=' + profile]

    if preset.get('signing', 'auto') == 'off':
        args += ['-DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED=NO', '-DCODE_SIGNING_REQUIRED=NO',
                 '-DCODE_SIGNING_ALLOWED=NO']

    return args + preset_cmake_args_fn(preset)


def apple_build_configuration(preset):
    configurations = {'debug': 'Debug', 'release': 'Release'}
    variant = preset.get('variant', 'release')
    configuration = configurations.get(variant) if isinstance(variant, str) else None
    if configuration is None:
        print('Apple variant must be debug or release', file=sys.stderr)
        return None
    arguments = preset.get('extraBuildArgs') or []
    if not isinstance(arguments, list) or any(
            not isinstance(argument, str) or argument == '--config' or argument.startswith('--config=')
            or argument == '--preset' or argument.startswith('--preset=') for argument in arguments):
        print('Select the Apple build configuration with variant, not extraBuildArgs', file=sys.stderr)
        return None
    return configuration


def apple_export_versions(descriptor, preset):
    settings = descriptor.get('settings') or {}
    name = preset.get('versionName', settings.get('versionName', '1.0'))
    code = preset.get('versionCode', settings.get('versionCode', 1))
    if not isinstance(name, str) or re.fullmatch(r'[0-9]+(?:\.[0-9]+){0,2}', name) is None:
        print('Apple versionName must contain one to three numeric components', file=sys.stderr)
        return None
    if not isinstance(code, int) or isinstance(code, bool) or code <= 0:
        print('Apple versionCode must be a positive integer', file=sys.stderr)
        return None
    return name, str(code)


def prepare_macos_metadata(project_dir, tokens):
    source = project_dir / 'native/macos'
    launcher = source / 'CMakeLists.txt'
    if not launcher.is_file() or '${SKY_MACOS_INFO_PLIST}' not in launcher.read_text(encoding='utf-8'):
        print('Update native/macos/CMakeLists.txt to use ${SKY_MACOS_INFO_PLIST} for MACOSX_BUNDLE_INFO_PLIST',
              file=sys.stderr)
        return None
    manifest_path = source / 'Info.plist'
    if not manifest_path.is_file():
        print('Missing project-owned macOS Info.plist', file=sys.stderr)
        return None
    with manifest_path.open('rb') as handle:
        manifest = plistlib.load(handle)
    if not isinstance(manifest, dict):
        print('macOS Info.plist must contain a dictionary', file=sys.stderr)
        return None
    manifest['CFBundleShortVersionString'] = tokens.get('{{VERSION_NAME}}', '1.0')
    manifest['CFBundleVersion'] = tokens.get('{{VERSION_CODE}}', '1')
    output = project_dir / 'build/macos/export/Info.plist'
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(plistlib.dumps(manifest, sort_keys=False))
    return '-DSKY_MACOS_INFO_PLIST=' + output.resolve().as_posix()


def prepare_ios_orientation(project_dir, preset, preset_orientation_fn, tokens=None):
    source = project_dir / 'native/ios'
    launcher = source / 'CMakeLists.txt'
    if not launcher.is_file() or '${SKY_IOS_INFO_PLIST}' not in launcher.read_text(encoding='utf-8'):
        raise SystemExit('Update native/ios/CMakeLists.txt to use ${SKY_IOS_INFO_PLIST} for MACOSX_BUNDLE_INFO_PLIST')
    with (source / 'Info.plist').open('rb') as handle:
        manifest = plistlib.load(handle)
    if not isinstance(manifest, dict):
        raise SystemExit('iOS Info.plist must contain a dictionary')
    orientations = IOS_ORIENTATIONS[preset_orientation_fn(preset)]
    for key in list(manifest):
        if key.startswith('UISupportedInterfaceOrientations~') or key.startswith('UISupportedInterfaceOrientations-'):
            manifest[key] = list(orientations)
    manifest['UISupportedInterfaceOrientations'] = list(orientations)
    manifest['UISupportedInterfaceOrientations~ipad'] = list(orientations)
    if tokens is not None:
        manifest['CFBundleShortVersionString'] = tokens.get('{{VERSION_NAME}}', '1.0')
        manifest['CFBundleVersion'] = tokens.get('{{VERSION_CODE}}', '1')
    output = project_dir / 'build/ios/export/Info.plist'
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(plistlib.dumps(manifest, sort_keys=False))
    return '-DSKY_IOS_INFO_PLIST=' + output.resolve().as_posix()


def find_apple_app(project_dir, platform, name, required=True, configuration=None):
    output = project_dir / 'build' / platform / 'bin'
    if configuration is None:
        candidates = sorted(output.glob('*/' + name + '.app')) + sorted(output.glob(name + '.app'))
    else:
        selected = output / configuration / (name + '.app')
        candidates = [selected] if selected.is_dir() else []
    if not candidates and not required:
        return None
    if len(candidates) != 1:
        raise SystemExit('需要唯一的 .app 产物，找到 {} 个: {}'.format(len(candidates), candidates))
    return candidates[0]


def zip_bundle(app, archive, prefix):
    with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED) as output:
        for source in [app] + sorted(app.rglob('*')):
            relative = Path(prefix) / app.name / source.relative_to(app)
            info = zipfile.ZipInfo.from_file(source, str(relative)) if not source.is_symlink() else \
                zipfile.ZipInfo(str(relative))
            info.create_system = 3
            info.external_attr = source.lstat().st_mode << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            if source.is_symlink():
                output.writestr(info, os.readlink(source))
            elif source.is_dir():
                output.writestr(info, b'')
            else:
                output.writestr(info, source.read_bytes())


def _sha256_file(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def apple_resource_inventory(destination):
    candidates = []
    for relative in ('configs', 'products', 'assets/shaders'):
        directory = destination / relative
        if directory.is_symlink():
            print('Apple runtime resource directory must not be a symlink: ' + relative, file=sys.stderr)
            return None
        if directory.is_dir():
            candidates.extend(sorted(directory.rglob('*')))
    candidates.extend(iter_pkg_files(destination))

    files = {}
    for path in candidates:
        if path.is_symlink():
            print('Apple runtime resource must not be a symlink: ' + str(path), file=sys.stderr)
            return None
        if path.is_file():
            files[path.relative_to(destination).as_posix()] = _sha256_file(path)
    return files


def apple_resource_directory(app, platform):
    return app / 'Contents/Resources' if platform == 'macos' else app


def apple_executable_directory(app, platform):
    return app / 'Contents/MacOS' if platform == 'macos' else app


def retire_legacy_macos_resources(destination):
    contents = destination.parent
    if destination.name != 'Resources' or contents.name != 'Contents' or contents.parent.suffix != '.app':
        return True
    bundle = contents.parent.resolve()
    executable_root = contents / 'MacOS'
    if (destination.is_symlink() or not destination.resolve().is_relative_to(bundle)
            or not executable_root.resolve().is_relative_to(bundle)):
        print('macOS application resource and executable directories must remain inside the bundle', file=sys.stderr)
        return False
    paths = [executable_root / relative for relative in ('configs', 'products', 'assets/shaders')]
    if any(not path.parent.resolve().is_relative_to(executable_root.resolve()) for path in paths):
        print('Refusing to retire legacy resources through an aliased executable directory', file=sys.stderr)
        return False
    for path in paths:
        if path.is_symlink() or path.is_file():
            path.unlink()
        elif path.is_dir():
            shutil.rmtree(path)
    assets = executable_root / 'assets'
    if assets.is_dir() and not assets.is_symlink() and not any(assets.iterdir()):
        assets.rmdir()
    return True


def apple_distribution_command(command, output, phase):
    result = subprocess.run(command, capture_output=True, text=True)
    log = output / (phase + '.log')
    log.write_text(result.stdout + result.stderr, encoding='utf-8')
    if result.returncode:
        print('Apple {} failed (exit {}); see {}'.format(phase, result.returncode, log), file=sys.stderr)
        return None
    return result


def verify_apple_distribution_app(app, preset, tokens, receipt, output, phase, team, development_preset_fn, load_json_fn):
    platform = preset['platform']
    resources = apple_resource_directory(app, platform)
    plist = app / 'Contents/Info.plist' if platform == 'macos' else app / 'Info.plist'
    if not plist.is_file() or not receipt.is_file():
        print('Signed Apple application is missing its metadata or fresh resource receipt', file=sys.stderr)
        return False
    with plist.open('rb') as handle:
        metadata = plistlib.load(handle)
    if not isinstance(metadata, dict) or (
            metadata.get('CFBundleIdentifier'), metadata.get('CFBundleShortVersionString'), metadata.get('CFBundleVersion')) != (
                tokens['{{APPLICATION_ID}}'], tokens['{{VERSION_NAME}}'], tokens['{{VERSION_CODE}}']):
        print('Signed Apple application identity/version differs from the selected preset', file=sys.stderr)
        return False
    executable = metadata.get('CFBundleExecutable')
    if not isinstance(executable, str) or not executable or '/' in executable or executable in ('.', '..'):
        print('Signed Apple application has no valid bundle executable', file=sys.stderr)
        return False
    binary = apple_executable_directory(app, platform) / executable
    if not binary.is_file() or (os.name != 'nt' and not (binary.stat().st_mode & stat.S_IXUSR)):
        print('Signed Apple application has no executable binary', file=sys.stderr)
        return False
    dev = development_preset_fn(preset)
    pkg_mode = is_pkg_mode(preset, dev)
    try:
        validate_directory_delivery(app, resource_dir=resources, pkg_mode=pkg_mode, shipping=not dev,
                                    label='Signed Apple ' + platform)
    except SystemExit as exc:
        print(str(exc), file=sys.stderr)
        return False
    expected = load_json_fn(receipt, {})
    files = apple_resource_inventory(resources)
    if pkg_mode:
        expected_volumes, err = validate_package_meta_bytes((resources / PKG_META_NAME).read_bytes())
        if err:
            print('Signed Apple application: ' + err, file=sys.stderr)
            return False
        required_keys = {PKG_META_NAME} | set(expected_volumes.keys())
    else:
        required_keys = {'configs/modules_game.json', 'products/catalog.bin'}
    if (not isinstance(expected, dict) or expected.get('platform') != platform
            or expected.get('distribution') != preset['name']
            or expected.get('configuration') != apple_build_configuration(preset)
            or not isinstance(expected.get('files'), dict)
            or not required_keys <= expected['files'].keys()
            or files is None or files != expected['files']):
        print('Signed Apple application resources do not match the pre-sign staging receipt', file=sys.stderr)
        return False
    if apple_distribution_command(['codesign', '--verify', '--deep', '--strict', str(app)], output,
                                  phase + '-codesign-verify') is None:
        return False
    identity = apple_distribution_command(['codesign', '--display', '--verbose=4', str(app)], output,
                                         phase + '-codesign-identity')
    if identity is None:
        return False
    signature = identity.stdout + identity.stderr
    if 'Signature=adhoc' in signature or 'Authority=' not in signature:
        print('Apple distribution requires a certificate signature, not an ad-hoc signature', file=sys.stderr)
        return False
    actual_team = re.search(r'^TeamIdentifier=(.+)$', signature, re.MULTILINE)
    if team and (actual_team is None or actual_team.group(1).strip() != team):
        print('Signed Apple application belongs to a different development team', file=sys.stderr)
        return False
    return True


def retire_apple_distribution(output):
    for name in ('Application.xcarchive', 'export', 'inspection', 'result.json'):
        path = output / name
        if path.is_symlink() or path.is_file():
            path.unlink()
        elif path.is_dir():
            shutil.rmtree(path)


def apple_distribution_failed(output, message):
    print(message, file=sys.stderr)
    retire_apple_distribution(output)
    return 1


def apple_archive_application(archive, tokens):
    manifest = archive / 'Info.plist'
    if not manifest.is_file():
        print('Apple archive is missing Info.plist', file=sys.stderr)
        return None
    with manifest.open('rb') as handle:
        metadata = plistlib.load(handle)
    properties = metadata.get('ApplicationProperties') if isinstance(metadata, dict) else None
    if not isinstance(properties, dict) or (
            properties.get('CFBundleIdentifier'), properties.get('CFBundleShortVersionString'), properties.get('CFBundleVersion')) != (
                tokens['{{APPLICATION_ID}}'], tokens['{{VERSION_NAME}}'], tokens['{{VERSION_CODE}}']):
        print('Expected an application archive with matching identity/version, not a generic archive', file=sys.stderr)
        return None
    relative = properties.get('ApplicationPath')
    if (not isinstance(relative, str) or not relative or Path(relative).is_absolute()
            or len(Path(relative).parts) != 2 or Path(relative).parts[0] != 'Applications'
            or '..' in Path(relative).parts or not relative.endswith('.app')):
        print('Apple archive has no valid ApplicationPath', file=sys.stderr)
        return None
    products = archive / 'Products'
    application = products / relative
    if not application.is_dir() or not application.resolve().is_relative_to(products.resolve()):
        print('Apple archive ApplicationPath does not identify its application product', file=sys.stderr)
        return None
    return application


def retire_apple_archive_products(project_dir, platform, configuration, name, output):
    generated = project_dir / 'build' / platform
    derived = output / 'DerivedData'
    archive_products = derived / 'ArchiveIntermediates/Launcher/InstallationBuildProductsLocation'
    if (derived.is_symlink() or not derived.resolve().is_relative_to(output.resolve())
            or not archive_products.resolve().is_relative_to(derived.resolve())):
        print('Refusing to retire Apple archive products through an aliased DerivedData directory', file=sys.stderr)
        return False
    configured = generated / 'bin' / configuration / (name + '.app')
    if not configured.parent.resolve().is_relative_to(generated.resolve()):
        print('Refusing to retire Apple app products outside the selected build directory', file=sys.stderr)
        return False
    for product in (configured, archive_products):
        if product.is_symlink():
            product.unlink()
        elif product.is_dir():
            shutil.rmtree(product)
    return True


def apple_export_options(path, output, team):
    if not path.is_file() or path.resolve().is_relative_to(output.resolve()):
        print('Supply an external export-options plist outside the generated distribution directory', file=sys.stderr)
        return None
    converted = subprocess.run(['plutil', '-convert', 'xml1', '-o', '-', str(path)], capture_output=True, text=True)
    if converted.returncode:
        print('Invalid Apple export-options plist: ' + str(path), file=sys.stderr)
        return None
    options = plistlib.loads(converted.stdout.encode('utf-8'))
    if not isinstance(options, dict) or options.get('destination', 'export') != 'export':
        print('Apple distribution only supports local export; uploading is not enabled', file=sys.stderr)
        return None
    if options.get('manageAppVersionAndBuildNumber') is True:
        print('Disable manageAppVersionAndBuildNumber to preserve the export preset version', file=sys.stderr)
        return None
    if team and options.get('teamID', team) != team:
        print('Export options select a different Apple development team', file=sys.stderr)
        return None
    return options


def run_apple_distribute(args, *, repo_root, load_descriptor_fn, find_preset_fn, resolve_fn, prepare_fn,
                         development_preset_fn, load_json_fn):
    if sys.platform != 'darwin':
        print('Apple distribution requires macOS and Xcode', file=sys.stderr)
        return 1
    engine = Path(args.engine).resolve() if args.engine else repo_root
    descriptor, _ = load_descriptor_fn(args.project)
    selected = find_preset_fn(descriptor.parent, args.preset)
    platform = selected.get('platform')
    if platform not in ('ios', 'macos'):
        print('apple-distribute requires an ios/macos preset', file=sys.stderr)
        return 1
    output = descriptor.parent / 'build' / platform / 'distribution'
    if output.is_symlink() or not output.parent.resolve().is_relative_to(descriptor.parent.resolve()):
        print('Apple distribution output must remain inside the project build directory', file=sys.stderr)
        return 1
    output.mkdir(parents=True, exist_ok=True)
    retire_apple_distribution(output)
    resolved = resolve_fn(args.project, args.preset)
    if resolved is None:
        return 1
    project_dir, preset, tokens, credentials = resolved
    if preset['platform'] != platform or preset.get('signing') != 'auto':
        print('apple-distribute requires an ios/macos preset with signing=auto', file=sys.stderr)
        return 1
    if (args.device and (platform != 'ios' or args.archive_only)) or (args.launch and not args.device):
        print('Device installation/launch requires an iOS export and an explicit --device', file=sys.stderr)
        return 1
    if not args.archive_only and not args.export_options:
        print('Apple export requires an explicit --export-options plist', file=sys.stderr)
        return 1
    if args.archive_only and args.export_options:
        print('--archive-only does not consume export options', file=sys.stderr)
        return 1
    if any(shutil.which(tool) is None for tool in ('cmake', 'xcodebuild', 'codesign', 'plutil', 'ditto', 'xcrun')):
        print('Apple distribution requires CMake and the installed Xcode command-line tools', file=sys.stderr)
        return 1
    native = project_dir / 'native/CMakeLists.txt'
    launcher = project_dir / 'native' / platform / 'CMakeLists.txt'
    if (not native.is_file() or 'SKY_APPLE_ARCHIVE_RESOURCES' not in native.read_text(encoding='utf-8')
            or not launcher.is_file() or 'sky_stage_apple_archive(Launcher)' not in launcher.read_text(encoding='utf-8')):
        print('Update native/CMakeLists.txt with the Apple pre-sign archive staging contract', file=sys.stderr)
        return 1
    material = apple_credentials(credentials)
    team = preset.get('team') or material['teamId']
    identity = preset.get('signingIdentity') or material['signingIdentity']
    if identity == '-':
        print('Apple distribution requires a certificate signing identity', file=sys.stderr)
        return 1
    options_path = Path(args.export_options).resolve() if args.export_options else None
    if options_path is not None:
        options = apple_export_options(options_path, output, team)
        if options is None:
            return 1
        if not team:
            team = options.get('teamID', '')
            if not isinstance(team, str):
                print('Apple export teamID must be a string', file=sys.stderr)
                return 1
            preset = dict(preset, team=team)
    if platform == 'ios' and not team:
        print('iOS distribution requires a development team in the preset, credentials or export options', file=sys.stderr)
        return 1
    configuration = apple_build_configuration(preset)
    receipt = project_dir / 'build' / platform / 'apple-stage' / (configuration + '.json')
    if receipt.exists():
        receipt.unlink()
    if prepare_fn(engine, project_dir, preset, tokens, credentials, build=False, archive_resources=True):
        return apple_distribution_failed(output, 'Apple archive preparation failed')
    projects = sorted((project_dir / 'build' / platform).glob('*.xcodeproj'))
    if len(projects) != 1:
        return apple_distribution_failed(output, 'Expected exactly one configured Xcode project for Apple distribution')
    if not retire_apple_archive_products(project_dir, platform, configuration, tokens['{{PROJECT_NAME}}'], output):
        return apple_distribution_failed(output, 'Apple archive product cleanup failed')
    archive = output / 'Application.xcarchive'
    command = ['xcodebuild', '-project', str(projects[0]), '-scheme', 'Launcher', '-configuration', configuration,
               '-destination', 'generic/platform=' + ('iOS' if platform == 'ios' else 'macOS'),
               '-archivePath', str(archive), '-derivedDataPath', str(output / 'DerivedData'),
               'CODE_SIGNING_ALLOWED=YES', 'CODE_SIGNING_REQUIRED=YES']
    if team:
        command.append('DEVELOPMENT_TEAM=' + team)
    if identity:
        command.append('CODE_SIGN_IDENTITY=' + identity)
    command += ['CODE_SIGN_STYLE=' + ('Manual' if preset.get('provisioningProfile') or material['provisioningProfile']
                                      else 'Automatic'), 'archive']
    if apple_distribution_command(command, output, 'archive') is None:
        return apple_distribution_failed(output, 'No Apple distribution was published')
    archived_application = apple_archive_application(archive, tokens)
    if archived_application is None or not verify_apple_distribution_app(
            archived_application, preset, tokens, receipt, output, 'archive', team, development_preset_fn, load_json_fn):
        return apple_distribution_failed(output, 'Apple archive validation failed')
    published = archive
    installed = False
    if not args.archive_only:
        exported = output / 'export'
        if apple_distribution_command(['xcodebuild', '-exportArchive', '-archivePath', str(archive),
                                       '-exportPath', str(exported), '-exportOptionsPlist', str(options_path)],
                                      output, 'export') is None:
            return apple_distribution_failed(output, 'Apple export failed; no deployable result was retained')
        if platform == 'ios':
            packages = sorted(exported.glob('*.ipa'))
            if len(packages) != 1:
                return apple_distribution_failed(output, 'Apple export did not produce exactly one IPA')
            with zipfile.ZipFile(packages[0]) as package:
                if any(name.startswith('/') or '..' in Path(name).parts for name in package.namelist()):
                    return apple_distribution_failed(output, 'Apple export contains an invalid archive entry')
            inspection = output / 'inspection'
            if apple_distribution_command(['ditto', '-x', '-k', str(packages[0]), str(inspection)],
                                          output, 'inspect-export') is None:
                return apple_distribution_failed(output, 'Cannot inspect the exported iOS application')
            applications = sorted((inspection / 'Payload').glob('*.app'))
            published = packages[0]
        else:
            applications = sorted(exported.glob('*.app'))
            published = applications[0] if len(applications) == 1 else exported
        if len(applications) != 1 or not verify_apple_distribution_app(
                applications[0], preset, tokens, receipt, output, 'export', team, development_preset_fn, load_json_fn):
            return apple_distribution_failed(output, 'Exported Apple application validation failed')
        if args.device:
            if apple_distribution_command(['xcrun', 'devicectl', 'device', 'install', 'app', '--device',
                                           args.device, str(applications[0])], output, 'install') is None:
                return apple_distribution_failed(output, 'Apple device installation failed')
            installed = True
            if args.launch and apple_distribution_command(
                    ['xcrun', 'devicectl', 'device', 'process', 'launch', '--device', args.device,
                     tokens['{{APPLICATION_ID}}']], output, 'launch') is None:
                return apple_distribution_failed(output, 'Apple application launch failed')
    result = {'platform': platform, 'configuration': configuration, 'archive': str(archive),
              'artifact': str(published), 'archiveOnly': args.archive_only, 'installed': installed,
              'bundleId': tokens['{{APPLICATION_ID}}'], 'versionName': tokens['{{VERSION_NAME}}'],
              'versionCode': tokens['{{VERSION_CODE}}']}
    (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print('Verified Apple artifact: ' + str(published))
    return 0


def collect_apple_package(engine, project_dir, preset, name, *, deploy_fn, development_preset_fn, versions=None):
    platform = preset['platform']
    configuration = apple_build_configuration(preset)
    if configuration is None:
        return None
    app = find_apple_app(project_dir, platform, name, configuration=configuration)
    resource_root = apple_resource_directory(app, platform)
    executable = apple_executable_directory(app, platform) / name
    plist = app / 'Contents' / 'Info.plist' if platform == 'macos' else app / 'Info.plist'
    if not plist.is_file() or not executable.is_file() or (
            os.name != 'nt' and not (executable.stat().st_mode & stat.S_IXUSR)):
        raise SystemExit('不完整的 Apple 应用包: {}'.format(app))
    if versions is not None:
        with plist.open('rb') as handle:
            manifest = plistlib.load(handle)
        if not isinstance(manifest, dict) or (
                manifest.get('CFBundleShortVersionString'), manifest.get('CFBundleVersion')) != tuple(versions):
            print('Built Apple bundle version does not match the selected export preset', file=sys.stderr)
            return None
    if not deploy_fn(engine, project_dir, preset, resource_root, name):
        return None
    dev = development_preset_fn(preset)
    validate_directory_delivery(app, resource_dir=resource_root, pkg_mode=is_pkg_mode(preset, dev),
                                shipping=not dev, label='Apple ' + platform)
    suffix = '-unsigned.ipa' if platform == 'ios' else '-macos.zip'
    archive = project_dir / 'build' / platform / (name + suffix)
    zip_bundle(app, archive, 'Payload' if platform == 'ios' else '')
    for line in ('应用: {}'.format(app), '产物: {}'.format(archive)):
        try:
            print(line)
        except UnicodeEncodeError:
            encoding = getattr(sys.stdout, 'encoding', None) or 'ascii'
            print(line.encode(encoding, errors='replace').decode(encoding))
    if platform == 'ios':
        note = '  未签名 IPA，仅用于检查打包内容；真机安装需要有效签名及描述文件。'
        try:
            print(note)
        except UnicodeEncodeError:
            encoding = getattr(sys.stdout, 'encoding', None) or 'ascii'
            print(note.encode(encoding, errors='replace').decode(encoding))
    return archive
