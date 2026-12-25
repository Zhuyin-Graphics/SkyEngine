## Context

This change implements **Phase 1** of the Aurora Render Core reorganization (`refactor/aurora-render-core`), focusing strictly on the RHI-independent shader compilation, variant metadata, code generation, and binary caching foundation before Phase 2 replaces the imperative RHI with `FrameGraph Execution Backend`.

## Goals / Non-Goals

**Goals:**
- Unlock true multi-threaded Slang compilation by eliminating `gCompilerMutex` and replacing the single global module cache with a thread-safe `SlangSessionPool` lending isolated per-worker `SlangWorkerSession`s.
- Split the 1,793-line `ShaderCompilerSlang.cpp` into 5 clean, single-responsibility modules.
- Eliminate redundant Slang compilations for non-default variants (`SKINNED=1`/`INSTANCED=1`) by seeding `BaselineFpCache` on default-variant compilation.
- Retire `ShaderVariantKey` (128-bit packed bitmask) and `ShaderVariantGen` (comment parser), moving `pipeline_variants` to strict JSON (`aurora/config/pipeline_variants.json`).
- Introduce unified `ShaderValueType` while keeping `RgFieldType` as a clean alias during Phase 1-3 migration.
- Fix `kFnv1aBasis`, eliminate `index.bin` duplicate `ShaderCacheKey` serialization (v12), fix O(N^2) `DecodeIndex`, eliminate `SaveIndex` double-decode, and make `ShaderCacheIndexLookup` O(1) for artifact queries.
- Deliver `ShaderMetaTool` (plus testable `ShaderMetaGen` library) generating deterministic, ABI-checked C++ headers directly from Slang reflection.

**Non-Goals:**
- Migrating the 32 existing pass headers away from `SharedShader.h` / `python/shader_headers.py` (scheduled incrementally in Phase 4 per approved Scheme A).
- Changing `IRenderBackend`, `FrameGraph`, or `ShaderResolver` public contract beyond clean O(1) lookup and v12 index format.

## Decisions

