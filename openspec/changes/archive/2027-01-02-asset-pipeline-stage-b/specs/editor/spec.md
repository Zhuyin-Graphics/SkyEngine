## ADDED Requirements

### Requirement: Direct In-Process C++ Project Shader Staging in `SandboxModule`

`SandboxModule` (`engine/sandbox/module/include/editor/sandbox/SandboxModule.h` / `engine/sandbox/module/src/SandboxModule.cpp`) SHALL expose `static bool StageProjectShaderBundle(const ProjectDescriptor &project, FileSystemPtr &bundle, std::string &error)` and stage project shader bundles directly in-process via `Framework`'s C++ `sky::StageProjectShaderSources(engineRoot, project, root / "assets" / "shaders", error)` without spawning `python`, `package_project.py stage-shaders`, or `AssetTool` subprocesses:
- Engine root discovery SHALL resolve `SKY_ENGINE_ROOT` when set to a valid directory containing `engine/aurora/resources.json` (or an `engine` directory), or otherwise walk up parent directories from `Platform::Get()->GetBundlePath()` (up to 6 levels) looking for `engine/aurora/resources.json`, failing closed with a descriptive diagnostic if no engine root can be located.
- Both CLI project startup (`SandboxModule::Init`) and Hub project opening (`SandboxModule::OpenProject`) SHALL use the same in-process C++ staging path into `<project>/Intermediate/editor-shaders/assets/shaders`, returning a `NativeFileSystem` rooted at `<project>/Intermediate/editor-shaders` without requiring `SKY_PYTHON` or `python/package_project.py` to be present on the host.
- Staging failures SHALL log a clear error and allow the editor to fall back safely to engine shader resources without leaving partial staged outputs in `<project>/Intermediate/editor-shaders/assets/shaders`.

#### Scenario: SandboxModule stages project shaders in-process without Python or subprocesses on CLI startup and Hub open

- **WHEN** `SandboxModule` opens a project declaring `resourceModules` (via CLI `--project` or Hub `OpenProject`) in an environment with no `SKY_PYTHON` / broken Python interpreter and valid `SKY_ENGINE_ROOT`
- **THEN** project shader sources are staged in-process into `<project>/Intermediate/editor-shaders/assets/shaders` with a canonical `shader-sources.json` and merged into `EditorRenderer`, with zero subprocess invocations and clean error fallback if a project shader descriptor is invalid
