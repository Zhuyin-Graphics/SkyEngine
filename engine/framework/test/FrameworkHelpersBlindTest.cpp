//
// Created on 2026/12/24.
//

#include <framework/asset/AssetBulkCodec.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/world/WorldSubSystemRegistry.h>

#include <core/archive/MemoryStreamArchive.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/serialization/Any.h>
#include <framework/serialization/SerializationContext.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

    class TestBulkAsset final : public sky::AssetBase {
    public:
        const uint8_t *GetData() const override
        {
            return nullptr;
        }
    };

    struct BlindSchemaConfigAlpha {
        int32_t threshold = 42;
        bool    enabled   = true;
    };

    struct BlindSchemaConfigBeta {
        float weight = 1.5f;
    };

    struct BlindSchemaConfigGamma {
        uint32_t limit = 8u;
    };

    template <typename T>
    class ScopedTestTypeRegistration {
    public:
        ScopedTestTypeRegistration(std::string_view name, const sky::Uuid &id) : typeId(id)
        {
            sky::SerializationContext::Get()->Register<T>(name, id);
        }

        ~ScopedTestTypeRegistration()
        {
            sky::SerializationContext::Get()->Unregister(typeId);
        }

        ScopedTestTypeRegistration(const ScopedTestTypeRegistration &)            = delete;
        ScopedTestTypeRegistration &operator=(const ScopedTestTypeRegistration &) = delete;

    private:
        sky::Uuid typeId;
    };

    static_assert(sky::BulkSliceFits(0u, 0u, 0u));
    static_assert(!sky::BulkSliceFits(0u, 1u, 0u));
    static_assert(!sky::BulkSliceFits(1u, 0u, 0u));
    static_assert(sky::BulkSliceFits(10u, 0u, 10u));
    static_assert(!sky::BulkSliceFits(11u, 0u, 10u));
    static_assert(sky::BulkSliceFits(0u, 10u, 10u));
    static_assert(!sky::BulkSliceFits(0u, 11u, 10u));
    static_assert(!sky::BulkSliceFits(std::numeric_limits<uint64_t>::max(), 1u, std::numeric_limits<uint64_t>::max()));
    static_assert(!sky::BulkSliceFits(1u, std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint64_t>::max()));
    static_assert(sky::BulkSliceFits(std::numeric_limits<uint64_t>::max(), 0u, std::numeric_limits<uint64_t>::max()));
    static_assert(noexcept(sky::BulkSliceFits(0u, 0u, 0u)));

} // namespace

TEST(FrameworkBulkCodecBlindTest, BulkSliceFitsBoundariesAndOverflow)
{
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    constexpr uint64_t kHalfPlusOne = (kMax / 2u) + 1u;

    EXPECT_TRUE(sky::BulkSliceFits(0u, 0u, 0u));
    EXPECT_TRUE(sky::BulkSliceFits(16u, 0u, 16u));
    EXPECT_TRUE(sky::BulkSliceFits(4u, 6u, 10u));
    EXPECT_TRUE(sky::BulkSliceFits(0u, kMax, kMax));
    EXPECT_TRUE(sky::BulkSliceFits(kMax - 10u, 10u, kMax));
    EXPECT_TRUE(sky::BulkSliceFits(kMax, 0u, kMax));

    EXPECT_FALSE(sky::BulkSliceFits(1u, 0u, 0u));
    EXPECT_FALSE(sky::BulkSliceFits(17u, 0u, 16u));
    EXPECT_FALSE(sky::BulkSliceFits(4u, 7u, 10u));
    EXPECT_FALSE(sky::BulkSliceFits(kMax - 10u, 11u, kMax));
    EXPECT_FALSE(sky::BulkSliceFits(kMax, 1u, kMax));
    EXPECT_FALSE(sky::BulkSliceFits(1u, kMax, kMax));
    EXPECT_FALSE(sky::BulkSliceFits(kHalfPlusOne, kHalfPlusOne, kMax));
}

