"""Check Aurora boundaries using production includes and real CMake target definitions."""

from collections import deque
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
AURORA = ROOT / 'engine/aurora'
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
LINK_KEYWORDS = frozenset({'PUBLIC', 'PRIVATE', 'INTERFACE', 'LINK_PUBLIC', 'LINK_PRIVATE', 'debug', 'optimized', 'general'})
SKY_SECTION_KEYWORDS = frozenset({
    'TARGET', 'STATIC', 'SHARED', 'NO_MEMORY_OVERRIDE', 'WIN32', 'MACOSX_BUNDLE',
    'SOURCES', 'PRIVATE_INC', 'PUBLIC_INC', 'INCS', 'LINK_LIBS', 'PUBLIC_LINK_LIBS',
    'PRIVATE_LINK_LIBS', 'LIBS', 'INSTALL_DIR', 'PUBLIC_DEFS', 'PRIVATE_DEFS',
    'WORKING_DIR', 'LABELS', 'NO_TEST', 'DEPENDENCIES',
})


def strip_cmake_comments(text):
    out_lines = []
    for line in text.splitlines():
        in_quote = False
        escaped = False
        cut = len(line)
        for idx, ch in enumerate(line):
            if escaped:
                escaped = False
                continue
            if ch == '\\' and in_quote:
                escaped = True
                continue
            if ch == '"':
                in_quote = not in_quote
            elif ch == '#' and not in_quote:
                cut = idx
                break
        out_lines.append(line[:cut])
    return '\n'.join(out_lines)


def parse_cmake_commands(text):
    cleaned = strip_cmake_comments(text)
    commands = []
    i = 0
    n = len(cleaned)
    while i < n:
        while i < n and cleaned[i].isspace():
            i += 1
        if i >= n:
            break
        start = i
        while i < n and (cleaned[i].isalnum() or cleaned[i] in '_-'):
            i += 1
        cmd_name = cleaned[start:i]
        while i < n and cleaned[i].isspace():
            i += 1
        if not cmd_name or i >= n or cleaned[i] != '(':
            while i < n and cleaned[i] != '\n':
                i += 1
            continue
        i += 1
        depth = 1
        args = []
        buf = []
        in_quote = False
        escaped = False
        while i < n and depth > 0:
            ch = cleaned[i]
            if escaped:
                buf.append(ch)
                escaped = False
            elif ch == '\\' and in_quote:
                buf.append(ch)
                escaped = True
            elif ch == '"':
                in_quote = not in_quote
            elif not in_quote and ch == '(':
                depth += 1
                buf.append(ch)
            elif not in_quote and ch == ')':
                depth -= 1
                if depth == 0:
                    if buf:
                        args.append(''.join(buf))
                        buf = []
                else:
                    buf.append(ch)
            elif not in_quote and ch.isspace():
                if buf:
                    args.append(''.join(buf))
                    buf = []
            else:
                buf.append(ch)
            i += 1
        commands.append((cmd_name.lower(), args))
    return commands


def normalize_link_token(token):
    token = token.strip()
    if not token or token in LINK_KEYWORDS:
        return []
    m = re.match(r'^\$<[A-Z0-9_]+:([^>]+)>$', token)
    if m:
        token = m.group(1)
    if token.startswith('$') or token.startswith('-'):
        return []
    return [part for part in token.split(';') if part and part not in LINK_KEYWORDS]


def expand_cmake_vars(tokens, env_vars):
    expanded = []
    for tok in tokens:
        m = re.fullmatch(r'\$\{([A-Za-z0-9_]+)\}', tok)
        if m and m.group(1) in env_vars:
            expanded.extend(env_vars[m.group(1)])
        else:
            expanded.append(tok)
    return expanded


