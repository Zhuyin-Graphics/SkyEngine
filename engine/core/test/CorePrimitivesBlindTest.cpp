//
// Created on 2026/12/24.
//

#include <core/file/BinaryCodec.h>
#include <core/file/FileSystem.h>
#include <core/hash/Sha256.h>
#include <core/util/String.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

    bool IsLowerHex64(const std::string &hex)
    {
        if (hex.size() != 64u) {
            return false;
        }
        for (const char ch : hex) {
            const bool isDigit = (ch >= '0' && ch <= '9');
            const bool isHex   = (ch >= 'a' && ch <= 'f');
            if (!isDigit && !isHex) {
                return false;
            }
        }
        return true;
    }

    std::span<const uint8_t> AsBytes(std::string_view text)
    {
        return {reinterpret_cast<const uint8_t *>(text.data()), text.size()};
    }

    static_assert(noexcept(sky::ReadU16LE(static_cast<const uint8_t *>(nullptr))));
    static_assert(noexcept(sky::ReadU32LE(static_cast<const uint8_t *>(nullptr))));
    static_assert(noexcept(sky::ReadU64LE(static_cast<const uint8_t *>(nullptr))));
    static_assert(noexcept(sky::WriteU16LE(static_cast<uint8_t *>(nullptr), uint16_t{0})));
    static_assert(noexcept(sky::WriteU32LE(static_cast<uint8_t *>(nullptr), uint32_t{0})));
    static_assert(noexcept(sky::WriteU64LE(static_cast<uint8_t *>(nullptr), uint64_t{0})));
    static_assert(noexcept(sky::ByteSpanReader(std::span<const uint8_t>{})));
    static_assert(noexcept(sky::ByteSpanReader(static_cast<const uint8_t *>(nullptr), size_t{0})));

} // namespace

TEST(CoreBinaryCodecBlindTest, WriteAndReadU16LEExactBytesAndUnalignedOffsets)
{
    constexpr std::array<uint16_t, 6> kValues = {0x0000u, 0x0001u, 0x0102u, 0xABCDu, 0xFF00u, 0xFFFFu};

    for (const uint16_t value : kValues) {
        for (size_t offset = 0; offset < 4; ++offset) {
            std::array<uint8_t, 8> buf;
            buf.fill(0x5Au);

            sky::WriteU16LE(buf.data() + offset, value);

            EXPECT_EQ(buf[offset + 0], static_cast<uint8_t>(value & 0xFFu));
            EXPECT_EQ(buf[offset + 1], static_cast<uint8_t>((value >> 8u) & 0xFFu));
            EXPECT_EQ(sky::ReadU16LE(buf.data() + offset), value);

            for (size_t i = 0; i < buf.size(); ++i) {
                if (i < offset || i >= offset + 2) {
                    EXPECT_EQ(buf[i], 0x5Au);
                }
            }
        }
    }
}

TEST(CoreBinaryCodecBlindTest, WriteAndReadU32LEExactBytesAndUnalignedOffsets)
{
    constexpr std::array<uint32_t, 6> kValues = {
        0x00000000u,
        0x00000001u,
        0x01020304u,
        0x89ABCDEFu,
        0xFF00AA55u,
        std::numeric_limits<uint32_t>::max(),
    };

    for (const uint32_t value : kValues) {
        for (size_t offset = 0; offset < 4; ++offset) {
            std::array<uint8_t, 12> buf;
            buf.fill(0xA5u);

            sky::WriteU32LE(buf.data() + offset, value);

            EXPECT_EQ(buf[offset + 0], static_cast<uint8_t>(value & 0xFFu));
            EXPECT_EQ(buf[offset + 1], static_cast<uint8_t>((value >> 8u) & 0xFFu));
            EXPECT_EQ(buf[offset + 2], static_cast<uint8_t>((value >> 16u) & 0xFFu));
            EXPECT_EQ(buf[offset + 3], static_cast<uint8_t>((value >> 24u) & 0xFFu));
            EXPECT_EQ(sky::ReadU32LE(buf.data() + offset), value);

            for (size_t i = 0; i < buf.size(); ++i) {
                if (i < offset || i >= offset + 4) {
                    EXPECT_EQ(buf[i], 0xA5u);
                }
            }
        }
    }
}

