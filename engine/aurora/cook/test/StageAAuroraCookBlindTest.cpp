//
// Blind specification tests for Stage A Aurora.Cook contracts:
// - ImageBlockEncoderRegistry::ComputeFingerprintFor per-format isolation, edge cases, non-zero guarantee, concurrency
// - AuroraImageBuilder::GetVersionForSettings with ImageCookSettings (NONE/BC7/ASTC/invalid), empty Any, and mismatched Any
//

#include <aurora/cook/image/AuroraImageBuilder.h>
#include <aurora/cook/image/IImageBlockEncoder.h>
#include <aurora/cook/image/ImageBuildConfig.h>
#include <aurora/cook/image/ImageCookSettings.h>
#include <aurora/cook/image/ImageTypes.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/serialization/Any.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::cook;

namespace {

    class StageAMockEncoder final : public IImageBlockEncoder {
    public:
        StageAMockEncoder(std::string inId, uint32_t inVersion, bool inBc7, bool inAstc)
            : id(std::move(inId)), version(inVersion), supportBc7(inBc7), supportAstc(inAstc)
        {
        }

        std::string_view GetEncoderId() const override
        {
            return id;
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
            return false;
        }

        bool Encode(const ImageBlockEncodeRequest &, std::string &error) const override
        {
            error = "not invoked in fingerprint tests";
            return false;
        }

    private:
        std::string id;
        uint32_t    version     = 1u;
        bool        supportBc7  = false;
        bool        supportAstc = false;
    };

    class ScopedEncoderSlot {
    public:
        ScopedEncoderSlot(ImageEncode inEncode, std::shared_ptr<IImageBlockEncoder> inEncoder) : encode(inEncode), encoder(std::move(inEncoder))
        {
            registered = ImageBlockEncoderRegistry::Get()->Register(encode, encoder);
        }

        ~ScopedEncoderSlot()
        {
            Reset();
        }

        ScopedEncoderSlot(const ScopedEncoderSlot &)            = delete;
        ScopedEncoderSlot &operator=(const ScopedEncoderSlot &) = delete;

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

    ImageCookSettings MakeSettings(ImageEncode encode, Quality quality = Quality::FAST, uint32_t block = 4u, bool srgb = true)
    {
        ImageCookSettings cfg;
        cfg.encode  = encode;
        cfg.quality = quality;
        cfg.block   = block;
        cfg.srgb    = srgb;
        return cfg;
    }

} // namespace

TEST(StageAAuroraCookBlindTest, ComputeFingerprintForBaselineUnregisteredAndInvalidEncodesReturnBaseVersion)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    const uint32_t    bases[]    = {0u, 1u, 2u, 42u, 0xFFFFFFFEu, 0xFFFFFFFFu};
    const ImageEncode allSlots[] = {
        ImageEncode::NONE,
        ImageEncode::BC7,
        ImageEncode::ASTC,
        ImageEncode::END,
        static_cast<ImageEncode>(static_cast<uint32_t>(ImageEncode::END) + 1u),
        static_cast<ImageEncode>(99u),
        static_cast<ImageEncode>(0xFFFFFFFFu),
    };

    for (const uint32_t base : bases) {
        for (const ImageEncode slot : allSlots) {
            EXPECT_EQ(registry->ComputeFingerprintFor(slot, base), base) << "base=" << base << " slot=" << static_cast<uint32_t>(slot);
        }
    }

    // Even when BOTH BC7 and ASTC are registered, NONE, END, and out-of-range slots still return baseVersion verbatim.
    const auto        bc7  = std::make_shared<StageAMockEncoder>("stagea.bc7", 1u, true, false);
    const auto        astc = std::make_shared<StageAMockEncoder>("stagea.astc", 1u, false, true);
    ScopedEncoderSlot bc7Guard(ImageEncode::BC7, bc7);
    ScopedEncoderSlot astcGuard(ImageEncode::ASTC, astc);
    ASSERT_TRUE(bc7Guard.IsRegistered());
    ASSERT_TRUE(astcGuard.IsRegistered());

    for (const uint32_t base : bases) {
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::NONE, base), base);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::END, base), base);
        EXPECT_EQ(registry->ComputeFingerprintFor(static_cast<ImageEncode>(static_cast<uint32_t>(ImageEncode::END) + 1u), base), base);
        EXPECT_EQ(registry->ComputeFingerprintFor(static_cast<ImageEncode>(0xFFFFFFFFu), base), base);
    }
}

