//
// Created on 2026/12/29.
//

#include "CoreTestHelpers.h"

#include <content/assets/CurveAsset.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/math/Curve.h>
#include <framework/asset/Asset.h>
#include <framework/serialization/BinaryArchive.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace sky;
using namespace sky::curve;

namespace {

    constexpr uint32_t kCurveFileMagic      = 0x56435243u;
    constexpr uint32_t kCurveFileVersion    = 1u;
    constexpr uint32_t kLargeClaimedKeys64K = 65536u;

    CurveAssetData MakeValidTwoChannelCurveData()
    {
        CurveAssetData data;
        data.version               = 1u;
        data.sourceHash            = uint64_t{0x1234u};
        data.valid                 = true;
        data.curve.channels        = 2u;
        data.curve.interpolation   = CurveInterpolation::CUBIC;
        data.curve.preWrap         = CurveWrap::MIRROR;
        data.curve.postWrap        = CurveWrap::REPEAT;

        CurveKey key0;
        key0.time       = 0.1f;
        key0.value      = Vector4{1.5f, -2.5f, 0.f, 0.f};
        key0.tangentIn  = Vector4{0.2f, -0.4f, 0.f, 0.f};
        key0.tangentOut = Vector4{0.8f, -1.2f, 0.f, 0.f};

        CurveKey key1;
        key1.time       = 0.9f;
        key1.value      = Vector4{3.25f, 4.75f, 0.f, 0.f};
        key1.tangentIn  = Vector4{-0.5f, 0.6f, 0.f, 0.f};
        key1.tangentOut = Vector4{0.1f, 0.3f, 0.f, 0.f};

        data.curve.keys = {key0, key1};
        return data;
    }

    std::vector<uint8_t> SerializeCurveData(const CurveAssetData &data)
    {
        OMemoryArchive      mem;
        BinaryOutputArchive out(mem);
        data.Save(out);
        EXPECT_TRUE(out.IsValid());
        const auto *raw = reinterpret_cast<const uint8_t *>(mem.Data());
        return std::vector<uint8_t>(raw, raw + mem.Size());
    }

    void SaveRawCurveStream(BinaryOutputArchive      &writer,
                            uint32_t                  magic,
                            uint32_t                  fileVersion,
                            uint32_t                  assetVersion,
                            uint64_t                  sourceHash,
                            uint32_t                  channels,
                            uint32_t                  interpolation,
                            uint32_t                  preWrap,
                            uint32_t                  postWrap,
                            uint32_t                  claimedKeyCount,
                            const std::vector<CurveKey> &actualKeys)
    {
        writer.SaveValue(magic);
        writer.SaveValue(fileVersion);
        writer.SaveValue(assetVersion);
        writer.SaveValue(sourceHash);
        writer.SaveValue(channels);
        writer.SaveValue(interpolation);
        writer.SaveValue(preWrap);
        writer.SaveValue(postWrap);
        writer.SaveValue(claimedKeyCount);
        for (const auto &k : actualKeys) {
            writer.SaveValue(k.time);
            for (int c = 0; c < 4; ++c) {
                writer.SaveValue(k.value.v[c]);
            }
            for (int c = 0; c < 4; ++c) {
                writer.SaveValue(k.tangentIn.v[c]);
            }
            for (int c = 0; c < 4; ++c) {
                writer.SaveValue(k.tangentOut.v[c]);
            }
        }
    }

    void ExpectCurveAssetUnchanged(const CurveAssetData &actual, const CurveAssetData &expected)
    {
        EXPECT_EQ(actual.valid, expected.valid);
        EXPECT_EQ(actual.IsLoadValid(), expected.IsLoadValid());
        EXPECT_EQ(actual.version, expected.version);
        EXPECT_EQ(actual.sourceHash, expected.sourceHash);
        EXPECT_EQ(actual.curve.channels, expected.curve.channels);
        EXPECT_EQ(actual.curve.interpolation, expected.curve.interpolation);
        EXPECT_EQ(actual.curve.preWrap, expected.curve.preWrap);
        EXPECT_EQ(actual.curve.postWrap, expected.curve.postWrap);
        ASSERT_EQ(actual.curve.keys.size(), expected.curve.keys.size());
        for (size_t i = 0u; i < expected.curve.keys.size(); ++i) {
            EXPECT_FLOAT_EQ(actual.curve.keys[i].time, expected.curve.keys[i].time);
            for (int c = 0; c < 4; ++c) {
                EXPECT_FLOAT_EQ(actual.curve.keys[i].value.v[c], expected.curve.keys[i].value.v[c]);
                EXPECT_FLOAT_EQ(actual.curve.keys[i].tangentIn.v[c], expected.curve.keys[i].tangentIn.v[c]);
                EXPECT_FLOAT_EQ(actual.curve.keys[i].tangentOut.v[c], expected.curve.keys[i].tangentOut.v[c]);
            }
        }
    }

} // namespace

