## 1. Blind Test Authoring (Isolated Outside Workspace During Implementation)

- [x] 1.1 Author high-density blind unit tests covering `ImageBlockEncoderRegistry` validation, cross-slot isolation, safe unregistration, concurrency, deterministic DDC fingerprinting, `ImageCompressor` padded delegation and fail-closed diagnostics, and `AuroraImageBuilder` fail-fast / HDR passthrough / version invalidation.
- [x] 1.2 Author high-density blind unit tests for `TexComp.BCTest` (`CreateBcBlockEncoder()` + `bc7decomp::unpack_bc7` decoded PSNR/alpha verification across all 5 `Quality` tiers, sRGB/linear, padded strides, invalid inputs, determinism, concurrency, and `TexComp.BC` module lifecycle).
- [x] 1.3 Author high-density blind unit tests for `TexComp.ASTCTest` (`CreateAstcBlockEncoder()` across 4x4/6x6/8x8, all 5 `Quality` tiers, sRGB/linear, alpha, non-tight strides, invalid inputs, concurrency, and `TexComp.ASTC` module lifecycle).
- [x] 1.4 Isolate blind test files outside the workspace before handing specs to the Implementer.

## 2. Third-Party & Build Configuration

- [x] 2.1 Remove `ispc_texcomp` from `cmake/thirdparty.json` and delete `cmake/thirdparty/Findispc_texcomp.cmake`.
- [x] 2.2 Add pinned `bc7enc_rdo` (`b9438627eef73a1157e84201b6fa6eb2ffd6d9f0`) to `cmake/thirdparty.json`, add `cmake/patches/bc7enc_rdo.patch`, add `cmake/thirdparty/Findbc7enc_rdo.cmake`, and add `"bc7enc_rdo"` to `default_exclude` in `cmake/thirdparty_prebuilt.json`.
- [x] 2.3 Register `texcomp-bc` (`SKY_BUILD_TEXCOMP_BC`, default `false`) and `texcomp-astc` (`SKY_BUILD_TEXCOMP_ASTC`, default `false`) in `plugins/plugins.json`, and enforce `NOT SKY_DEVELOP` / mobile disable gating in `cmake/plugin_switches.cmake`.
- [x] 2.4 Register `TexComp.BC` and `TexComp.ASTC` (`roles: ["builder"]`) in `configs/modules.json` and regenerate all five host manifests via `python python/module_manifests.py --generate`.

## 3. Aurora.Cook Block Encoder Abstraction

- [x] 3.1 Add `engine/aurora/cook/image/include/aurora/cook/image/IImageBlockEncoder.h` defining `ImageBlockEncodeRequest`, `IImageBlockEncoder`, and cross-DLL `Singleton<ImageBlockEncoderRegistry>`.
- [x] 3.2 Refactor `engine/aurora/cook/image/src/ImageCompressor.cpp`, `engine/aurora/cook/image/src/AuroraImageBuilder.cpp`, `engine/aurora/cook/image/include/aurora/cook/image/AuroraImageBuilder.h`, and `engine/aurora/cook/CMakeLists.txt` to delegate strictly via `ImageBlockEncoderRegistry`, remove all `ispc_texcomp` / `astc` links and `SKY_COOK_HAS_ISPC_TEXCOMP` macros, enforce fail-closed diagnostics, and expose encoder-aware `AuroraImageBuilder::GetVersion()`.
- [x] 3.3 Update existing `engine/aurora/cook/test/CookPipelineTest.cpp` so `Aurora.CookTest` does not depend on `SKY_COOK_HAS_ISPC_TEXCOMP` or direct `astcenc` linkage.

## 4. Texture Compression Plugins (`plugins/texcomp/bc` & `plugins/texcomp/astc`)

- [x] 4.1 Implement `plugins/texcomp/bc` (`CMakeLists.txt`, `include/texcomp/bc/BcBlockEncoder.h`, `src/BcBlockEncoder.cpp`, `module/BcEncoderModule.cpp`) backed by `3rdParty::bc7enc_rdo` with all 5 `Quality` tiers, sRGB/linear perceptual weighting, alpha fidelity, deterministic multi-row encoding, and `TexComp.BC` module lifecycle.
- [x] 4.2 Implement `plugins/texcomp/astc` (`CMakeLists.txt`, `include/texcomp/astc/AstcBlockEncoder.h`, `src/AstcBlockEncoder.cpp`, `module/AstcEncoderModule.cpp`) backed by `3rdParty::astc` with ABI `static_assert`, 4x4/6x6/8x8 support, non-tight stride repacking, and `TexComp.ASTC` module lifecycle.

## 5. Contract Tests, Docs & Blind Verification

- [x] 5.1 Update `python/tests/test_third_party_prebuilt.py`, `python/tests/test_module_configuration.py`, and `docs/features/asset-pipeline.md`.
- [x] 5.2 Build local `bc7enc_rdo` via `python/third_party.py -p Win32 -t bc7enc_rdo`, stage blind tests into the workspace, verify default-OFF build (`Aurora.CookTest`, `AssetTool`, `SandboxEditor`, Python contracts) and plugins-ON build (`TexComp.BCTest`, `TexComp.ASTCTest`, `Aurora.CookTest`), and iterate cleanly until 100% green.
- [x] 5.3 Run `clang-format --dry-run -Werror`, `module_manifests.py --check`, full Python unittest discovery, and code rule audit (ASCII-only, no `throw`/`try`/`catch`/`dynamic_cast`, include delimiters, comment brevity). (Note: 319/320 Python tests pass; 1 unrelated pre-existing failure in `test_v3_end_to_end_pipeline.py` at `ShaderCookTool` on `water/WaterSurface.slang:VSMain` reported to user.)