def collect_repo_cmake_targets(root):
    targets = {}
    cmake_files = []
    for base in ('engine', 'plugins'):
        base_dir = root / base
        if base_dir.is_dir():
            cmake_files.extend(sorted(base_dir.rglob('CMakeLists.txt')))

    for cmake_file in cmake_files:
        text = cmake_file.read_text(encoding='utf-8', errors='replace')
        local_vars = {}
        for cmd, raw_args in parse_cmake_commands(text):
            if cmd == 'set' and len(raw_args) >= 1:
                local_vars[raw_args[0]] = expand_cmake_vars(raw_args[1:], local_vars)
            elif cmd == 'list' and len(raw_args) >= 3:
                op = raw_args[0].upper()
                var_name = raw_args[1]
                cur = list(local_vars.get(var_name, []))
                vals = expand_cmake_vars(raw_args[2:], local_vars)
                if op == 'APPEND':
                    cur.extend(vals)
                elif op == 'REMOVE_ITEM':
                    cur = [v for v in cur if v not in vals]
                local_vars[var_name] = cur
            elif cmd in ('sky_add_library', 'sky_add_module', 'sky_add_exe'):
                args = expand_cmake_vars(raw_args, local_vars)
                target_name = None
                links = set()
                section = None
                for tok in args:
                    if tok in SKY_SECTION_KEYWORDS:
                        section = tok
                        continue
                    if section == 'TARGET' and target_name is None:
                        target_name = tok
                    elif section in ('LINK_LIBS', 'PUBLIC_LINK_LIBS', 'PRIVATE_LINK_LIBS', 'LIBS'):
                        links.update(normalize_link_token(tok))
                if target_name and not target_name.startswith('$'):
                    entry = targets.setdefault(target_name, {'file': cmake_file, 'links': set(), 'kind': cmd})
                    entry['links'].update(links)
            elif cmd in ('add_library', 'add_executable') and raw_args:
                target_name = raw_args[0]
                if not target_name.startswith('$') and 'ALIAS' not in raw_args[1:3]:
                    targets.setdefault(target_name, {'file': cmake_file, 'links': set(), 'kind': cmd})
            elif cmd == 'target_link_libraries' and len(raw_args) >= 2:
                args = expand_cmake_vars(raw_args, local_vars)
                target_name = args[0]
                if target_name in targets:
                    for tok in args[1:]:
                        targets[target_name]['links'].update(normalize_link_token(tok))
    return targets


def transitive_links(targets, start_target):
    visited = set()
    queue = deque(targets[start_target]['links'])
    while queue:
        dep = queue.popleft()
        if dep in visited:
            continue
        visited.add(dep)
        if dep in targets:
            for nxt in targets[dep]['links']:
                if nxt not in visited:
                    queue.append(nxt)
    return visited


def production_files(layer):
    for directory in ('include', 'src'):
        root = AURORA / layer / directory
        if not root.exists():
            continue
        for path in sorted(root.rglob('*')):
            if path.is_file() and path.suffix in ('.h', '.hpp', '.inl', '.cpp'):
                yield path