TEST(Round2CurveLoadBlindTest, RoundTripsValidTwoChannelCurveAssetData)
{
    const auto validData = MakeValidTwoChannelCurveData();
    std::string validateError;
    ASSERT_TRUE(validData.curve.Validate(validateError)) << validateError;

    OMemoryArchive      outMem;
    BinaryOutputArchive out(outMem);
    validData.Save(out);
    ASSERT_TRUE(out.IsValid());

    IMemoryArchive     inMem(outMem.Data(), outMem.Size());
    BinaryInputArchive in(inMem);
    CurveAssetData     decoded;
    EXPECT_FALSE(decoded.IsLoadValid());
    decoded.Load(in);

    EXPECT_TRUE(in.IsValid());
    EXPECT_TRUE(decoded.valid);
    EXPECT_TRUE(decoded.IsLoadValid());
    ExpectCurveAssetUnchanged(decoded, validData);
}

TEST(Round2CurveLoadBlindTest, BadMagicAndBadVersionsInvalidateArchiveAndPreserveTarget)
{
    const auto validData = MakeValidTwoChannelCurveData();

    // Empty stream.
    {
        CurveAssetData             target = validData;
        const std::vector<uint8_t> emptyBytes;
        IMemoryArchive             inMem(reinterpret_cast<const char *>(emptyBytes.data()), emptyBytes.size());
        BinaryInputArchive         in(inMem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid());
        EXPECT_TRUE(target.valid);
        EXPECT_EQ(target.curve.keys.size(), 2u);
        EXPECT_EQ(target.sourceHash, uint64_t{0x1234u});
        ExpectCurveAssetUnchanged(target, validData);
    }

    // 1. Bad magic values.
    for (const uint32_t badMagic : {0u, 0xDEADBEEFu, kCurveFileMagic ^ 0xFFu, UINT32_MAX}) {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, badMagic, kCurveFileVersion, 1u, uint64_t{0x9999u}, 1u, 0u, 0u, 0u, 1u, {CurveKey{0.f, Vector4{1.f, 0.f, 0.f, 0.f}}});

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "magic=" << badMagic;
        EXPECT_TRUE(target.valid);
        EXPECT_EQ(target.curve.keys.size(), 2u);
        EXPECT_EQ(target.sourceHash, uint64_t{0x1234u});
        ExpectCurveAssetUnchanged(target, validData);
    }

    // 2. Bad fileVersion and bad CurveAssetData::version values.
    for (const uint32_t badFileVer : {0u, 2u, 99u, UINT32_MAX}) {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, kCurveFileMagic, badFileVer, 1u, uint64_t{0x9999u}, 1u, 0u, 0u, 0u, 1u, {CurveKey{0.f, Vector4{1.f, 0.f, 0.f, 0.f}}});

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "fileVersion=" << badFileVer;
        ExpectCurveAssetUnchanged(target, validData);
    }

    for (const uint32_t badAssetVer : {0u, 2u, 99u, UINT32_MAX}) {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, badAssetVer, uint64_t{0x9999u}, 1u, 0u, 0u, 0u, 1u,
                           {CurveKey{0.f, Vector4{1.f, 0.f, 0.f, 0.f}}});

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "assetVersion=" << badAssetVer;
        ExpectCurveAssetUnchanged(target, validData);
    }
}

TEST(Round2CurveLoadBlindTest, OutOfRangeEnumsInvalidateArchiveAndPreserveTarget)
{
    const auto          validData  = MakeValidTwoChannelCurveData();
    const std::vector<CurveKey> oneKey = {CurveKey{0.f, Vector4{1.f, 0.f, 0.f, 0.f}}};

    for (const uint32_t badInterp : {static_cast<uint32_t>(CurveInterpolation::END), 99u, 256u, UINT32_MAX}) {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, 1u, uint64_t{0x77u}, 1u, badInterp, 0u, 0u, 1u, oneKey);

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "interpolation=" << badInterp;
        ExpectCurveAssetUnchanged(target, validData);
    }

    for (const uint32_t badWrap : {static_cast<uint32_t>(CurveWrap::END), 99u, 256u, UINT32_MAX}) {
        // Out-of-range preWrap.
        {
            OMemoryArchive      outMem;
            BinaryOutputArchive out(outMem);
            SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, 1u, uint64_t{0x77u}, 1u, 0u, badWrap, 0u, 1u, oneKey);

            CurveAssetData     target = validData;
            IMemoryArchive     inMem(outMem.Data(), outMem.Size());
            BinaryInputArchive in(inMem);
            target.Load(in);

            EXPECT_FALSE(in.IsValid()) << "preWrap=" << badWrap;
            ExpectCurveAssetUnchanged(target, validData);
        }

        // Out-of-range postWrap.
        {
            OMemoryArchive      outMem;
            BinaryOutputArchive out(outMem);
            SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, 1u, uint64_t{0x77u}, 1u, 0u, 0u, badWrap, 1u, oneKey);

            CurveAssetData     target = validData;
            IMemoryArchive     inMem(outMem.Data(), outMem.Size());
            BinaryInputArchive in(inMem);
            target.Load(in);

            EXPECT_FALSE(in.IsValid()) << "postWrap=" << badWrap;
            ExpectCurveAssetUnchanged(target, validData);
        }
    }
}

