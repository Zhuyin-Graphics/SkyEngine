## ADDED Requirements

### Requirement: Plugin-Backed Image Block Compression Registry & DDC Coherence

`AuroraCook.Static` (`engine/aurora/cook`) SHALL decouple LDR texture block compression behind a consumer-owned interface `sky::aurora::cook::IImageBlockEncoder` and cross-DLL singleton `sky::aurora::cook::ImageBlockEncoderRegistry : public sky::Singleton<ImageBlockEncoderRegistry>` declared in `<aurora/cook/image/IImageBlockEncoder.h>`, without linking `ispc_texcomp`, `astc-encoder`, or `bc7enc_rdo` directly:
- `ImageBlockEncodeRequest` SHALL carry `ImageEncode encode`, `Quality quality`, `uint32_t blockSize`, `bool srgb`, `bool hasAlpha`, `const uint8_t *srcPixels`, `uint32_t srcStride`, `uint32_t width`, `uint32_t height`, `uint8_t *dstBlocks`, and `uint32_t dstSize`.
- `IImageBlockEncoder` SHALL expose `GetEncoderId() const` (non-empty stable ASCII identifier), `GetEncoderVersion() const` (monotonic `uint32_t`), `Supports(ImageEncode) const`, and `Encode(const ImageBlockEncodeRequest &, std::string &error) const`.
- `ImageBlockEncoderRegistry` SHALL enforce thread-safe registration and lookup across DLLs:
  - `Register(ImageEncode, std::shared_ptr<IImageBlockEncoder>)` SHALL reject null pointers, `ImageEncode::NONE`, out-of-range `encode >= ImageEncode::END`, encoders where `!Supports(encode)`, and duplicate registrations for an already occupied `encode` slot without mutating existing registrations.
  - `Unregister(ImageEncode, const std::shared_ptr<IImageBlockEncoder> &)` SHALL verify exact owner identity (`ptr` and `owner_before`), return `false` on mismatch or invalid `encode`, and release the retired `shared_ptr` strictly outside the internal mutex.
  - `Acquire(ImageEncode) const` and `HasEncoder(ImageEncode) const` SHALL return `nullptr` / `false` for `NONE`, out-of-range values, or unregistered slots.
  - `ComputeFingerprint(uint32_t baseVersion) const` SHALL return `baseVersion` when no encoders are registered, and when one or more encoders are registered SHALL deterministically hash `baseVersion` together with every registered `(encode, encoderId, encoderVersion)` in ascending `ImageEncode` order (guaranteed non-zero) so adding, removing, replacing, or bumping any encoder changes the fingerprint deterministically.
- `ImageCompressor` SHALL validate payload/format/mip bounds, compute block-aligned dimensions (`extW`, `extH`) with edge-replicated padding when source dimensions are not multiples of the target block size, look up `ImageBlockEncoderRegistry::Get()->Acquire(payload.config.encode)`, and invoke `encoder->Encode(...)`. When no encoder is registered or encoding fails, `ImageCompressor` SHALL fail closed with a clear diagnostic error naming the missing format and plugin switch (`SKY_BUILD_TEXCOMP_BC` / `SKY_BUILD_TEXCOMP_ASTC` or `encode=NONE`), clear output mip bytes/lengths (`data == nullptr`, `dataLength == 0`, `rowPitch == 0`), and never silently fall back to uncompressed `RGBA8`.
- `AuroraImageBuilder::Request()` SHALL reject missing encoders fail-fast before resizing or mip generation for RGBA8 2D compressed requests, SHALL continue preserving non-RGBA8/HDR inputs uncompressed without requiring an LDR block encoder plugin, and `AuroraImageBuilder::GetVersion()` SHALL return `ImageBlockEncoderRegistry::Get()->ComputeFingerprint(2u)` so `AssetDdc` invalidates entries whenever registered encoder backends or versions change.

#### Scenario: Registry enforces validation, cross-slot isolation, safe unregistration, and deterministic DDC fingerprinting

- **WHEN** callers attempt invalid registrations (`nullptr`, `ImageEncode::NONE`, `ImageEncode::END`, unsupported `encode`, or duplicate registration for the same `encode`), concurrent `Acquire`/`ComputeFingerprint` calls alongside `Register`/`Unregister`, and mismatched-owner `Unregister` calls
- **THEN** invalid and duplicate registrations return `false` without altering existing slots, mismatched `Unregister` returns `false`, valid `Unregister` releases the encoder outside the lock and restores the slot for subsequent registration, and `ComputeFingerprint(2u)` changes deterministically across encoder add/replace/version-bump/remove transitions

#### Scenario: ImageCompressor and AuroraImageBuilder delegate padded blocks, fail closed when plugins are absent, and keep HDR uncompressed