### 1. Pool-Owned `SlangWorkerSession`s with Isolated `IGlobalSession`s
- **Decision**: Maintain a deliberately leaked process-wide `SlangSessionPool` alongside `gGlobalSession` that lends `std::unique_ptr<SlangWorkerSession>` instances via RAII (`ScopedSlangWorkerSession`) across a microsecond pool mutex. Each `SlangWorkerSession` owns its own isolated `slang::IGlobalSession` (matching Slang's threading contract that distinct global sessions execute in parallel safely) plus its own bounded `SlangModuleCache` (16 entries) keyed by `(target, environment, sourcePath, SlangSourceContentKey{primary, secondary, size}, variantHash, ...)` without copying full source strings. Only one-time global-session creation, `PinDxcLibraries`, and worker DXC path setup touch `gGlobalSessionMutex`.
- **Rationale**: A single Slang `IGlobalSession` is not thread-safe across concurrent child `ISession`s, and raw `thread_local` COM wrappers risk destroying Slang COM objects after `slang.dll` unloads on Windows. Pool-owned worker sessions with isolated `IGlobalSession`s stay completely lock-free throughout `findProfile` -> `createSession` -> `loadModuleFromSourceString` -> `link` -> `getEntryPointCode` -> `CollectSlangResources` and reuse warm module caches across tasks.

### 2. Seed `BaselineFpCache` on Default-Variant Compile
- **Decision**: When `ShaderCompilerSlang::Compile` compiles a shader whose variant matches the schema defaults (`!probe`), record `ComputeMaterialGroup2Fingerprint(candidate.reflection)` into the thread-safe `BaselineFpCache` (keyed by content fingerprint + observed dep hashes). When a non-default variant compiles (`probe == true`), check `BaselineFpCache` first and only fall back to `ReflectBaselineMaterialFingerprint` on cache miss.
- **Rationale**: Preserves 100% of the strict Group-2 stability invariant (including isolated negative tests that compile only a broken non-default variant) while eliminating 100% of redundant baseline compilations during normal cooking and runtime compilation.

### 3. Strict JSON `pipeline_variants.json` Replacing `pipeline_variants.slang` & `ShaderVariantGen`
- **Decision**: Replace `aurora/config/pipeline_variants.slang` with `aurora/config/pipeline_variants.json` (`{"reservedBits": 16, "variants": [{"key": "...", "type": "bool"|"uint32"|"int32", "width": 1, "default": false|0}]}`). `GlobalVariantLayout::Load` parses it with RapidJSON using strict key allowlisting, unique-key checks, and typed defaults, and `ShaderVariantGen.{h,cpp}` + `ShaderVariantKey` are deleted.
- **Rationale**: `python/module_resources.py` already stages `.json` files inside `assets/shaders/`. Eliminating custom comment parsing and 128-bit bit-packing removes ~450 lines of legacy code while keeping `GlobalVariantLayout` and `ShaderVariantAssembler` strictly aligned with logical typed `ShaderVariantSelection`.

### 4. `ShaderCacheIndex` v12 Deduplication & O(1) Lookup
- **Decision**: Fix `kFnv1aBasis = 14695981039346656037ull`, bump `ShaderCacheIndex::kFormatVersion` to `12`, omit redundant `ShaderCacheKey` + `compileHash` on disk in `EncodeIndex` (reconstructing `key = MakeCacheKeyFromIdentity(identity)` and `compileHash = CompileHash(key)` in `DecodeIndex`), use `std::unordered_map<uint64_t, std::vector<size_t>>` in `DecodeIndex` and `ValidateIndex`, replace `SaveIndex`'s round-trip decode with `ValidateIndex`, and populate per-path `compileHash -> artifactIndex` & `publishedHash -> artifactIndex` maps inside `ShaderCacheIndexLookup::Build`.
- **Rationale**: Every field of `ShaderCacheKey` is deterministically derived from `ShaderStageIdentity`. Removing duplicate serialization nearly halves `index.bin` size and decode work while bringing decode duplicate checks and runtime lookups from O(N^2)/O(N) down to O(1).

### 5. `ShaderMetaTool` Slang-First Generator (Explicit Structs, Strict GPU ABI Whitelist)
- **Decision**: Build `ShaderMetaGen` (in `Aurora.ShaderCompiler.Static`) and `ShaderMetaTool` (CLI tool) using `ShaderCompilerSlang::ReflectBlocks` on SPIR-V target to reflect explicit Slang `struct` + top-level resource declarations (no `ParameterBlock<T>`). Enforce strict portable ABI whitelist:
  - Allowed members: `float`, `int32_t`, `uint32_t`, `Vector2` (`float2`), `Vector4` (`float4`), `Int4` (`int4` -> `std::array<int32_t, 4>`), `Uint4` (`uint4` -> `std::array<uint32_t, 4>`), `Matrix4` (`float4x4`, column-major, stride 16), and 16B-aligned arrays `Vector4[N]` / `Matrix4[N]` (`1 <= N <= 4096`).
  - Explicitly rejected: bare `bool`, bare `float3` / 3-component vectors, scalar or `Vector2` arrays, row-major matrices, nested structs, or `ParameterBlock`.
  - Emits deterministic ASCII-only C++ header with `alignas`, `static_assert(sizeof/offsetof)`, `constexpr` slot descriptors (`{set, binding}`), and `constexpr uint64_t kLayoutFingerprint`, plus `--check` mode for CI drift enforcement.
- **Rationale**: Avoids Metal Argument Buffers while guaranteeing byte-identical C++ <-> SPIR-V/DXIL/MSL uniform structs validated by compiler `static_assert`s.

## Risks / Trade-offs

- **[Risk] Slang internal concurrency edge cases on `createSession` / `findProfile`** -> **Mitigation**: Guard all `gGlobalSession` calls (`createSession`, `findProfile`, `PinDxcLibraries`) with `gGlobalSessionMutex`, keep `ISession` strictly exclusive to one checked-out `SlangWorkerSession` at a time, and stress-test 4-8 concurrent compilation threads across SPIR-V, MSL, and DXIL in `Aurora.ShaderTest`.
- **[Risk] Changing `kFnv1aBasis` invalidates any cached local DDC files on developer machines** -> **Mitigation**: `ShaderCacheIndex::kFormatVersion` bumps `11 -> 12` and `ShaderLocalCache` keys include hashes/producer version; stale entries miss cleanly and rebuild automatically without corruption.
- **[Risk] Removing `ShaderVariantKey` requires updating legacy unit tests in `ShaderVariantTest.cpp`, `GlobalVariantLayoutTest.cpp`, and `ShaderVariantAssemblerTest.cpp`** -> **Mitigation**: Update tests to validate canonical typed `ShaderVariantSelection` / `ShaderVariant` behavior directly (higher coverage, zero 128-bit artificial cap).
