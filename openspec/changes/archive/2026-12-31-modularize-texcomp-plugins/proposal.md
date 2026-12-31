## Why

`Aurora.Cook` currently hardcodes BC7 compression through a private fork of Intel's unmaintained `ispc_texcomp` (`DynamicModule` runtime DLL loading, unpinned repo commit, external ISPC compiler toolchain, and Win32/MacOS-x86-only binaries) and links `3rdParty::astc` directly into `AuroraCook.Static`. Because `ispc_texcomp` is unavailable on Linux and Apple Silicon (`MacOS-arm`), BC7 cooking fails on those hosts and forces desktop `linux` targets onto ASTC while every build inherits tight coupling to compression libraries.

## What Changes

- **Remove `ispc_texcomp` completely (**BREAKING** for builds expecting the old runtime DLL)**: delete `ispc_texcomp` from `cmake/thirdparty.json`, remove `cmake/thirdparty/Findispc_texcomp.cmake`, remove `SKY_COOK_HAS_ISPC_TEXCOMP` CMake/C++ guards, and remove `DynamicModule("ispc_texcomp")` loading from `ImageCompressor.cpp`.
- **Decouple block compression in `Aurora.Cook`**: introduce a consumer-owned `IImageBlockEncoder` interface and cross-DLL `Singleton<ImageBlockEncoderRegistry>` under `engine/aurora/cook/image/`, remove direct `3rdParty::astc` and `3rdParty::ispc_texcomp` links from `AuroraCook.Static`, keep shared 2D mip validation/edge-replicated block padding/layout calculation in `ImageCompressor`, fail closed with explicit diagnostic errors when no encoder is registered for a requested `ImageEncode`, and fold active encoder versions into `AuroraImageBuilder::GetVersion()` so DDC invalidates deterministically across encoder changes.
- **Extract BC and ASTC encoders into optional builder-only plugins (disabled by default)**:
  - `plugins/texcomp/bc` (`SKY_BUILD_TEXCOMP_BC`, default `OFF` in `plugins/plugins.json`, module `TexComp.BC`, `roles: ["builder"]`, gated by `SKY_DEVELOP AND NOT SKY_MOBILE`): pure C++ static `bc7enc_rdo` backend (`bc7enc.cpp` + `rgbcx.cpp` + `bc7decomp.cpp`, pinned commit via `cmake/thirdparty.json` + `cmake/patches/bc7enc_rdo.patch`, excluded from default `thirdparty_prebuilt.json` SDK until staged per platform) implementing `ImageEncode::BC7` with block-row parallel compression and all 5 `Quality` tiers plus sRGB/linear perceptual weighting and alpha fidelity.
  - `plugins/texcomp/astc` (`SKY_BUILD_TEXCOMP_ASTC`, default `OFF` in `plugins/plugins.json`, module `TexComp.ASTC`, `roles: ["builder"]`, gated by `SKY_DEVELOP AND NOT SKY_MOBILE`): wraps existing `3rdParty::astc` (`astc-encoder 5.7.0`) implementing `ImageEncode::ASTC` (`4x4`, `6x6`, `8x8`) with ABI `static_assert` guard and future hook readiness for ARM `astc-encoder` native LZ-RDO.
- **Update manifests, tests, and documentation**: regenerate all 5 host manifests via `python/module_manifests.py --generate`, update `python/tests/test_third_party_prebuilt.py` and `python/tests/test_module_configuration.py`, split `Aurora.CookTest` to test the registry/fail-closed/padding/DDC contract with mock encoders while moving real codec quality (decoded PSNR/alpha/block-size) tests into `TexComp.BCTest` and `TexComp.ASTCTest`, and update `docs/features/asset-pipeline.md`.

## Capabilities

### New Capabilities

_(None — all requirements extend existing canonical SkyEngine domains.)_

### Modified Capabilities

- `assets`: Decouple `Aurora.Cook` image block compression behind `IImageBlockEncoder` and cross-DLL `ImageBlockEncoderRegistry`, enforce fail-closed reporting when a requested encoder plugin is absent, and incorporate registered encoder fingerprints into `AuroraImageBuilder::GetVersion()` for DDC coherence.
- `build`: Retire `ispc_texcomp`, register pinned pure-C++ `bc7enc_rdo` (in `thirdparty.json` and `thirdparty_prebuilt.json` `default_exclude`), and add optional `SKY_DEVELOP`-only desktop builder plugins `plugins/texcomp/bc` (`SKY_BUILD_TEXCOMP_BC`, default `OFF`) and `plugins/texcomp/astc` (`SKY_BUILD_TEXCOMP_ASTC`, default `OFF`) with declarative `configs/modules.json` builder registration.

## Impact

- **Engine**: `engine/aurora/cook/{CMakeLists.txt,image/include/aurora/cook/image/*,image/src/*,test/*}`
- **Plugins**: new `plugins/texcomp/bc/*`, `plugins/texcomp/astc/*`, updated `plugins/plugins.json`
- **Build & Third-Party**: `cmake/thirdparty.json`, `cmake/thirdparty_prebuilt.json`, `cmake/patches/bc7enc_rdo.patch`, `cmake/thirdparty/Findbc7enc_rdo.cmake`, removed `cmake/thirdparty/Findispc_texcomp.cmake`, `configs/modules.json` + 5 generated manifests
- **Tests & Docs**: `python/tests/test_third_party_prebuilt.py`, `python/tests/test_module_configuration.py`, `python/tests/test_develop_configuration.py`, `docs/features/asset-pipeline.md`