- **WHEN** `ImageCompressor` and `AuroraImageBuilder` process RGBA8 2D textures (including non-block-aligned sizes such as `9x9` and `5x3`, multi-mip chains, and alpha images) with a mock encoder registered, with no encoder registered, with an encoder returning failure, and with an `.hdr` float input under a `BC7`/`ASTC` config
- **THEN** registered encoders receive exact edge-replicated block-aligned RGBA8 surfaces and output sizes (`ceil(w/bw)*ceil(h/bh)*blockSize`), missing or failing encoders fail closed with descriptive diagnostics and zeroed output buffers without silently outputting `RGBA8`, and HDR sources succeed uncompressed without requiring any block encoder plugin

### Requirement: Pure-C++ BC7 and ASTC Texture Compression Plugins

Optional builder-only plugins SHALL implement `IImageBlockEncoder` without `ispc_texcomp` or external ISPC compiler dependencies:
- **`plugins/texcomp/bc` (`TexComp.BC.Static` / `TexComp.BC`)**:
  - Public factory `<texcomp/bc/BcBlockEncoder.h>` (`sky::texcomp::CreateBcBlockEncoder()`) SHALL return an `IImageBlockEncoder` backed by pure-C++ `3rdParty::bc7enc_rdo` (`GetEncoderId() == "bc7enc_rdo"`, `GetEncoderVersion() >= 1u`, `Supports(ImageEncode::BC7) == true`, all other `ImageEncode` values `false`).
  - `Encode` SHALL reject non-`BC7` requests, invalid `Quality >= Quality::END`, null pixel/output pointers, zero or non-multiple-of-4 dimensions, `srcStride < width * 4`, or undersized `dstSize < (width / 4) * (height / 4) * 16` without writing out-of-bounds.
  - `Encode` SHALL support all 5 `Quality` levels (`ULTRA_FAST`, `VERY_FAST`, `FAST`, `BASIC`, `SLOW`), perceptual YCbCr weighting for `srgb == true` vs linear weighting for `srgb == false`, alpha preservation when `hasAlpha == true`, thread-safe concurrent invocations, and deterministic bit-exact output across repeated calls on identical input (producing valid hardware BC7 blocks whose decoded RGBA8 output preserves solid colors, smooth gradients, and alpha channels with high PSNR).
  - Module `TexComp.BC` (`REGISTER_MODULE_TAGGED`) SHALL register the BC7 encoder in `Init()` (failing `Init()` if registration fails) and unregister it cleanly in `Shutdown()`.
- **`plugins/texcomp/astc` (`TexComp.ASTC.Static` / `TexComp.ASTC`)**:
  - Public factory `<texcomp/astc/AstcBlockEncoder.h>` (`sky::texcomp::CreateAstcBlockEncoder()`) SHALL return an `IImageBlockEncoder` backed by `3rdParty::astc` (`GetEncoderId() == "astcenc"`, `GetEncoderVersion() >= 1u`, `Supports(ImageEncode::ASTC) == true`, all other `ImageEncode` values `false`), preserving the compile-time `static_assert` on `astcenc_context_alloc`.
  - `Encode` SHALL reject non-`ASTC` requests, `blockSize` outside `{4, 6, 8}`, invalid `Quality >= Quality::END`, null pointers, zero or non-multiple-of-`blockSize` dimensions, `srcStride < width * 4`, or undersized `dstSize < (width / blockSize) * (height / blockSize) * 16`; when `srcStride > width * 4`, `Encode` SHALL repack tightly packed rows before invoking `astcenc_compress_image`.
  - `Encode` SHALL support block sizes `4`, `6`, and `8`, all 5 `Quality` levels, `srgb` vs linear profiles, alpha weighting, and thread-safe concurrent invocations, producing valid 16-byte ASTC blocks.
  - Module `TexComp.ASTC` (`REGISTER_MODULE_TAGGED`) SHALL register the ASTC encoder in `Init()` (failing `Init()` if registration fails) and unregister it cleanly in `Shutdown()`.

#### Scenario: BcBlockEncoder encodes valid high-PSNR BC7 across all quality tiers, sRGB/linear, alpha, non-tight strides, and concurrency

- **WHEN** `CreateBcBlockEncoder()` encodes solid, gradient, and alpha RGBA8 surfaces (including padded strides and multi-block images) across all 5 `Quality` presets and concurrent threads, and the resulting BC7 blocks are decoded via `bc7decomp::unpack_bc7`
- **THEN** encoding succeeds deterministically across threads and repeated calls, decoded RGB/Alpha channels accurately reconstruct the input (high PSNR and alpha fidelity), and all malformed requests fail cleanly with explicit error messages

#### Scenario: AstcBlockEncoder encodes valid ASTC 4x4/6x6/8x8 across quality tiers, padded strides, and module lifecycle

- **WHEN** `CreateAstcBlockEncoder()` encodes RGBA8 surfaces for block sizes 4, 6, and 8 (including non-tight `srcStride`, sRGB/linear, and alpha) and `TexComp.ASTC` runs `Init()`/`Shutdown()` lifecycle cycles
- **THEN** valid 16-byte-per-block ASTC payloads are produced for all supported block sizes and profiles, malformed requests fail cleanly, and module `Init()`/`Shutdown()` cleanly registers and unregisters `ImageEncode::ASTC`
