## Context

`Aurora.Cook` (`engine/aurora/cook`) currently implements LDR texture block compression directly inside `ImageCompressor.cpp`:
- BC7 calls Intel's archived `ispc_texcomp` through a private fork (`bluesky013/ISPCTextureCompressor`), custom ISPC compiler build script, runtime `DynamicModule("ispc_texcomp")` loading, and platform `#if defined(SKY_COOK_HAS_ISPC_TEXCOMP)` guards that disable BC7 on Linux and Apple Silicon (`MacOS-arm`).
- ASTC links `3rdParty::astc` (`astc-encoder 5.7.0`) directly into `AuroraCook.Static`.
- CI prebuilt third-party SDK archives (`Zhuyin-Graphics/SkyEngine-3RD`, `v1.0.0`) enforce exact package key verification against `cmake/thirdparty.json` minus `cmake/thirdparty_prebuilt.json`'s `default_exclude`.

Moving BC and ASTC codecs behind a consumer-owned plugin contract allows immediate retirement of `ispc_texcomp`, keeps `Aurora.Cook` free of texture codec third-party dependencies, leaves both codec plugins `OFF` by default so existing four-platform prebuilt SDK archives remain valid immediately, and lets `bc7enc_rdo` (and future ASTC LZ-RDO) roll out cleanly across Windows, Linux, and macOS (x86_64 and arm64).

## Goals / Non-Goals

**Goals:**
- Remove `ispc_texcomp` completely from `cmake/thirdparty.json`, CMake find modules, `Aurora.Cook`, tests, and documentation.
- Define a consumer-owned `IImageBlockEncoder` interface and cross-DLL `Singleton<ImageBlockEncoderRegistry>` in `engine/aurora/cook/image/` (`sky::aurora::cook`).
- Keep shared input validation, block-aligned edge-replication padding, mip output sizing, and fail-closed diagnostics inside `ImageCompressor` and `AuroraImageBuilder`, while folding active encoder identities/versions into `AuroraImageBuilder::GetVersion()` for DDC invalidation.
- Deliver two optional builder-only plugins gated by `SKY_DEVELOP AND NOT SKY_MOBILE`, both defaulting to `OFF` in `plugins/plugins.json`:
  - `plugins/texcomp/bc` (`SKY_BUILD_TEXCOMP_BC`, module `TexComp.BC`, static `bc7enc_rdo` pure C++ backend: `bc7enc.cpp` + `rgbcx.cpp` + `bc7decomp.cpp`, zero ISPC compiler, zero OpenMP).
  - `plugins/texcomp/astc` (`SKY_BUILD_TEXCOMP_ASTC`, module `TexComp.ASTC`, static `3rdParty::astc` backend with ABI `static_assert`).
- Pin `bc7enc_rdo` at an exact upstream commit with `cmake/patches/bc7enc_rdo.patch` and list it in `cmake/thirdparty_prebuilt.json` `default_exclude` until per-platform prebuilt SDK archives are rolled out.

**Non-Goals:**
- Enabling `SKY_BUILD_TEXCOMP_BC` or `SKY_BUILD_TEXCOMP_ASTC` by default in this change, or changing `configs/cook_targets.jsonc` `linux` target before `bc7enc_rdo` prebuilt SDKs are published across platforms.
- Enabling BC7 RDO post-processing, upgrading `astc-encoder` to LZ-RDO, or adding lossless compression to `SKYPGK2` / `SPRD v3` bulk sections (tracked as follow-up work once codec plugins are in place).
- Adding BC1/BC3/BC4/BC5/BC6H `ImageEncode` enum values in this change (the `IImageBlockEncoder` interface and `bc7enc_rdo` package make them straightforward additive extensions).

## Decisions

### 1. Consumer-owned `IImageBlockEncoder` + cross-DLL `Singleton<ImageBlockEncoderRegistry>`
- **Choice**: Place `IImageBlockEncoder.h` in `engine/aurora/cook/image/include/aurora/cook/image/` and inherit `ImageBlockEncoderRegistry` from `sky::Singleton<ImageBlockEncoderRegistry>` (matching `MeshAuthoringCompilerRegistry` and `SceneInterchangeRegistry`).
- **Rationale**: `AuroraCook.Static` is a static library linked into both `Aurora.Cook` and plugin/test binaries. Inheriting `sky::Singleton<T>` anchors the registry in `Environment` so plugins in separate DLLs (`TexComp.BC`, `TexComp.ASTC`) register into the exact same instance queried by `AuroraImageBuilder` and `ImageCompressor`. Retired `shared_ptr<IImageBlockEncoder>` handles are moved out and destroyed strictly after releasing `mutex` to prevent re-entrant deadlocks during shutdown.
- **Alternative rejected**: Keeping `DynamicModule` symbol loading per codec. Rejected because it hides ABI mismatches until runtime, duplicates dynamic module plumbing, and breaks static module packaging (`SKY_MODULE_PACKAGING=static`).

### 2. Two independent two-level plugins (`plugins/texcomp/bc` and `plugins/texcomp/astc`)
- **Choice**: Register `texcomp-bc` (`plugins/texcomp/bc`, `SKY_BUILD_TEXCOMP_BC`, default `false`) and `texcomp-astc` (`plugins/texcomp/astc`, `SKY_BUILD_TEXCOMP_ASTC`, default `false`) in `plugins/plugins.json`, with builder-only modules `TexComp.BC` and `TexComp.ASTC` in `configs/modules.json` (`roles: ["builder"]`, `dependencies: ["Aurora.Cook"]`).
- **Rationale**: Mirrors existing two-level plugin convention (`plugins/pcg/city`), keeps `bc7enc_rdo` and `astc-encoder` third-party dependencies completely isolated so each can be enabled or rolled out per host platform independently, and guarantees zero texture-encoder code enters `modules_game.json`, `modules_asset_audit.json`, or Shipping/mobile targets.
- **Gating**: In `cmake/plugin_switches.cmake`, when `NOT SKY_DEVELOP OR _sky_is_mobile`, force both switches to `OFF` / `_runtime_enabled false` (matching `SKY_BUILD_NETWORK_PLUGIN`), and each plugin's `CMakeLists.txt` skips cleanly if `NOT SKY_DEVELOP OR SKY_MOBILE`.