class AuroraIncludeBoundaryTest(unittest.TestCase):
    def test_lower_layers_do_not_include_upper_layers_or_plugins(self):
        boundaries = {
            'core': ('framework/', 'aurora/pipeline/', 'aurora/adaptor/', 'aurora/runtime/',
                     'editor/', 'sandbox/', 'plugin/', 'plugins/'),
            'pipeline': ('framework/', 'aurora/adaptor/', 'aurora/runtime/',
                         'editor/', 'sandbox/', 'plugin/', 'plugins/'),
            'world_bridge': ('framework/', 'aurora/pipeline/', 'aurora/adaptor/components/',
                             'aurora/adaptor/assets/', 'aurora/runtime/',
                             'editor/', 'sandbox/', 'plugin/', 'plugins/'),
            'adaptor': ('aurora/runtime/', 'plugin/', 'plugins/'),
        }
        for layer, forbidden in boundaries.items():
            for path in production_files(layer):
                for include in INCLUDE.findall(path.read_text(encoding='utf-8')):
                    with self.subTest(source=path.relative_to(ROOT), include=include):
                        self.assertFalse(include.startswith(forbidden))
                        self.assertNotIn('/runtime/', include)

    def test_world_bridge_interface_exports_only_four_headers(self):
        wb_root = AURORA / 'world_bridge/include'
        headers = sorted(path.relative_to(wb_root).as_posix() for path in wb_root.rglob('*') if path.is_file())
        self.assertEqual(headers, [
            'aurora/adaptor/renderer/ISceneLightInputProvider.h',
            'aurora/adaptor/renderer/ISceneRenderExtensionSource.h',
            'aurora/adaptor/renderer/SceneExtensionSessionHelper.h',
            'aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h',
        ])
        for rel in headers:
            self.assertFalse((AURORA / 'adaptor/include' / rel).exists(), f'Duplicate header in adaptor: {rel}')

    def test_legacy_terrain_and_vegetation_adaptors_removed(self):
        for rel in (
            'plugins/terrain/adaptor/include/terrain/adaptor/TerrainRenderAdaptor.h',
            'plugins/terrain/adaptor/src/TerrainRenderAdaptor.cpp',
            'plugins/terrain/adaptor/test/TerrainRenderAdaptorTest.cpp',
            'plugins/vegetation/adaptor/include/vegetation/adaptor/VegetationAuroraAdaptor.h',
            'plugins/vegetation/adaptor/src/VegetationAuroraAdaptor.cpp',
            'plugins/vegetation/adaptor/test/VegetationAuroraAdaptorTest.cpp',
        ):
            self.assertFalse((ROOT / rel).exists(), f'Legacy adaptor file must be deleted: {rel}')

    def test_pipeline_shader_layouts_remain_private(self):
        private_headers = {path.name for path in (AURORA / 'pipeline/shaders').glob('*.h')}
        self.assertIn('MaterialBlock.h', private_headers)
        self.assertIn('SkinningBatch.h', private_headers)
        self.assertIn('SceneObjectBatch.h', private_headers)
        paths = list(production_files('adaptor'))
        paths.extend((AURORA / 'pipeline/include').rglob('*.h'))
        for path in paths:
            for include in INCLUDE.findall(path.read_text(encoding='utf-8')):
                with self.subTest(source=path.relative_to(ROOT), include=include):
                    self.assertNotIn(Path(include).name, private_headers)
                    self.assertNotIn('pipeline/shaders/', include)

    def test_renderer_host_demoted_to_l2_without_scene_or_shader_contracts(self):
        self.assertFalse((AURORA / 'adaptor/include/aurora/adaptor/renderer/RendererHost.h').exists())
        self.assertFalse((AURORA / 'adaptor/src/renderer/RendererHost.cpp').exists())
        for source in ('core/include/aurora/renderer/RendererHost.h',
                       'core/src/renderer/RendererHost.cpp'):
            text = (AURORA / source).read_text(encoding='utf-8')
            with self.subTest(source=source):
                for symbol in ('RegisterScenePass', 'SceneRenderFeature', 'SceneEnvironmentQuality',
                               'SceneViewSettings', 'ShaderFileSystem', 'ShaderResources'):
                    self.assertNotIn(symbol, text)
                self.assertFalse(any(include.startswith(('framework/', 'aurora/pipeline/', 'aurora/shader/', 'aurora/adaptor/'))
                                     for include in INCLUDE.findall(text)))

    def test_celestial_light_component_does_not_include_direct_light_component(self):
        celestial = ROOT / 'engine/weather/adaptor/render/src/CelestialLightComponent.cpp'
        self.assertTrue(celestial.is_file(), f'Missing {celestial}')
        for inc in INCLUDE.findall(celestial.read_text(encoding='utf-8')):
            self.assertNotIn('DirectLightComponent.h', inc, 'CelestialLightComponent.cpp must not include DirectLightComponent.h')

    def test_global_cmake_transitive_link_closure_enforces_layering_boundaries(self):
        targets = collect_repo_cmake_targets(ROOT)

        def assert_forbids(target_name, forbidden):
            self.assertIn(target_name, targets, f'Expected CMake target {target_name} to exist')
            direct = targets[target_name]['links']
            closure = transitive_links(targets, target_name)
            rel_file = targets[target_name]['file'].relative_to(ROOT)
            for bad in sorted(forbidden):
                self.assertNotIn(bad, direct, f'Target {target_name} ({rel_file}) directly links forbidden {bad}')
                self.assertNotIn(bad, closure, f'Target {target_name} ({rel_file}) transitively links forbidden {bad}; closure={sorted(closure)}')

        for target in (
            'Aurora.WorldBridge.Interface',
            'Terrain',
            'Vegetation',
            'Aurora.ResourceData.Static',
            'Aurora.ShaderSchema.Static',
            'Aurora.Core.Static',
            'Aurora.Pipeline.Static',
            'Water.Render.Static',
            'Weather.Render.Static',
            'Particle.RenderFeature.Static',
            'Terrain.RenderFeature.Static',
            'Vegetation.RenderFeature.Static',
            'UiRenderFeature.Static',
        ):
            with self.subTest(target=target):
                assert_forbids(target, {'Framework', 'Aurora.Adaptor.Static'})

        for target in (
            'Water.Render.Static',
            'Weather.Render.Static',
            'Particle.RenderFeature.Static',
            'Terrain.RenderFeature.Static',
            'Vegetation.RenderFeature.Static',
            'UiRenderFeature.Static',
        ):
            with self.subTest(target=target, forbidden='Aurora.Pipeline.Static'):
                assert_forbids(target, {'Aurora.Pipeline.Static'})

        for target in (
            'Terrain.Adaptor',
            'Terrain.AuroraRender',
            'Vegetation.Adaptor',
            'Vegetation.AuroraRender',
            'Particle.Render.Static',
            'Particle.Render',
            'Weather.RenderAdaptor.Static',
            'Weather.Render',
            'Water.RenderAdaptor.Static',
            'Water.Render',
            'RecastNavigation.Render.Static',
            'JoltPhysics.Render.Static',
        ):
            with self.subTest(target=target):
                assert_forbids(target, {'Aurora.Adaptor.Static'})

        for target in ('Water.RenderAdaptor.Static', 'RecastNavigation.Render.Static'):
            with self.subTest(target=target, required='Aurora.WorldBridge.Interface'):
                self.assertIn(target, targets, f'Expected CMake target {target} to exist')
                self.assertIn('Aurora.WorldBridge.Interface', targets[target]['links'])

        assert_forbids('ShaderCookTool', {'Aurora.Pipeline.Static', 'Aurora.Adaptor.Static'})