TEST(CoreBinaryCodecBlindTest, WriteAndReadU64LEExactBytesAndUnalignedOffsets)
{
    constexpr std::array<uint64_t, 6> kValues = {
        0x0000000000000000ull,
        0x0000000000000001ull,
        0x0102030405060708ull,
        0xFEDCBA9876543210ull,
        0x8000000000000001ull,
        std::numeric_limits<uint64_t>::max(),
    };

    for (const uint64_t value : kValues) {
        for (size_t offset = 0; offset < 8; ++offset) {
            std::array<uint8_t, 20> buf;
            buf.fill(0xC3u);

            sky::WriteU64LE(buf.data() + offset, value);

            for (size_t byteIdx = 0; byteIdx < 8; ++byteIdx) {
                EXPECT_EQ(buf[offset + byteIdx], static_cast<uint8_t>((value >> (byteIdx * 8u)) & 0xFFu));
            }
            EXPECT_EQ(sky::ReadU64LE(buf.data() + offset), value);

            for (size_t i = 0; i < buf.size(); ++i) {
                if (i < offset || i >= offset + 8) {
                    EXPECT_EQ(buf[i], 0xC3u);
                }
            }
        }
    }
}

TEST(CoreBinaryCodecBlindTest, AppendLEToEmptyAndPrefixedBuffers)
{
    std::vector<uint8_t> emptyOut;
    sky::AppendU16LE(emptyOut, 0x3412u);
    EXPECT_EQ(emptyOut, (std::vector<uint8_t>{0x12u, 0x34u}));

    std::vector<uint8_t> prefixed = {0xDEu, 0xADu};
    sky::AppendU16LE(prefixed, 0x0201u);
    sky::AppendU32LE(prefixed, 0x06050403u);
    sky::AppendU64LE(prefixed, 0x0E0D0C0B0A090807ull);

    const std::vector<uint8_t> expected = {
        0xDEu, 0xADu,
        0x01u, 0x02u,
        0x03u, 0x04u, 0x05u, 0x06u,
        0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Du, 0x0Eu,
    };
    EXPECT_EQ(prefixed, expected);
}

TEST(CoreBinaryCodecBlindTest, ByteSpanReaderSequentialRoundTripBothConstructors)
{
    std::vector<uint8_t> payload;
    payload.push_back(0x7Fu);
    sky::AppendU16LE(payload, 0xBEEFu);
    sky::AppendU32LE(payload, 0x12345678u);
    sky::AppendU64LE(payload, 0x1122334455667788ull);
    const std::array<uint8_t, 4> rawChunk  = {0xAAu, 0xBBu, 0xCCu, 0xDDu};
    const std::array<uint8_t, 3> spanChunk = {0x10u, 0x20u, 0x30u};
    const std::array<uint8_t, 5> skipChunk = {0x91u, 0x92u, 0x93u, 0x94u, 0x95u};
    payload.insert(payload.end(), rawChunk.begin(), rawChunk.end());
    payload.insert(payload.end(), spanChunk.begin(), spanChunk.end());
    payload.insert(payload.end(), skipChunk.begin(), skipChunk.end());
    payload.push_back(0xFEu);

    const auto verifyReader = [&](sky::ByteSpanReader reader) {
        EXPECT_EQ(reader.Offset(), 0u);
        EXPECT_EQ(reader.Size(), payload.size());
        EXPECT_EQ(reader.Remaining(), payload.size());

        uint8_t  v8  = 0;
        uint16_t v16 = 0;
        uint32_t v32 = 0;
        uint64_t v64 = 0;

        ASSERT_TRUE(reader.ReadU8(v8));
        EXPECT_EQ(v8, 0x7Fu);
        EXPECT_EQ(reader.Offset(), 1u);

        ASSERT_TRUE(reader.ReadU16LE(v16));
        EXPECT_EQ(v16, 0xBEEFu);
        EXPECT_EQ(reader.Offset(), 3u);

        ASSERT_TRUE(reader.ReadU32LE(v32));
        EXPECT_EQ(v32, 0x12345678u);
        EXPECT_EQ(reader.Offset(), 7u);

        ASSERT_TRUE(reader.ReadU64LE(v64));
        EXPECT_EQ(v64, 0x1122334455667788ull);
        EXPECT_EQ(reader.Offset(), 15u);
        EXPECT_EQ(reader.Remaining(), payload.size() - 15u);

        std::array<uint8_t, 4> readRaw = {};
        ASSERT_TRUE(reader.ReadBytes(readRaw.data(), readRaw.size()));
        EXPECT_EQ(readRaw, rawChunk);
        EXPECT_EQ(reader.Offset(), 19u);

        std::span<const uint8_t> readSpan;
        ASSERT_TRUE(reader.ReadSpan(spanChunk.size(), readSpan));
        ASSERT_EQ(readSpan.size(), spanChunk.size());
        EXPECT_EQ(std::memcmp(readSpan.data(), spanChunk.data(), spanChunk.size()), 0);
        EXPECT_EQ(readSpan.data(), payload.data() + 19u);
        EXPECT_EQ(reader.Offset(), 22u);

        ASSERT_TRUE(reader.Skip(skipChunk.size()));
        EXPECT_EQ(reader.Offset(), 27u);
        EXPECT_EQ(reader.Remaining(), 1u);

        uint8_t tail = 0;
        ASSERT_TRUE(reader.ReadU8(tail));
        EXPECT_EQ(tail, 0xFEu);
        EXPECT_EQ(reader.Offset(), payload.size());
        EXPECT_EQ(reader.Remaining(), 0u);
    };

    verifyReader(sky::ByteSpanReader(std::span<const uint8_t>(payload)));
    verifyReader(sky::ByteSpanReader(payload.data(), payload.size()));
}

