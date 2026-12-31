//
// Blind specification tests for IImageBlockEncoder, ImageBlockEncoderRegistry,
// ImageCompressor, and AuroraImageBuilder without third-party codec linkage.
//

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/cook/image/AuroraImageBuilder.h>
#include <aurora/cook/image/IImageBlockEncoder.h>
#include <aurora/cook/image/ImageBuildConfig.h>
#include <aurora/cook/image/ImageCompressor.h>
#include <aurora/cook/image/ImageCookSettings.h>
#include <aurora/cook/image/ImageProcess.h>
#include <aurora/cook/image/ImageTypes.h>
#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/serialization/Any.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::cook;

namespace {

    using EncoderIdReturn = decltype(std::declval<const IImageBlockEncoder &>().GetEncoderId());

    std::string_view ToStringView(EncoderIdReturn value)
    {
        if constexpr (std::is_same_v<EncoderIdReturn, const char *>) {
            return value != nullptr ? std::string_view(value) : std::string_view{};
        } else {
            return std::string_view(value);
        }
    }

    struct RecordedEncodeCall {
        ImageEncode          encode    = ImageEncode::NONE;
        Quality              quality   = Quality::FAST;
        uint32_t             blockSize = 0;
        bool                 srgb      = false;
        bool                 hasAlpha  = false;
        uint32_t             srcStride = 0;
        uint32_t             width     = 0;
        uint32_t             height    = 0;
        uint32_t             dstSize   = 0;
        std::vector<uint8_t> srcCopy;
    };

    class MockBlockEncoder final : public IImageBlockEncoder {
    public:
        MockBlockEncoder(std::string inId, uint32_t inVersion, bool inSupportBc7, bool inSupportAstc, bool inSupportInvalid = false)
            : id(std::move(inId)), version(inVersion), supportBc7(inSupportBc7), supportAstc(inSupportAstc), supportInvalid(inSupportInvalid)
        {
        }

        EncoderIdReturn GetEncoderId() const override
        {
            if constexpr (std::is_same_v<EncoderIdReturn, const char *>) {
                return id.c_str();
            } else {
                return id;
            }
        }

        uint32_t GetEncoderVersion() const override
        {
            return version;
        }

        bool Supports(ImageEncode encode) const override
        {
            if (encode == ImageEncode::BC7) {
                return supportBc7;
            }
            if (encode == ImageEncode::ASTC) {
                return supportAstc;
            }
            return supportInvalid;
        }

        bool Encode(const ImageBlockEncodeRequest &request, std::string &error) const override
        {
            const uint32_t callIndex = callCount.fetch_add(1u, std::memory_order_acq_rel);

            if (captureRequests) {
                RecordedEncodeCall record;
                record.encode    = request.encode;
                record.quality   = request.quality;
                record.blockSize = request.blockSize;
                record.srgb      = request.srgb;
                record.hasAlpha  = request.hasAlpha;
                record.srcStride = request.srcStride;
                record.width     = request.width;
                record.height    = request.height;
                record.dstSize   = request.dstSize;
                if (request.srcPixels != nullptr && request.srcStride > 0u && request.height > 0u) {
                    const size_t totalBytes = static_cast<size_t>(request.srcStride) * static_cast<size_t>(request.height);
                    record.srcCopy.assign(request.srcPixels, request.srcPixels + totalBytes);
                }
                const std::lock_guard lock(captureMutex);
                calls.push_back(std::move(record));
            }

            if (failOnCallIndex >= 0 && static_cast<int32_t>(callIndex) == failOnCallIndex) {
                if (request.dstBlocks != nullptr && request.dstSize > 0u) {
                    // Dirty destination bytes to verify caller clears output on failure.
                    std::memset(request.dstBlocks, 0xCC, request.dstSize);
                }
                error = failMessage;
                return false;
            }

            if (shouldFail) {
                if (request.dstBlocks != nullptr && request.dstSize > 0u) {
                    std::memset(request.dstBlocks, 0xEE, request.dstSize);
                }
                error = failMessage;
                return false;
            }

            if (request.encode == ImageEncode::ASTC && request.blockSize != 4u && request.blockSize != 6u && request.blockSize != 8u) {
                error = "mock: invalid ASTC block size";
                return false;
            }

            if (request.dstBlocks == nullptr || request.dstSize == 0u) {
                error = "mock: invalid destination buffer";
                return false;
            }

            for (uint32_t i = 0; i < request.dstSize; ++i) {
                request.dstBlocks[i] = static_cast<uint8_t>((outputSeed + callIndex * 29u + i * 7u) & 0xFFu);
            }
            return true;
        }

        std::vector<RecordedEncodeCall> SnapshotCalls() const
        {
            const std::lock_guard lock(captureMutex);
            return calls;
        }

        std::string                             id;
        uint32_t                                version         = 1u;
        bool                                    supportBc7      = false;
        bool                                    supportAstc     = false;
        bool                                    supportInvalid  = false;
        bool                                    captureRequests = true;
        bool                                    shouldFail      = false;
        int32_t                                 failOnCallIndex = -1;
        std::string                             failMessage     = "mock encoder failure";
        uint8_t                                 outputSeed      = 0x31u;
        mutable std::atomic<uint32_t>           callCount{0u};
        mutable std::mutex                      captureMutex;
        mutable std::vector<RecordedEncodeCall> calls;
    };

    class ScopedEncoderRegistration {
    public:
        ScopedEncoderRegistration(ImageEncode inEncode, std::shared_ptr<IImageBlockEncoder> inEncoder)
            : encode(inEncode), encoder(std::move(inEncoder))
        {
            registered = ImageBlockEncoderRegistry::Get()->Register(encode, encoder);
        }

        ~ScopedEncoderRegistration()
        {
            Reset();
        }

        ScopedEncoderRegistration(const ScopedEncoderRegistration &)            = delete;
        ScopedEncoderRegistration &operator=(const ScopedEncoderRegistration &) = delete;

        bool IsRegistered() const
        {
            return registered;
        }

        bool Reset()
        {
            if (!registered) {
                return false;
            }
            registered = false;
            return ImageBlockEncoderRegistry::Get()->Unregister(encode, encoder);
        }

    private:
        ImageEncode                         encode = ImageEncode::NONE;
        std::shared_ptr<IImageBlockEncoder> encoder;
        bool                                registered = false;
    };