@unittest.skipUnless(shutil.which('cmake'), 'CMake is required')
class AuroraConfigurationTest(unittest.TestCase):
    def fixture(self, root):
        for directory in ('core', 'pipeline', 'world_bridge', 'adaptor', 'runtime', 'rhi/test'):
            shutil.copytree(AURORA / directory, root / 'engine/aurora' / directory)
        (root / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.20)
project(AuroraConfiguration LANGUAGES CXX)
set(ENGINE_ROOT "@ROOT@")
set(3RD_PATH "${CMAKE_CURRENT_SOURCE_DIR}/unused")
include("${ENGINE_ROOT}/cmake/options.cmake")
include("${ENGINE_ROOT}/cmake/functions.cmake")
enable_testing()
foreach(dependency Core Framework Content.Assets.Static
        Aurora.RHI.Interface Aurora.RHI.Data.Static Aurora.RHI.Static
        Aurora.FrameBackend.Static Aurora.FrameBackend.Mock.Static Aurora.ShaderCompiler.Static
        Physics.SoftBody.Interface Aurora.Cook)
    add_library(${dependency} INTERFACE)
endforeach()
add_library(3rdParty::rapidjson INTERFACE IMPORTED)
add_library(3rdParty::googletest INTERFACE IMPORTED)
add_subdirectory(engine/aurora/core)
add_subdirectory(engine/aurora/pipeline)
add_subdirectory(engine/aurora/world_bridge)
add_subdirectory(engine/aurora/adaptor)
add_subdirectory(engine/aurora/runtime)
file(WRITE "${CMAKE_BINARY_DIR}/aurora-targets.txt" "")
foreach(target Aurora.Renderer.Interface Aurora.ResourceData.Static Aurora.ShaderSchema.Static Aurora.WorldBridge.Interface
        Aurora.Core.Static Aurora.Pipeline.Static
        Aurora.Assets.Static Aurora.Adaptor.Static Aurora.Metadata Aurora.Render
        Aurora.CoreTest Aurora.PipelineTest Aurora.AdaptorTest
        Aurora.Renderer.ModuleTest Aurora.Renderer.ModuleCpuTest
        Aurora.Renderer.StaticModuleTest Aurora.Renderer.StaticModuleCpuTest)
    if(TARGET ${target})
        get_target_property(kind ${target} TYPE)
        get_target_property(source ${target} SOURCE_DIR)
        get_target_property(links ${target} LINK_LIBRARIES)
        get_target_property(interface_links ${target} INTERFACE_LINK_LIBRARIES)
        get_target_property(includes ${target} INCLUDE_DIRECTORIES)
        get_target_property(public_includes ${target} INTERFACE_INCLUDE_DIRECTORIES)
        get_target_property(definitions ${target} COMPILE_DEFINITIONS)
        file(APPEND "${CMAKE_BINARY_DIR}/aurora-targets.txt"
            "${target}|${kind}|${source}|${links}|${interface_links}|${includes}|${public_includes}|${definitions}\\n")
    endif()
