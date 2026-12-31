#!/usr/bin/env python3
"""SkyEngine thin platform packaging orchestrator (V3).

Project/target/resource queries, semantic cooking, shader-usage emission,
SCAT v2 closure/chunk planning, SKYPGK2 .pkg container writing, and deep
runtime-mount auditing all live in C++ `AssetTool` + `ShaderCookTool`. This
script only orchestrates:
- create: scaffold project from engine/templates/{game,launcher}
- cook-shaders / stage-shaders / stage-runtime: delegate to AssetTool + ShaderCookTool
- generate / package / apple-distribute: IDE/CMake assembly + unified 6-platform gates
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import apple_distribution as _apple
from apple_distribution import (
    apple_build_configuration,
    apple_export_versions,
    apple_resource_inventory,
    find_apple_app,
    prepare_macos_metadata,
    retire_legacy_macos_resources,
    zip_bundle,
)
from module_resources import stage as stage_module_sources
from package_gates import (
    HARMONYOS_SHIPPING_LIB_EXCLUDES,
    PKG_META_NAME,
    env_or,
    is_forbidden_shipping_path,
    is_macos_bundle_subdir,
    is_pkg_mode,
    print_line,
    strip_development_resources,
    validate_android_apk,
    validate_directory_delivery,
    validate_harmonyos_hap,
    validate_pkg_preset,
)

REPO_ROOT = Path(__file__).resolve().parent.parent

TOKEN_KEYS = [
    '{{PROJECT_NAME}}',
    '{{PROJECT_DISPLAY_NAME}}',
    '{{APPLICATION_ID}}',
    '{{ANDROID_NAMESPACE}}',
    '{{ANDROID_NAMESPACE_PATH}}',
    '{{LAUNCHER_LIB_NAME}}',
    '{{VERSION_NAME}}',
    '{{VERSION_CODE}}',
    '{{COMPILE_SDK}}',
    '{{MIN_SDK}}',
    '{{TARGET_SDK}}',
    '{{NDK_VERSION}}',
    '{{ANDROID_ABI}}',
    '{{ANDROID_ABIS_GROOVY}}',
    '{{MODULE_PACKAGING}}',
    '{{ANDROID_CMAKE_ARGUMENTS}}',
    '{{ANDROID_ORIENTATION}}',
    '{{DEVELOP_MODE}}',
    '{{ANDROID_KEYSTORE_PATH}}',
    '{{ANDROID_KEYSTORE_ALIAS}}',
    '{{ANDROID_STORE_PASSWORD}}',
    '{{ANDROID_KEY_PASSWORD}}',
]

LAUNCHER_PLATFORMS = ['android', 'ios', 'macos', 'windows', 'linux', 'harmonyos']
ORIENTATIONS = ('landscape', 'portrait', 'auto_rotation', 'auto_rotation_landscape', 'auto_rotation_portrait')
ANDROID_ORIENTATIONS = dict(zip(ORIENTATIONS, ('landscape', 'portrait', 'fullSensor', 'sensorLandscape', 'sensorPortrait')))

ENV_ANDROID = {
    'keystorePath': 'SKY_ANDROID_KEYSTORE',
    'storePassword': 'SKY_ANDROID_STORE_PASSWORD',
    'keyAlias': 'SKY_ANDROID_KEY_ALIAS',
    'keyPassword': 'SKY_ANDROID_KEY_PASSWORD',
}


def preset_orientation(preset):
    value = preset.get('orientation', 'landscape')
    if value == 'default':
        value = 'landscape'
    if not isinstance(value, str) or value not in ORIENTATIONS:
        raise SystemExit('Invalid orientation: expected default, ' + ', '.join(ORIENTATIONS))
    if preset.get('platform') not in ('android', 'harmonyos', 'ios') and value != 'landscape':
        raise SystemExit('orientation is only supported on android, harmonyos and ios')
    return value


def sanitize_identifier(name):
    ident = ''.join(ch for ch in name if ch.isalnum() or ch == '_')
    if not ident or ident[0].isdigit():
        ident = 'Game' + ident
    return ident


def sanitize_package(application_id):
    parts = [p for p in application_id.split('.') if p]
    clean = []
    for part in parts:
        seg = ''.join(ch for ch in part if ch.isalnum() or ch == '_')
        if not seg or seg[0].isdigit():
            seg = 'p' + seg
        clean.append(seg)
    return '.'.join(clean) if clean else 'com.skyengine.game'


def substitute_text(text, tokens):
    for key in TOKEN_KEYS:
        text = text.replace(key, tokens[key])
    return text


def instantiate_template(template_dir, out_dir, tokens):
    if not template_dir.is_dir():
        raise SystemExit('模板目录不存在: {}'.format(template_dir))
    out_dir.mkdir(parents=True, exist_ok=True)
    for src in template_dir.rglob('*'):
        if not src.is_file():
            continue
        rel = src.relative_to(template_dir).as_posix()
        dst = out_dir / substitute_text(rel, tokens)
        dst.parent.mkdir(parents=True, exist_ok=True)
        data = src.read_bytes()
        for key in TOKEN_KEYS:
            data = data.replace(key.encode('ascii'), tokens[key].encode('utf-8'))
        dst.write_bytes(data)
        if dst.name == 'gradlew':
            dst.chmod(dst.stat().st_mode | 0o111)
    print_line('生成: {}'.format(out_dir))


def load_json(path, default=None):
    path = Path(path)
    if not path.is_file():
        return default
    with path.open('r', encoding='utf-8') as handle:
        return json.load(handle)


def load_descriptor(project_arg):
    path = Path(project_arg).resolve()
    if path.is_dir():
        candidates = sorted(path.glob('*.skyproj'))
        if not candidates:
            raise SystemExit('未找到 .skyproj: {}'.format(path))
        path = candidates[0]
    if not path.is_file():
        raise SystemExit('工程描述符不存在: {}'.format(path))
    return path, load_json(path, {})


def optional_descriptor(project_dir):
    return load_descriptor(project_dir)[1] if any(Path(project_dir).glob('*.skyproj')) else {}


def find_preset(project_dir, name):
    presets = load_json(Path(project_dir) / 'export_presets.json', [])
    defaults = {}
    if isinstance(presets, dict):
        defaults = presets.get('defaults', {}) or {}
        presets = presets.get('presets', [])
    for preset in presets:
        if preset.get('name') == name:
            merged = dict(defaults)
            merged.update(preset)
            if isinstance(defaults.get('cacheVariables'), dict) and isinstance(preset.get('cacheVariables'), dict):
                merged['cacheVariables'] = {**defaults['cacheVariables'], **preset['cacheVariables']}
            return merged
    raise SystemExit('未找到导出预设: {} (于 {})'.format(name, Path(project_dir) / 'export_presets.json'))


def android_credentials(credentials, keystore_name):
    android = credentials.get('android') or {}
    entry = android.get(keystore_name) or {}
    return {field: env_or(entry.get(field), env) for field, env in ENV_ANDROID.items()}


def base_tokens(descriptor):
    name = descriptor.get('name') or 'Game'
    identifier = sanitize_identifier(name)
    settings = descriptor.get('settings') or {}
    namespace = sanitize_package('com.skyengine.' + identifier.lower())
    return {
        '{{PROJECT_NAME}}': identifier,
        '{{PROJECT_DISPLAY_NAME}}': name,
        '{{ANDROID_NAMESPACE}}': namespace,
        '{{ANDROID_NAMESPACE_PATH}}': namespace.replace('.', '/'),
        '{{LAUNCHER_LIB_NAME}}': identifier,
        '{{VERSION_NAME}}': str(settings.get('versionName') or '1.0'),
        '{{VERSION_CODE}}': str(settings.get('versionCode') or 1),
        '{{COMPILE_SDK}}': '34',
        '{{MIN_SDK}}': '29',
        '{{TARGET_SDK}}': '33',
        '{{NDK_VERSION}}': '28.1.13356709',
        '{{ANDROID_ABI}}': 'arm64-v8a',
        '{{ANDROID_ABIS_GROOVY}}': "'arm64-v8a'",
        '{{MODULE_PACKAGING}}': 'dynamic',
        '{{ANDROID_CMAKE_ARGUMENTS}}': "'-DSKY_MODULE_PACKAGING=dynamic'",
        '{{ANDROID_ORIENTATION}}': 'landscape',
        '{{DEVELOP_MODE}}': 'false',
        '{{APPLICATION_ID}}': namespace,
        '{{ANDROID_KEYSTORE_PATH}}': '',
        '{{ANDROID_KEYSTORE_ALIAS}}': '',
        '{{ANDROID_STORE_PASSWORD}}': '',
        '{{ANDROID_KEY_PASSWORD}}': '',
    }


def build_tokens(descriptor, preset, credentials):
    tokens = base_tokens(descriptor)
    tokens['{{ANDROID_ORIENTATION}}'] = ANDROID_ORIENTATIONS[preset_orientation(preset)]
    settings = descriptor.get('settings') or {}

    tokens['{{APPLICATION_ID}}'] = preset.get('bundleId') or ''
    tokens['{{VERSION_NAME}}'] = str(preset.get('versionName') or settings.get('versionName') or '1.0')
    tokens['{{VERSION_CODE}}'] = str(preset.get('versionCode') or settings.get('versionCode') or 1)
    tokens['{{COMPILE_SDK}}'] = str(preset.get('compileSdk', 34))
    tokens['{{MIN_SDK}}'] = str(preset.get('minSdk', 29))
    tokens['{{TARGET_SDK}}'] = str(preset.get('targetSdk', 33))
    tokens['{{NDK_VERSION}}'] = str(preset.get('ndkVersion', '28.1.13356709'))
    abis = list(preset.get('abis') or ['arm64-v8a'])
    tokens['{{ANDROID_ABI}}'] = abis[0]
    tokens['{{ANDROID_ABIS_GROOVY}}'] = ', '.join("'{}'".format(abi) for abi in abis)
    tokens['{{MODULE_PACKAGING}}'] = str(preset.get('packing', 'dynamic'))
    tokens['{{DEVELOP_MODE}}'] = str(development_preset(preset)).lower()

    if preset.get('platform') == 'android':
        android = android_credentials(credentials, preset.get('keystore', 'release'))
        tokens['{{ANDROID_KEYSTORE_PATH}}'] = android['keystorePath']
        tokens['{{ANDROID_KEYSTORE_ALIAS}}'] = android['keyAlias']
        tokens['{{ANDROID_STORE_PASSWORD}}'] = android['storePassword']
        tokens['{{ANDROID_KEY_PASSWORD}}'] = android['keyPassword']
    return tokens


def gradle_wrapper_name():
    return 'gradlew.bat' if os.name == 'nt' else 'gradlew'


def development_preset(preset):
    variables = dict(preset.get('cacheVariables') or {})
    for argument in preset.get('extraConfigureArgs') or []:
        if argument.startswith('-D') and '=' in argument:
            name, value = argument[2:].split('=', 1)
            variables[name.split(':', 1)[0]] = value
    return any(str(variables.get(key, '')).upper() in ('1', 'ON', 'TRUE', 'YES')
               for key in ('SKY_DEVELOP', 'SKY_BUILD_TOOL', 'SKY_BUILD_SANDBOX'))


def shipping_cmake_args(preset):
    if development_preset(preset):
        return []
    return [
        '-DSKY_DEVELOP=OFF',
        '-DSKY_BUILD_TOOL=OFF',
        '-DSKY_BUILD_SANDBOX=OFF',
        '-DSKY_BUILD_TEST=OFF',
    ]


def preset_cmake_args(preset):
    args = shipping_cmake_args(preset)
    for key, value in (preset.get('cacheVariables') or {}).items():
        if isinstance(value, bool):
            value = 'ON' if value else 'OFF'
        args.append('-D{}={}'.format(key, value))
    for field, variable in (('compileDefinitions', 'SKY_EXTRA_CXX_DEFINITIONS'),
                            ('compileFlags', 'SKY_EXTRA_CXX_FLAGS')):
        values = preset.get(field) or []
        if values:
            args.append('-D{}={}'.format(variable, ';'.join(values)))
    return args + list(preset.get('extraConfigureArgs') or [])


def android_cmake_args(engine, preset):
    args = ['-DSKY_ENGINE_ROOT=' + str(engine),
            '-DSKY_MODULE_PACKAGING=' + str(preset.get('packing', 'dynamic')),
            '-DSKY_SHADER_DISTRIBUTION=' + str(preset.get('name') or preset.get('platform', 'android'))]
    args += preset_cmake_args(preset)
    args.append('-DSKY_DEPLOY_RUNTIME_RESOURCES=OFF')
    if os.environ.get('SKY_3RD_PATH'):
        args.append('-D3RD_PATH=' + os.environ['SKY_3RD_PATH'])
    return ', '.join("'" + arg.replace('\\', '\\\\').replace("'", "\\'") + "'" for arg in args)


def apple_cmake_args(preset, credentials, default_bundle_id):
    return _apple.apple_cmake_args(preset, credentials, default_bundle_id, preset_cmake_args)


def prepare_ios_orientation(project_dir, preset, tokens=None):
    return _apple.prepare_ios_orientation(project_dir, preset, preset_orientation, tokens=tokens)


def cmd_apple_distribute(args):
    return _apple.run_apple_distribute(
        args,
        repo_root=REPO_ROOT,
        load_descriptor_fn=load_descriptor,
        find_preset_fn=find_preset,
        resolve_fn=_resolve,
        prepare_fn=_prepare,
        development_preset_fn=development_preset,
        load_json_fn=load_json,
    )


def collect_apple_package(engine, project_dir, preset, name, versions=None, query_result=None):
    deploy_fn = deploy_runtime_resources
    if query_result is not None and deploy_runtime_resources is _ORIG_DEPLOY_RUNTIME_RESOURCES:
        def deploy_fn(eng, proj, pre, dst, pkg_id):
            return deploy_runtime_resources(eng, proj, pre, dst, pkg_id, query_result=query_result)
    return _apple.collect_apple_package(
        engine, project_dir, preset, name,
        deploy_fn=deploy_fn,
        development_preset_fn=development_preset,
        versions=versions,
    )


def prepare_harmonyos_project(engine, project_dir, preset, tokens, credentials):
    out_dir = project_dir / 'build' / 'harmonyos'
    source = project_dir / 'native' / 'harmonyos' / 'entry'
    if not source.is_dir():
        raise SystemExit('Missing project-owned HarmonyOS launcher: ' + str(source))
    manifest_path = source / 'src/main/module.json5'
    try:
        import json5
    except ImportError as exc:
        raise SystemExit(
            "HarmonyOS packaging requires the 'json5' package (install with: pip install -r python/requirements.txt)"
        ) from exc
    manifest, error, _ = json5.parse(manifest_path.read_text(encoding='utf-8'), allow_duplicate_keys=False)
    if error:
        raise SystemExit('Invalid HarmonyOS module.json5: ' + error)
    module = manifest.get('module') if isinstance(manifest, dict) else None
    abilities = module.get('abilities') if isinstance(module, dict) else None
    main = module.get('mainElement') if isinstance(module, dict) else None
    if not isinstance(main, str) or not isinstance(abilities, list):
        raise SystemExit('HarmonyOS module.json5 requires mainElement and abilities')
    entries = [entry for entry in abilities if isinstance(entry, dict) and entry.get('name') == main]
    if len(entries) != 1:
        raise SystemExit('HarmonyOS mainElement must identify exactly one ability')
    entries[0]['orientation'] = preset_orientation(preset)
    abis = preset.get('abis') or ['arm64-v8a']
    if abis != ['arm64-v8a']:
        raise SystemExit('HarmonyOS currently requires abis=[arm64-v8a]')
    compile_sdk = preset.get('compileSdk', 26)
    target_sdk = preset.get('targetSdk', 26)
    min_sdk = preset.get('minSdk', 26)
    if not all(isinstance(v, int) and v >= 26 for v in (compile_sdk, target_sdk, min_sdk)) or not compile_sdk >= target_sdk >= min_sdk:
        raise SystemExit('HarmonyOS requires compileSdk >= targetSdk >= minSdk >= 26')
    if preset.get('variant', 'debug') not in ('debug', 'release'):
        raise SystemExit('HarmonyOS variant must be debug or release')
    if preset.get('extraBuildArgs'):
        raise SystemExit('HarmonyOS extraBuildArgs are not supported by the Hvigor packaging entry')
    signing = preset.get('signing', 'off')
    if signing not in ('auto', 'off'):
        raise SystemExit('HarmonyOS signing must be auto or off')
    product = {'name': 'default', 'compileSdkVersion': '{}.0.0'.format(compile_sdk),
               'targetSdkVersion': '{}.0.0'.format(target_sdk), 'compatibleSdkVersion': '{}.0.0'.format(min_sdk),
               'runtimeOS': 'HarmonyOS',
               'buildOption': {'strictMode': {'caseSensitiveCheck': True, 'useNormalizedOHMUrl': True}}}
    configs = []
    if signing == 'auto':
        material = credentials.get('harmonyos') or {}
        fields = ('storeFile', 'storePassword', 'keyAlias', 'keyPassword', 'signAlg', 'profile', 'certpath')
        if any(not isinstance(material.get(key), str) or not material[key] for key in fields):
            raise SystemExit('HarmonyOS signing requires the full harmonyos material in export_credentials.json')
        material = {key: material[key] for key in fields}
        for key in ('storeFile', 'profile', 'certpath'):
            path = (project_dir / material[key]).resolve()
            if not path.is_file():
                raise SystemExit('HarmonyOS signing file is missing: ' + key)
            material[key] = path.as_posix()
        configs = [{'name': 'default', 'type': 'HarmonyOS', 'material': material}]
        product['signingConfig'] = 'default'
    for name in ('src', 'types'):
        generated = out_dir / 'entry' / name
        if generated.exists():
            shutil.rmtree(generated)
    shutil.copytree(source, out_dir / 'entry', dirs_exist_ok=True)
    instantiate_template(engine / 'engine/templates/ide/harmonyos', out_dir, tokens)
    (out_dir / 'entry/src/main/module.json5').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    root_profile = {'app': {'signingConfigs': configs, 'products': [product],
                            'buildModeSet': [{'name': 'debug'}, {'name': 'release'}]},
                    'modules': [{'name': 'entry', 'srcPath': './entry',
                                 'targets': [{'name': 'default', 'applyToProducts': ['default']}]}]}
    arguments = ['-DSKY_ENGINE_ROOT=' + engine.as_posix(), '-DOHOS_STL=c++_shared',
                 '-DSKY_MODULE_PACKAGING=' + str(preset.get('packing', 'dynamic')),
                 '-DSKY_SHADER_DISTRIBUTION=' + preset['name']]
    arguments += preset_cmake_args(preset)
    arguments.append('-DSKY_DEPLOY_RUNTIME_RESOURCES=OFF')
    if os.environ.get('SKY_3RD_PATH'):
        arguments.append('-D3RD_PATH=' + Path(os.environ['SKY_3RD_PATH']).as_posix())
    native_lib_opt = {'collectAllLibs': True}
    if not development_preset(preset):
        native_lib_opt['filter'] = {'excludes': list(HARMONYOS_SHIPPING_LIB_EXCLUDES)}
    module_profile = {'apiType': 'stageMode', 'targets': [{'name': 'default'}],
                      'buildOption': {'externalNativeOptions': {
                          'path': './src/main/cpp/CMakeLists.txt',
                          'arguments': arguments, 'abiFilters': abis},
                          'nativeLib': native_lib_opt}}
    for path, data in ((out_dir / 'build-profile.json5', root_profile),
                       (out_dir / 'entry/build-profile.json5', module_profile)):
        path.write_text(json.dumps(data, indent=2) + '\n', encoding='utf-8')
    return out_dir


def package_android(out_dir, tokens, variant, preset=None):
    wrapper = out_dir / gradle_wrapper_name()
    if not wrapper.is_file():
        raise SystemExit('缺少 gradle wrapper: {}'.format(wrapper))
    task = ':app:assemble' + ('Release' if variant == 'release' else 'Debug')
    cmd = [str(wrapper), '-p', str(out_dir), task]
    env = os.environ.copy()
    if tokens.get('{{ANDROID_STORE_PASSWORD}}'):
        env['SKY_ANDROID_STORE_PASSWORD'] = tokens['{{ANDROID_STORE_PASSWORD}}']
    if tokens.get('{{ANDROID_KEY_PASSWORD}}'):
        env['SKY_ANDROID_KEY_PASSWORD'] = tokens['{{ANDROID_KEY_PASSWORD}}']
    print_line('构建: {}'.format(' '.join(cmd)))
    result = subprocess.run(cmd, env=env)
    if result.returncode != 0:
        raise SystemExit('gradle 构建失败 (exit {})'.format(result.returncode))

    apk = out_dir / 'app' / 'build' / 'outputs' / 'apk' / variant / 'app-{}.apk'.format(variant)
    if not apk.is_file():
        raise SystemExit('未找到 APK: {}'.format(apk))
    if preset is not None:
        dev = development_preset(preset)
        validate_android_apk(apk, pkg_mode=is_pkg_mode(preset, dev), shipping=not dev)
    dest = out_dir / '{}-{}.apk'.format(tokens['{{PROJECT_NAME}}'], variant)
    shutil.copy2(apk, dest)
    print_line('产物: {}'.format(dest))
    return dest


def package_harmonyos(out_dir, preset, tokens):
    tools_root = os.environ.get('HARMONYOS_COMMAND_LINE_TOOLS')
    suffix = '.bat' if os.name == 'nt' else ''
    commands = []
    for name in ('ohpm', 'hvigorw'):
        command = Path(tools_root) / 'bin' / (name + suffix) if tools_root else shutil.which(name)
        if not command or not Path(command).is_file():
            raise SystemExit('Set HARMONYOS_COMMAND_LINE_TOOLS to the official command-line-tools directory')
        commands.append(str(command))
    mode = preset.get('variant', 'debug')
    subprocess.run([commands[0], 'install', '--all'], cwd=out_dir, check=True)
    subprocess.run([commands[1], '--mode', 'module', '-p', 'product=default',
                    '-p', 'module=entry@default', '-p', 'buildMode=' + mode,
                    'assembleHap', '--no-daemon'], cwd=out_dir, check=True)
    signed = preset.get('signing', 'off') != 'off'
    artifacts = list((out_dir / 'entry/build/default/outputs/default').glob(
        '*-signed.hap' if signed else '*-unsigned.hap'))
    if len(artifacts) != 1:
        raise SystemExit('Expected exactly one HarmonyOS HAP, found {}'.format(len(artifacts)))
    dev = development_preset(preset)
    validate_harmonyos_hap(artifacts[0], tokens['{{LAUNCHER_LIB_NAME}}'], preset.get('abis') or ['arm64-v8a'],
                           pkg_mode=is_pkg_mode(preset, dev), shipping=not dev)
    destination = out_dir / '{}-{}-{}.hap'.format(tokens['{{PROJECT_NAME}}'], mode, 'signed' if signed else 'unsigned')
    shutil.copy2(artifacts[0], destination)
    print_line('产物: {}'.format(destination))
    return destination


# ---------------------------------------------------------------------------
# C++ AssetTool & ShaderCookTool Delegation
# ---------------------------------------------------------------------------

def _find_host_tool(engine, base_name, fallback_develop=False):
    name = base_name + ('.exe' if os.name == 'nt' else '')
    host_tools_dir = os.environ.get('SKY_HOST_TOOLS_DIR')
    if host_tools_dir:
        candidate = Path(host_tools_dir).expanduser().resolve() / name
        return candidate if (fallback_develop or candidate.is_file()) else None
    for sub in ('Develop', 'Debug', 'Release', 'RelWithDebInfo', ''):
        candidate = Path(engine) / 'output' / 'bin' / sub / name if sub else Path(engine) / 'output' / 'bin' / name
        if candidate.is_file():
            return candidate
    return (Path(engine) / 'output' / 'bin' / 'Develop' / name) if fallback_develop else None


def find_asset_tool(engine):
    return _find_host_tool(engine, 'AssetTool', fallback_develop=False)


def shader_cook_tool(engine):
    return _find_host_tool(engine, 'ShaderCookTool', fallback_develop=True)


def query_project(engine, project_dir=None, preset_name=None, target=None, platform=None,
                  modules_manifest=None, shader_targets=None, asset_tool=None):
    """Query C++ AssetTool (single source of truth) for resolved target, shaders, and resource configs."""
    engine_path = Path(engine).resolve() if engine else REPO_ROOT
    atool = Path(asset_tool).resolve() if asset_tool else find_asset_tool(engine_path)
    if atool is None or not atool.is_file():
        return None, 'Build AssetTool before querying project configuration'
    cmd = [str(atool), 'query', '--engine', str(engine_path)]
    if project_dir is not None:
        cmd += ['--project', str(Path(project_dir).resolve())]
    if preset_name:
        cmd += ['--preset', str(preset_name)]
    if target:
        cmd += ['--target', str(target)]
    if platform:
        cmd += ['--platform', str(platform)]
    if modules_manifest:
        cmd += ['--modules-manifest', str(Path(modules_manifest).resolve())]
    for st in shader_targets or []:
        cmd += ['--shader-target', str(st)]
    result = subprocess.run(cmd, cwd=str(atool.parent), capture_output=True, text=True)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        return None, detail or 'AssetTool query failed (exit {})'.format(result.returncode)
    try:
        payload = json.loads(result.stdout)
    except ValueError as exc:
        return None, 'Invalid JSON from AssetTool query: ' + str(exc)
    return payload, ''


def cooked_shader_dir(project_dir, distribution):
    return Path(project_dir) / 'Intermediate/shaders' / distribution


def cook_project_shaders(engine, project_dir, descriptor, distribution, targets, platform,
                         cooked_dir=None, preset_name=None, tool=None, asset_tool=None,
                         cook_assets_target=None, resource_configs=None):
    """Run AssetTool (--emit-shader-usage, optionally chained with --cook-all) + ShaderCookTool."""
    engine = Path(engine).resolve()
    project_dir = Path(project_dir).resolve()
    atool = Path(asset_tool).resolve() if asset_tool else find_asset_tool(engine)
    if atool is None or not atool.is_file():
        return 'Build AssetTool before cooking shaders'
    stool = Path(tool).resolve() if tool else shader_cook_tool(engine)
    if not stool.is_file():
        return 'ShaderCookTool is not built: ' + str(stool)
    if resource_configs is None:
        query, error = query_project(engine, project_dir, preset_name=preset_name, platform=platform, asset_tool=atool)
        if error:
            return error
        configs = [Path(p) for p in query.get('resourceConfigs', [])]
    else:
        configs = [Path(p) for p in resource_configs]

    build = project_dir / 'build/shader-cook'
    build.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        tmp = Path(tmp)
        sources, products = tmp / 'sources', tmp / 'products'
        products.mkdir(parents=True, exist_ok=True)
        error = stage_module_sources(configs, sources)
        if error:
            return error
        usage = build / (distribution + '.usage.json')
        dist_json = products / 'distribution.json'
        emit_cmd = [str(atool)]
        if cook_assets_target is not None:
            emit_cmd += ['--cook-all']
            if cook_assets_target:
                emit_cmd += ['--target', str(cook_assets_target)]
        emit_cmd += [
            '--emit-shader-usage', str(usage),
            '--distribution-out', str(dist_json),
            '--project', str(project_dir),
            '--engine', str(engine),
            '--shader-sources', str(sources),
            '--platform', str(platform),
            '--distribution', str(distribution),
        ]
        if cooked_dir and (cook_assets_target is not None or Path(cooked_dir).is_dir()):
            emit_cmd += ['--cooked', str(Path(cooked_dir).resolve())]
        if preset_name and (project_dir / 'export_presets.json').is_file():
            emit_cmd += ['--preset', str(preset_name)]
        for t in targets or []:
            emit_cmd += ['--shader-target', str(t)]
        emit_res = subprocess.run(emit_cmd, cwd=str(atool.parent), capture_output=True, text=True)
        if emit_res.returncode != 0:
            (build / (distribution + '.log')).write_text(emit_res.stdout + emit_res.stderr, encoding='utf-8')
            label = 'AssetTool --cook-all --emit-shader-usage' if cook_assets_target is not None else 'AssetTool --emit-shader-usage'
            return '{} failed ({}): {}'.format(label, emit_res.returncode, emit_res.stderr.strip())

        ddc_dir = project_dir / 'cache/shaders'
        ddc_dir.mkdir(parents=True, exist_ok=True)
        cook_cmd = [str(stool), '--ddc', str(ddc_dir), str(usage), str(sources), str(products)]
        cook_res = subprocess.run(cook_cmd, cwd=str(stool.parent), capture_output=True, text=True)
        (build / (distribution + '.log')).write_text(
            emit_res.stdout + emit_res.stderr + cook_res.stdout + cook_res.stderr, encoding='utf-8')
        if cook_res.returncode != 0:
            return 'Project shader cook failed ({}); see {}'.format(cook_res.returncode, build / (distribution + '.log'))

        destination = cooked_shader_dir(project_dir, distribution).resolve()
        if not destination.is_relative_to((project_dir / 'Intermediate/shaders').resolve()):
            return 'Shader product destination escapes project Intermediate/shaders'
        destination.parent.mkdir(parents=True, exist_ok=True)
        if destination.exists():
            shutil.rmtree(destination)
        shutil.copytree(products, destination)
    return ''


def _resolvable_preset_name(project_dir, preset):
    name = preset.get('name') if isinstance(preset, dict) else None
    if name and (Path(project_dir) / 'export_presets.json').is_file():
        try:
            find_preset(project_dir, name)
            return name
        except SystemExit:
            pass
    return None


def prepare_shader_products(engine, project_dir, preset, cook_assets=False, query_result=None, _query_box=None):
    _, descriptor = load_descriptor(project_dir)
    platform = preset.get('platform') or ''
    distribution = preset.get('name') or platform
    preset_name = _resolvable_preset_name(project_dir, preset)
    if preset.get('shaderCachePackaging') == 'none':
        if cook_assets:
            return run_cook(engine, project_dir, preset.get('cookTarget') or platform, preset=None)
        return True
    if query_result is not None:
        query, error = query_result, ''
    else:
        query, error = query_project(
            engine, project_dir,
            preset_name=preset_name,
            target=preset.get('cookTarget') or None,
            platform=platform or None,
            shader_targets=preset.get('shaderTargets') or None,
        )
    if error:
        print(error, file=sys.stderr)
        return False
    if _query_box is not None:
        _query_box[0] = query
    target_info = query.get('target') or {}
    target = target_info.get('canonical') or platform
    targets = target_info.get('shaderTargets') or []
    configs = [Path(p) for p in query.get('resourceConfigs', [])]
    cooked_dir = Path(project_dir) / 'Intermediate/cooked' / target if target else None
    error = cook_project_shaders(engine, project_dir, descriptor, distribution, targets, platform,
                                 cooked_dir=cooked_dir, preset_name=preset_name,
                                 cook_assets_target=target if cook_assets else None,
                                 resource_configs=configs)
    if error:
        print(error, file=sys.stderr)
    return not error


def run_cook(engine, project_dir, platform, preset=None, query_result=None, _query_box=None):
    """Cook into Intermediate/cooked/<cookTarget>/ backed by cache/ddc/v1/ (chained with shader emission when preset is set)."""
    tool = find_asset_tool(engine)
    if tool is None:
        print('Build AssetTool before packaging; a full asset cook is required', file=sys.stderr)
        return False
    project_dir = Path(project_dir).resolve()
    if preset is not None and preset.get('shaderCachePackaging') != 'none':
        if prepare_shader_products is _ORIG_PREPARE_SHADER_PRODUCTS:
            cooked_ok = prepare_shader_products(engine, project_dir, preset, cook_assets=True,
                                                query_result=query_result, _query_box=_query_box)
        else:
            cooked_ok = prepare_shader_products(engine, project_dir, preset, cook_assets=True)
        if not cooked_ok:
            print('Asset/shader cook failed', file=sys.stderr)
            return False
        return True
    target = str((preset.get('cookTarget') or preset.get('platform') or platform) if preset is not None else (platform or '')).strip()
    cmd = [str(tool), '--project', str(project_dir), '--engine', str(Path(engine).resolve()), '--cook-all']
    preset_name = _resolvable_preset_name(project_dir, preset) if preset is not None else None
    if preset_name:
        cmd.extend(['--preset', str(preset_name)])
    if target:
        cmd.extend(['--target', target])
    print('cook: {}'.format(' '.join(cmd)))
    result = subprocess.run(cmd, cwd=str(tool.parent))
    if result.returncode != 0:
        print('AssetTool cook failed (exit {})'.format(result.returncode), file=sys.stderr)
        return False
    return True


def deploy_runtime_resources(engine, project_dir, preset, destination, package_id, development=None, descriptor=None,
                             query_result=None):
    """Delegate staging, closure pruning, chunk packing, and Shipping audit to C++ AssetTool."""
    engine = Path(engine).resolve()
    project_dir = Path(project_dir).resolve()
    destination = Path(destination)
    development = development_preset(preset) if development is None else development
    descriptor = optional_descriptor(project_dir) if descriptor is None else descriptor

    if validate_pkg_preset(preset) is None:
        return False
    dest_resolved = destination.resolve()
    if (dest_resolved == project_dir or dest_resolved in project_dir.parents
            or dest_resolved.is_relative_to(project_dir / 'Intermediate/cooked')):
        print('Package destination must not replace project files or cooked products', file=sys.stderr)
        return False

    runtime_directory = None
    if preset.get('platform') == 'macos' and is_macos_bundle_subdir(destination, 'Resources'):
        if not retire_legacy_macos_resources(destination):
            return False
        runtime_directory = destination.parent / 'MacOS'

    tool = find_asset_tool(engine)
    if tool is None:
        print('Build AssetTool before deploying runtime resources', file=sys.stderr)
        return False

    # Forward --preset when it exists in export_presets.json; only pass CLI roots when no preset was forwarded.
    preset_name = _resolvable_preset_name(project_dir, preset)
    forwarded_preset = preset_name is not None

    platform = preset.get('platform', '')
    if query_result is not None:
        query, error = query_result, ''
    else:
        query, error = query_project(
            engine, project_dir,
            preset_name=preset_name,
            target=preset.get('cookTarget') or None,
            platform=platform or None,
            asset_tool=tool,
        )
    if error:
        print(error, file=sys.stderr)
        return False

    if development:
        configs = [Path(p) for p in query.get('resourceConfigs', [])]
        error = stage_module_sources(configs, destination / 'assets/shaders')
        if error:
            print(error, file=sys.stderr)
            return False
    else:
        strip_development_resources(destination, runtime_directory)

    target = (query.get('target') or {}).get('canonical') or preset.get('cookTarget') or platform
    distribution = preset.get('name') or platform or 'default'
    shader_pkg = str(preset.get('shaderCachePackaging', 'embedded'))
    cooked_dir = project_dir / 'Intermediate/cooked' / target
    shaders_dir = cooked_shader_dir(project_dir, distribution)

    cmd = [
        str(tool.resolve()), 'pack',
        '--project', str(project_dir),
        '--engine', str(engine),
        '--cooked', str(cooked_dir),
        '--out', str(destination),
        '--package-id', str(package_id),
        '--asset-packaging', str(preset.get('assetPackaging', 'loose')),
        '--shader-packaging', shader_pkg,
        '--volume-bytes', str(int(preset.get('assetPackagingVolumeBytes', 0))),
    ]
    if platform:
        cmd += ['--platform', str(platform)]
    if target:
        cmd += ['--target', str(target)]
    if shader_pkg != 'none' and shaders_dir.is_dir() and (shaders_dir / 'distribution.json').is_file():
        cmd += ['--shaders', str(shaders_dir)]

    if forwarded_preset:
        cmd += ['--preset', str(preset['name'])]
    else:
        for world in preset.get('worlds') or []:
            cmd += ['--world', str(world)]
        for extra_root in preset.get('extraRoots') or []:
            cmd += ['--extra-root', str(extra_root)]
    if isinstance(descriptor, dict) and descriptor.get('defaultScene'):
        cmd += ['--default-scene', str(descriptor['defaultScene'])]
    if development:
        cmd.append('--development')

    pack_res = subprocess.run(cmd, cwd=str(tool.parent))
    if pack_res.returncode != 0:
        print('AssetTool pack failed (exit {})'.format(pack_res.returncode), file=sys.stderr)
        return False

    if not development:
        audit_cmd = [str(tool.resolve()), 'audit', '--package', str(destination), '--verify-payloads', '--shipping']
        if shader_pkg == 'none':
            audit_cmd.append('--allow-no-shaders')
        audit_res = subprocess.run(audit_cmd, cwd=str(tool.parent))
        if audit_res.returncode != 0:
            print('AssetTool audit failed (exit {})'.format(audit_res.returncode), file=sys.stderr)
            return False
    return True


def run_cmake_preset(engine, project_dir, platform, build, extra, extra_build, configuration=None):
    native_dir = project_dir / 'native'
    env = os.environ.copy()
    env['SKY_ENGINE_ROOT'] = str(engine)
    args = list(extra)
    if env.get('SKY_3RD_PATH'):
        args.append('-D3RD_PATH=' + env['SKY_3RD_PATH'])
    if configuration is not None:
        args.append('-DCMAKE_BUILD_TYPE=' + configuration)
    configure = ['cmake', '--preset', platform] + args
    print_line('配置: {} (cwd={})'.format(' '.join(configure), native_dir))
    result = subprocess.run(configure, cwd=str(native_dir), env=env)
    if result.returncode != 0:
        raise SystemExit('cmake 配置失败 (exit {})'.format(result.returncode))
    if build:
        build_cmd = ['cmake', '--build', '--preset', platform]
        if configuration is not None:
            build_cmd += ['--config', configuration]
        build_cmd += list(extra_build)
        print_line('构建: {} (cwd={})'.format(' '.join(build_cmd), native_dir))
        result = subprocess.run(build_cmd, cwd=str(native_dir), env=env)
        if result.returncode != 0:
            raise SystemExit('cmake 构建失败 (exit {})'.format(result.returncode))


def cmd_create(args):
    def progress(stage_name):
        if getattr(args, 'progress', False):
            print('[sky-create] ' + stage_name, flush=True)

    engine = Path(args.engine).resolve() if args.engine else REPO_ROOT
    project_dir = Path(args.dir).resolve() / args.name
    if project_dir.exists() and any(project_dir.iterdir()):
        if not args.force:
            raise SystemExit('目标已存在且非空: {} (用 --force 覆盖)'.format(project_dir))

    descriptor = {'name': args.name}
    tokens = base_tokens(descriptor)

    progress('templates')
    instantiate_template(engine / 'engine' / 'templates' / 'game', project_dir, tokens)
    progress('launchers')
    launcher_root = engine / 'engine' / 'templates' / 'launcher'
    for platform in LAUNCHER_PLATFORMS:
        platform_dir = launcher_root / platform
        if platform_dir.is_dir():
            instantiate_template(platform_dir, project_dir / 'native' / platform, tokens)

    progress('directories')
    for sub in ('assets', 'configs', 'cache'):
        (project_dir / sub).mkdir(parents=True, exist_ok=True)

    identifier = tokens['{{PROJECT_NAME}}']
    skyproj = {
        'id': identifier.lower(),
        'name': args.name,
        'engineVersion': '0.1.0',
        'defaultScene': '',
        'settings': {
            'rhi': 'vulkan',
            'versionName': '1.0',
            'versionCode': 1,
        },
        'modules': [identifier + 'Module'],
        'plugins': [],
    }
    progress('descriptor')
    with (project_dir / (args.name + '.skyproj')).open('w', encoding='utf-8') as handle:
        json.dump(skyproj, handle, indent=2)
    print_line('工程: {}'.format(project_dir))
    return 0


def valid_bundle_id(platform, value):
    if not isinstance(value, str) or not value:
        return False
    if platform in ('ios', 'macos'):
        return re.fullmatch(r'[A-Za-z0-9.-]+', value) is not None
    if platform == 'harmonyos':
        return 7 <= len(value) <= 128 and re.fullmatch(
            r'[A-Za-z](?:[A-Za-z0-9_]*[A-Za-z0-9])?(?:\.[A-Za-z0-9](?:[A-Za-z0-9_]*[A-Za-z0-9])?){2,}', value) is not None
    return re.fullmatch(r'[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+', value) is not None


def _resolve(project_arg, preset_name):
    skyproj, descriptor = load_descriptor(project_arg)
    project_dir = skyproj.parent
    preset = find_preset(project_dir, preset_name)
    if validate_pkg_preset(preset) is None:
        return None
    if preset['platform'] in ('android', 'harmonyos', 'ios', 'macos'):
        bundle_id = preset.get('bundleId')
        if not valid_bundle_id(preset['platform'], bundle_id):
            print('Export preset requires a valid {} bundleId; move the install identity from .skyproj to each platform preset.'.format(
                preset['platform']), file=sys.stderr)
            return None
    credentials = load_json(project_dir / 'export_credentials.json', {})
    tokens = build_tokens(descriptor, preset, credentials)
    if preset['platform'] in ('ios', 'macos'):
        versions = apple_export_versions(descriptor, preset)
        if apple_build_configuration(preset) is None or versions is None:
            return None
        tokens['{{VERSION_NAME}}'], tokens['{{VERSION_CODE}}'] = versions
    if preset['platform'] == 'android':
        launchers = list((project_dir / 'native/android/java').rglob('SkyEngineActivity.java'))
        if len(launchers) != 1:
            print('Android export requires exactly one project-owned SkyEngineActivity.java.', file=sys.stderr)
            return None
        declaration = re.search(r'^\s*package\s+([A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)\s*;',
                                launchers[0].read_text(encoding='utf-8'), re.MULTILINE)
        if declaration is None:
            print('Android launcher has no valid Java package declaration.', file=sys.stderr)
            return None
        tokens['{{ANDROID_NAMESPACE}}'] = declaration.group(1)
        tokens['{{ANDROID_NAMESPACE_PATH}}'] = declaration.group(1).replace('.', '/')
    return project_dir, preset, tokens, credentials


def retire_package_artifacts(project_dir, platform):
    output = project_dir / 'build' / platform
    patterns = {
        'android': ('*.apk', 'app/build/outputs/apk/**/*.apk'),
        'harmonyos': ('*.hap', 'entry/build/default/outputs/default/*.hap'),
        'ios': ('*.ipa',),
        'macos': ('*-macos.zip',),
        'windows': (),
        'linux': (),
    }
    for pattern in patterns.get(platform, ()):
        for artifact in output.glob(pattern):
            artifact.unlink()


_ORIG_COLLECT_APPLE_PACKAGE = collect_apple_package
_ORIG_PREPARE_SHADER_PRODUCTS = prepare_shader_products
_ORIG_RUN_COOK = run_cook
_ORIG_DEPLOY_RUNTIME_RESOURCES = deploy_runtime_resources


def _prepare(engine, project_dir, preset, tokens, credentials, build, archive_resources=False):
    platform = preset['platform']
    orientation = preset_orientation(preset)
    query_box = [None]
    if platform in ('android', 'harmonyos'):
        if platform == 'android':
            out_dir = project_dir / 'build/android'
            tokens = dict(tokens)
            tokens['{{ANDROID_ORIENTATION}}'] = ANDROID_ORIENTATIONS[orientation]
            tokens['{{ANDROID_CMAKE_ARGUMENTS}}'] = android_cmake_args(engine, preset)
            instantiate_template(engine / 'engine/templates/ide/android', out_dir, tokens)
            resources = out_dir / 'app/src/main/assets'
        else:
            out_dir = prepare_harmonyos_project(engine, project_dir, preset, tokens, credentials)
            resources = out_dir / 'entry/src/main/resources/rawfile'
        retire_package_artifacts(project_dir, platform)
        cooked_ok = (run_cook(engine, project_dir, platform, preset, _query_box=query_box)
                     if run_cook is _ORIG_RUN_COOK else run_cook(engine, project_dir, platform, preset))
        if not cooked_ok:
            return 1
        pkg_name = tokens.get('{{PROJECT_NAME}}', project_dir.name)
        deployed_ok = (deploy_runtime_resources(engine, project_dir, preset, resources, pkg_name, query_result=query_box[0])
                       if query_box[0] is not None and deploy_runtime_resources is _ORIG_DEPLOY_RUNTIME_RESOURCES
                       else deploy_runtime_resources(engine, project_dir, preset, resources, pkg_name))
        if not deployed_ok:
            return 1
        if build:
            if platform == 'android':
                package_android(out_dir, tokens, preset.get('variant', 'debug'), preset=preset)
            else:
                package_harmonyos(out_dir, preset, tokens)
    elif platform in ('ios', 'macos'):
        if build and preset.get('signing', 'auto') != 'off':
            raise SystemExit('Apple package 要求 signing=off；签名分发请使用 apple-distribute。')
        configuration = apple_build_configuration(preset)
        if configuration is None:
            return 1
        metadata_args = []
        if platform == 'ios':
            metadata_args.append(prepare_ios_orientation(project_dir, preset, tokens))
        elif preset.get('bundle'):
            metadata = prepare_macos_metadata(project_dir, tokens)
            if metadata is None:
                return 1
            metadata_args.append(metadata)
        if not archive_resources:
            retire_package_artifacts(project_dir, platform)
        if build:
            old_app = find_apple_app(project_dir, platform, tokens['{{PROJECT_NAME}}'], required=False,
                                     configuration=configuration)
            if old_app is not None:
                shutil.rmtree(old_app)
        cooked_ok = (run_cook(engine, project_dir, platform, preset, _query_box=query_box)
                     if run_cook is _ORIG_RUN_COOK else run_cook(engine, project_dir, platform, preset))
        if not cooked_ok:
            return 1
        deployment_args = ['-DSKY_APPLE_ARCHIVE_RESOURCES=' + ('ON' if archive_resources else 'OFF')]
        if archive_resources:
            deployment_args += ['-DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED=YES',
                                '-DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED=YES',
                                '-DCODE_SIGNING_ALLOWED=YES', '-DCODE_SIGNING_REQUIRED=YES']
        deployment_args.append('-DSKY_DEPLOY_RUNTIME_RESOURCES=' + ('OFF' if build or archive_resources else 'ON'))
        run_cmake_preset(engine, project_dir, platform, build=build,
                         extra=apple_cmake_args(preset, credentials, tokens['{{APPLICATION_ID}}']) + metadata_args + deployment_args,
                         extra_build=preset.get('extraBuildArgs') or [], configuration=configuration)
        if build:
            versions = (tokens.get('{{VERSION_NAME}}', '1.0'), tokens.get('{{VERSION_CODE}}', '1'))
            collected = (collect_apple_package(engine, project_dir, preset, tokens['{{PROJECT_NAME}}'], versions,
                                               query_result=query_box[0])
                         if query_box[0] is not None and collect_apple_package is _ORIG_COLLECT_APPLE_PACKAGE
                         else collect_apple_package(engine, project_dir, preset, tokens['{{PROJECT_NAME}}'], versions))
            if collected is None:
                return 1
    elif platform in ('windows', 'linux'):
        variant_map = {'debug': 'Debug', 'develop': 'Develop', 'release': 'Release'}
        variant = preset.get('variant')
        if variant is None:
            configuration = None
        elif isinstance(variant, str) and variant in variant_map:
            configuration = variant_map[variant]
        else:
            print('Desktop variant must be debug, develop, or release', file=sys.stderr)
            return 1
        if not run_cook(engine, project_dir, platform, preset):
            return 1
        extra = [
            '-DSKY_MODULE_PACKAGING=' + str(preset.get('packing', 'dynamic')),
            '-DSKY_SHADER_DISTRIBUTION=' + str(preset.get('name') or platform),
        ] + preset_cmake_args(preset)
        extra_build = list(preset.get('extraBuildArgs') or [])
        if not any(arg == '--target' or arg.startswith('--target=') for arg in extra_build):
            extra_build = ['--target', 'Launcher'] + extra_build
        run_cmake_preset(engine, project_dir, platform, build=build,
                         extra=extra, extra_build=extra_build, configuration=configuration)
        if build:
            dev = development_preset(preset)
            bin_dir = project_dir / 'build' / platform / 'bin'
            if configuration is not None and (bin_dir / configuration).is_dir():
                bin_dir = bin_dir / configuration
            elif configuration is None and platform == 'windows' and bin_dir.is_dir():
                candidates = ('Develop', 'Release', 'Debug') if dev else ('Release', 'Develop', 'Debug')
                for cfg in candidates:
                    if (bin_dir / cfg).is_dir():
                        bin_dir = bin_dir / cfg
                        break
            if not bin_dir.is_dir():
                raise SystemExit('Desktop {} build output directory is missing: {}'.format(platform, bin_dir))
            validate_directory_delivery(bin_dir, pkg_mode=is_pkg_mode(preset, dev), shipping=not dev,
                                        label='Desktop ' + platform)
    else:
        raise SystemExit('不支持的平台: {}'.format(platform))


def _run_preset_command(args, build):
    engine = Path(args.engine).resolve() if args.engine else REPO_ROOT
    resolved = _resolve(args.project, args.preset)
    if resolved is None:
        return 1
    project_dir, preset, tokens, credentials = resolved
    return _prepare(engine, project_dir, preset, tokens, credentials, build=build) or 0


def cmd_generate(args):
    return _run_preset_command(args, build=False)


def cmd_package(args):
    return _run_preset_command(args, build=True)


def cmd_cook_shaders(args):
    engine = Path(args.engine).resolve() if args.engine else REPO_ROOT
    project, descriptor = load_descriptor(args.project)
    error = cook_project_shaders(
        engine, project.parent, descriptor, args.distribution, args.target, args.platform,
        cooked_dir=Path(args.cooked).resolve() if getattr(args, 'cooked', None) else None,
        tool=Path(args.tool).resolve() if args.tool else None,
    )
    if error:
        print(error, file=sys.stderr)
        return 1
    return 0


def cmd_stage_shaders(args):
    engine = Path(args.engine).resolve() if args.engine else REPO_ROOT
    project, _ = load_descriptor(args.project)
    query, error = query_project(engine, project.parent)
    if not error:
        configs = [Path(p) for p in query.get('resourceConfigs', [])]
        error = stage_module_sources(configs, Path(args.destination))
    if error:
        print(error, file=sys.stderr)
        return 1
    return 0


def cmd_stage_runtime(args):
    engine = Path(args.engine).resolve() if args.engine else REPO_ROOT
    project, descriptor = load_descriptor(args.project)
    project_dir = project.parent
    preset = find_preset(project_dir, args.distribution)
    if getattr(args, 'xcode_environment', False):
        target = os.environ.get('TARGET_BUILD_DIR', '')
        folder = os.environ.get('UNLOCALIZED_RESOURCES_FOLDER_PATH', '')
        relative = Path(folder)
        if (preset.get('platform') not in ('ios', 'macos') or not target or not Path(target).is_absolute()
                or not folder or relative.is_absolute() or '..' in relative.parts
                or os.environ.get('CONFIGURATION') != apple_build_configuration(preset)):
            print('Apple archive staging requires the selected configuration and Xcode product environment', file=sys.stderr)
            return 1
        destination = Path(target) / relative
        if not destination.resolve().is_relative_to(Path(target).resolve()) or not any(
                path.suffix == '.app' for path in [destination] + list(destination.parents)
                if path.is_relative_to(Path(target))):
            print('Xcode runtime resource destination must belong to its application bundle', file=sys.stderr)
            return 1
        if preset['platform'] == 'macos' and not is_macos_bundle_subdir(destination, 'Resources'):
            print('macOS Xcode resources must use Contents/Resources', file=sys.stderr)
            return 1
    else:
        destination = Path(args.destination)
        if preset.get('platform') == 'macos' and is_macos_bundle_subdir(destination, 'MacOS'):
            destination = destination.parent / 'Resources'
    receipt = Path(args.receipt).resolve() if getattr(args, 'receipt', None) else None
    if receipt is not None:
        if receipt.is_relative_to(destination.resolve()):
            print('Apple resource receipts must remain outside the signed application', file=sys.stderr)
            return 1
        if receipt.exists():
            receipt.unlink()
    manifest = cooked_shader_dir(project_dir, args.distribution) / 'distribution.json'
    if not args.development and preset.get('shaderCachePackaging', 'embedded') != 'none' and not manifest.is_file():
        print('Shader distribution has not been cooked: ' + args.distribution, file=sys.stderr)
        return 1
    if not deploy_runtime_resources(engine, project_dir, preset, destination, project.stem, args.development, descriptor=descriptor):
        return 1
    if receipt is not None:
        files = apple_resource_inventory(destination)
        if files is None:
            return 1
        receipt.parent.mkdir(parents=True, exist_ok=True)
        receipt.write_text(json.dumps({'platform': preset['platform'], 'distribution': args.distribution,
                                       'configuration': apple_build_configuration(preset), 'files': files},
                                      indent=2) + '\n', encoding='utf-8')
    return 0


def main():
    parser = argparse.ArgumentParser(description='SkyEngine 工程工具')
    sub = parser.add_subparsers(dest='command', required=True)

    p_create = sub.add_parser('create', help='从模板创建工程')
    p_create.add_argument('--dir', required=True, help='父目录')
    p_create.add_argument('--name', required=True, help='工程名')
    p_create.add_argument('--progress', action='store_true', help='输出工程创建阶段，供编辑器展示进度')
    p_create.add_argument('--engine', type=str, help='引擎目录（默认仓库根）')
    p_create.add_argument('--force', action='store_true', default=False, help='目标非空时覆盖')
    p_create.set_defaults(func=cmd_create)

    p_shaders = sub.add_parser('cook-shaders', help='Cook one project shader distribution via AssetTool + ShaderCookTool')
    p_shaders.add_argument('-p', '--project', required=True)
    p_shaders.add_argument('--distribution', default='default')
    p_shaders.add_argument('--platform', choices=['windows', 'macos', 'ios', 'android', 'linux', 'harmonyos'], required=True)
    p_shaders.add_argument('--target', choices=['vulkan', 'metal', 'd3d12'], action='append', required=True)
    p_shaders.add_argument('--cooked', help='Optional cooked target directory containing catalog.bin')
    p_shaders.add_argument('--engine')
    p_shaders.add_argument('--tool')
    p_shaders.set_defaults(func=cmd_cook_shaders)

    p_sources = sub.add_parser('stage-shaders', help='Stage the selected project shader source inventory')
    p_sources.add_argument('-p', '--project', required=True)
    p_sources.add_argument('--engine')
    p_sources.add_argument('--destination', required=True)
    p_sources.set_defaults(func=cmd_stage_shaders)

    p_runtime = sub.add_parser('stage-runtime', help='Deploy selected runtime products/configs during native builds')
    p_runtime.add_argument('-p', '--project', required=True)
    p_runtime.add_argument('--engine')
    p_runtime.add_argument('--distribution', required=True)
    destination = p_runtime.add_mutually_exclusive_group(required=True)
    destination.add_argument('--destination')
    destination.add_argument('--xcode-environment', action='store_true', help='Use the current Xcode archive product directory')
    p_runtime.add_argument('--receipt', help='Write a resource inventory outside the application bundle')
    p_runtime.add_argument('--development', action='store_true')
    p_runtime.set_defaults(func=cmd_stage_runtime)

    p_apple = sub.add_parser('apple-distribute', help='Archive, verify and locally export a signed Apple application')
    p_apple.add_argument('-p', '--project', required=True)
    p_apple.add_argument('--preset', required=True)
    p_apple.add_argument('--engine')
    p_apple.add_argument('--export-options', help='External Xcode export-options plist; destination must be export')
    p_apple.add_argument('--archive-only', action='store_true', help='Verify a local signed archive without claiming export')
    p_apple.add_argument('--device', help='Explicit iOS device UDID to install the verified exported application')
    p_apple.add_argument('--launch', action='store_true', help='Launch after explicit iOS device installation')
    p_apple.set_defaults(func=cmd_apple_distribute)

    for name, helptext in (('generate', '按预设生成平台工程'), ('package', '按预设打包')):
        p = sub.add_parser(name, help=helptext)
        p.add_argument('-p', '--project', required=True, help='.skyproj 路径（或工程目录）')
        p.add_argument('--preset', required=True, help='export_presets.json 中的预设名')
        p.add_argument('--engine', type=str, help='引擎目录（默认仓库根）')
        if name == 'generate':
            p.set_defaults(func=cmd_generate)
        else:
            p.set_defaults(func=cmd_package)

    args = parser.parse_args()
    return args.func(args)


if __name__ == '__main__':
    sys.exit(main())