    ImageObjectPtr MakePatternRgba8(uint32_t width, uint32_t height, bool withAlpha = false)
    {
        auto image = ImageObject::CreateImage2D(width, height, PixelFormat::RGBA8_UNORM);
        image->FillMip0();
        uint8_t *dst = image->mips[0].data.get();
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const size_t idx = static_cast<size_t>(y * width + x) * 4u;
                dst[idx + 0u]    = static_cast<uint8_t>((17u + x * 19u) & 0xFFu);
                dst[idx + 1u]    = static_cast<uint8_t>((31u + y * 23u) & 0xFFu);
                dst[idx + 2u]    = static_cast<uint8_t>((53u + x * 7u + y * 11u) & 0xFFu);
                dst[idx + 3u]    = withAlpha ? static_cast<uint8_t>((40u + (x * 13u + y * 17u) % 200u) & 0xFFu) : 255u;
            }
        }
        return image;
    }

    void PrepopulateOutputMip(ImageMipData &mip)
    {
        mip.width      = 4u;
        mip.height     = 4u;
        mip.depth      = 1u;
        mip.rowPitch   = 16u;
        mip.dataLength = 16u;
        mip.data       = std::make_unique<uint8_t[]>(16u);
        std::memset(mip.data.get(), 0x7Au, 16u);
    }

    void AppendBe32(std::vector<uint8_t> &out, uint32_t value)
    {
        out.push_back(static_cast<uint8_t>((value >> 24u) & 0xFFu));
        out.push_back(static_cast<uint8_t>((value >> 16u) & 0xFFu));
        out.push_back(static_cast<uint8_t>((value >> 8u) & 0xFFu));
        out.push_back(static_cast<uint8_t>(value & 0xFFu));
    }

    uint32_t ComputePngCrc32(const uint8_t *data, size_t size)
    {
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < size; ++i) {
            crc ^= data[i];
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1u) != 0u ? ((crc >> 1u) ^ 0xEDB88320u) : (crc >> 1u);
            }
        }
        return crc ^ 0xFFFFFFFFu;
    }

    void AppendPngChunk(std::vector<uint8_t> &png, const char type[4], const std::vector<uint8_t> &payload)
    {
        AppendBe32(png, static_cast<uint32_t>(payload.size()));
        const size_t crcStart = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), payload.begin(), payload.end());
        AppendBe32(png, ComputePngCrc32(png.data() + crcStart, png.size() - crcStart));
    }

    // Minimal RFC 1950/1951 stored-block RGBA8 PNG writer (zero external encoder dependencies).
    std::vector<uint8_t> MakeRgba8Png(uint32_t width, uint32_t height, const std::vector<uint8_t> &rgba)
    {
        std::vector<uint8_t> png = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};

        std::vector<uint8_t> ihdr;
        AppendBe32(ihdr, width);
        AppendBe32(ihdr, height);
        ihdr.push_back(8u); // bit depth
        ihdr.push_back(6u); // RGBA
        ihdr.push_back(0u); // deflate
        ihdr.push_back(0u); // filter
        ihdr.push_back(0u); // non-interlaced
        AppendPngChunk(png, "IHDR", ihdr);

        std::vector<uint8_t> raw;
        raw.reserve(static_cast<size_t>(height) * (1u + static_cast<size_t>(width) * 4u));
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        for (uint32_t y = 0; y < height; ++y) {
            raw.push_back(0u); // filter None
            const size_t rowStart = static_cast<size_t>(y) * rowBytes;
            raw.insert(raw.end(), rgba.begin() + static_cast<std::ptrdiff_t>(rowStart),
                       rgba.begin() + static_cast<std::ptrdiff_t>(rowStart + rowBytes));
        }

        std::vector<uint8_t> idat;
        idat.push_back(0x78u);
        idat.push_back(0x01u);

        size_t offset = 0u;
        do {
            const size_t   chunkLen = std::min<size_t>(65535u, raw.size() - offset);
            const bool     isFinal  = (offset + chunkLen) >= raw.size();
            const uint16_t len16    = static_cast<uint16_t>(chunkLen);
            const uint16_t nlen16   = static_cast<uint16_t>(~len16);
            idat.push_back(isFinal ? 0x01u : 0x00u);
            idat.push_back(static_cast<uint8_t>(len16 & 0xFFu));
            idat.push_back(static_cast<uint8_t>((len16 >> 8u) & 0xFFu));
            idat.push_back(static_cast<uint8_t>(nlen16 & 0xFFu));
            idat.push_back(static_cast<uint8_t>((nlen16 >> 8u) & 0xFFu));
            idat.insert(idat.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset), raw.begin() + static_cast<std::ptrdiff_t>(offset + chunkLen));
            offset += chunkLen;
        } while (offset < raw.size());

        uint32_t s1 = 1u;
        uint32_t s2 = 0u;
        for (const uint8_t byte : raw) {
            s1 = (s1 + byte) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
        AppendBe32(idat, (s2 << 16u) | s1);
        AppendPngChunk(png, "IDAT", idat);
        AppendPngChunk(png, "IEND", {});
        return png;
    }

    struct TempCookWorkspace {
        std::filesystem::path directory;
        std::string           bundleKey;
        NativeFileSystemPtr   files;

        bool Init(const char *prefix)
        {
            std::error_code ec;
            const auto      tmp = std::filesystem::temp_directory_path(ec);
            if (ec) {
                return false;
            }
            const std::string tag = Uuid::Create().ToString();
            directory             = tmp / (std::string(prefix) + tag);
            std::filesystem::create_directories(directory, ec);
            if (ec) {
                return false;
            }
            bundleKey = "blind_" + tag;
            files     = new NativeFileSystem(FilePath(directory));
            auto *mgr = AssetManager::Get();
            mgr->RegisterAssetHandler<Texture>();
            mgr->MountOrReplaceProductBundle(files, bundleKey);
            return true;
        }

        ~TempCookWorkspace()
        {
            AssetExecutor::Get()->WaitForAll();
            if (!bundleKey.empty()) {
                AssetManager::Get()->UnmountProductBundle(bundleKey);
            }
            files.Reset(nullptr);
            if (!directory.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(directory, ec);
            }
        }

        bool WriteBinary(const std::string &filename, const std::vector<uint8_t> &bytes) const
        {
            std::ofstream output(directory / filename, std::ios::binary);
            if (!output) {
                return false;
            }
            output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            return output.good();
        }

        AssetBuildRequest MakeRequest(const std::string &filename, const std::string &ext, const ImageCookSettings &settings) const
        {
            AssetBuildRequest request;
            request.file             = files->OpenFile(filename);
            request.assetInfo        = new AssetSourceInfo();
            request.assetInfo->uuid  = Uuid::Create();
            request.assetInfo->path  = FilePath(filename);
            request.assetInfo->ext   = ext;
            request.target           = bundleKey;
            request.resolvedSettings = Any(settings);
            return request;
        }
    };

} // namespace

