## 1. Modular Parallel `ShaderCompilerSlang` & `SlangSessionPool`

- [x] 1.1 Extract `DxcToolchain.{h,cpp}` and `SpirvPostProcess.{h,cpp}` from `ShaderCompilerSlang.cpp`
- [x] 1.2 Implement `SlangSessionPool.{h,cpp}` with pool-owned per-worker `SlangWorkerSession`s (removing global `gCompilerMutex` from compile/link/reflect), content-hash module LRU (removing full `source` copies), and thread-safe `BaselineFpCache`
- [x] 1.3 Extract `SlangReflectionExtractor.{h,cpp}` (resource/block/vertex/MSL `SubpassInput` extraction and Group-2 fingerprint)
- [x] 1.4 Slim `ShaderCompilerSlang.cpp` into a thin orchestrator and seed `BaselineFpCache` on default-variant compiles to eliminate redundant non-default baseline compilations
- [x] 1.5 Add multi-threaded concurrent compilation stress & determinism tests in `Aurora.ShaderTest`

## 2. Retire `ShaderVariantKey` / `ShaderVariantGen` & Strict JSON `pipeline_variants.json`

- [x] 2.1 Replace `aurora/config/pipeline_variants.slang` with strict JSON `aurora/config/pipeline_variants.json` and update `GlobalVariantLayout::Load` to parse strict JSON (rejecting unknown/duplicate keys and invalid types)
- [x] 2.2 Update all production and test loaders from `pipeline_variants.slang` to `pipeline_variants.json` and delete `ShaderVariantGen.{h,cpp}`
- [x] 2.3 Remove 128-bit `ShaderVariantKey` from `ShaderVariant.{h,cpp}`, `GlobalVariantLayout.{h,cpp}`, `ShaderVariantAssembler.{h,cpp}`, `ShaderTechnique.h`, and update affected unit tests
- [x] 2.4 Define canonical `enum class ShaderValueType : uint8_t` in `ShaderFieldType.h` (keeping `using RgFieldType = ShaderValueType;` alias during migration)

## 3. Streamlined `ShaderCacheIndex` v12, O(1) Lookup & FNV-1a Fix

- [x] 3.1 Fix `kFnv1aBasis` in `ShaderHash.h` to standard 64-bit FNV-1a basis (`14695981039346656037ull`)
- [x] 3.2 Bump `ShaderCacheIndex::kFormatVersion` to `12`, omit duplicate `ShaderCacheKey`/`compileHash` on disk in `ShaderCacheCodec.cpp` (deriving losslessly from `ShaderStageIdentity`), and replace O(N^2) duplicate check in `DecodeIndex` with O(1) hash map
- [x] 3.3 Replace `SaveIndex` encode+decode round trip with direct in-memory `ValidateIndex`, and add per-path O(1) artifact hash indices to `ShaderCacheIndexLookup` wired into `ShaderResolver.cpp` and `ShaderCacheWriter.cpp`
- [x] 3.4 Add unit tests verifying v12 round-trip, deduplicated wire size, O(1) `ShaderCacheIndexLookup` hits/misses, and rejection of v11/corrupt indices

## 4. Slang-Reflection `ShaderMetaTool`

- [x] 4.1 Implement `ShaderMetaGen.{h,cpp}` in `Aurora.ShaderCompiler.Static` reflecting explicit Slang structs and top-level resources, enforcing strict portable GPU struct ABI whitelist (rejecting `bool`, `float3`, scalar/`Vector2` arrays, nested structs), and generating deterministic ASCII-only C++ headers with `alignas`, `static_assert(sizeof/offsetof)`, `constexpr` slot bindings, and `kLayoutFingerprint`
- [x] 4.2 Implement `engine/aurora/shader/tool/ShaderMetaTool.cpp` CLI (with `--check` drift mode) and register `ShaderMetaTool` EXE target in `engine/aurora/shader/CMakeLists.txt` (zero `Aurora.Pipeline.Static` dependency)
- [x] 4.3 Add comprehensive `ShaderMetaGenTest.cpp` tests in `Aurora.ShaderTest` (valid generation, ABI rejection, deterministic output, C++ struct layout verification)

## 5. Verification

- [x] 5.1 Run `openspec validate refactor-aurora-core-phase1-shader-foundation` and `python python/tests/test_cmake_source_ownership.py`
- [x] 5.2 Verify ASCII-only compliance on all touched `.h`/`.cpp` files
- [x] 5.3 Build all affected targets (`ShaderMetaTool`, `ShaderCookTool`, `Aurora.CoreTest`, `Aurora.ShaderTest`, `Aurora.PipelineTest`, `Aurora.AdaptorTest`, `Aurora.CookTest`, `Aurora.Renderer.*`, `Terrain*`, `Vegetation*`, `EditorRenderTest`) and run full CPU + ShaderTargets + GPU verification suites