TEST(StageAAuroraCookBlindTest, ComputeFingerprintForCrossSlotIsolationAcrossRegisterReplaceVersionBumpAndUnregister)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    const auto bc7V1   = std::make_shared<StageAMockEncoder>("stagea.bc7", 1u, true, false);
    const auto bc7V2   = std::make_shared<StageAMockEncoder>("stagea.bc7", 2u, true, false);
    const auto bc7Alt  = std::make_shared<StageAMockEncoder>("stagea.bc7.alt", 2u, true, false);
    const auto astcV1  = std::make_shared<StageAMockEncoder>("stagea.astc", 1u, false, true);
    const auto astcV2  = std::make_shared<StageAMockEncoder>("stagea.astc", 2u, false, true);
    const auto astcAlt = std::make_shared<StageAMockEncoder>("stagea.astc.alt", 2u, false, true);

    // 1. Register ASTC v1 alone: BC7 and NONE remain at baseVersion (2u).
    uint32_t fpAstcV1 = 0u;
    uint32_t fpBc7V1  = 0u;
    {
        ScopedEncoderSlot astcGuard(ImageEncode::ASTC, astcV1);
        ASSERT_TRUE(astcGuard.IsRegistered());

        fpAstcV1 = registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u);
        EXPECT_NE(fpAstcV1, 0u);
        EXPECT_NE(fpAstcV1, 2u);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), 2u);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::NONE, 2u), 2u);

        // 2. Register BC7 v1 alongside ASTC v1: ASTC fingerprint must stay bit-for-bit identical.
        ScopedEncoderSlot bc7Guard(ImageEncode::BC7, bc7V1);
        ASSERT_TRUE(bc7Guard.IsRegistered());

        fpBc7V1 = registry->ComputeFingerprintFor(ImageEncode::BC7, 2u);
        EXPECT_NE(fpBc7V1, 0u);
        EXPECT_NE(fpBc7V1, 2u);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), fpAstcV1);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::NONE, 2u), 2u);

        // 3. Replace ASTC v1 -> ASTC v2 (version bump): BC7 and NONE must NOT perturb.
        ASSERT_TRUE(astcGuard.Reset());
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), 2u);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), fpBc7V1);

        ScopedEncoderSlot astcV2Guard(ImageEncode::ASTC, astcV2);
        ASSERT_TRUE(astcV2Guard.IsRegistered());
        const uint32_t fpAstcV2 = registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u);
        EXPECT_NE(fpAstcV2, 0u);
        EXPECT_NE(fpAstcV2, fpAstcV1);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), fpBc7V1);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::NONE, 2u), 2u);

        // 4. Replace ASTC v2 -> ASTC alt ID: BC7 and NONE still untouched.
        ASSERT_TRUE(astcV2Guard.Reset());
        ScopedEncoderSlot astcAltGuard(ImageEncode::ASTC, astcAlt);
        ASSERT_TRUE(astcAltGuard.IsRegistered());
        const uint32_t fpAstcAlt = registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u);
        EXPECT_NE(fpAstcAlt, 0u);
        EXPECT_NE(fpAstcAlt, fpAstcV2);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), fpBc7V1);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::NONE, 2u), 2u);

        // 5. Unregister ASTC completely: BC7 still equals fpBc7V1.
        ASSERT_TRUE(astcAltGuard.Reset());
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), 2u);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), fpBc7V1);
    }

    // 6. Symmetric direction: pin ASTC v1 while mutating BC7 (register, version-bump, id-change, unregister).
    {
        ScopedEncoderSlot astcGuard(ImageEncode::ASTC, astcV1);
        ASSERT_TRUE(astcGuard.IsRegistered());
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), fpAstcV1);

        {
            ScopedEncoderSlot bc7Guard(ImageEncode::BC7, bc7V1);
            ASSERT_TRUE(bc7Guard.IsRegistered());
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), fpBc7V1);
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), fpAstcV1);
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::NONE, 2u), 2u);
        }
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), fpAstcV1);

        uint32_t fpBc7V2 = 0u;
        {
            ScopedEncoderSlot bc7Guard(ImageEncode::BC7, bc7V2);
            ASSERT_TRUE(bc7Guard.IsRegistered());
            fpBc7V2 = registry->ComputeFingerprintFor(ImageEncode::BC7, 2u);
            EXPECT_NE(fpBc7V2, 0u);
            EXPECT_NE(fpBc7V2, fpBc7V1);
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), fpAstcV1);
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::NONE, 2u), 2u);
        }

        {
            ScopedEncoderSlot bc7Guard(ImageEncode::BC7, bc7Alt);
            ASSERT_TRUE(bc7Guard.IsRegistered());
            const uint32_t fpBc7Alt = registry->ComputeFingerprintFor(ImageEncode::BC7, 2u);
            EXPECT_NE(fpBc7Alt, 0u);
            EXPECT_NE(fpBc7Alt, fpBc7V2);
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), fpAstcV1);
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::NONE, 2u), 2u);
        }

        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), 2u);
        EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), fpAstcV1);
    }

    EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), 2u);
    EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), 2u);
}