TEST(ImageBlockEncoderRegistryTest, RegisterRejectsInvalidAndDuplicateEntries)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    const auto bc7First    = std::make_shared<MockBlockEncoder>("mock.bc7.first", 1u, true, false);
    const auto bc7Second   = std::make_shared<MockBlockEncoder>("mock.bc7.second", 2u, true, false);
    const auto astcOnly    = std::make_shared<MockBlockEncoder>("mock.astc.only", 1u, false, true);
    const auto promiscuous = std::make_shared<MockBlockEncoder>("mock.promiscuous", 1u, true, true, true);

    EXPECT_FALSE(registry->Register(ImageEncode::BC7, nullptr));
    EXPECT_FALSE(registry->Register(ImageEncode::ASTC, nullptr));
    EXPECT_FALSE(registry->Register(ImageEncode::NONE, promiscuous));
    EXPECT_FALSE(registry->Register(ImageEncode::END, promiscuous));
    EXPECT_FALSE(registry->Register(static_cast<ImageEncode>(42u), promiscuous));
    EXPECT_FALSE(registry->Register(static_cast<ImageEncode>(0xFFFFFFFFu), promiscuous));
    EXPECT_FALSE(registry->Register(ImageEncode::ASTC, bc7First));
    EXPECT_FALSE(registry->Register(ImageEncode::BC7, astcOnly));

    EXPECT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    ScopedEncoderRegistration bc7Guard(ImageEncode::BC7, bc7First);
    ASSERT_TRUE(bc7Guard.IsRegistered());
    EXPECT_TRUE(registry->HasEncoder(ImageEncode::BC7));
    EXPECT_EQ(registry->Acquire(ImageEncode::BC7), bc7First);

    // Duplicate registration must fail without mutating the occupied slot.
    EXPECT_FALSE(registry->Register(ImageEncode::BC7, bc7First));
    EXPECT_FALSE(registry->Register(ImageEncode::BC7, bc7Second));
    EXPECT_EQ(registry->Acquire(ImageEncode::BC7), bc7First);

    // Independent ASTC slot must still accept registration.
    ScopedEncoderRegistration astcGuard(ImageEncode::ASTC, astcOnly);
    ASSERT_TRUE(astcGuard.IsRegistered());
    EXPECT_EQ(registry->Acquire(ImageEncode::ASTC), astcOnly);
    EXPECT_EQ(registry->Acquire(ImageEncode::BC7), bc7First);
}

TEST(ImageBlockEncoderRegistryTest, AcquireAndHasEncoderHandleValidEmptyAndOutOfRange)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);

    EXPECT_FALSE(registry->HasEncoder(ImageEncode::NONE));
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::ASTC));
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::END));
    EXPECT_FALSE(registry->HasEncoder(static_cast<ImageEncode>(99u)));
    EXPECT_FALSE(registry->HasEncoder(static_cast<ImageEncode>(0xFFFFFFFFu)));

    EXPECT_EQ(registry->Acquire(ImageEncode::NONE), nullptr);
    EXPECT_EQ(registry->Acquire(ImageEncode::BC7), nullptr);
    EXPECT_EQ(registry->Acquire(ImageEncode::ASTC), nullptr);
    EXPECT_EQ(registry->Acquire(ImageEncode::END), nullptr);
    EXPECT_EQ(registry->Acquire(static_cast<ImageEncode>(99u)), nullptr);
    EXPECT_EQ(registry->Acquire(static_cast<ImageEncode>(0xFFFFFFFFu)), nullptr);

    const auto                dual = std::make_shared<MockBlockEncoder>("mock.dual", 3u, true, true);
    ScopedEncoderRegistration bc7Guard(ImageEncode::BC7, dual);
    ScopedEncoderRegistration astcGuard(ImageEncode::ASTC, dual);
    ASSERT_TRUE(bc7Guard.IsRegistered());
    ASSERT_TRUE(astcGuard.IsRegistered());

    EXPECT_TRUE(registry->HasEncoder(ImageEncode::BC7));
    EXPECT_TRUE(registry->HasEncoder(ImageEncode::ASTC));
    EXPECT_EQ(registry->Acquire(ImageEncode::BC7), dual);
    EXPECT_EQ(registry->Acquire(ImageEncode::ASTC), dual);
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::NONE));
    EXPECT_EQ(registry->Acquire(ImageEncode::NONE), nullptr);

    // Unregistering one slot leaves the sibling slot intact.
    EXPECT_TRUE(bc7Guard.Reset());
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    EXPECT_EQ(registry->Acquire(ImageEncode::BC7), nullptr);
    EXPECT_TRUE(registry->HasEncoder(ImageEncode::ASTC));
    EXPECT_EQ(registry->Acquire(ImageEncode::ASTC), dual);
}

TEST(ImageBlockEncoderRegistryTest, UnregisterEnforcesExactOwnerAndReleasesOutsideLock)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);

    const auto first  = std::make_shared<MockBlockEncoder>("mock.bc7.a", 1u, true, false);
    const auto second = std::make_shared<MockBlockEncoder>("mock.bc7.b", 1u, true, false);

    // Rejects invalid slots, null pointers, and unregistered slots.
    EXPECT_FALSE(registry->Unregister(ImageEncode::NONE, first));
    EXPECT_FALSE(registry->Unregister(ImageEncode::END, first));
    EXPECT_FALSE(registry->Unregister(static_cast<ImageEncode>(77u), first));
    EXPECT_FALSE(registry->Unregister(ImageEncode::BC7, nullptr));
    EXPECT_FALSE(registry->Unregister(ImageEncode::BC7, first));

    ASSERT_TRUE(registry->Register(ImageEncode::BC7, first));

    EXPECT_FALSE(registry->Unregister(ImageEncode::BC7, nullptr));
    EXPECT_FALSE(registry->Unregister(ImageEncode::BC7, second));
    EXPECT_FALSE(registry->Unregister(ImageEncode::ASTC, first));
    EXPECT_FALSE(registry->Unregister(ImageEncode::NONE, first));

    // Foreign control block aliasing the same raw pointer must fail owner check.
    const std::shared_ptr<IImageBlockEncoder> foreignOwner(first.get(), [](IImageBlockEncoder *) {});
    EXPECT_FALSE(registry->Unregister(ImageEncode::BC7, foreignOwner));

    // Null pointer aliasing the registered control block must fail pointer check.
    const std::shared_ptr<IImageBlockEncoder> nullAlias(first, nullptr);
    EXPECT_FALSE(registry->Unregister(ImageEncode::BC7, nullAlias));
    EXPECT_EQ(registry->Acquire(ImageEncode::BC7), first);

    EXPECT_TRUE(registry->Unregister(ImageEncode::BC7, first));
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    EXPECT_FALSE(registry->Unregister(ImageEncode::BC7, first));

    // Verify destruction of retired handle re-entering the registry does not deadlock
    // and that re-registration succeeds immediately after Unregister.
    std::atomic<bool> deleterRan{false};
    std::atomic<bool> sawReplacementInDeleter{false};
    {
        std::shared_ptr<IImageBlockEncoder> tracked(new MockBlockEncoder("mock.bc7.tracked", 1u, true, false), [&](IImageBlockEncoder *ptr) {
            const auto current = registry->Acquire(ImageEncode::BC7);
            sawReplacementInDeleter.store(current == second && registry->HasEncoder(ImageEncode::BC7), std::memory_order_release);
            (void)registry->ComputeFingerprint(2u);
            deleterRan.store(true, std::memory_order_release);
            delete ptr;
        });

        ASSERT_TRUE(registry->Register(ImageEncode::BC7, tracked));
        EXPECT_EQ(tracked.use_count(), 2);

        auto inFlight = registry->Acquire(ImageEncode::BC7);
        ASSERT_EQ(inFlight, tracked);
        EXPECT_EQ(tracked.use_count(), 3);

        ASSERT_TRUE(registry->Unregister(ImageEncode::BC7, tracked));
        EXPECT_EQ(tracked.use_count(), 2);
        EXPECT_FALSE(registry->HasEncoder(ImageEncode::BC7));
        EXPECT_FALSE(deleterRan.load(std::memory_order_acquire));

        ScopedEncoderRegistration replacementGuard(ImageEncode::BC7, second);
        ASSERT_TRUE(replacementGuard.IsRegistered());

        tracked.reset();
        EXPECT_FALSE(deleterRan.load(std::memory_order_acquire));

        inFlight.reset();
        EXPECT_TRUE(deleterRan.load(std::memory_order_acquire));
        EXPECT_TRUE(sawReplacementInDeleter.load(std::memory_order_acquire));
    }

    EXPECT_FALSE(registry->HasEncoder(ImageEncode::BC7));
}