TEST(CoreBinaryCodecBlindTest, ByteSpanReaderZeroLengthOperations)
{
    const std::array<uint8_t, 2> sentinelSrc = {0x55u, 0x66u};

    sky::ByteSpanReader emptySpanReader{std::span<const uint8_t>{}};
    EXPECT_EQ(emptySpanReader.Offset(), 0u);
    EXPECT_EQ(emptySpanReader.Size(), 0u);
    EXPECT_EQ(emptySpanReader.Remaining(), 0u);

    std::span<const uint8_t> outSpan = sentinelSrc;
    EXPECT_TRUE(emptySpanReader.ReadBytes(nullptr, 0u));
    EXPECT_TRUE(emptySpanReader.ReadSpan(0u, outSpan));
    EXPECT_TRUE(outSpan.empty());
    EXPECT_TRUE(emptySpanReader.Skip(0u));
    EXPECT_EQ(emptySpanReader.Offset(), 0u);

    sky::ByteSpanReader nullPtrReader(nullptr, 0u);
    EXPECT_EQ(nullPtrReader.Size(), 0u);
    EXPECT_TRUE(nullPtrReader.ReadBytes(nullptr, 0u));
    EXPECT_TRUE(nullPtrReader.Skip(0u));

    const std::array<uint8_t, 3> data = {0x01u, 0x02u, 0x03u};
    sky::ByteSpanReader          reader(data);
    std::array<uint8_t, 2>       dstBuf = {0xAAu, 0xBBu};

    EXPECT_TRUE(reader.ReadBytes(dstBuf.data(), 0u));
    EXPECT_EQ(dstBuf, (std::array<uint8_t, 2>{0xAAu, 0xBBu}));
    EXPECT_EQ(reader.Offset(), 0u);

    uint8_t first = 0;
    ASSERT_TRUE(reader.ReadU8(first));
    EXPECT_EQ(first, 0x01u);

    outSpan = sentinelSrc;
    EXPECT_TRUE(reader.ReadSpan(0u, outSpan));
    EXPECT_TRUE(outSpan.empty());
    EXPECT_EQ(reader.Offset(), 1u);

    ASSERT_TRUE(reader.Skip(2u));
    EXPECT_EQ(reader.Remaining(), 0u);

    outSpan = sentinelSrc;
    EXPECT_TRUE(reader.ReadBytes(nullptr, 0u));
    EXPECT_TRUE(reader.ReadSpan(0u, outSpan));
    EXPECT_TRUE(outSpan.empty());
    EXPECT_TRUE(reader.Skip(0u));
    EXPECT_EQ(reader.Offset(), 3u);
}