TEST(Round2CurveLoadBlindTest, TruncatedStreamsClaimingHugeKeyCountInvalidateArchiveWithoutClobberingTarget)
{
    const auto validData  = MakeValidTwoChannelCurveData();
    const auto validBytes = SerializeCurveData(validData);

    // Header-only streams claiming MAX_CURVE_KEYS, 65536, and 0x7FFFFFFF keys with 0 key bytes remaining.
    for (const uint32_t claimedCount : {MAX_CURVE_KEYS, MAX_CURVE_KEYS + 1u, kLargeClaimedKeys64K, 0x7FFFFFFFu, UINT32_MAX}) {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, 1u, uint64_t{0x5555u}, 1u, 0u, 0u, 0u, claimedCount, {});

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "claimedCount=" << claimedCount;
        ExpectCurveAssetUnchanged(target, validData);
    }

    // Truncate valid serialized curve at every cut point before end-of-stream.
    for (const size_t cut : {size_t{1u}, size_t{4u}, size_t{12u}, size_t{36u}, size_t{40u}, validBytes.size() / 2u, validBytes.size() - 1u}) {
        CurveAssetData     target = validData;
        IMemoryArchive     inMem(reinterpret_cast<const char *>(validBytes.data()), cut);
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "cut=" << cut;
        ExpectCurveAssetUnchanged(target, validData);
    }
}

TEST(Round2CurveLoadBlindTest, UnsortedKeysInvalidChannelsAndNonFiniteValuesInvalidateArchiveAndPreserveTarget)
{
    const auto validData = MakeValidTwoChannelCurveData();

    // Unsorted key times (0.8f followed by 0.2f) fail Curve::Validate.
    {
        CurveKey k0;
        k0.time  = 0.8f;
        k0.value = Vector4{1.f, 2.f, 0.f, 0.f};
        CurveKey k1;
        k1.time  = 0.2f;
        k1.value = Vector4{3.f, 4.f, 0.f, 0.f};

        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, 1u, uint64_t{0x8888u}, 2u, 0u, 0u, 0u, 2u, {k0, k1});

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid());
        ExpectCurveAssetUnchanged(target, validData);
    }

    // Zero keys, invalid channel counts (0, 5), and non-finite NaN key time must also fail closed.
    {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, 1u, uint64_t{0x8888u}, 2u, 0u, 0u, 0u, 0u, {});

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid());
        ExpectCurveAssetUnchanged(target, validData);
    }

    for (const uint32_t badChannels : {0u, 5u, 99u}) {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, 1u, uint64_t{0x8888u}, badChannels, 0u, 0u, 0u, 1u,
                           {CurveKey{0.f, Vector4{1.f, 0.f, 0.f, 0.f}}});

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "channels=" << badChannels;
        ExpectCurveAssetUnchanged(target, validData);
    }

    {
        CurveKey nanKey;
        nanKey.time  = std::numeric_limits<float>::quiet_NaN();
        nanKey.value = Vector4{1.f, 0.f, 0.f, 0.f};

        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        SaveRawCurveStream(out, kCurveFileMagic, kCurveFileVersion, 1u, uint64_t{0x8888u}, 1u, 0u, 0u, 0u, 1u, {nanKey});

        CurveAssetData     target = validData;
        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid());
        ExpectCurveAssetUnchanged(target, validData);
    }

    // AssetHandler<CurveAsset>::Load must reject corrupt inputs and keep an already-populated Asset<CurveAsset> intact.
    {
        const auto asset = std::make_shared<Asset<CurveAsset>>();
        asset->Data() = validData;

        OMemoryArchive      badMem;
        BinaryOutputArchive badOut(badMem);
        SaveRawCurveStream(badOut, 0xBAD00000u, kCurveFileVersion, 1u, uint64_t{0x1u}, 1u, 0u, 0u, 0u, 1u,
                           {CurveKey{0.f, Vector4{1.f, 0.f, 0.f, 0.f}}});

        IMemoryArchive           inMem(badMem.Data(), badMem.Size());
        AssetHandler<CurveAsset> handler;
        EXPECT_FALSE(handler.Load(inMem, asset));
        ExpectCurveAssetUnchanged(asset->Data(), validData);
    }
}