TEST(ImageBlockEncoderRegistryTest, ComputeFingerprintDeterministicOrderIndependentAndMirrorsBuilderVersion)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    AuroraImageBuilder builder;

    EXPECT_EQ(registry->ComputeFingerprint(0u), 0u);
    EXPECT_EQ(registry->ComputeFingerprint(2u), 2u);
    EXPECT_EQ(registry->ComputeFingerprint(12345u), 12345u);
    EXPECT_EQ(builder.GetVersion(), 2u);

    const auto bc7V1  = std::make_shared<MockBlockEncoder>("mock.bc7", 1u, true, false);
    const auto bc7V2  = std::make_shared<MockBlockEncoder>("mock.bc7", 2u, true, false);
    const auto bc7Alt = std::make_shared<MockBlockEncoder>("mock.bc7.alt", 1u, true, false);
    const auto astcV1 = std::make_shared<MockBlockEncoder>("mock.astc", 1u, false, true);

    uint32_t fpBc7V1 = 0u;
    {
        ScopedEncoderRegistration guard(ImageEncode::BC7, bc7V1);
        ASSERT_TRUE(guard.IsRegistered());
        fpBc7V1 = registry->ComputeFingerprint(2u);
        EXPECT_NE(fpBc7V1, 0u);
        EXPECT_NE(fpBc7V1, 2u);
        EXPECT_EQ(registry->ComputeFingerprint(2u), fpBc7V1);
        EXPECT_NE(registry->ComputeFingerprint(0u), 0u);
        EXPECT_NE(registry->ComputeFingerprint(3u), fpBc7V1);
        EXPECT_EQ(builder.GetVersion(), fpBc7V1);
    }
    EXPECT_EQ(registry->ComputeFingerprint(2u), 2u);
    EXPECT_EQ(builder.GetVersion(), 2u);

    uint32_t fpBc7V2 = 0u;
    {
        ScopedEncoderRegistration guard(ImageEncode::BC7, bc7V2);
        ASSERT_TRUE(guard.IsRegistered());
        fpBc7V2 = registry->ComputeFingerprint(2u);
        EXPECT_NE(fpBc7V2, 0u);
        EXPECT_NE(fpBc7V2, fpBc7V1);
        EXPECT_EQ(builder.GetVersion(), fpBc7V2);
    }

    uint32_t fpBc7Alt = 0u;
    {
        ScopedEncoderRegistration guard(ImageEncode::BC7, bc7Alt);
        ASSERT_TRUE(guard.IsRegistered());
        fpBc7Alt = registry->ComputeFingerprint(2u);
        EXPECT_NE(fpBc7Alt, 0u);
        EXPECT_NE(fpBc7Alt, fpBc7V1);
        EXPECT_NE(fpBc7Alt, fpBc7V2);
    }

    // Registration order must not alter the resulting fingerprint.
    uint32_t fpOrderBc7ThenAstc = 0u;
    {
        ScopedEncoderRegistration bc7Guard(ImageEncode::BC7, bc7V1);
        ScopedEncoderRegistration astcGuard(ImageEncode::ASTC, astcV1);
        ASSERT_TRUE(bc7Guard.IsRegistered());
        ASSERT_TRUE(astcGuard.IsRegistered());
        fpOrderBc7ThenAstc = registry->ComputeFingerprint(2u);
        EXPECT_NE(fpOrderBc7ThenAstc, 0u);
        EXPECT_NE(fpOrderBc7ThenAstc, fpBc7V1);
        EXPECT_EQ(builder.GetVersion(), fpOrderBc7ThenAstc);
    }

    uint32_t fpOrderAstcThenBc7 = 0u;
    {
        ScopedEncoderRegistration astcGuard(ImageEncode::ASTC, astcV1);
        ScopedEncoderRegistration bc7Guard(ImageEncode::BC7, bc7V1);
        ASSERT_TRUE(astcGuard.IsRegistered());
        ASSERT_TRUE(bc7Guard.IsRegistered());
        fpOrderAstcThenBc7 = registry->ComputeFingerprint(2u);
        EXPECT_EQ(fpOrderAstcThenBc7, fpOrderBc7ThenAstc);
        EXPECT_EQ(builder.GetVersion(), fpOrderAstcThenBc7);

        ASSERT_TRUE(astcGuard.Reset());
        EXPECT_EQ(registry->ComputeFingerprint(2u), fpBc7V1);
        EXPECT_EQ(builder.GetVersion(), fpBc7V1);
    }

    EXPECT_EQ(registry->ComputeFingerprint(2u), 2u);
    EXPECT_EQ(builder.GetVersion(), 2u);
}

TEST(ImageBlockEncoderRegistryTest, ConcurrentRegisterUnregisterAcquireAndFingerprint)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);

    constexpr int         kIterations = 300;
    std::atomic<bool>     start{false};
    std::atomic<bool>     stopReaders{false};
    std::atomic<uint32_t> badObservations{0u};
    std::atomic<uint32_t> bc7Wins{0u};

    auto bc7Writer = [&](uint32_t workerId) {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < kIterations; ++i) {
            auto enc = std::make_shared<MockBlockEncoder>("mock.bc7.t" + std::to_string(workerId), static_cast<uint32_t>(i + 1), true, false);
            if (registry->Register(ImageEncode::BC7, enc)) {
                bc7Wins.fetch_add(1u, std::memory_order_relaxed);
                if (!registry->Unregister(ImageEncode::BC7, enc)) {
                    badObservations.fetch_add(1u, std::memory_order_relaxed);
                }
            } else {
                // Loser must never be allowed to unregister another thread's encoder.
                if (registry->Unregister(ImageEncode::BC7, enc)) {
                    badObservations.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }
    };

    auto astcWriter = [&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < kIterations; ++i) {
            auto enc = std::make_shared<MockBlockEncoder>("mock.astc.t", static_cast<uint32_t>(i + 1), false, true);
            if (!registry->Register(ImageEncode::ASTC, enc)) {
                badObservations.fetch_add(1u, std::memory_order_relaxed);
                continue;
            }
            if (!registry->Unregister(ImageEncode::ASTC, enc)) {
                badObservations.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    };

    auto reader = [&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        while (!stopReaders.load(std::memory_order_acquire)) {
            (void)registry->HasEncoder(ImageEncode::BC7);
            (void)registry->HasEncoder(ImageEncode::ASTC);
            if (const auto enc = registry->Acquire(ImageEncode::BC7)) {
                if (!enc->Supports(ImageEncode::BC7) || ToStringView(enc->GetEncoderId()).empty() || enc->GetEncoderVersion() == 0u) {
                    badObservations.fetch_add(1u, std::memory_order_relaxed);
                }
            }
            if (const auto enc = registry->Acquire(ImageEncode::ASTC)) {
                if (!enc->Supports(ImageEncode::ASTC) || ToStringView(enc->GetEncoderId()).empty() || enc->GetEncoderVersion() == 0u) {
                    badObservations.fetch_add(1u, std::memory_order_relaxed);
                }
            }
            const uint32_t fp = registry->ComputeFingerprint(2u);
            if (fp == 0u) {
                badObservations.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    };

    std::vector<std::thread> readers;
    readers.reserve(4u);
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back(reader);
    }

    std::thread w1(bc7Writer, 1u);
    std::thread w2(bc7Writer, 2u);
    std::thread w3(astcWriter);

    start.store(true, std::memory_order_release);
    w1.join();
    w2.join();
    w3.join();

    stopReaders.store(true, std::memory_order_release);
    for (auto &t : readers) {
        t.join();
    }

    EXPECT_EQ(badObservations.load(), 0u);
    EXPECT_GT(bc7Wins.load(), 0u);
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::ASTC));
}

