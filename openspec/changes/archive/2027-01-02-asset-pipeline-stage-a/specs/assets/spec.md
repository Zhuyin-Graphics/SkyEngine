## ADDED Requirements

### Requirement: Scoped DDC Builder Fingerprinting, Extra Cook-Key Inputs & Pipeline Hardening

`AssetBuilder`, `CookEngine`, `ImageBlockEncoderRegistry`, `AssetIoInternal`, `ExportPresets`, and `AssetTool` shader-usage emission SHALL enforce exact DDC key coherence, VFS-safe bundle traversal, Windows long-path preset reads, and cook-target-aware shader environments:
- **Settings-scoped builder version & extra cook-key bytes**:
  - `AssetBuilder` (`<framework/asset/AssetBuilder.h>`) SHALL provide `virtual uint32_t GetVersionForSettings(const Any &resolvedSettings) const` (defaulting to `GetVersion()`) and `virtual bool AppendExtraCookKeyBytes(const CookConfig &config, const std::string &target, const Any &resolvedSettings, std::vector<uint8_t> &out) const` (defaulting to `true`).
  - `CookEngine::Run` SHALL set `CookKeyInput::builderVersion = builder->GetVersionForSettings(resolvedSettings)` and invoke `builder->AppendExtraCookKeyBytes(cookCfg, target, resolvedSettings, canonicalSettingsBytes)`, failing the source fail-closed if `AppendExtraCookKeyBytes` returns `false`.
- **Per-format image block encoder DDC fingerprinting**:
  - `ImageBlockEncoderRegistry` (`<aurora/cook/image/IImageBlockEncoder.h>`) SHALL expose `uint32_t ComputeFingerprintFor(ImageEncode encode, uint32_t baseVersion) const` returning `baseVersion` when `encode == ImageEncode::NONE`, out of range (`>= ImageEncode::END`), or unregistered, and otherwise deterministically hashing `(baseVersion, encode, encoderId, encoderVersion)` (guaranteed non-zero) without folding unrelated `ImageEncode` slots.
  - `AuroraImageBuilder::GetVersionForSettings(const Any &resolvedSettings) const` SHALL return `ImageBlockEncoderRegistry::Get()->ComputeFingerprintFor(cfg->encode, 2u)` when `resolvedSettings` holds `cook::ImageCookSettings` (falling back to `GetVersion()` otherwise), so loading or changing an ASTC encoder does not invalidate `BC7` or `NONE` DDC keys and vice versa.
- **`SoftBodyBuilder` target & mesh-domain DDC coherence**:
  - `SoftBodyBuilder` (`plugins/softbody/builder`) SHALL override `IsPlatformDependent()` to return `true` and override `AppendExtraCookKeyBytes(...)` to resolve the target's merged `"mesh"` cook domain via `config.ResolveMergedDomainJson(target, "mesh", ...)` and append its canonical bytes to `out` (returning `false` if domain resolution fails), ensuring cross-target or per-target `mesh.defaultMaterial` changes produce distinct DDC CookKeys.
- **VFS-safe bundle file traversal (`ForEachBundleRegularFile`)**:
  - `sky::asset_io::ForEachBundleRegularFile` (`engine/framework/src/asset/AssetIoInternal.h`) SHALL iterate `std::filesystem::recursive_directory_iterator` ONLY when `!fs->GetPath().GetStr().empty()` AND `std::filesystem::is_directory(ToNativeFsPath(root), ec) && !ec`; whenever `GetPath()` is empty OR is not an existing native directory (such as synthetic `MultiFileSystem` or `PackageFileSystem` roots), it SHALL fall through to `fs->ListFiles(files)` (skipping `.bulk_gen` paths).
- **Windows long-path `ExportPresets::Load`**:
  - `ExportPresets::Load(const std::string &path)` (`engine/framework/src/project/ExportPreset.cpp`) SHALL open `path` via `ToNativeFsPath(std::filesystem::path(path))` so >240-character Windows paths round-trip cleanly alongside `ExportPresets::Save`.
- **Custom cook-target & `shader.spirv` wiring in `AssetTool --emit-shader-usage`**:
  - `ShaderUsageEmitOptions` (`tools/asset_tool/ShaderUsageEmitter.h`) SHALL include `std::string target` separate from `std::string platform`, and `tools/asset_tool/main.cpp` SHALL populate `target` when `--target` is passed and `platform` when `--platform` is passed.
  - `ResolveShaderTargets` (`tools/asset_tool/ShaderUsageEmitter.cpp`) SHALL pass `options.target` to `ResolveEffectiveTargetAndShaders(...)` and, when a resolved target is `ShaderTarget::SPIRV` and `resolved.spirv` is non-empty, SHALL parse strict `<major>.<minor>` ASCII digits into `env.profile = "spirv_<major>_<minor>"` and `env.minimumVersion = major * 10000u + minor * 100u` (rejecting malformed values fail-closed) BEFORE applying explicit `preset.shaderEnvironments` overrides.

#### Scenario: Per-format image encoder fingerprinting and SoftBodyBuilder mesh-domain DDC keying stay isolated and accurate

- **WHEN** `ComputeFingerprintFor` and `AuroraImageBuilder::GetVersionForSettings` are queried with `BC7`, `ASTC`, and `NONE` settings while registering/unregistering/replacing `BC7` and `ASTC` encoders, and when `SoftBodyBuilder::AppendExtraCookKeyBytes` runs across targets with different `cook_targets.jsonc` `mesh.defaultMaterial` values
- **THEN** registering or changing an `ASTC` encoder leaves `BC7` and `NONE` fingerprints unchanged, changing a `BC7` encoder changes only the `BC7` fingerprint, `SoftBodyBuilder::IsPlatformDependent()` is `true`, and differing `mesh` domain configs produce distinct `CookEngine` / `AssetDdc` keys

#### Scenario: VFS bundle traversal, long-path ExportPresets, and custom target shader.spirv resolution succeed fail-closed

- **WHEN** `ForEachBundleRegularFile` traverses a `MultiFileSystem` or `PackageFileSystem` with a non-empty synthetic path, `ExportPresets::Load`/`Save` runs on a >260-character path on Windows, and `AssetTool --emit-shader-usage` runs against a custom `cook_targets.jsonc` target declaring `shader.spirv = "1.4"` (and an invalid `"bad"` value)
- **THEN** `ForEachBundleRegularFile` enumerates all virtual files via `ListFiles()` without returning empty, `ExportPresets::Load` succeeds on Windows long paths, and `EmitShaderUsage` emits `profile = "spirv_1_4"` / `minimumVersion = 10400` (overridable by preset `shaderEnvironments`) while failing closed on malformed `shader.spirv`