TEST(FrameworkBulkCodecBlindTest, AppendBulkBytesAlignmentPaddingAndZeroFill)
{
    std::vector<uint8_t> bulk;
    uint64_t             offset = 999u;
    uint64_t             size   = 999u;

    // Empty append on empty bulk.
    ASSERT_TRUE(sky::AppendBulkBytes(bulk, std::span<const uint8_t>{}, offset, size));
    EXPECT_EQ(offset, 0u);
    EXPECT_EQ(size, 0u);
    EXPECT_TRUE(bulk.empty());

    // Default alignment = 1 appends directly.
    const std::array<uint8_t, 3> chunkA = {0x11u, 0x22u, 0x33u};
    ASSERT_TRUE(sky::AppendBulkBytes(bulk, chunkA, offset, size));
    EXPECT_EQ(offset, 0u);
    EXPECT_EQ(size, 3u);
    EXPECT_EQ(bulk.size(), 3u);

    // Alignment = 4 inserts 1 zero byte at index 3.
    const std::array<uint8_t, 2> chunkB = {0x44u, 0x55u};
    ASSERT_TRUE(sky::AppendBulkBytes(bulk, chunkB, offset, size, 4u));
    EXPECT_EQ(offset, 4u);
    EXPECT_EQ(size, 2u);
    ASSERT_EQ(bulk.size(), 6u);
    EXPECT_EQ(bulk[3], 0x00u);
    EXPECT_EQ(bulk[4], 0x44u);
    EXPECT_EQ(bulk[5], 0x55u);

    // Alignment = 16 inserts 10 zero bytes at indices 6..15.
    const std::array<uint8_t, 16> chunkC = {
        0xA0u, 0xA1u, 0xA2u, 0xA3u, 0xA4u, 0xA5u, 0xA6u, 0xA7u,
        0xA8u, 0xA9u, 0xAAu, 0xABu, 0xACu, 0xADu, 0xAEu, 0xAFu,
    };
    ASSERT_TRUE(sky::AppendBulkBytes(bulk, chunkC, offset, size, 16u));
    EXPECT_EQ(offset, 16u);
    EXPECT_EQ(size, 16u);
    ASSERT_EQ(bulk.size(), 32u);
    for (size_t i = 6u; i < 16u; ++i) {
        EXPECT_EQ(bulk[i], 0x00u);
    }
    EXPECT_EQ(std::memcmp(bulk.data() + 16u, chunkC.data(), chunkC.size()), 0);

    // Already aligned to 16 inserts zero padding bytes.
    const std::array<uint8_t, 1> chunkD = {0xFEu};
    ASSERT_TRUE(sky::AppendBulkBytes(bulk, chunkD, offset, size, 16u));
    EXPECT_EQ(offset, 32u);
    EXPECT_EQ(size, 1u);
    EXPECT_EQ(bulk.size(), 33u);
    EXPECT_EQ(bulk[32], 0xFEu);
}

TEST(FrameworkBulkCodecBlindTest, AppendBulkBytesRejectsInvalidAlignmentsWithoutMutation)
{
    constexpr std::array<uint64_t, 9> kBadAlignments = {
        0u,
        3u,
        5u,
        6u,
        12u,
        15u,
        17u,
        (uint64_t{1} << 63u) + 1u,
        std::numeric_limits<uint64_t>::max(),
    };

    const std::vector<uint8_t>   initialBulk = {0xAAu, 0xBBu, 0xCCu};
    const std::array<uint8_t, 2> payload     = {0x01u, 0x02u};

    for (const uint64_t badAlign : kBadAlignments) {
        std::vector<uint8_t> bulk      = initialBulk;
        uint64_t             outOffset = 0x1234u;
        uint64_t             outSize   = 0x5678u;

        EXPECT_FALSE(sky::AppendBulkBytes(bulk, payload, outOffset, outSize, badAlign));
        EXPECT_EQ(bulk, initialBulk);
        EXPECT_EQ(outOffset, 0x1234u);
        EXPECT_EQ(outSize, 0x5678u);

        EXPECT_FALSE(sky::AppendBulkBytes(bulk, std::span<const uint8_t>{}, outOffset, outSize, badAlign));
        EXPECT_EQ(bulk, initialBulk);
        EXPECT_EQ(outOffset, 0x1234u);
        EXPECT_EQ(outSize, 0x5678u);
    }
}

