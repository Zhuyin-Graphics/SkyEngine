## Why

Phase 0 cleared dead scaffolding, empty `SHADOWS`/`IBL` variant bloat, and CMake layering violations, leaving the pure shader compilation and caching subsystem ready for its Phase 1 structural overhaul:
- `ShaderCompilerSlang.cpp` (1,793 lines) serializes all compilations behind a single global `gCompilerMutex`, stores full source string copies inside its session and baseline caches, and fails to seed `BaselineFpCache` during default-variant compilation (causing every subsequent non-default variant like `SKINNED=1`/`INSTANCED=1` to trigger a redundant Slang compile).
- `ShaderHash.h` uses a truncated FNV-1a offset basis (`1469598103934665603ull`, missing the trailing `7`), `ShaderCacheCodec` serializes duplicate `ShaderCacheKey` + `ShaderStageIdentity` payloads for every artifact and validates duplicates in O(N^2), `SaveIndex` performs a redundant encode-then-full-decode round trip, and `ShaderCacheIndexLookup` linearly scans per-path artifacts.
- `GlobalVariantLayout` still parses `@variant` comment blocks from `pipeline_variants.slang` via `ShaderVariantGen` and carries the legacy 128-bit `ShaderVariantKey` bit-packing helper that zero production runtime paths consume.
- Authoring new shared GPU layouts still relies on nested `AURORA_SHADER_PASS` X-Macros and `python/shader_headers.py` regex parsing instead of Slang reflection-driven C++ code generation with strict portable ABI validation.

## What Changes

- **Modular lock-free parallel `ShaderCompilerSlang` + `SlangSessionPool`**:
  - Split `ShaderCompilerSlang.cpp` (1,793 lines) into 5 focused units under `engine/aurora/shader/src/`: `DxcToolchain.{h,cpp}`, `SpirvPostProcess.{h,cpp}`, `SlangSessionPool.{h,cpp}`, `SlangReflectionExtractor.{h,cpp}`, and thin orchestrator `ShaderCompilerSlang.cpp`.
  - Remove global `gCompilerMutex` from compilation, linking, code generation, and reflection; lend isolated per-worker `SlangWorkerSession`s from `SlangSessionPool` (locking `gGlobalSessionMutex` only for one-time init, DXC pinning, and `createSession`/`findProfile`), and replace full `std::string source` cache keys with collision-resistant content hashes `{hash, size, secondaryHash}`.
  - Seed thread-safe `BaselineFpCache` whenever a default-variant compile succeeds so subsequent non-default variants (`SKINNED=1`, `INSTANCED=1`, etc.) verify Group-2 ABI stability in O(1) without a redundant Slang compilation.
- **Retire 128-bit `ShaderVariantKey` & `ShaderVariantGen`; migrate `pipeline_variants` to strict JSON**:
  - Replace `engine/aurora/assets/shaders/aurora/config/pipeline_variants.slang` with strict JSON `engine/aurora/assets/shaders/aurora/config/pipeline_variants.json` and parse it directly in `GlobalVariantLayout::Load` (rejecting unknown keys, duplicate keys, invalid types/widths, or reserved-budget overflow).
  - Delete `ShaderVariantKey` and `ShaderVariantGen.{h,cpp}`; canonical typed `ShaderVariant` / `ShaderVariantSelection` is now the single variant representation.
  - Introduce unified `enum class ShaderValueType : uint8_t` in `ShaderFieldType.h` (aliasing `RgFieldType = ShaderValueType` for seamless migration of existing Material assets).
- **Streamlined `ShaderCacheIndex` v12, O(1) lookup & standard FNV-1a**:
  - Fix `kFnv1aBasis` in `ShaderHash.h` to the standard 64-bit FNV-1a offset basis (`14695981039346656037ull`).
  - Bump `ShaderCacheIndex::kFormatVersion` to `12`: serialize only `ShaderStageIdentity` per artifact record (reconstructing `ShaderCacheKey` and `compileHash` losslessly on `DecodeIndex`), replace O(N^2) duplicate checking in `DecodeIndex` with O(1) hash lookup, validate `ShaderCacheIndex` directly in memory in `SaveIndex` without round-trip decoding, and add per-path O(1) artifact hash indices to `ShaderCacheIndexLookup`.
- **Deliver Slang-reflection `ShaderMetaTool` with strict GPU Struct ABI whitelist**:
  - Implement `ShaderMetaGen.{h,cpp}` (library API in `Aurora.ShaderCompiler.Static`) and `ShaderMetaTool` (offline EXE in `engine/aurora/shader/CMakeLists.txt`, zero `Aurora.Pipeline.Static` dependency).
  - Reflect explicit Slang structs and top-level resource bindings (no `ParameterBlock<T>`, keeping Metal direct argument bindings zero-overhead), enforce the strict portable GPU struct ABI whitelist (allowing `float`, `int32_t`, `uint32_t`, `Vector2`, `Vector4`, `Int4`/`Uint4`, column-major `Matrix4`, and 16B-aligned `Vector4[N]`/`Matrix4[N]`; rejecting bare `bool`, bare `float3`, scalar/`Vector2` arrays, and nested structs), and emit deterministic ASCII-only C++ layout headers with `alignas`, `static_assert(sizeof/offsetof)`, `constexpr` slot bindings, and `kLayoutFingerprint` (plus `--check` CI drift mode).

## Capabilities

### New Capabilities
<!-- None; all changes extend the existing aurora-rhi domain specification. -->

### Modified Capabilities
- `aurora-rhi`: Lock-free parallel `SlangSessionPool` compilation without `gCompilerMutex`, default-variant `BaselineFpCache` seeding, 5-module `ShaderCompilerSlang` decomposition, strict JSON `pipeline_variants.json` replacing `ShaderVariantGen` and 128-bit `ShaderVariantKey`, unified `ShaderValueType`, `ShaderMetaTool` reflection-based C++ layout generation with strict GPU ABI whitelist, standard 64-bit FNV-1a basis, and deduplicated O(1) `ShaderCacheIndex` v12.

## Impact

- **Affected targets**: `Aurora.Core.Static`, `Aurora.ShaderCompiler.Static`, `ShaderCookTool`, `ShaderMetaTool` (new offline EXE), `Aurora.Pipeline.Static`, `Aurora.Adaptor.Static`, and test suites `Aurora.CoreTest`, `Aurora.ShaderTest`, `Aurora.PipelineTest`, `Aurora.AdaptorTest`.
- **Cache format bump**: `ShaderCacheIndex::kFormatVersion` bumps from `11` to `12` alongside the standard FNV-1a basis fix; existing dev DDC entries automatically miss and rebuild transparently, and packaged `PRODUCTS` caches fail closed if stale until recooked.
- **No RHI or Pipeline runtime behavior change**: Existing 32 shared pass headers remain intact under `SharedShader.h` and migrate incrementally in Phase 4 (approved Scheme A).