TEST(StageAAuroraCookBlindTest, ComputeFingerprintForDeterminismNonZeroGuaranteeAndEncodeSlotDistinction)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);

    // Same (id, version) registered in BC7 vs ASTC must produce distinct fingerprints because encode slot is hashed.
    const auto dual = std::make_shared<StageAMockEncoder>("stagea.dual", 5u, true, true);
    {
        ScopedEncoderSlot bc7Guard(ImageEncode::BC7, dual);
        ScopedEncoderSlot astcGuard(ImageEncode::ASTC, dual);
        ASSERT_TRUE(bc7Guard.IsRegistered());
        ASSERT_TRUE(astcGuard.IsRegistered());

        const uint32_t fpBc7  = registry->ComputeFingerprintFor(ImageEncode::BC7, 2u);
        const uint32_t fpAstc = registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u);
        EXPECT_NE(fpBc7, 0u);
        EXPECT_NE(fpAstc, 0u);
        EXPECT_NE(fpBc7, fpAstc);

        // Determinism across repeated calls.
        for (int i = 0; i < 8; ++i) {
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), fpBc7);
            EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u), fpAstc);
        }

        // Non-zero guarantee even when baseVersion == 0u, and distinct baseVersions yield distinct hashes.
        const uint32_t fpBase0   = registry->ComputeFingerprintFor(ImageEncode::BC7, 0u);
        const uint32_t fpBase1   = registry->ComputeFingerprintFor(ImageEncode::BC7, 1u);
        const uint32_t fpBaseMax = registry->ComputeFingerprintFor(ImageEncode::BC7, 0xFFFFFFFFu);
        EXPECT_NE(fpBase0, 0u);
        EXPECT_NE(fpBase1, 0u);
        EXPECT_NE(fpBaseMax, 0u);
        EXPECT_NE(fpBase0, fpBase1);
        EXPECT_NE(fpBase1, fpBc7);
        EXPECT_NE(fpBase0, fpBaseMax);
    }

    // Empty encoder ID and version 0 still produce deterministic non-zero hashes.
    const auto emptyIdV0 = std::make_shared<StageAMockEncoder>("", 0u, true, false);
    const auto emptyIdV1 = std::make_shared<StageAMockEncoder>("", 1u, true, false);
    uint32_t   fpEmpty0  = 0u;
    {
        ScopedEncoderSlot guard(ImageEncode::BC7, emptyIdV0);
        ASSERT_TRUE(guard.IsRegistered());
        fpEmpty0 = registry->ComputeFingerprintFor(ImageEncode::BC7, 0u);
        EXPECT_NE(fpEmpty0, 0u);
    }
    {
        ScopedEncoderSlot guard(ImageEncode::BC7, emptyIdV1);
        ASSERT_TRUE(guard.IsRegistered());
        const uint32_t fpEmpty1 = registry->ComputeFingerprintFor(ImageEncode::BC7, 0u);
        EXPECT_NE(fpEmpty1, 0u);
        EXPECT_NE(fpEmpty1, fpEmpty0);
    }
}