TEST(ImageCompressorContractTest, FailsClosedWhenNoEncoderRegistered)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    auto runMissingCheck = [](const ImageBuildConfig &config, const char *expectedFormat, const char *expectedSwitch) {
        auto image      = MakePatternRgba8(8u, 8u);
        auto compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));
        PrepopulateOutputMip(compressed->mips[0]);

        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = config;
        payload.mip        = 0u;
        payload.hasAlpha   = false;

        ImageCompressor compressor(payload);
        compressor.DoWork();

        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
        EXPECT_NE(compressor.GetError().find(expectedFormat), std::string::npos) << compressor.GetError();
        EXPECT_NE(compressor.GetError().find(expectedSwitch), std::string::npos) << compressor.GetError();
        EXPECT_EQ(compressed->mips[0].data, nullptr);
        EXPECT_EQ(compressed->mips[0].dataLength, 0u);
        EXPECT_EQ(compressed->mips[0].rowPitch, 0u);
    };

    ImageBuildConfig bc7Cfg;
    bc7Cfg.encode = ImageEncode::BC7;
    bc7Cfg.srgb   = true;
    runMissingCheck(bc7Cfg, "BC7", "SKY_BUILD_TEXCOMP_BC");

    ImageBuildConfig astcCfg;
    astcCfg.encode = ImageEncode::ASTC;
    astcCfg.block  = 4u;
    astcCfg.srgb   = true;
    runMissingCheck(astcCfg, "ASTC", "SKY_BUILD_TEXCOMP_ASTC");

    // Cross-slot check: registering ASTC alone must still fail BC7 closed.
    {
        auto                      astcMock = std::make_shared<MockBlockEncoder>("mock.astc", 1u, false, true);
        ScopedEncoderRegistration guard(ImageEncode::ASTC, astcMock);
        ASSERT_TRUE(guard.IsRegistered());
        runMissingCheck(bc7Cfg, "BC7", "SKY_BUILD_TEXCOMP_BC");
        EXPECT_EQ(astcMock->callCount.load(), 0u);
    }

    // Cross-slot check: registering BC7 alone must still fail ASTC closed.
    {
        auto                      bc7Mock = std::make_shared<MockBlockEncoder>("mock.bc7", 1u, true, false);
        ScopedEncoderRegistration guard(ImageEncode::BC7, bc7Mock);
        ASSERT_TRUE(guard.IsRegistered());
        runMissingCheck(astcCfg, "ASTC", "SKY_BUILD_TEXCOMP_ASTC");
        EXPECT_EQ(bc7Mock->callCount.load(), 0u);
    }
}

TEST(ImageCompressorContractTest, FailsClosedWhenEncoderReturnsFalse)
{
    auto mock         = std::make_shared<MockBlockEncoder>("mock.bc7.fail", 1u, true, false);
    mock->shouldFail  = true;
    mock->failMessage = "injected bc7 backend failure";

    ScopedEncoderRegistration guard(ImageEncode::BC7, mock);
    ASSERT_TRUE(guard.IsRegistered());

    ImageBuildConfig config;
    config.encode = ImageEncode::BC7;
    config.srgb   = false;

    auto image      = MakePatternRgba8(8u, 8u);
    auto compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));
    PrepopulateOutputMip(compressed->mips[0]);

    ImageCompressor::Payload payload;
    payload.image      = image;
    payload.compressed = compressed;
    payload.config     = config;
    payload.mip        = 0u;
    payload.hasAlpha   = true;

    ImageCompressor compressor(payload);
    compressor.DoWork();

    EXPECT_EQ(mock->callCount.load(), 1u);
    EXPECT_FALSE(compressor.HasSucceeded());
    EXPECT_NE(compressor.GetError().find("injected bc7 backend failure"), std::string::npos) << compressor.GetError();
    EXPECT_EQ(compressed->mips[0].data, nullptr);
    EXPECT_EQ(compressed->mips[0].dataLength, 0u);
    EXPECT_EQ(compressed->mips[0].rowPitch, 0u);
}