TEST(CoreBinaryCodecBlindTest, ByteSpanReaderTruncatedReadsPreserveOffsetAndOutputs)
{
    const std::array<uint8_t, 2> sentinelSpanSrc = {0x19u, 0x29u};

    // Empty buffer rejects every non-zero read without clobbering outputs.
    {
        sky::ByteSpanReader      reader{std::span<const uint8_t>{}};
        uint8_t                  v8   = 0x5Au;
        uint16_t                 v16  = 0x5A5Au;
        uint32_t                 v32  = 0x5A5A5A5Au;
        uint64_t                 v64  = 0x5A5A5A5A5A5A5A5Aull;
        std::array<uint8_t, 4>   buf  = {0xCCu, 0xCCu, 0xCCu, 0xCCu};
        std::span<const uint8_t> span = sentinelSpanSrc;

        EXPECT_FALSE(reader.ReadU8(v8));
        EXPECT_FALSE(reader.ReadU16LE(v16));
        EXPECT_FALSE(reader.ReadU32LE(v32));
        EXPECT_FALSE(reader.ReadU64LE(v64));
        EXPECT_FALSE(reader.ReadBytes(buf.data(), 1u));
        EXPECT_FALSE(reader.ReadSpan(1u, span));
        EXPECT_FALSE(reader.Skip(1u));

        EXPECT_EQ(reader.Offset(), 0u);
        EXPECT_EQ(reader.Remaining(), 0u);
        EXPECT_EQ(v8, 0x5Au);
        EXPECT_EQ(v16, 0x5A5Au);
        EXPECT_EQ(v32, 0x5A5A5A5Au);
        EXPECT_EQ(v64, 0x5A5A5A5A5A5A5A5Aull);
        EXPECT_EQ(buf, (std::array<uint8_t, 4>{0xCCu, 0xCCu, 0xCCu, 0xCCu}));
        EXPECT_EQ(span.data(), sentinelSpanSrc.data());
        EXPECT_EQ(span.size(), sentinelSpanSrc.size());
    }

    // Exact N - 1 truncation boundaries for U16, U32, U64, ReadBytes, ReadSpan, and Skip.
    {
        const std::array<uint8_t, 7> data = {0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u};
        sky::ByteSpanReader          reader(data);

        uint64_t v64 = 0xDEADBEEF12345678ull;
        EXPECT_FALSE(reader.ReadU64LE(v64));
        EXPECT_EQ(v64, 0xDEADBEEF12345678ull);
        EXPECT_EQ(reader.Offset(), 0u);

        uint32_t v32 = 0;
        ASSERT_TRUE(reader.ReadU32LE(v32));
        EXPECT_EQ(v32, 0x44332211u);
        EXPECT_EQ(reader.Remaining(), 3u);

        uint32_t v32Sentinel = 0xCAFEBABEu;
        EXPECT_FALSE(reader.ReadU32LE(v32Sentinel));
        EXPECT_EQ(v32Sentinel, 0xCAFEBABEu);
        EXPECT_EQ(reader.Offset(), 4u);

        std::array<uint8_t, 4> buf = {0xEEu, 0xEEu, 0xEEu, 0xEEu};
        EXPECT_FALSE(reader.ReadBytes(buf.data(), 4u));
        EXPECT_EQ(buf, (std::array<uint8_t, 4>{0xEEu, 0xEEu, 0xEEu, 0xEEu}));
        EXPECT_EQ(reader.Offset(), 4u);

        std::span<const uint8_t> span = sentinelSpanSrc;
        EXPECT_FALSE(reader.ReadSpan(4u, span));
        EXPECT_EQ(span.data(), sentinelSpanSrc.data());
        EXPECT_EQ(span.size(), sentinelSpanSrc.size());
        EXPECT_EQ(reader.Offset(), 4u);

        EXPECT_FALSE(reader.Skip(4u));
        EXPECT_EQ(reader.Offset(), 4u);

        uint16_t v16 = 0;
        ASSERT_TRUE(reader.ReadU16LE(v16));
        EXPECT_EQ(v16, 0x6655u);
        EXPECT_EQ(reader.Remaining(), 1u);

        uint16_t v16Sentinel = 0x7788u;
        EXPECT_FALSE(reader.ReadU16LE(v16Sentinel));
        EXPECT_EQ(v16Sentinel, 0x7788u);
        EXPECT_EQ(reader.Offset(), 6u);

        uint8_t last = 0;
        ASSERT_TRUE(reader.ReadU8(last));
        EXPECT_EQ(last, 0x77u);
        EXPECT_EQ(reader.Remaining(), 0u);
    }
}