TEST(StageAAuroraCookBlindTest, ComputeFingerprintForConcurrentIsolationAndThreadSafety)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    const auto        pinnedBc7 = std::make_shared<StageAMockEncoder>("stagea.pinned.bc7", 9u, true, false);
    ScopedEncoderSlot bc7Guard(ImageEncode::BC7, pinnedBc7);
    ASSERT_TRUE(bc7Guard.IsRegistered());
    const uint32_t expectedBc7Fp = registry->ComputeFingerprintFor(ImageEncode::BC7, 2u);
    ASSERT_NE(expectedBc7Fp, 0u);
    ASSERT_NE(expectedBc7Fp, 2u);

    constexpr int         kIterations = 400;
    std::atomic<bool>     start{false};
    std::atomic<bool>     stopReaders{false};
    std::atomic<uint32_t> violations{0u};

    auto astcChurner = [&](uint32_t workerId) {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < kIterations; ++i) {
            auto enc = std::make_shared<StageAMockEncoder>("stagea.astc.w" + std::to_string(workerId), static_cast<uint32_t>(i + 1), false, true);
            if (registry->Register(ImageEncode::ASTC, enc)) {
                if (!registry->Unregister(ImageEncode::ASTC, enc)) {
                    violations.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }
    };

    auto reader = [&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        while (!stopReaders.load(std::memory_order_acquire)) {
            if (registry->ComputeFingerprintFor(ImageEncode::BC7, 2u) != expectedBc7Fp) {
                violations.fetch_add(1u, std::memory_order_relaxed);
            }
            if (registry->ComputeFingerprintFor(ImageEncode::NONE, 2u) != 2u) {
                violations.fetch_add(1u, std::memory_order_relaxed);
            }
            if (registry->ComputeFingerprintFor(ImageEncode::END, 2u) != 2u) {
                violations.fetch_add(1u, std::memory_order_relaxed);
            }
            if (registry->ComputeFingerprintFor(static_cast<ImageEncode>(88u), 2u) != 2u) {
                violations.fetch_add(1u, std::memory_order_relaxed);
            }
            if (registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u) == 0u) {
                violations.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    };

    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back(reader);
    }
    std::thread w1(astcChurner, 1u);
    std::thread w2(astcChurner, 2u);

    start.store(true, std::memory_order_release);
    w1.join();
    w2.join();
    stopReaders.store(true, std::memory_order_release);
    for (auto &t : readers) {
        t.join();
    }

    EXPECT_EQ(violations.load(), 0u);
    EXPECT_EQ(registry->ComputeFingerprintFor(ImageEncode::BC7, 2u), expectedBc7Fp);
    EXPECT_FALSE(registry->HasEncoder(ImageEncode::ASTC));
}

