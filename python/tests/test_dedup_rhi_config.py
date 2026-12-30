"""Blind configuration and build-boundary tests for dedup-aurora-rhi.

Standalone unittest module designed to run directly or merge into
python/tests/test_aurora_configuration.py.
"""

from collections import deque
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


def resolve_repo_root():
    env_root = os.environ.get('SKY_REPO_ROOT')
    if env_root:
        candidate = Path(env_root).resolve()
        if (candidate / 'engine/aurora/rhi').is_dir():
            return candidate
    file_candidate = Path(__file__).resolve().parents[2]
    if (file_candidate / 'engine/aurora/rhi').is_dir():
        return file_candidate
    cwd_candidate = Path.cwd().resolve()
    if (cwd_candidate / 'engine/aurora/rhi').is_dir():
        return cwd_candidate
    return file_candidate


ROOT = resolve_repo_root()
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
    for base in ('engine', 'plugins', 'tools'):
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


class DedupAuroraRhiConfigTest(unittest.TestCase):
    DELETED_RELATIVE_PATHS = (
        'engine/aurora/rhi/interface/include/aurora/rhi/Barrier.h',
        'engine/aurora/rhi/interface/src/Barrier.cpp',
        'engine/aurora/rhi/interface/include/aurora/rhi/Encoder.h',
        'engine/aurora/rhi/common/FrameUploadArena.h',
        'engine/aurora/rhi/common/FrameUploadArena.cpp',
        'engine/aurora/rhi/vulkan/include/VulkanEncoder.h',
        'engine/aurora/rhi/vulkan/src/VulkanEncoder.cpp',
        'engine/aurora/rhi/dx12/include/D3D12Encoder.h',
        'engine/aurora/rhi/dx12/src/D3D12Encoder.cpp',
        'engine/aurora/rhi/metal/include/MetalEncoder.h',
        'engine/aurora/rhi/metal/src/MetalEncoder.mm',
        'engine/aurora/rhi/vulkan/src/rdg/VulkanFramebufferCache.h',
        'engine/aurora/rhi/vulkan/src/rdg/VulkanFramebufferCache.cpp',
    )

    DELETED_BASENAMES = frozenset(Path(rel).name for rel in DELETED_RELATIVE_PATHS)

    def test_retired_direct_mode_and_dead_rhi_files_are_removed(self):
        for rel in self.DELETED_RELATIVE_PATHS:
            with self.subTest(path=rel):
                self.assertFalse((ROOT / rel).exists(), f'Retired RHI file must be deleted: {rel}')

        rhi_root = AURORA / 'rhi'
        self.assertTrue(rhi_root.is_dir(), f'Missing RHI root: {rhi_root}')
        for path in sorted(rhi_root.rglob('*')):
            if path.is_file():
                with self.subTest(found=path.relative_to(ROOT).as_posix()):
                    self.assertNotIn(
                        path.name,
                        self.DELETED_BASENAMES,
                        f'Retired RHI file must not exist anywhere under engine/aurora/rhi: {path.relative_to(ROOT)}',
                    )

        self.assertTrue(
            (rhi_root / 'common/TimelineRingAllocator.h').is_file(),
            'Unified TimelineRingAllocator.h must exist in engine/aurora/rhi/common/',
        )

    def test_production_aurora_files_do_not_include_removed_headers_or_mock_backend(self):
        forbidden_headers = frozenset({
            'Barrier.h',
            'Encoder.h',
            'FrameUploadArena.h',
            'VulkanEncoder.h',
            'D3D12Encoder.h',
            'MetalEncoder.h',
            'VulkanFramebufferCache.h',
            'MockRenderBackend.h',
        })
        for path in sorted(AURORA.rglob('*')):
            if not path.is_file() or path.suffix not in ('.h', '.hpp', '.inl', '.cpp', '.mm'):
                continue
            rel = path.relative_to(AURORA)
            if 'test' in rel.parts or path.name in ('MockRenderBackend.h', 'MockRenderBackend.cpp'):
                continue
            text = path.read_text(encoding='utf-8', errors='replace')
            for inc in INCLUDE.findall(text):
                header_name = Path(inc).name
                with self.subTest(source=path.relative_to(ROOT).as_posix(), include=inc):
                    self.assertNotIn(
                        header_name,
                        forbidden_headers,
                        f'Production file {path.relative_to(ROOT)} must not include {inc}',
                    )

    def test_no_production_target_transitively_links_mock_backend(self):
        targets = collect_repo_cmake_targets(ROOT)

        self.assertIn('Aurora.FrameBackend.Static', targets)
        self.assertIn('Aurora.FrameBackend.Mock.Static', targets)
        self.assertIn(
            'Aurora.FrameBackend.Static',
            targets['Aurora.FrameBackend.Mock.Static']['links'],
            'Aurora.FrameBackend.Mock.Static must link Aurora.FrameBackend.Static',
        )

        required_prod_targets = (
            'Aurora.FrameBackend.Static',
            'Aurora.RHI.Static',
            'Aurora.Core.Static',
            'Aurora.Pipeline.Static',
            'Aurora.Assets.Static',
            'Aurora.Adaptor.Static',
            'Aurora.Metadata',
            'Aurora.Render',
            'Aurora.Vulkan',
            'Aurora.DX12',
            'Aurora.Metal',
        )
        for target_name in required_prod_targets:
            with self.subTest(target=target_name):
                self.assertIn(target_name, targets, f'Expected production target {target_name} to exist')
                direct = targets[target_name]['links']
                closure = transitive_links(targets, target_name)
                rel_file = targets[target_name]['file'].relative_to(ROOT)
                self.assertNotIn(
                    'Aurora.FrameBackend.Mock.Static',
                    direct,
                    f'Production target {target_name} ({rel_file}) directly links Aurora.FrameBackend.Mock.Static',
                )
                self.assertNotIn(
                    'Aurora.FrameBackend.Mock.Static',
                    closure,
                    f'Production target {target_name} ({rel_file}) transitively links Aurora.FrameBackend.Mock.Static',
                )

        # Also guard every non-test library/module/executable across engine/ and plugins/.
        for target_name, meta in sorted(targets.items()):
            if target_name == 'Aurora.FrameBackend.Mock.Static' or 'Test' in target_name or 'Benchmark' in target_name:
                continue
            closure = transitive_links(targets, target_name)
            with self.subTest(all_prod_target=target_name):
                self.assertNotIn(
                    'Aurora.FrameBackend.Mock.Static',
                    closure,
                    f'Non-test target {target_name} ({meta["file"].relative_to(ROOT)}) links Aurora.FrameBackend.Mock.Static',
                )

    @unittest.skipUnless(shutil.which('cmake'), 'CMake is required')
    def test_real_cmake_mock_backend_source_ownership_and_test_gating(self):
        for build_tests in (False, True):
            case_name = 'tests-on' if build_tests else 'tests-off'
            with self.subTest(case=case_name), tempfile.TemporaryDirectory(prefix='sky-dedup-rhi-common-') as temporary:
                root = Path(temporary)
                shutil.copytree(AURORA / 'rhi/common', root / 'engine/aurora/rhi/common')
                (root / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.20)