TEST(CoreBinaryCodecBlindTest, ByteSpanReaderSizeTOverflowProtection)
{
    const std::array<uint8_t, 16> data = {
        0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u,
        0x08u, 0x09u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Du, 0x0Eu, 0x0Fu,
    };
    const std::array<uint8_t, 2> sentinelSpanSrc = {0xABu, 0xCDu};

    sky::ByteSpanReader reader(data);
    ASSERT_TRUE(reader.Skip(5u));
    ASSERT_EQ(reader.Offset(), 5u);

    constexpr size_t kMaxSize = std::numeric_limits<size_t>::max();
    const std::array<size_t, 4> overflowCounts = {
        kMaxSize,
        kMaxSize - 4u,
        kMaxSize - 1u,
        (kMaxSize / 2u) + 1u,
    };

    std::array<uint8_t, 8>   buf  = {0x99u, 0x99u, 0x99u, 0x99u, 0x99u, 0x99u, 0x99u, 0x99u};
    std::span<const uint8_t> span = sentinelSpanSrc;

    for (const size_t count : overflowCounts) {
        EXPECT_FALSE(reader.Skip(count));
        EXPECT_EQ(reader.Offset(), 5u);
        EXPECT_EQ(reader.Remaining(), 11u);

        EXPECT_FALSE(reader.ReadBytes(buf.data(), count));
        EXPECT_EQ(reader.Offset(), 5u);
        EXPECT_EQ(buf[0], 0x99u);

        EXPECT_FALSE(reader.ReadSpan(count, span));
        EXPECT_EQ(reader.Offset(), 5u);
        EXPECT_EQ(span.data(), sentinelSpanSrc.data());
        EXPECT_EQ(span.size(), sentinelSpanSrc.size());
    }

    uint8_t nextByte = 0;
    ASSERT_TRUE(reader.ReadU8(nextByte));
    EXPECT_EQ(nextByte, 0x05u);
    EXPECT_EQ(reader.Offset(), 6u);
}

TEST(CoreFileSystemBlindTest, ToNativeFsPathEmptyRelativeShortAndLongPaths)
{
    const std::filesystem::path emptyPath;
    EXPECT_TRUE(sky::ToNativeFsPath(emptyPath).empty());

    const std::filesystem::path relPath = std::filesystem::path("assets") / "textures" / "albedo.png";
    const auto                  nativeRel = sky::ToNativeFsPath(relPath);
    EXPECT_FALSE(nativeRel.empty());

    const std::filesystem::path shortAbs = std::filesystem::temp_directory_path() / "sky_short_file.bin";
    const auto                  nativeShort = sky::ToNativeFsPath(shortAbs);
    EXPECT_FALSE(nativeShort.empty());

    std::filesystem::path longPath = std::filesystem::temp_directory_path();
    for (int i = 0; i < 16; ++i) {
        longPath /= "segment_0123456789ab";
    }
    longPath /= "payload.bin";
    ASSERT_GE(longPath.native().size(), 260u);

    const auto nativeLong = sky::ToNativeFsPath(longPath);
    EXPECT_FALSE(nativeLong.empty());

#ifdef _WIN32
    const std::wstring nativeLongW = nativeLong.wstring();
    EXPECT_EQ(nativeLongW.rfind(L"\\\\?\\", 0), 0u);
    EXPECT_EQ(sky::ToNativeFsPath(nativeLong), nativeLong);

    const std::filesystem::path alreadyPrefixed(L"\\\\?\\C:\\sky_short\\data.bin");
    EXPECT_EQ(sky::ToNativeFsPath(alreadyPrefixed), alreadyPrefixed);

    std::wstring uncLong = L"\\\\fileserver\\share";
    for (int i = 0; i < 16; ++i) {
        uncLong += L"\\segment_0123456789ab";
    }
    const std::filesystem::path uncPath(uncLong);
    const auto                  nativeUnc = sky::ToNativeFsPath(uncPath);
    EXPECT_EQ(nativeUnc.wstring().rfind(L"\\\\?\\UNC\\", 0), 0u);
    EXPECT_EQ(sky::ToNativeFsPath(nativeUnc), nativeUnc);
#else
    EXPECT_EQ(nativeRel, relPath);
    EXPECT_EQ(nativeShort, shortAbs);
    EXPECT_EQ(nativeLong, longPath);
    EXPECT_EQ(sky::ToNativeFsPath(nativeLong), longPath);
#endif
}