TEST(ImageCompressorContractTest, EdgeReplicatedPaddingForNonAlignedDimensions)
{
    struct PaddingCase {
        ImageEncode encode;
        uint32_t    block;
        uint32_t    srcW;
        uint32_t    srcH;
        uint32_t    extW;
        uint32_t    extH;
        uint32_t    dstSize;
        Quality     quality;
        bool        srgb;
        bool        hasAlpha;
    };

    const std::array<PaddingCase, 6> cases = {{
        {ImageEncode::BC7, 4u, 9u, 9u, 12u, 12u, 144u, Quality::FAST, true, false},
        {ImageEncode::BC7, 4u, 5u, 3u, 8u, 4u, 32u, Quality::BASIC, false, true},
        {ImageEncode::ASTC, 6u, 7u, 5u, 12u, 6u, 32u, Quality::VERY_FAST, true, false},
        {ImageEncode::ASTC, 8u, 9u, 1u, 16u, 8u, 32u, Quality::SLOW, false, true},
        {ImageEncode::BC7, 4u, 8u, 8u, 8u, 8u, 64u, Quality::ULTRA_FAST, true, false},
        {ImageEncode::BC7, 4u, 1u, 1u, 4u, 4u, 16u, Quality::FAST, false, false},
    }};

    auto                      bc7Mock  = std::make_shared<MockBlockEncoder>("mock.bc7.pad", 1u, true, false);
    auto                      astcMock = std::make_shared<MockBlockEncoder>("mock.astc.pad", 1u, false, true);
    ScopedEncoderRegistration bc7Guard(ImageEncode::BC7, bc7Mock);
    ScopedEncoderRegistration astcGuard(ImageEncode::ASTC, astcMock);
    ASSERT_TRUE(bc7Guard.IsRegistered());
    ASSERT_TRUE(astcGuard.IsRegistered());

    for (const auto &tc : cases) {
        SCOPED_TRACE(std::to_string(tc.srcW) + "x" + std::to_string(tc.srcH) + " block=" + std::to_string(tc.block));

        auto &activeMock = (tc.encode == ImageEncode::BC7) ? bc7Mock : astcMock;
        {
            const std::lock_guard lock(activeMock->captureMutex);
            activeMock->calls.clear();
        }
        activeMock->callCount.store(0u, std::memory_order_release);

        ImageBuildConfig config;
        config.encode  = tc.encode;
        config.block   = tc.block;
        config.quality = tc.quality;
        config.srgb    = tc.srgb;

        auto image      = MakePatternRgba8(tc.srcW, tc.srcH, tc.hasAlpha);
        auto compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));

        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = config;
        payload.mip        = 0u;
        payload.hasAlpha   = tc.hasAlpha;

        ImageCompressor compressor(payload);
        compressor.DoWork();

        ASSERT_TRUE(compressor.HasSucceeded()) << compressor.GetError();
        EXPECT_TRUE(compressor.GetError().empty());
        ASSERT_NE(compressed->mips[0].data, nullptr);
        EXPECT_EQ(compressed->mips[0].dataLength, tc.dstSize);

        const auto calls = activeMock->SnapshotCalls();
        ASSERT_EQ(calls.size(), 1u);
        const auto &rec = calls[0];
        EXPECT_EQ(rec.encode, tc.encode);
        EXPECT_EQ(rec.quality, tc.quality);
        EXPECT_EQ(rec.blockSize, tc.block);
        EXPECT_EQ(rec.srgb, tc.srgb);
        EXPECT_EQ(rec.hasAlpha, tc.hasAlpha);
        EXPECT_EQ(rec.width, tc.extW);
        EXPECT_EQ(rec.height, tc.extH);
        EXPECT_EQ(rec.srcStride, tc.extW * 4u);
        EXPECT_EQ(rec.dstSize, tc.dstSize);
        ASSERT_EQ(rec.srcCopy.size(), static_cast<size_t>(tc.extW) * static_cast<size_t>(tc.extH) * 4u);

        const uint8_t *src = image->mips[0].data.get();
        for (uint32_t y = 0; y < tc.extH; ++y) {
            const uint32_t sy = std::min(y, tc.srcH - 1u);
            for (uint32_t x = 0; x < tc.extW; ++x) {
                const uint32_t sx     = std::min(x, tc.srcW - 1u);
                const size_t   srcIdx = static_cast<size_t>(sy * tc.srcW + sx) * 4u;
                const size_t   padIdx = static_cast<size_t>(y * tc.extW + x) * 4u;
                ASSERT_EQ(rec.srcCopy[padIdx + 0u], src[srcIdx + 0u]) << "R mismatch at (" << x << "," << y << ")";
                ASSERT_EQ(rec.srcCopy[padIdx + 1u], src[srcIdx + 1u]) << "G mismatch at (" << x << "," << y << ")";
                ASSERT_EQ(rec.srcCopy[padIdx + 2u], src[srcIdx + 2u]) << "B mismatch at (" << x << "," << y << ")";
                ASSERT_EQ(rec.srcCopy[padIdx + 3u], src[srcIdx + 3u]) << "A mismatch at (" << x << "," << y << ")";
            }
        }

        // Verify mock-generated block bytes were stored verbatim in the output mip.
        for (uint32_t i = 0; i < tc.dstSize; ++i) {
            const uint8_t expected = static_cast<uint8_t>((activeMock->outputSeed + i * 7u) & 0xFFu);
            ASSERT_EQ(compressed->mips[0].data[i], expected) << "dst byte mismatch at " << i;
        }
    }
}

TEST(ImageCompressorContractTest, EncodeNoneSucceedsWithoutTouchingRegistry)
{
    auto image = MakePatternRgba8(8u, 8u);

    ImageBuildConfig config;
    config.encode = ImageEncode::NONE;
    config.srgb   = true;

    // Empty registry path.
    {
        auto                     compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));
        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = config;
        payload.mip        = 0u;

        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_TRUE(compressor.HasSucceeded()) << compressor.GetError();
        EXPECT_TRUE(compressor.GetError().empty());
    }

    // Populated registry path: NONE must never invoke registered encoders.
    {
        auto                      bc7Mock  = std::make_shared<MockBlockEncoder>("mock.bc7", 1u, true, false);
        auto                      astcMock = std::make_shared<MockBlockEncoder>("mock.astc", 1u, false, true);
        ScopedEncoderRegistration bc7Guard(ImageEncode::BC7, bc7Mock);
        ScopedEncoderRegistration astcGuard(ImageEncode::ASTC, astcMock);

        auto                     compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));
        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = config;
        payload.mip        = 0u;

        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_TRUE(compressor.HasSucceeded()) << compressor.GetError();
        EXPECT_EQ(bc7Mock->callCount.load(), 0u);
        EXPECT_EQ(astcMock->callCount.load(), 0u);
    }
}