### 3. `bc7enc_rdo` pure C++ static library (zero ISPC, zero OpenMP)
- **Choice**: Pin `richgel999/bc7enc_rdo` commit `b9438627eef73a1157e84201b6fa6eb2ffd6d9f0` in `cmake/thirdparty.json` for `Win32`, `MacOS-x86`, `MacOS-arm`, and `Linux`. Provide `cmake/patches/bc7enc_rdo.patch` replacing upstream's CLI-only CMakeLists (which requires `-fopenmp` and CMake 2.8) with a CMake 3.16+ static library `bc7enc_rdo` compiling `bc7enc.cpp`, `bc7decomp.cpp`, and `rgbcx.cpp` and installing headers under `include/bc7enc_rdo/`.
- **Rationale**: Pure standard C++ builds cleanly on MSVC, GCC, and AppleClang (x86_64 and arm64) without external compilers or OpenMP runtime DLLs. `BcBlockEncoder` initializes `bc7enc_compress_block_init()` safely once, maps all 5 `Quality` tiers (`ULTRA_FAST`..`SLOW`) to `bc7enc_compress_block_params`, selects perceptual YCbCr weights for sRGB and linear weights for linear maps, honors `hasAlpha`, and encodes 4x4 block rows deterministically with multi-threaded chunking via `Task::Run` / `Core` or bounded workers when block count is large.
- **Alternative rejected**: Keeping ISPC via `bc7e.ispc` or `ISPCTextureCompressor`. Rejected because maintaining an external ISPC compiler toolchain across 4 host OS/arch combinations outweighs marginal offline cook speed differences.

### 4. Fail-closed missing encoder & deterministic DDC fingerprinting
- **Choice**: When `config.IsCompressed()` is true for an RGBA8 2D image and `ImageBlockEncoderRegistry::Get()->Acquire(config.encode)` returns null, both `AuroraImageBuilder::Request()` (before resize/mipgen) and `ImageCompressor::DoWork()` fail closed with an explicit error naming the format and plugin switch (`SKY_BUILD_TEXCOMP_BC` / `SKY_BUILD_TEXCOMP_ASTC` or `encode=NONE`). Non-RGBA8/HDR inputs still pass through uncompressed without requiring an LDR encoder plugin.
- **DDC coherence**: `AuroraImageBuilder::GetVersion()` returns `ImageBlockEncoderRegistry::Get()->ComputeFingerprint(2u)`, mixing base builder version `2u` with FNV-1a 32-bit over all registered `(encode, encoderId, encoderVersion)` sorted by `ImageEncode`. Switching codecs or bumping encoder versions automatically invalidates stale DDC entries.

## Risks / Trade-offs

- **[Risk] Default builds (`SKY_BUILD_TEXCOMP_BC=OFF`, `SKY_BUILD_TEXCOMP_ASTC=OFF`) fail to cook projects using default `cook_targets.jsonc` (`BC7`/`ASTC`)** → Mitigation: Fail-closed error message explicitly instructs enabling `-DSKY_BUILD_TEXCOMP_BC=ON` / `-DSKY_BUILD_TEXCOMP_ASTC=ON` or overriding project `encode` to `NONE`; `run_asset_tool_package_tests.py` already overrides `encode: NONE`, and docs clearly document the plugin switches and rollout sequence.
- **[Risk] `bc7enc_rdo` is in `default_exclude` so CI does not build `TexComp.BC` until prebuilt archives include it** → Mitigation: Build `bc7enc_rdo` locally via `python/third_party.py -p Win32 -t bc7enc_rdo` during verification to run full `TexComp.BCTest` (including `bc7decomp::unpack_bc7` PSNR/alpha verification) and `TexComp.ASTCTest`, while CI verifies both default-OFF builds and CMake/manifest configuration contracts across all platforms.
- **[Risk] `bc7enc_compress_block_init()` global table initialization race if called concurrently from multiple threads** → Mitigation: Guard one-time initialization with a `std::mutex` + `bool` inside `BcBlockEncoder` before any `bc7enc_compress_block` call (pure 3rd-party LUT init, never reflection).

## Migration Plan

1. **Stage 1 (this change)**: Retire `ispc_texcomp`, land `IImageBlockEncoder` + `ImageBlockEncoderRegistry`, deliver `plugins/texcomp/bc` and `plugins/texcomp/astc` (both default `OFF`), update manifests/tests/docs, and merge cleanly with existing `SkyEngine-3RD` v1.0.0 prebuilt archives.
2. **Stage 2**: Publish `bc7enc_rdo` into `SkyEngine-3RD` archives for `Win32`, `Linux`, `MacOS-x86`, and `MacOS-arm`, remove `bc7enc_rdo` from `default_exclude`, enable `SKY_BUILD_TEXCOMP_BC` / `SKY_BUILD_TEXCOMP_ASTC` per platform, and switch `configs/cook_targets.jsonc` `linux` target from `ASTC` to `BC7`.
3. **Stage 3**: Upgrade `astc-encoder` to enable native `ASTCENC_FLG_USE_LZ_RDO` alongside optional `SKYPGK2`/Bulk lossless compression so BC7 RDO and ASTC LZ-RDO shrink installed and packaged footprints.