TEST(FrameworkBulkCodecBlindTest, ReadBulkExactVectorAndPointerOverloads)
{
    TestBulkAsset        asset;
    std::vector<uint8_t> source(32u);
    for (size_t i = 0; i < source.size(); ++i) {
        source[i] = static_cast<uint8_t>(0x30u + i);
    }
    asset.AddBulk(source.data(), source.size());

    // Valid full, middle, and tail reads via vector overload replace prior contents.
    std::vector<uint8_t> vecOut = {0xDEu, 0xADu};
    ASSERT_TRUE(sky::ReadBulkExact(asset, 0u, source.size(), vecOut));
    EXPECT_EQ(vecOut, source);

    vecOut = {0xFFu};
    ASSERT_TRUE(sky::ReadBulkExact(asset, 5u, 7u, vecOut));
    ASSERT_EQ(vecOut.size(), 7u);
    EXPECT_EQ(std::memcmp(vecOut.data(), source.data() + 5u, 7u), 0);

    // Valid raw pointer reads.
    std::array<uint8_t, 8> rawOut;
    rawOut.fill(0xCCu);
    ASSERT_TRUE(sky::ReadBulkExact(asset, 24u, 8u, rawOut.data()));
    EXPECT_EQ(std::memcmp(rawOut.data(), source.data() + 24u, 8u), 0);

    // Zero-length reads at start, middle, and exact end.
    vecOut = {0x11u, 0x22u};
    ASSERT_TRUE(sky::ReadBulkExact(asset, 0u, 0u, vecOut));
    EXPECT_TRUE(vecOut.empty());

    vecOut = {0x11u, 0x22u};
    ASSERT_TRUE(sky::ReadBulkExact(asset, source.size(), 0u, vecOut));
    EXPECT_TRUE(vecOut.empty());

    EXPECT_TRUE(sky::ReadBulkExact(asset, 0u, 0u, static_cast<uint8_t *>(nullptr)));
    EXPECT_TRUE(sky::ReadBulkExact(asset, source.size(), 0u, static_cast<uint8_t *>(nullptr)));

    // Empty asset zero-length succeeds, non-zero fails without clobbering.
    TestBulkAsset        emptyAsset;
    std::vector<uint8_t> emptyVec = {0x99u};
    ASSERT_TRUE(sky::ReadBulkExact(emptyAsset, 0u, 0u, emptyVec));
    EXPECT_TRUE(emptyVec.empty());

    emptyVec = {0x99u, 0x88u};
    EXPECT_FALSE(sky::ReadBulkExact(emptyAsset, 0u, 1u, emptyVec));
    EXPECT_EQ(emptyVec, (std::vector<uint8_t>{0x99u, 0x88u}));
}

TEST(FrameworkBulkCodecBlindTest, ReadBulkExactErrorsPreserveCallerOutput)
{
    TestBulkAsset                asset;
    const std::array<uint8_t, 8> payload = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
    asset.AddBulk(payload.data(), payload.size());

    const std::vector<uint8_t>   vecSentinel = {0xAAu, 0xBBu, 0xCCu};
    const std::array<uint8_t, 8> rawSentinel = {0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au};
    constexpr uint64_t           kMax        = std::numeric_limits<uint64_t>::max();

    struct BadSlice {
        uint64_t offset;
        uint64_t size;
    };
    constexpr std::array<BadSlice, 6> kBadSlices = {{
        {9u, 0u},
        {0u, 9u},
        {5u, 4u},
        {8u, 1u},
        {kMax, 1u},
        {1u, kMax},
    }};

    for (const auto &bad : kBadSlices) {
        std::vector<uint8_t>   vecOut = vecSentinel;
        std::array<uint8_t, 8> rawOut = rawSentinel;

        EXPECT_FALSE(sky::ReadBulkExact(asset, bad.offset, bad.size, vecOut));
        EXPECT_EQ(vecOut, vecSentinel);

        EXPECT_FALSE(sky::ReadBulkExact(asset, bad.offset, bad.size, rawOut.data()));
        EXPECT_EQ(rawOut, rawSentinel);
    }

    // Null output buffer with non-zero read length must fail cleanly.
    EXPECT_FALSE(sky::ReadBulkExact(asset, 0u, 4u, static_cast<uint8_t *>(nullptr)));
}