TEST(ImageCompressorContractTest, RejectsInvalidPayloadsAndNonRgba8Formats)
{
    auto                      bc7Mock  = std::make_shared<MockBlockEncoder>("mock.bc7", 1u, true, false);
    auto                      astcMock = std::make_shared<MockBlockEncoder>("mock.astc", 1u, false, true);
    ScopedEncoderRegistration bc7Guard(ImageEncode::BC7, bc7Mock);
    ScopedEncoderRegistration astcGuard(ImageEncode::ASTC, astcMock);
    ASSERT_TRUE(bc7Guard.IsRegistered());
    ASSERT_TRUE(astcGuard.IsRegistered());

    ImageBuildConfig bc7Cfg;
    bc7Cfg.encode = ImageEncode::BC7;
    bc7Cfg.srgb   = false;

    // Null image.
    {
        auto                     src        = MakePatternRgba8(4u, 4u);
        auto                     compressed = CompressedImage::CreateFromImageObject(src, PixelFormat::BC7_UNORM_BLOCK);
        ImageCompressor::Payload payload;
        payload.image      = nullptr;
        payload.compressed = compressed;
        payload.config     = bc7Cfg;
        payload.mip        = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
    }

    // Null compressed output.
    {
        ImageCompressor::Payload payload;
        payload.image      = MakePatternRgba8(4u, 4u);
        payload.compressed = nullptr;
        payload.config     = bc7Cfg;
        payload.mip        = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
    }

    // Out-of-range mip index.
    {
        auto                     image      = MakePatternRgba8(4u, 4u);
        auto                     compressed = CompressedImage::CreateFromImageObject(image, PixelFormat::BC7_UNORM_BLOCK);
        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = bc7Cfg;
        payload.mip        = 1u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
    }

    // Mismatched empty compressed mips vector.
    {
        auto image         = MakePatternRgba8(4u, 4u);
        auto compressed    = std::make_shared<CompressedImage>();
        compressed->width  = 4u;
        compressed->height = 4u;
        compressed->format = PixelFormat::BC7_UNORM_BLOCK;
        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = bc7Cfg;
        payload.mip        = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
    }

    // Non-RGBA8 formats must fail before touching the encoder.
    for (const PixelFormat fmt : {PixelFormat::RGBA32_SFLOAT, PixelFormat::RGBA16_SFLOAT, PixelFormat::R8_UNORM}) {
        auto image = ImageObject::CreateImage2D(4u, 4u, fmt);
        image->FillMip0();
        auto compressed = CompressedImage::CreateFromImageObject(image, PixelFormat::BC7_UNORM_BLOCK);
        PrepopulateOutputMip(compressed->mips[0]);

        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = bc7Cfg;
        payload.mip        = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
        EXPECT_EQ(compressed->mips[0].data, nullptr);
        EXPECT_EQ(compressed->mips[0].dataLength, 0u);
        EXPECT_EQ(compressed->mips[0].rowPitch, 0u);
    }

    // Empty / null mip data and zero dimensions.
    {
        auto image = MakePatternRgba8(4u, 4u);
        image->mips[0].data.reset();
        auto compressed = CompressedImage::CreateFromImageObject(image, PixelFormat::BC7_UNORM_BLOCK);
        PrepopulateOutputMip(compressed->mips[0]);
        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = bc7Cfg;
        payload.mip        = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
        EXPECT_EQ(compressed->mips[0].data, nullptr);
        EXPECT_EQ(compressed->mips[0].dataLength, 0u);
        EXPECT_EQ(compressed->mips[0].rowPitch, 0u);
    }
    {
        auto image                          = MakePatternRgba8(4u, 4u);
        image->mips[0].dataLength           = 0u;
        auto                     compressed = CompressedImage::CreateFromImageObject(image, PixelFormat::BC7_UNORM_BLOCK);
        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = bc7Cfg;
        payload.mip        = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
    }
    {
        auto image                          = MakePatternRgba8(4u, 4u);
        image->mips[0].width                = 0u;
        auto                     compressed = CompressedImage::CreateFromImageObject(image, PixelFormat::BC7_UNORM_BLOCK);
        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = bc7Cfg;
        payload.mip        = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
    }

    // Out-of-range encode enum.
    for (const ImageEncode badEncode : {ImageEncode::END, static_cast<ImageEncode>(99u)}) {
        auto image      = MakePatternRgba8(4u, 4u);
        auto compressed = CompressedImage::CreateFromImageObject(image, PixelFormat::BC7_UNORM_BLOCK);
        PrepopulateOutputMip(compressed->mips[0]);
        ImageCompressor::Payload payload;
        payload.image         = image;
        payload.compressed    = compressed;
        payload.config.encode = badEncode;
        payload.mip           = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
        EXPECT_EQ(compressed->mips[0].data, nullptr);
        EXPECT_EQ(compressed->mips[0].dataLength, 0u);
        EXPECT_EQ(compressed->mips[0].rowPitch, 0u);
    }

    EXPECT_EQ(bc7Mock->callCount.load(), 0u);
    EXPECT_EQ(astcMock->callCount.load(), 0u);

    // Invalid ASTC block size fails cleanly and zeroes output mip.
    for (const uint32_t badBlock : {0u, 5u, 12u}) {
        auto image      = MakePatternRgba8(8u, 8u);
        auto compressed = CompressedImage::CreateFromImageObject(image, PixelFormat::ASTC_4x4_UNORM_BLOCK);
        PrepopulateOutputMip(compressed->mips[0]);
        ImageCompressor::Payload payload;
        payload.image         = image;
        payload.compressed    = compressed;
        payload.config.encode = ImageEncode::ASTC;
        payload.config.block  = badBlock;
        payload.mip           = 0u;
        ImageCompressor compressor(payload);
        compressor.DoWork();
        EXPECT_FALSE(compressor.HasSucceeded());
        EXPECT_FALSE(compressor.GetError().empty());
        EXPECT_EQ(compressed->mips[0].data, nullptr);
        EXPECT_EQ(compressed->mips[0].dataLength, 0u);
        EXPECT_EQ(compressed->mips[0].rowPitch, 0u);
    }
}

TEST(AuroraImageBuilderContractTest, MissingEncoderFailsFastOnPngForBc7AndAstc)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    TempCookWorkspace ws;
    ASSERT_TRUE(ws.Init("sky_blind_missing_"));

    std::vector<uint8_t> rgba(8u * 8u * 4u, 200u);
    ASSERT_TRUE(ws.WriteBinary("albedo.png", MakeRgba8Png(8u, 8u, rgba)));

    AuroraImageBuilder builder;

    {
        ImageCookSettings bc7Settings;
        bc7Settings.encode      = ImageEncode::BC7;
        bc7Settings.srgb        = true;
        bc7Settings.generateMip = true;

        const auto       request = ws.MakeRequest("albedo.png", ".png", bc7Settings);
        AssetBuildResult result;
        builder.Request(request, result);

        EXPECT_EQ(result.retCode, AssetBuildRetCode::FAILED);
        EXPECT_FALSE(result.error.empty());
        EXPECT_NE(result.error.find("BC7"), std::string::npos) << result.error;
        EXPECT_NE(result.error.find("SKY_BUILD_TEXCOMP_BC"), std::string::npos) << result.error;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(request.assetInfo->uuid, ws.bundleKey));
    }

    {
        ImageCookSettings astcSettings;
        astcSettings.encode      = ImageEncode::ASTC;
        astcSettings.block       = 4u;
        astcSettings.srgb        = true;
        astcSettings.generateMip = true;

        const auto       request = ws.MakeRequest("albedo.png", ".png", astcSettings);
        AssetBuildResult result;
        builder.Request(request, result);

        EXPECT_EQ(result.retCode, AssetBuildRetCode::FAILED);
        EXPECT_FALSE(result.error.empty());
        EXPECT_NE(result.error.find("ASTC"), std::string::npos) << result.error;
        EXPECT_NE(result.error.find("SKY_BUILD_TEXCOMP_ASTC"), std::string::npos) << result.error;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(request.assetInfo->uuid, ws.bundleKey));
    }
}