TEST(CoreSha256BlindTest, StandardVectorsAndBlockBoundaries)
{
    const std::string emptyHash = sky::Sha256Hex(std::span<const uint8_t>{});
    EXPECT_TRUE(IsLowerHex64(emptyHash));
    EXPECT_EQ(emptyHash, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    const std::string abcHash = sky::Sha256Hex(AsBytes("abc"));
    EXPECT_TRUE(IsLowerHex64(abcHash));
    EXPECT_EQ(abcHash, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // 56-byte NIST vector crosses the 64-byte padding spillover threshold.
    const std::string nist56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    EXPECT_EQ(sky::Sha256Hex(AsBytes(nist56)), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // 112-byte multi-block NIST vector.
    const std::string nist112 =
        "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
        "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    EXPECT_EQ(sky::Sha256Hex(AsBytes(nist112)), "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");

    // Exact 55 / 56 / 64 / 1000 byte block boundaries.
    const std::string a55(55u, 'a');
    const std::string a56(56u, 'a');
    const std::string a64(64u, 'a');
    const std::string a1000(1000u, 'a');
    EXPECT_EQ(sky::Sha256Hex(AsBytes(a55)), "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
    EXPECT_EQ(sky::Sha256Hex(AsBytes(a56)), "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
    EXPECT_EQ(sky::Sha256Hex(AsBytes(a64)), "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
    EXPECT_EQ(sky::Sha256Hex(AsBytes(a1000)), "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");

    // Arbitrary binary bytes including embedded NULs and high-bit octets.
    const std::array<uint8_t, 7> binData = {0x00u, 0x01u, 0x7Fu, 0x80u, 0xFEu, 0xFFu, 0x00u};
    EXPECT_EQ(sky::Sha256Hex(binData), "95bace44d3e60544f9e459550b0627d91cd89145f73a2bc8e6e5cccb6976acab");
}

TEST(CoreSha256BlindTest, ConcurrentDeterminism)
{
    constexpr int            kThreads = 4;
    std::vector<std::string> results(kThreads);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    const std::string input(1000u, 'a');
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (int iter = 0; iter < 64; ++iter) {
                results[t] = sky::Sha256Hex(AsBytes(input));
            }
        });
    }
    for (auto &worker : workers) {
        worker.join();
    }

    for (const auto &digest : results) {
        EXPECT_EQ(digest, "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");
    }
}

TEST(CoreStringBlindTest, ToLowerAsciiBoundariesHighBytesAndEmbeddedNuls)
{
    EXPECT_EQ(sky::ToLowerAscii(""), "");
    EXPECT_EQ(sky::ToLowerAscii("ABCDEFGHIJKLMNOPQRSTUVWXYZ"), "abcdefghijklmnopqrstuvwxyz");
    EXPECT_EQ(sky::ToLowerAscii("abcdefghijklmnopqrstuvwxyz"), "abcdefghijklmnopqrstuvwxyz");
    EXPECT_EQ(sky::ToLowerAscii("0123456789!@#$%^&*()-_=+[]{}|;:',.<>?/~` \t\r\n"),
              "0123456789!@#$%^&*()-_=+[]{}|;:',.<>?/~` \t\r\n");

    // Immediate neighbors of 'A' (0x41) and 'Z' (0x5A) must remain untouched.
    EXPECT_EQ(sky::ToLowerAscii("@AZ[`az{"), "@az[`az{");

    // High-bit UTF-8 / raw bytes must pass through byte-for-byte unchanged (no locale folding).
    const std::string utf8Mixed = "Path/\xC3\x89\xC3\x9C\xE4\xB8\xAD\x80\xFF/File.BIN";
    const std::string utf8Expect = "path/\xC3\x89\xC3\x9C\xE4\xB8\xAD\x80\xFF/file.bin";
    const std::string utf8Lower = sky::ToLowerAscii(utf8Mixed);
    EXPECT_EQ(utf8Lower, utf8Expect);
    EXPECT_EQ(sky::ToLowerAscii(utf8Lower), utf8Expect);

    // Embedded NUL bytes must be preserved with exact length.
    const std::string      withNuls("A\0B\0Z", 5u);
    const std::string      expectedNuls("a\0b\0z", 5u);
    const std::string      foldedNuls = sky::ToLowerAscii(withNuls);
    EXPECT_EQ(foldedNuls.size(), 5u);
    EXPECT_EQ(foldedNuls, expectedNuls);
}