TEST(FrameworkBulkCodecBlindTest, ReadBulkExactConcurrentReaders)
{
    TestBulkAsset        asset;
    std::vector<uint8_t> source(256u);
    for (size_t i = 0; i < source.size(); ++i) {
        source[i] = static_cast<uint8_t>(i);
    }
    asset.AddBulk(source.data(), source.size());

    constexpr int            kThreads = 4;
    std::array<bool, 4>      allOk    = {true, true, true, true};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            const uint64_t       sliceOffset = static_cast<uint64_t>(t) * 64u;
            std::vector<uint8_t> out;
            for (int iter = 0; iter < 64; ++iter) {
                if (!sky::ReadBulkExact(asset, sliceOffset, 64u, out) || out.size() != 64u ||
                    std::memcmp(out.data(), source.data() + sliceOffset, 64u) != 0) {
                    allOk[t] = false;
                    return;
                }
            }
        });
    }
    for (auto &worker : workers) {
        worker.join();
    }
    for (const bool ok : allOk) {
        EXPECT_TRUE(ok);
    }
}

TEST(FrameworkBinaryArchiveBlindTest, LoadCheckedCountValidBoundaries)
{
    // Count = 0 with empty remaining stream.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{0u});

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        uint32_t                count = 777u;
        ASSERT_TRUE(reader.LoadCheckedCount(count, 0u, 1u, 0u));
        EXPECT_EQ(count, 0u);
        EXPECT_TRUE(reader.IsValid());
    }

    // Exact boundary: count == maxCount and count * minBytesPerElement + trailingBytes == remaining.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{4u});
        for (uint32_t i = 0; i < 4u; ++i) {
            writer.SaveValue(uint64_t{100u + i});
        }
        writer.SaveValue(uint32_t{0xCAFEBABEu});

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        uint32_t                count = 0u;
        ASSERT_TRUE(reader.LoadCheckedCount(count, 4u, sizeof(uint64_t), sizeof(uint32_t)));
        EXPECT_EQ(count, 4u);
        EXPECT_TRUE(reader.IsValid());

        for (uint32_t i = 0; i < 4u; ++i) {
            uint64_t elem = 0u;
            reader.LoadValue(elem);
            EXPECT_EQ(elem, 100u + i);
        }
        uint32_t trailer = 0u;
        reader.LoadValue(trailer);
        EXPECT_EQ(trailer, 0xCAFEBABEu);
        EXPECT_TRUE(reader.IsValid());
    }

    // Zero minBytesPerElement allows count <= maxCount even with zero payload bytes remaining.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{5u});

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        uint32_t                count = 0u;
        ASSERT_TRUE(reader.LoadCheckedCount(count, 5u, 0u, 0u));
        EXPECT_EQ(count, 5u);
        EXPECT_TRUE(reader.IsValid());
    }
}