TEST(AuroraImageBuilderContractTest, MockEncoderProducesCompressedMipChainAndDetectsAlpha)
{
    TempCookWorkspace ws;
    ASSERT_TRUE(ws.Init("sky_blind_builder_"));

    // Opaque 8x8 PNG: every pixel has alpha == 255.
    std::vector<uint8_t> opaquePixels(8u * 8u * 4u);
    for (uint32_t i = 0; i < 64u; ++i) {
        opaquePixels[i * 4u + 0u] = static_cast<uint8_t>(i * 3u);
        opaquePixels[i * 4u + 1u] = static_cast<uint8_t>(255u - i * 2u);
        opaquePixels[i * 4u + 2u] = static_cast<uint8_t>(40u + i);
        opaquePixels[i * 4u + 3u] = 255u;
    }
    ASSERT_TRUE(ws.WriteBinary("opaque.png", MakeRgba8Png(8u, 8u, opaquePixels)));

    // Alpha 8x8 PNG: a single pixel drops below 255.
    auto alphaPixels                      = opaquePixels;
    alphaPixels[(5u * 8u + 3u) * 4u + 3u] = 128u;
    ASSERT_TRUE(ws.WriteBinary("alpha.png", MakeRgba8Png(8u, 8u, alphaPixels)));

    AuroraImageBuilder builder;

    // Case 1: Opaque PNG -> BC7 full mip chain (8x8, 4x4, 2x2, 1x1), hasAlpha == false.
    {
        auto                      bc7Mock = std::make_shared<MockBlockEncoder>("mock.bc7.builder", 1u, true, false);
        ScopedEncoderRegistration guard(ImageEncode::BC7, bc7Mock);
        ASSERT_TRUE(guard.IsRegistered());

        ImageCookSettings settings;
        settings.encode      = ImageEncode::BC7;
        settings.quality     = Quality::BASIC;
        settings.srgb        = true;
        settings.generateMip = true;

        const auto       request = ws.MakeRequest("opaque.png", ".png", settings);
        AssetBuildResult result;
        builder.Request(request, result);
        ASSERT_EQ(result.retCode, AssetBuildRetCode::SUCCESS) << result.error;

        const auto cooked = AssetManager::Get()->LoadAsset<Texture>(request.assetInfo->uuid, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(cooked, nullptr);
        cooked->BlockUntilLoaded();
        ASSERT_TRUE(cooked->IsLoaded());

        const auto &data = cooked->Data();
        EXPECT_EQ(data.format, PixelFormat::BC7_SRGB_BLOCK);
        EXPECT_EQ(data.width, 8u);
        EXPECT_EQ(data.height, 8u);
        EXPECT_EQ(data.mipLevels, 4u);
        ASSERT_EQ(data.slices.size(), 4u);
        EXPECT_EQ(data.slices[0].size, 64u);
        EXPECT_EQ(data.slices[1].size, 16u);
        EXPECT_EQ(data.slices[2].size, 16u);
        EXPECT_EQ(data.slices[3].size, 16u);
        EXPECT_EQ(data.dataSize, 112u);

        const auto calls = bc7Mock->SnapshotCalls();
        ASSERT_EQ(calls.size(), 4u);
        for (const auto &call : calls) {
            EXPECT_EQ(call.encode, ImageEncode::BC7);
            EXPECT_EQ(call.quality, Quality::BASIC);
            EXPECT_EQ(call.blockSize, 4u);
            EXPECT_TRUE(call.srgb);
            EXPECT_FALSE(call.hasAlpha);
        }
    }

    // Case 2: Alpha PNG -> ASTC 6x6 full mip chain, hasAlpha == true.
    {
        auto                      astcMock = std::make_shared<MockBlockEncoder>("mock.astc.builder", 1u, false, true);
        ScopedEncoderRegistration guard(ImageEncode::ASTC, astcMock);
        ASSERT_TRUE(guard.IsRegistered());

        ImageCookSettings settings;
        settings.encode      = ImageEncode::ASTC;
        settings.block       = 6u;
        settings.quality     = Quality::SLOW;
        settings.srgb        = false;
        settings.generateMip = true;

        const auto       request = ws.MakeRequest("alpha.png", ".png", settings);
        AssetBuildResult result;
        builder.Request(request, result);
        ASSERT_EQ(result.retCode, AssetBuildRetCode::SUCCESS) << result.error;

        const auto cooked = AssetManager::Get()->LoadAsset<Texture>(request.assetInfo->uuid, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(cooked, nullptr);
        cooked->BlockUntilLoaded();
        ASSERT_TRUE(cooked->IsLoaded());

        const auto &data = cooked->Data();
        EXPECT_EQ(data.format, PixelFormat::ASTC_6x6_UNORM_BLOCK);
        EXPECT_EQ(data.width, 8u);
        EXPECT_EQ(data.height, 8u);
        EXPECT_EQ(data.mipLevels, 4u);
        ASSERT_EQ(data.slices.size(), 4u);
        EXPECT_EQ(data.slices[0].size, 64u);
        EXPECT_EQ(data.slices[1].size, 16u);
        EXPECT_EQ(data.slices[2].size, 16u);
        EXPECT_EQ(data.slices[3].size, 16u);
        EXPECT_EQ(data.dataSize, 112u);

        const auto calls = astcMock->SnapshotCalls();
        ASSERT_EQ(calls.size(), 4u);
        for (const auto &call : calls) {
            EXPECT_EQ(call.encode, ImageEncode::ASTC);
            EXPECT_EQ(call.quality, Quality::SLOW);
            EXPECT_EQ(call.blockSize, 6u);
            EXPECT_FALSE(call.srgb);
            EXPECT_TRUE(call.hasAlpha);
        }
    }

    // Case 3: Encoder failure mid-mip-chain fails the build without publishing.
    {
        auto mock             = std::make_shared<MockBlockEncoder>("mock.bc7.midfail", 1u, true, false);
        mock->failOnCallIndex = 1;
        mock->failMessage     = "mip1 encode failure";
        ScopedEncoderRegistration guard(ImageEncode::BC7, mock);
        ASSERT_TRUE(guard.IsRegistered());

        ImageCookSettings settings;
        settings.encode      = ImageEncode::BC7;
        settings.srgb        = true;
        settings.generateMip = true;

        const auto       request = ws.MakeRequest("opaque.png", ".png", settings);
        AssetBuildResult result;
        builder.Request(request, result);
        EXPECT_EQ(result.retCode, AssetBuildRetCode::FAILED);
        EXPECT_NE(result.error.find("mip1 encode failure"), std::string::npos) << result.error;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(request.assetInfo->uuid, ws.bundleKey));
    }
}

TEST(AuroraImageBuilderContractTest, HdrSucceedsUncompressedWithoutAnyEncoder)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    TempCookWorkspace ws;
    ASSERT_TRUE(ws.Init("sky_blind_hdr_"));

    {
        std::ofstream hdr(ws.directory / "sky.hdr", std::ios::binary);
        ASSERT_TRUE(hdr.good());
        hdr << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 4\n";
        for (int i = 0; i < 16; ++i) {
            const char rgbe[4] = {static_cast<char>(128), static_cast<char>(96), static_cast<char>(64), static_cast<char>(129)};
            hdr.write(rgbe, 4);
        }
    }

    AuroraImageBuilder builder;

    for (const ImageEncode encode : {ImageEncode::BC7, ImageEncode::ASTC}) {
        SCOPED_TRACE(static_cast<uint32_t>(encode));
        ImageCookSettings settings;
        settings.encode      = encode;
        settings.block       = 4u;
        settings.srgb        = true;
        settings.generateMip = false;

        const auto       request = ws.MakeRequest("sky.hdr", ".hdr", settings);
        AssetBuildResult result;
        builder.Request(request, result);
        ASSERT_EQ(result.retCode, AssetBuildRetCode::SUCCESS) << result.error;

        const auto cooked = AssetManager::Get()->LoadAsset<Texture>(request.assetInfo->uuid, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(cooked, nullptr);
        cooked->BlockUntilLoaded();
        ASSERT_TRUE(cooked->IsLoaded());
        EXPECT_EQ(cooked->Data().format, PixelFormat::RGBA32_SFLOAT);
        EXPECT_EQ(cooked->Data().width, 4u);
        EXPECT_EQ(cooked->Data().height, 4u);
    }
}