TEST(StageAAuroraCookBlindTest, AuroraImageBuilderGetVersionForSettingsScopesByEncodeAndFallsBackOnEmptyOrMismatchedAny)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::BC7));
    ASSERT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    AuroraImageBuilder  builder;
    const AssetBuilder &baseBuilder = builder;

    const Any noneAny(MakeSettings(ImageEncode::NONE));
    const Any bc7Any(MakeSettings(ImageEncode::BC7));
    const Any astcAny(MakeSettings(ImageEncode::ASTC, Quality::SLOW, 6u, false));
    const Any invalidEncodeAny(MakeSettings(ImageEncode::END));
    const Any outOfRangeEncodeAny(MakeSettings(static_cast<ImageEncode>(77u)));
    const Any emptyAny;
    const Any wrongUintAny(uint32_t{99u});
    const Any wrongStrAny(std::string("not_image_cook_settings"));

    // 1. Baseline with no encoders registered: all resolve to 2u.
    EXPECT_EQ(baseBuilder.GetVersion(), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(noneAny), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(bc7Any), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(astcAny), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(invalidEncodeAny), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(outOfRangeEncodeAny), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(emptyAny), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(wrongUintAny), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(wrongStrAny), 2u);

    const auto astcV1 = std::make_shared<StageAMockEncoder>("stagea.builder.astc", 1u, false, true);
    const auto astcV2 = std::make_shared<StageAMockEncoder>("stagea.builder.astc", 2u, false, true);
    const auto bc7V1  = std::make_shared<StageAMockEncoder>("stagea.builder.bc7", 1u, true, false);
    const auto bc7V2  = std::make_shared<StageAMockEncoder>("stagea.builder.bc7", 2u, true, false);

    // 2. Register ONLY ASTC v1: ASTC settings get ASTC fingerprint; BC7 and NONE stay 2u; empty/mismatched fall back to GetVersion().
    uint32_t expectedAstcV1 = 0u;
    uint32_t expectedBc7V1  = 0u;
    {
        ScopedEncoderSlot astcGuard(ImageEncode::ASTC, astcV1);
        ASSERT_TRUE(astcGuard.IsRegistered());

        expectedAstcV1 = registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u);
        ASSERT_NE(expectedAstcV1, 0u);
        ASSERT_NE(expectedAstcV1, 2u);

        EXPECT_EQ(baseBuilder.GetVersionForSettings(astcAny), expectedAstcV1);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(bc7Any), 2u);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(noneAny), 2u);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(invalidEncodeAny), 2u);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(outOfRangeEncodeAny), 2u);

        const uint32_t fallbackVer = baseBuilder.GetVersion();
        EXPECT_EQ(fallbackVer, registry->ComputeFingerprint(2u));
        EXPECT_EQ(baseBuilder.GetVersionForSettings(emptyAny), fallbackVer);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(wrongUintAny), fallbackVer);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(wrongStrAny), fallbackVer);

        // 3. Register BC7 v1 alongside ASTC v1: ASTC version unchanged, BC7 gets BC7-scoped version, NONE stays 2u.
        ScopedEncoderSlot bc7Guard(ImageEncode::BC7, bc7V1);
        ASSERT_TRUE(bc7Guard.IsRegistered());

        expectedBc7V1 = registry->ComputeFingerprintFor(ImageEncode::BC7, 2u);
        ASSERT_NE(expectedBc7V1, 0u);
        ASSERT_NE(expectedBc7V1, 2u);
        EXPECT_NE(expectedBc7V1, expectedAstcV1);

        EXPECT_EQ(baseBuilder.GetVersionForSettings(bc7Any), expectedBc7V1);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(astcAny), expectedAstcV1);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(noneAny), 2u);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(emptyAny), baseBuilder.GetVersion());
        EXPECT_EQ(baseBuilder.GetVersionForSettings(wrongUintAny), baseBuilder.GetVersion());
        EXPECT_EQ(baseBuilder.GetVersionForSettings(wrongStrAny), baseBuilder.GetVersion());

        // Non-encode ImageCookSettings fields must not perturb GetVersionForSettings.
        const Any bc7AltParams(MakeSettings(ImageEncode::BC7, Quality::SLOW, 8u, false));
        EXPECT_EQ(baseBuilder.GetVersionForSettings(bc7AltParams), expectedBc7V1);

        // 4. Bump ASTC v1 -> v2: ONLY ASTC settings version changes; BC7 and NONE stay identical.
        ASSERT_TRUE(astcGuard.Reset());
        ScopedEncoderSlot astcV2Guard(ImageEncode::ASTC, astcV2);
        ASSERT_TRUE(astcV2Guard.IsRegistered());

        const uint32_t expectedAstcV2 = registry->ComputeFingerprintFor(ImageEncode::ASTC, 2u);
        EXPECT_NE(expectedAstcV2, expectedAstcV1);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(astcAny), expectedAstcV2);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(bc7Any), expectedBc7V1);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(noneAny), 2u);

        // 5. Bump BC7 v1 -> v2: ONLY BC7 settings version changes; ASTC and NONE stay identical.
        ASSERT_TRUE(bc7Guard.Reset());
        ScopedEncoderSlot bc7V2Guard(ImageEncode::BC7, bc7V2);
        ASSERT_TRUE(bc7V2Guard.IsRegistered());

        const uint32_t expectedBc7V2 = registry->ComputeFingerprintFor(ImageEncode::BC7, 2u);
        EXPECT_NE(expectedBc7V2, expectedBc7V1);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(bc7Any), expectedBc7V2);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(astcAny), expectedAstcV2);
        EXPECT_EQ(baseBuilder.GetVersionForSettings(noneAny), 2u);
    }

    // After unregistering both, all return 2u again.
    EXPECT_EQ(baseBuilder.GetVersionForSettings(bc7Any), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(astcAny), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(noneAny), 2u);
    EXPECT_EQ(baseBuilder.GetVersionForSettings(emptyAny), 2u);
}