TEST(FrameworkBinaryArchiveBlindTest, LoadCheckedCountRejectsBoundsOverflowAndTruncation)
{
    constexpr uint32_t kSentinel = 0x5A5A5A5Au;
    constexpr uint64_t kMaxU64   = std::numeric_limits<uint64_t>::max();

    // Exceeds maxCount even when stream has plenty of bytes.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{5u});
        const std::array<char, 64> padding = {};
        writer.SaveValue(padding.data(), padding.size());

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        uint32_t                count = kSentinel;
        EXPECT_FALSE(reader.LoadCheckedCount(count, 4u, 1u, 0u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(count, kSentinel);
    }

    // count * minBytesPerElement exceeds remaining by 1 byte.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{4u});
        const std::array<char, 31> payload = {};
        writer.SaveValue(payload.data(), payload.size());

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        uint32_t                count = kSentinel;
        EXPECT_FALSE(reader.LoadCheckedCount(count, 10u, 8u, 0u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(count, kSentinel);
    }

    // trailingBytes exceeds remaining.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{2u});
        const std::array<char, 19> payload = {};
        writer.SaveValue(payload.data(), payload.size());

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        uint32_t                count = kSentinel;
        EXPECT_FALSE(reader.LoadCheckedCount(count, 10u, 8u, 4u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(count, kSentinel);
    }

    // Multiplication overflow: count * minBytesPerElement wraps 64-bit arithmetic.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{0x10000000u});
        const std::array<char, 16> payload = {};
        writer.SaveValue(payload.data(), payload.size());

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        uint32_t                count = kSentinel;
        EXPECT_FALSE(reader.LoadCheckedCount(count, std::numeric_limits<uint32_t>::max(), uint64_t{1} << 40u, 0u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(count, kSentinel);
    }

    // Addition overflow: count * minBytesPerElement + trailingBytes wraps 64-bit arithmetic.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{1u});
        const std::array<char, 16> payload = {};
        writer.SaveValue(payload.data(), payload.size());

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        uint32_t                count = kSentinel;
        EXPECT_FALSE(reader.LoadCheckedCount(count, 10u, kMaxU64, 1u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(count, kSentinel);
    }

    // Truncated stream (< 4 bytes) and already-invalid archive.
    {
        const std::array<char, 2> shortBuf = {1, 2};
        sky::IMemoryArchive       inMem(shortBuf.data(), shortBuf.size());
        sky::BinaryInputArchive   reader(inMem);
        uint32_t                  count = kSentinel;
        EXPECT_FALSE(reader.LoadCheckedCount(count, 10u, 1u, 0u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(count, kSentinel);
    }

    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{0u});

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        reader.Invalidate();
        uint32_t count = kSentinel;
        EXPECT_FALSE(reader.LoadCheckedCount(count, 10u, 1u, 0u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(count, kSentinel);
    }
}

TEST(FrameworkBinaryArchiveBlindTest, LoadStringBoundedRoundTripAndFailures)
{
    // Empty string with maxLength = 0 and non-empty string with embedded NUL at exact maxLength.
    {
        const std::string        embedded("a\0b\0c", 5u);
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(std::string{});
        writer.SaveValue(embedded);
        writer.SaveValue(uint32_t{0x12345678u});

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);

        std::string first = "overwrite_me";
        ASSERT_TRUE(reader.LoadStringBounded(first, 0u));
        EXPECT_TRUE(first.empty());
        EXPECT_TRUE(reader.IsValid());

        std::string second = "overwrite_me_too";
        ASSERT_TRUE(reader.LoadStringBounded(second, 5u));
        EXPECT_EQ(second.size(), 5u);
        EXPECT_EQ(second, embedded);

        uint32_t tail = 0u;
        reader.LoadValue(tail);
        EXPECT_EQ(tail, 0x12345678u);
        EXPECT_TRUE(reader.IsValid());
    }

    const std::string kSentinel = "preserve_sentinel";

    // Exceeds maxLength by 1 even when full bytes exist in stream.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(std::string("abcdef"));

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        std::string             out = kSentinel;
        EXPECT_FALSE(reader.LoadStringBounded(out, 5u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(out, kSentinel);
    }

    // Length within maxLength but truncated payload.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(uint32_t{10u});
        const std::array<char, 9> shortBytes = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
        writer.SaveValue(shortBytes.data(), shortBytes.size());

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        std::string             out = kSentinel;
        EXPECT_FALSE(reader.LoadStringBounded(out, 64u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(out, kSentinel);
    }

    // Huge declared length on short stream must fail without allocating.
    {
        sky::OMemoryArchive      outMem;
        sky::BinaryOutputArchive writer(outMem);
        writer.SaveValue(std::numeric_limits<uint32_t>::max());

        sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        sky::BinaryInputArchive reader(inMem);
        std::string             out = kSentinel;
        EXPECT_FALSE(reader.LoadStringBounded(out, std::numeric_limits<uint32_t>::max()));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(out, kSentinel);
    }

    // Truncated length header (< 4 bytes).
    {
        const std::array<char, 3> raw = {0x01, 0x00, 0x00};
        sky::IMemoryArchive       inMem(raw.data(), raw.size());
        sky::BinaryInputArchive   reader(inMem);
        std::string               out = kSentinel;
        EXPECT_FALSE(reader.LoadStringBounded(out, 16u));
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(out, kSentinel);
    }
}

TEST(FrameworkBinaryArchiveBlindTest, SaveVec3AndLoadVec3RoundTripAndTruncation)
{
    const sky::Vector3 v1(-123.5f, 0.0f, 45678.25f);
    const sky::Vector3 v2(std::numeric_limits<float>::max(), std::numeric_limits<float>::lowest(), 1.0f / 3.0f);

    sky::OMemoryArchive      outMem;
    sky::BinaryOutputArchive writer(outMem);
    sky::SaveVec3(writer, v1);
    EXPECT_EQ(outMem.Size(), sizeof(float) * 3u);
    sky::SaveVec3(writer, v2);
    EXPECT_EQ(outMem.Size(), sizeof(float) * 6u);
    ASSERT_TRUE(writer.IsValid());

    sky::IMemoryArchive     inMem(outMem.Data(), outMem.Size());
    sky::BinaryInputArchive reader(inMem);
    sky::Vector3            out1(9.0f, 9.0f, 9.0f);
    sky::Vector3            out2(9.0f, 9.0f, 9.0f);
    sky::LoadVec3(reader, out1);
    sky::LoadVec3(reader, out2);
    ASSERT_TRUE(reader.IsValid());
    EXPECT_EQ(out1, v1);
    EXPECT_EQ(out2, v2);

    // Truncated streams (0, 4, 8, 11 bytes) must invalidate archive without clobbering caller output.
    const sky::Vector3 kSentinel(7.25f, -8.5f, 9.75f);
    for (const size_t truncSize : {size_t{0u}, size_t{4u}, size_t{8u}, size_t{11u}}) {
        sky::IMemoryArchive     truncMem(outMem.Data(), truncSize);
        sky::BinaryInputArchive truncReader(truncMem);
        sky::Vector3            target = kSentinel;
        sky::LoadVec3(truncReader, target);
        EXPECT_FALSE(truncReader.IsValid());
        EXPECT_EQ(target, kSentinel);
    }
}

TEST(FrameworkWorldSubSystemSchemaBlindTest, RegisterConfiglessPersistentSchemaAndRejectDuplicate)
{
    auto           &registry = sky::WorldSubSystemRegistry::Get();
    const sky::Name name("BlindTest.SubSystem.ConfiglessBasic");

    ASSERT_TRUE(registry.RegisterConfiglessPersistentSchema(name));

    const auto schema = registry.GetPersistentSchema(name, false);
    ASSERT_NE(schema, nullptr);
    EXPECT_FALSE(static_cast<bool>(schema->factory));
    EXPECT_EQ(schema->configType, nullptr);
    if (schema->makeDefaultConfig) {
        EXPECT_FALSE(static_cast<bool>(schema->makeDefaultConfig()));
    }
    if (schema->validate) {
        std::string err;
        EXPECT_TRUE(schema->validate(sky::Any{}, err));
    }

    // Duplicate registration (configless or typed) must be rejected without clobbering schema.
    EXPECT_FALSE(registry.RegisterConfiglessPersistentSchema(name));

    ScopedTestTypeRegistration<BlindSchemaConfigAlpha> regAlpha(
        "BlindTest.SubSystem.AlphaForDup", sky::Uuid::CreateFromString("A1000001-0000-4000-8000-000000000001"));
    EXPECT_FALSE(registry.RegisterPersistentSchema<BlindSchemaConfigAlpha>(name));

    const auto afterDup = registry.GetPersistentSchema(name, false);
    ASSERT_NE(afterDup, nullptr);
    EXPECT_EQ(afterDup->configType, nullptr);
}

TEST(FrameworkWorldSubSystemSchemaBlindTest, RegisterTypedPersistentSchemaDefaultAndTypeChecks)
{
    ScopedTestTypeRegistration<BlindSchemaConfigAlpha> regAlpha(
        "BlindTest.SubSystem.TypedAlpha", sky::Uuid::CreateFromString("A1000002-0000-4000-8000-000000000002"));
    ScopedTestTypeRegistration<BlindSchemaConfigBeta> regBeta(
        "BlindTest.SubSystem.TypedBeta", sky::Uuid::CreateFromString("A1000003-0000-4000-8000-000000000003"));

    auto           &registry = sky::WorldSubSystemRegistry::Get();
    const sky::Name name("BlindTest.SubSystem.TypedNoValidator");

    ASSERT_TRUE(registry.RegisterPersistentSchema<BlindSchemaConfigAlpha>(name));

    const auto schema = registry.GetPersistentSchema(name, false);
    ASSERT_NE(schema, nullptr);
    EXPECT_FALSE(static_cast<bool>(schema->factory));
    EXPECT_EQ(schema->configType, sky::TypeInfo<BlindSchemaConfigAlpha>::RtInfo());
    ASSERT_TRUE(static_cast<bool>(schema->makeDefaultConfig));
    ASSERT_TRUE(static_cast<bool>(schema->validate));

    const sky::Any defaultCfg = schema->makeDefaultConfig();
    const auto    *typedDefault = defaultCfg.GetAsConst<BlindSchemaConfigAlpha>();
    ASSERT_NE(typedDefault, nullptr);
    EXPECT_EQ(typedDefault->threshold, 42);
    EXPECT_TRUE(typedDefault->enabled);

    // Matching config type succeeds.
    std::string err;
    EXPECT_TRUE(schema->validate(defaultCfg, err));
    EXPECT_TRUE(schema->validate(sky::Any(BlindSchemaConfigAlpha{-10, false}), err));

    // Wrong Any types and empty Any must be rejected with diagnostic error.
    err.clear();
    EXPECT_FALSE(schema->validate(sky::Any{}, err));
    EXPECT_FALSE(err.empty());

    err.clear();
    EXPECT_FALSE(schema->validate(sky::Any(BlindSchemaConfigBeta{2.0f}), err));
    EXPECT_FALSE(err.empty());

    err.clear();
    EXPECT_FALSE(schema->validate(sky::Any(int32_t{7}), err));
    EXPECT_FALSE(err.empty());

    // Duplicate registration fails and preserves original configType.
    EXPECT_FALSE(registry.RegisterPersistentSchema<BlindSchemaConfigBeta>(name));
    EXPECT_FALSE(registry.RegisterConfiglessPersistentSchema(name));
    const auto afterDup = registry.GetPersistentSchema(name, false);
    ASSERT_NE(afterDup, nullptr);
    EXPECT_EQ(afterDup->configType, sky::TypeInfo<BlindSchemaConfigAlpha>::RtInfo());
}

TEST(FrameworkWorldSubSystemSchemaBlindTest, RegisterTypedPersistentSchemaCustomValidatorPropagation)
{
    ScopedTestTypeRegistration<BlindSchemaConfigGamma> regGamma(
        "BlindTest.SubSystem.TypedGamma", sky::Uuid::CreateFromString("A1000004-0000-4000-8000-000000000004"));
    ScopedTestTypeRegistration<BlindSchemaConfigBeta> regBeta(
        "BlindTest.SubSystem.TypedBetaForGamma", sky::Uuid::CreateFromString("A1000005-0000-4000-8000-000000000005"));

    auto           &registry      = sky::WorldSubSystemRegistry::Get();
    const sky::Name name("BlindTest.SubSystem.TypedWithValidator");
    int             validatorHits = 0;

    ASSERT_TRUE(registry.RegisterPersistentSchema<BlindSchemaConfigGamma>(
        name, [&](const BlindSchemaConfigGamma &cfg, std::string &error) {
            ++validatorHits;
            if (cfg.limit == 0u || cfg.limit > 64u) {
                error = "limit must be within [1, 64]";
                return false;
            }
            return true;
        }));
    // Registration validates the default config instance via ValidDefault().
    EXPECT_EQ(validatorHits, 1);
    validatorHits = 0;

    const auto schema = registry.GetPersistentSchema(name, false);
    ASSERT_NE(schema, nullptr);
    ASSERT_TRUE(static_cast<bool>(schema->validate));

    // Wrong Any types must fail before invoking the typed validator.
    std::string err;
    EXPECT_FALSE(schema->validate(sky::Any{}, err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(validatorHits, 0);

    err.clear();
    EXPECT_FALSE(schema->validate(sky::Any(BlindSchemaConfigBeta{3.0f}), err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(validatorHits, 0);

    // Valid config invokes validator and passes.
    err.clear();
    EXPECT_TRUE(schema->validate(sky::Any(BlindSchemaConfigGamma{16u}), err));
    EXPECT_EQ(validatorHits, 1);

    // Invalid config invokes validator and propagates error text.
    err.clear();
    EXPECT_FALSE(schema->validate(sky::Any(BlindSchemaConfigGamma{0u}), err));
    EXPECT_EQ(validatorHits, 2);
    EXPECT_NE(err.find("limit must be within [1, 64]"), std::string::npos);

    err.clear();
    EXPECT_FALSE(schema->validate(sky::Any(BlindSchemaConfigGamma{65u}), err));
    EXPECT_EQ(validatorHits, 3);
    EXPECT_NE(err.find("limit must be within [1, 64]"), std::string::npos);
}