project(DedupRhiCommonConfig LANGUAGES CXX)
set(ENGINE_ROOT "@ROOT@")
set(3RD_PATH "${CMAKE_CURRENT_SOURCE_DIR}/unused")
include("${ENGINE_ROOT}/cmake/options.cmake")
include("${ENGINE_ROOT}/cmake/functions.cmake")
add_library(Aurora.RHI.Interface INTERFACE)
set(CURRENT_FOLDER "Aurora")
add_subdirectory(engine/aurora/rhi/common)
file(WRITE "${CMAKE_BINARY_DIR}/rhi-common-targets.txt" "")
foreach(target Aurora.FrameBackend.Static Aurora.FrameBackend.Mock.Static)
    if(TARGET ${target})
        get_target_property(kind ${target} TYPE)
        get_target_property(sources ${target} SOURCES)
        get_target_property(links ${target} LINK_LIBRARIES)
        get_target_property(ilinks ${target} INTERFACE_LINK_LIBRARIES)
        file(APPEND "${CMAKE_BINARY_DIR}/rhi-common-targets.txt"
            "${target}|${kind}|${sources}|${links}|${ilinks}\\n")
    endif()
endforeach()
'''.replace('@ROOT@', ROOT.as_posix()), encoding='utf-8')

                result = subprocess.run(
                    ['cmake', '-S', str(root), '-B', str(root / 'build'), f'-DSKY_BUILD_TEST={"ON" if build_tests else "OFF"}'],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    encoding='utf-8',
                    errors='replace',
                    timeout=120,
                )
                self.assertEqual(result.returncode, 0, result.stdout)

                rows = {}
                for line in (root / 'build/rhi-common-targets.txt').read_text(encoding='utf-8').splitlines():
                    if not line:
                        continue
                    parts = line.split('|')
                    rows[parts[0]] = {
                        'kind': parts[1],
                        'sources': {Path(s).name for s in parts[2].split(';') if s},
                        'links': set(parts[3].split(';')) - {'', 'links-NOTFOUND'},
                        'ilinks': set(parts[4].split(';')) - {'', 'ilinks-NOTFOUND'},
                    }

                self.assertIn('Aurora.FrameBackend.Static', rows)
                prod = rows['Aurora.FrameBackend.Static']
                self.assertEqual(prod['kind'], 'STATIC_LIBRARY')
                self.assertNotIn('MockRenderBackend.cpp', prod['sources'])
                self.assertNotIn('MockRenderBackend.h', prod['sources'])
                self.assertNotIn('FrameUploadArena.cpp', prod['sources'])
                self.assertNotIn('FrameUploadArena.h', prod['sources'])

                if build_tests:
                    self.assertIn(
                        'Aurora.FrameBackend.Mock.Static',
                        rows,
                        'Aurora.FrameBackend.Mock.Static must be defined when SKY_BUILD_TEST=ON',
                    )
                    mock = rows['Aurora.FrameBackend.Mock.Static']
                    self.assertEqual(mock['kind'], 'STATIC_LIBRARY')
                    self.assertIn('MockRenderBackend.cpp', mock['sources'])
                    self.assertIn('Aurora.FrameBackend.Static', mock['links'] | mock['ilinks'])
                else:
                    self.assertNotIn(
                        'Aurora.FrameBackend.Mock.Static',
                        rows,
                        'Aurora.FrameBackend.Mock.Static must NOT be defined when SKY_BUILD_TEST=OFF',
                    )


if __name__ == '__main__':
    unittest.main()