endforeach()
get_property(modules GLOBAL PROPERTY SKY_STATIC_MODULE_TARGETS)
file(WRITE "${CMAKE_BINARY_DIR}/static-modules.txt" "${modules}")
'''.replace('@ROOT@', ROOT.as_posix()), encoding='utf-8')

    def check_targets(self, root, targets, tests, static):
        layers = {
            'Aurora.ResourceData.Static': ('core', {'Core', 'Aurora.Renderer.Interface', 'Aurora.RHI.Interface'}),
            'Aurora.ShaderSchema.Static': ('core', {'Core', 'Aurora.ResourceData.Static', 'Aurora.RHI.Data.Static',
                                                    '3rdParty::rapidjson'}),
            'Aurora.Core.Static': ('core', {'Core', 'Aurora.ResourceData.Static', 'Aurora.ShaderSchema.Static',
                                            'Aurora.RHI.Static', 'Aurora.FrameBackend.Static', '3rdParty::rapidjson'}),
            'Aurora.Pipeline.Static': ('pipeline', {'Core', 'Aurora.RHI.Static', 'Aurora.Core.Static'}),
            'Aurora.Assets.Static': ('adaptor', {'Aurora.ResourceData.Static', 'Aurora.ShaderSchema.Static',
                                                 'Aurora.RHI.Data.Static', 'Framework', 'Core'}),
            'Aurora.Adaptor.Static': ('adaptor', {'Aurora.Assets.Static', 'Aurora.WorldBridge.Interface',
                                                  'Aurora.Renderer.Interface', 'Aurora.Core.Static',
                                                  'Aurora.Pipeline.Static', 'Aurora.RHI.Static', 'Framework', 'Core'}),
            'Aurora.Metadata': ('runtime', {'Aurora.Assets.Static', 'Framework'}),
            'Aurora.Render': ('runtime', {'Aurora.Adaptor.Static', 'Core'}),
        }
        for target, (directory, allowed) in layers.items():
            with self.subTest(target=target):
                self.assertIn(target, targets)
                self.assertTrue(targets[target]['source'].endswith('/engine/aurora/' + directory))
                self.assertEqual(set(targets[target]['links'].split(';')), allowed)
                for include in targets[target]['public_includes'].split(';'):
                    self.assertNotRegex(include, r'/aurora/[^/]+/(src|shaders)(/|$)')
        interface = targets['Aurora.Renderer.Interface']
        self.assertEqual(interface['kind'], 'INTERFACE_LIBRARY')
        self.assertEqual(set(interface['interface_links'].split(';')), {'Core', 'Aurora.RHI.Interface'})
        self.assertNotRegex(interface['public_includes'], r'/aurora/[^/]+/(src|shaders)(/|$)')
        wb = targets['Aurora.WorldBridge.Interface']
        self.assertEqual(wb['kind'], 'INTERFACE_LIBRARY')
        self.assertEqual(set(wb['interface_links'].split(';')), {'Core', 'Aurora.Renderer.Interface'})
        self.assertNotIn('Framework', wb['interface_links'])
        self.assertNotIn('Aurora.Adaptor.Static', wb['interface_links'])
        self.assertIn('/engine/aurora/world_bridge/include', wb['public_includes'])
        self.assertNotIn('/engine/aurora/adaptor/include', wb['public_includes'])
        self.assertNotIn('Aurora.Core.Static', targets['Aurora.Assets.Static']['links'])
        self.assertNotIn('/pipeline/shaders', targets['Aurora.Adaptor.Static']['includes'])
        for target in ('Aurora.CoreTest', 'Aurora.PipelineTest', 'Aurora.AdaptorTest',
                       'Aurora.Renderer.ModuleTest', 'Aurora.Renderer.ModuleCpuTest',
                       'Aurora.Renderer.StaticModuleTest', 'Aurora.Renderer.StaticModuleCpuTest'):
            self.assertEqual(target in targets, tests, target)
        modules = {'Aurora.Metadata', 'Aurora.Render'}
        for target in modules:
            self.assertEqual(targets[target]['kind'], 'STATIC_LIBRARY' if static else 'SHARED_LIBRARY')
            if static:
                self.assertIn('SKY_MODULE_TAG=' + target.replace('.', '_'), targets[target]['definitions'])
        registered = set((root / 'build/static-modules.txt').read_text().split(';')) - {''}
        self.assertEqual(registered, modules if static else set())
        if tests:
            fixture = targets['Aurora.Renderer.StaticModuleTest']
            self.assertIn('SKY_MODULE_TAG=Aurora_Render_Contract', fixture['definitions'])
            if static:
                module_links = set(targets['Aurora.Renderer.ModuleTest']['links'].split(';'))
                self.assertTrue(modules <= module_links)

    def check_source_owners(self, root, tests):
        records = [line.split(' | ', 1) for line in
                   (root / 'build/source-ownership.txt').read_text().splitlines()]
        owners = {path: set(owner.split(';')) for path, owner in records}
        resource_data_sources = {
            'resource/MaterialSchema.cpp', 'resource/MeshBuilder.cpp', 'resource/Skin.cpp',
            'renderer/SceneBloom.cpp', 'renderer/SceneGi.cpp', 'renderer/SceneMedium.cpp',
            'renderer/ScenePostProcessSettings.cpp', 'renderer/SceneTsaa.cpp', 'renderer/SceneViewSettings.cpp',
        }
        shader_schema_sources = {
            'aurora/shader/ShaderRef.cpp', 'aurora/shader/ShaderVariant.cpp',
            'aurora/shader/ShaderSourceBundle.cpp', 'aurora/shader/ShaderCompanion.cpp',
            'aurora/shader/ShaderDistribution.cpp', 'aurora/shader/ShaderCacheCodec.cpp',
            'aurora/shader/ShaderCacheStore.cpp', 'aurora/shader/ShaderFileSystem.cpp',
            'aurora/shader/ShaderUsage.cpp', 'aurora/shader/GlobalVariantLayout.cpp',
        }
        asset_sources = {
            'MeshAsset.cpp', 'SkinAsset.cpp', 'MaterialReflection.cpp',
            'assets/LodGroupAsset.cpp', 'assets/AuroraAssetReflection.cpp',
            'assets/AuroraAssetToolExtensions.cpp',
        }
        expected = {}
        for layer, owner in (('core', 'Aurora.Core.Static'), ('pipeline', 'Aurora.Pipeline.Static'),
                             ('adaptor', 'Aurora.Adaptor.Static')):
            source_root = root / 'engine/aurora' / layer / 'src'
            for path in source_root.rglob('*.cpp'):
                rel = path.relative_to(source_root).as_posix()
                if layer == 'core' and rel in resource_data_sources:
                    actual_owner = 'Aurora.ResourceData.Static'
                elif layer == 'core' and rel in shader_schema_sources:
                    actual_owner = 'Aurora.ShaderSchema.Static'
                elif layer == 'adaptor' and rel in asset_sources:
                    actual_owner = 'Aurora.Assets.Static'
                else:
                    actual_owner = owner
                expected[path] = {actual_owner}
        expected[root / 'engine/aurora/runtime/src/AuroraMetadata.cpp'] = {'Aurora.Metadata'}
        registry_owners = {'Aurora.Render'}
        if tests:
            registry_owners.update({'Aurora.Renderer.StaticModuleTest', 'Aurora.Renderer.StaticModuleCpuTest'})
        expected[root / 'engine/aurora/runtime/src/AuroraRegistry.cpp'] = registry_owners
        self.assertIn(root / 'engine/aurora/pipeline/src/SceneRenderPipeline.cpp', expected)
        self.assertIn(root / 'engine/aurora/core/src/renderer/RendererRuntime.cpp', expected)
        for source, wanted in expected.items():
            path = source.resolve().as_posix()
            with self.subTest(source=source.relative_to(root)):
                self.assertEqual(owners.get(path.lower() if os.name == 'nt' else path), wanted)

    def test_real_target_dependencies_and_source_ownership(self):
        cases = (('dynamic-shipping', False, False, False),
                 ('dynamic-tool-tests', True, True, False),
                 ('static-shipping', False, False, True),
                 ('static-tool-tests', True, True, True))
        for name, develop, tests, static in cases:
            with self.subTest(case=name), tempfile.TemporaryDirectory(prefix='sky-aurora-config-') as temporary:
                root = Path(temporary)
                self.fixture(root)
                options = [f'-DSKY_BUILD_TOOL={"ON" if develop else "OFF"}',
                           f'-DSKY_BUILD_TEST={"ON" if tests else "OFF"}',
                           f'-DSKY_MODULE_PACKAGING={"static" if static else "dynamic"}']
                result = subprocess.run(['cmake', '-S', str(root), '-B', str(root / 'build'), *options],
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        text=True, encoding='utf-8', errors='replace', timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout)
                fields = ('kind', 'source', 'links', 'interface_links', 'includes',
                          'public_includes', 'definitions')
                targets = {row[0]: dict(zip(fields, row[1:])) for row in (
                    line.split('|') for line in (root / 'build/aurora-targets.txt').read_text().splitlines())}
                self.check_targets(root, targets, tests, static)
                self.check_source_owners(root, tests)

    def test_external_render_features_and_plugin_boundaries(self):
        subdirs = (
            'engine/terrain',
            'engine/vegetation',
            'plugins/terrain/adaptor',
            'plugins/vegetation/adaptor',
            'engine/particle/adaptor/render',
            'engine/weather/render',
            'engine/weather/adaptor/render',
            'engine/water/render',
            'engine/water/adaptor/render',
            'plugins/recast/render',
            'engine/sandbox/render',
            'plugins/jolt/render',
            'engine/aurora/shader',
        )
        with tempfile.TemporaryDirectory(prefix='sky-aurora-ext-boundaries-') as temporary:
            root = Path(temporary)
            for rel in subdirs:
                shutil.copytree(ROOT / rel, root / rel)
            (root / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.20)
project(AuroraExternalBoundaries LANGUAGES CXX)
set(ENGINE_ROOT "@ROOT@")
set(3RD_PATH "${CMAKE_CURRENT_SOURCE_DIR}/unused")
set(SKY_BUILD_TOOL ON CACHE BOOL "" FORCE)
set(SKY_BUILD_TEST OFF CACHE BOOL "" FORCE)
set(SKY_BUILD_FREETYPE OFF CACHE BOOL "" FORCE)
include("${ENGINE_ROOT}/cmake/options.cmake")
include("${ENGINE_ROOT}/cmake/functions.cmake")
macro(sky_find_3rd)
endmacro()
foreach(dependency Core Framework Physics EditorCore UI Particle Navigation Weather.Interface Water.Interface
        Aurora.Renderer.Interface Aurora.WorldBridge.Interface
        Aurora.Core.Static Aurora.Pipeline.Static Aurora.Assets.Static Aurora.Adaptor.Static
        Aurora.RHI.Static Aurora.RHI.Data.Static)
    add_library(${dependency} INTERFACE)
endforeach()
add_library(3rdParty::slang INTERFACE IMPORTED)
add_library(3rdParty::dxcompiler INTERFACE IMPORTED)
add_library(3rdParty::spirv_cross INTERFACE IMPORTED)
add_library(3rdParty::rapidjson INTERFACE IMPORTED)
add_subdirectory(engine/terrain)
add_subdirectory(engine/vegetation)
add_subdirectory(plugins/terrain/adaptor)
add_subdirectory(plugins/vegetation/adaptor)
add_subdirectory(engine/particle/adaptor/render)
add_subdirectory(engine/weather/render)
add_subdirectory(engine/weather/adaptor/render)
add_subdirectory(engine/water/render)
add_subdirectory(engine/water/adaptor/render)
add_subdirectory(plugins/recast/render)
add_subdirectory(engine/sandbox/render)
add_subdirectory(plugins/jolt/render)
add_subdirectory(engine/aurora/shader)
file(WRITE "${CMAKE_BINARY_DIR}/ext-targets.txt" "")
foreach(target Terrain Vegetation
        Terrain.RenderFeature.Static Terrain.Adaptor Terrain.AuroraRender
        Vegetation.RenderFeature.Static Vegetation.Adaptor Vegetation.AuroraRender
        Particle.RenderFeature.Static Particle.Render.Static Particle.Render
        Weather.Render.Static Weather.RenderAdaptor.Static Weather.Render
        Water.Render.Static Water.RenderAdaptor.Static Water.Render
        RecastNavigation.Render.Static
        UiRenderFeature.Static
        JoltPhysics.Render.Static
        ShaderCookTool)
    if(TARGET ${target})
        get_target_property(links ${target} LINK_LIBRARIES)
        file(APPEND "${CMAKE_BINARY_DIR}/ext-targets.txt" "${target}|${links}\\n")
    endif()
endforeach()
'''.replace('@ROOT@', ROOT.as_posix()), encoding='utf-8')
            result = subprocess.run(['cmake', '-S', str(root), '-B', str(root / 'build')],
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    text=True, encoding='utf-8', errors='replace', timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout)
            links_by_target = {
                row[0]: set(row[1].split(';')) - {''}
                for row in (line.split('|', 1) for line in (root / 'build/ext-targets.txt').read_text().splitlines())
            }
            expected = {
                'Terrain': {'Core'},
                'Vegetation': {'Core'},
                'Terrain.RenderFeature.Static': {'Terrain', 'Aurora.Core.Static'},
                'Terrain.Adaptor': {'Terrain.RenderFeature.Static', 'Aurora.WorldBridge.Interface', 'Framework'},
                'Terrain.AuroraRender': {'Terrain.Adaptor'},
                'Vegetation.RenderFeature.Static': {'Vegetation', 'Aurora.Core.Static'},
                'Vegetation.Adaptor': {'Vegetation.RenderFeature.Static', 'Aurora.WorldBridge.Interface', 'Framework'},
                'Vegetation.AuroraRender': {'Vegetation.Adaptor'},
                'Particle.RenderFeature.Static': {'Particle', 'Aurora.Core.Static'},
                'Particle.Render.Static': {'Particle.RenderFeature.Static', 'Aurora.WorldBridge.Interface', 'Framework'},
                'Particle.Render': {'Particle.Render.Static'},
                'Weather.Render.Static': {'Weather.Interface', 'Aurora.Core.Static'},
                'Weather.RenderAdaptor.Static': {'Weather.Render.Static', 'Aurora.WorldBridge.Interface', 'Framework'},
                'Weather.Render': {'Weather.RenderAdaptor.Static'},
                'Water.Render.Static': {'Water.Interface', 'Aurora.Core.Static'},
                'Water.RenderAdaptor.Static': {'Water.Render.Static', 'Framework', 'Aurora.WorldBridge.Interface', 'Weather.Interface'},
                'Water.Render': {'Water.RenderAdaptor.Static'},
                'RecastNavigation.Render.Static': {'Navigation', 'Aurora.WorldBridge.Interface', 'Aurora.Core.Static'},
                'UiRenderFeature.Static': {'Core', 'Aurora.Core.Static'},
                'JoltPhysics.Render.Static': {'Physics', 'Framework', 'Aurora.Assets.Static'},
                'ShaderCookTool': {'Aurora.ShaderCompiler.Static', 'Aurora.Core.Static', 'Core'},
            }
            for target, wanted in expected.items():
                with self.subTest(target=target):
                    self.assertIn(target, links_by_target)
                    self.assertEqual(links_by_target[target], wanted)
                    self.assertNotIn('Aurora.Adaptor.Static', links_by_target[target])
            self.assertNotIn('Aurora.Pipeline.Static', links_by_target['ShaderCookTool'])
            for pure_l2 in ('Water.Render.Static', 'Weather.Render.Static',
                            'Particle.RenderFeature.Static', 'Terrain.RenderFeature.Static',
                            'Vegetation.RenderFeature.Static', 'UiRenderFeature.Static'):
                self.assertNotIn('Framework', links_by_target[pure_l2])
                self.assertNotIn('Aurora.Pipeline.Static', links_by_target[pure_l2])
                self.assertNotIn('Aurora.Adaptor.Static', links_by_target[pure_l2])
            for bridge in ('Water.RenderAdaptor.Static', 'RecastNavigation.Render.Static'):
                self.assertIn('Aurora.WorldBridge.Interface', links_by_target[bridge])
                self.assertNotIn('Aurora.Adaptor.Static', links_by_target[bridge])
            for rel in (
                'engine/particle/adaptor/render/include/particle/render/ParticleRenderFeature.h',
                'plugins/terrain/adaptor/include/terrain/adaptor/TerrainRenderFeature.h',
                'plugins/vegetation/adaptor/include/vegetation/adaptor/VegetationRenderFeature.h',
            ):
                header_text = (ROOT / rel).read_text(encoding='utf-8')
                with self.subTest(header=rel):
                    self.assertNotIn('SKY_AURORA_WORLD_BRIDGE', header_text)


if __name__ == '__main__':
    unittest.main()
