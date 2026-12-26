#include <animation/assets/AnimationAsset.h>
#include <animation/core/AnimationClip.h>
#include <animation/core/AnimationEvent.h>
#include <animation/core/AnimationTypes.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/math/Quaternion.h>
#include <core/math/Transform.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/serialization/BinaryArchive.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <vector>

using namespace sky;
using namespace sky::animation;

namespace {

    AnimationClipAssetData MakeValidRawClipAssetData(std::vector<uint8_t> &outBulk)
    {
        AnimationClip clip(Name("HeroSprint"));
        clip.SetFrameRate(60.f);
        clip.SetSourceFrameCount(61);

        AnimBoneTrack rootTrack;
        rootTrack.boneName        = Name("Hips");
        rootTrack.position.times  = {0, 30, 60};
        rootTrack.position.values = {Vector3(0.f, 1.f, 0.f), Vector3(0.f, 1.2f, 1.5f), Vector3(0.f, 1.f, 3.f)};
        rootTrack.scale.times     = {0, 60};
        rootTrack.scale.values    = {Vector3(1.f, 1.f, 1.f), Vector3(1.f, 1.f, 1.f)};
        rootTrack.rotation.times  = {0, 60};
        rootTrack.rotation.values = {Quaternion(1.f, 0.f, 0.f, 0.f), Quaternion(1.f, 0.f, 0.f, 0.f)};
        EXPECT_TRUE(clip.AddTrack(std::move(rootTrack)));

        AnimFloatCurveTrack curve;
        curve.curveName   = Name("FootContact");
        curve.keys.times  = {0, 30, 60};
        curve.keys.values = {0.f, 1.f, 0.f};
        EXPECT_TRUE(clip.AddCurve(std::move(curve)));

        AnimEventMarker marker;
        marker.time        = 0.5f;
        marker.name        = Name("footstep.left");
        marker.payloadJson = R"({"surface":"stone"})";
        marker.targetKind  = AnimNotifyTargetKind::Socket;
        marker.targetName  = Name("foot_l");
        marker.minWeight   = 0.25f;
        EXPECT_TRUE(clip.AddEvent(std::move(marker)));

        AnimNotifyState state;
        state.startTime    = 0.1f;
        state.endTime      = 0.7f;
        state.name         = Name("trail.active");
        state.payloadJson  = R"({"intensity":1})";
        state.targetKind   = AnimNotifyTargetKind::Bone;
        state.targetName   = Name("Hips");
        state.followTarget = true;
        state.minWeight    = 0.2f;
        EXPECT_TRUE(clip.AddNotifyState(std::move(state)));

        AnimationClipAssetData data;
        AnimAclBuildHint       hint;
        hint.enabled = false;
        EXPECT_TRUE(data.PopulateFromClip(clip, Uuid::CreateWithSeed(77), hint));
        EXPECT_TRUE(data.BuildBulk(outBulk));
        EXPECT_FALSE(outBulk.empty());
        return data;
    }

    AnimationClipAssetData MakeValidAclClipAssetData(uint64_t &outBulkSize)
    {
        AnimationClipAssetData data;
        data.version           = AnimationClipAssetData::CURRENT_VERSION;
        data.name              = "HeroAclIdle";
        data.frameRate         = 30.f;
        data.skeleton          = Uuid::CreateWithSeed(88);
        data.sourceFrameCount  = 30;
        data.encoding          = ClipTrackEncoding::Acl;
        data.aclSkeletonLayout = 0x123456789ABCDEF0ull;
        data.aclNumBones       = 4;
        data.aclNumSamples     = 30;
        data.aclBlob           = AnimBulkSlice{0u, 256u};
        data.validation        = AnimationStatus::Ok();
        outBulkSize            = 256u;
        return data;
    }

    std::vector<uint8_t> SerializeClipData(const AnimationClipAssetData &data)
    {
        OMemoryArchive      mem;
        BinaryOutputArchive out(mem);
        data.Save(out);
        EXPECT_TRUE(out.IsValid());
        const auto *raw = reinterpret_cast<const uint8_t *>(mem.Data());
        return std::vector<uint8_t>(raw, raw + mem.Size());
    }

    void ExpectClipStateUnchanged(const AnimationClipAssetData &actual, const AnimationClipAssetData &expected)
    {
        EXPECT_EQ(actual.version, expected.version);
        EXPECT_EQ(actual.name, expected.name);
        EXPECT_FLOAT_EQ(actual.frameRate, expected.frameRate);
        EXPECT_EQ(actual.skeleton, expected.skeleton);
        EXPECT_EQ(actual.sourceFrameCount, expected.sourceFrameCount);
        EXPECT_EQ(actual.encoding, expected.encoding);
        EXPECT_EQ(actual.aclSkeletonLayout, expected.aclSkeletonLayout);
        EXPECT_EQ(actual.aclNumBones, expected.aclNumBones);
        EXPECT_EQ(actual.aclNumSamples, expected.aclNumSamples);
        EXPECT_EQ(actual.aclBlob.offset, expected.aclBlob.offset);
        EXPECT_EQ(actual.aclBlob.size, expected.aclBlob.size);
        EXPECT_EQ(actual.channels.size(), expected.channels.size());
        EXPECT_EQ(actual.curves.size(), expected.curves.size());
        EXPECT_EQ(actual.events.size(), expected.events.size());
        EXPECT_EQ(actual.notifyStates.size(), expected.notifyStates.size());
        EXPECT_EQ(actual.IsLoadValid(), expected.IsLoadValid());
        if (!actual.channels.empty() && !expected.channels.empty()) {
            EXPECT_EQ(actual.channels[0].name, expected.channels[0].name);
            EXPECT_EQ(actual.channels[0].posTimes.offset, expected.channels[0].posTimes.offset);
            EXPECT_EQ(actual.channels[0].posTimes.size, expected.channels[0].posTimes.size);
        }
        if (!actual.curves.empty() && !expected.curves.empty()) {
            EXPECT_EQ(actual.curves[0].name, expected.curves[0].name);
        }
        if (!actual.events.empty() && !expected.events.empty()) {
            EXPECT_EQ(actual.events[0].name, expected.events[0].name);
        }
        if (!actual.notifyStates.empty() && !expected.notifyStates.empty()) {
            EXPECT_EQ(actual.notifyStates[0].name, expected.notifyStates[0].name);
        }
    }

    // Locate the first differing byte between two serialized streams that vary in one field.
    bool FindFirstDiffOffset(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, size_t &outOffset)
    {
        const size_t minLen = std::min(a.size(), b.size());
        for (size_t i = 0; i < minLen; ++i) {
            if (a[i] != b[i]) {
                outOffset = i;
                return true;
            }
        }
        return false;
    }

} // namespace

TEST(AnimationClipValidateBulkBlindTest, AcceptsValidRawAndAclBulkSlices)
{
    std::vector<uint8_t> rawBulk;
    const auto           rawData = MakeValidRawClipAssetData(rawBulk);
    EXPECT_TRUE(rawData.ValidateBulk(rawBulk.size()));
    EXPECT_TRUE(rawData.ValidateBulk(rawBulk.size() + 64u));

    uint64_t   aclBulkSize = 0;
    const auto aclData     = MakeValidAclClipAssetData(aclBulkSize);
    EXPECT_TRUE(aclData.ValidateBulk(aclBulkSize));
    EXPECT_TRUE(aclData.ValidateBulk(aclBulkSize + 128u));
}

TEST(AnimationClipValidateBulkBlindTest, RejectsZeroByteAndTruncatedBulkForRawAndAcl)
{
    std::vector<uint8_t> rawBulk;
    const auto           rawData = MakeValidRawClipAssetData(rawBulk);
    ASSERT_GT(rawBulk.size(), 1u);
    EXPECT_FALSE(rawData.ValidateBulk(0u));
    EXPECT_FALSE(rawData.ValidateBulk(rawBulk.size() - 1u));

    uint64_t   aclBulkSize = 0;
    const auto aclData     = MakeValidAclClipAssetData(aclBulkSize);
    EXPECT_FALSE(aclData.ValidateBulk(0u));
    EXPECT_FALSE(aclData.ValidateBulk(aclBulkSize - 1u));
}

TEST(AnimationClipValidateBulkBlindTest, RejectsEachOutOfBoundsChannelAndCurveSlice)
{
    std::vector<uint8_t> rawBulk;
    const auto           baseline = MakeValidRawClipAssetData(rawBulk);
    const uint64_t       total    = rawBulk.size();
    ASSERT_EQ(baseline.channels.size(), 1u);
    ASSERT_EQ(baseline.curves.size(), 1u);

    const auto checkMutated = [total](AnimationClipAssetData mutated) {
        EXPECT_FALSE(mutated.ValidateBulk(total));
    };

    {
        auto d                     = baseline;
        d.channels[0].posTimes.size = static_cast<uint32_t>(total - d.channels[0].posTimes.offset + 1u);
        checkMutated(std::move(d));
    }
    {
        auto d                      = baseline;
        d.channels[0].posValues.size = static_cast<uint32_t>(total - d.channels[0].posValues.offset + 1u);
        checkMutated(std::move(d));
    }
    {
        auto d                       = baseline;
        d.channels[0].scaleTimes.size = static_cast<uint32_t>(total - d.channels[0].scaleTimes.offset + 1u);
        checkMutated(std::move(d));
    }
    {
        auto d                        = baseline;
        d.channels[0].scaleValues.size = static_cast<uint32_t>(total - d.channels[0].scaleValues.offset + 1u);
        checkMutated(std::move(d));
    }
    {
        auto d                     = baseline;
        d.channels[0].rotTimes.size = static_cast<uint32_t>(total - d.channels[0].rotTimes.offset + 1u);
        checkMutated(std::move(d));
    }
    {
        auto d                      = baseline;
        d.channels[0].rotValues.size = static_cast<uint32_t>(total - d.channels[0].rotValues.offset + 1u);
        checkMutated(std::move(d));
    }
    {
        auto d               = baseline;
        d.curves[0].times.size = static_cast<uint32_t>(total - d.curves[0].times.offset + 1u);
        checkMutated(std::move(d));
    }
    {
        auto d                = baseline;
        d.curves[0].values.size = static_cast<uint32_t>(total - d.curves[0].values.offset + 1u);
        checkMutated(std::move(d));
    }
}

TEST(AnimationClipValidateBulkBlindTest, Rejects32BitSliceOffsetPlusSizeWraparoundAndPastEndZeroSlice)
{
    const uint32_t kMax32 = std::numeric_limits<uint32_t>::max();

    {
        std::vector<uint8_t> rawBulk;
        auto                 data = MakeValidRawClipAssetData(rawBulk);
        // If added in uint32_t, (kMax32 - 7) + 16 wraps to 8 and would falsely pass.
        data.channels[0].posValues = AnimBulkSlice{kMax32 - 7u, 16u};
        EXPECT_FALSE(data.ValidateBulk(4096ull));
        EXPECT_FALSE(data.ValidateBulk(static_cast<uint64_t>(kMax32)));
        EXPECT_FALSE(data.ValidateBulk(static_cast<uint64_t>(kMax32) + 8ull));
    }
    {
        uint64_t aclBulkSize = 0;
        auto     data        = MakeValidAclClipAssetData(aclBulkSize);
        data.aclBlob         = AnimBulkSlice{kMax32 - 15u, 32u};
        EXPECT_FALSE(data.ValidateBulk(4096ull));
        EXPECT_FALSE(data.ValidateBulk(static_cast<uint64_t>(kMax32)));
        EXPECT_FALSE(data.ValidateBulk(static_cast<uint64_t>(kMax32) + 16ull));
    }
    {
        std::vector<uint8_t> rawBulk;
        auto                 data = MakeValidRawClipAssetData(rawBulk);
        // Zero-length slice with offset strictly past totalBulkSize still violates BulkSliceFits.
        data.curves[0].times = AnimBulkSlice{static_cast<uint32_t>(rawBulk.size() + 1u), 0u};
        EXPECT_FALSE(data.ValidateBulk(rawBulk.size()));
    }
}

TEST(AnimationClipValidateBulkBlindTest, AssetHandlerValidateProductBulkMatchesValidateBulk)
{
    std::vector<uint8_t>              rawBulk;
    Asset<AnimationClip>              asset;
    asset.Data() = MakeValidRawClipAssetData(rawBulk);
    const AssetHandler<AnimationClip> handler;

    EXPECT_TRUE(handler.ValidateProductBulk(asset, rawBulk.size()));
    EXPECT_FALSE(handler.ValidateProductBulk(asset, rawBulk.size() - 1u));
    EXPECT_FALSE(handler.ValidateProductBulk(asset, 0u));
}

TEST(AnimationClipLoadStagingBlindTest, LoadReturnsAnimationStatusAndDefaultStartsInvalid)
{
    static_assert(std::is_same_v<decltype(std::declval<AnimationClipAssetData &>().Load(
                                     std::declval<BinaryInputArchive &>())),
                                 AnimationStatus>);

    AnimationClipAssetData fresh;
    EXPECT_FALSE(fresh.IsLoadValid());
    EXPECT_FALSE(static_cast<bool>(fresh.validation));
    const auto initialSnapshot = fresh;

    // Empty, legacy v4, and garbage inputs must return error AnimationStatus and keep fresh untouched.
    {
        const std::vector<uint8_t> emptyBytes;
        IMemoryArchive             mem(emptyBytes.data(), emptyBytes.size());
        BinaryInputArchive         in(mem);
        const auto                 status = fresh.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(status.message.empty());
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(fresh, initialSnapshot);
    }
    {
        OMemoryArchive      memOut;
        BinaryOutputArchive out(memOut);
        out.SaveValue(4u);
        IMemoryArchive     mem(memOut.Data(), memOut.Size());
        BinaryInputArchive in(mem);
        const auto         status = fresh.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_EQ(status.error, AnimationError::UnsupportedVersion);
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(fresh, initialSnapshot);
    }
    {
        const std::vector<uint8_t> garbage(64u, 0xFFu);
        IMemoryArchive             mem(garbage.data(), garbage.size());
        BinaryInputArchive         in(mem);
        const auto                 status = fresh.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(fresh, initialSnapshot);
    }

    // clear() resets an already-loaded clip back to unloaded invalid state.
    std::vector<uint8_t> bulk;
    auto                 loaded = MakeValidRawClipAssetData(bulk);
    ASSERT_TRUE(loaded.IsLoadValid());
    loaded.clear();
    EXPECT_FALSE(loaded.IsLoadValid());
    EXPECT_FALSE(static_cast<bool>(loaded.validation));
}

TEST(AnimationClipLoadStagingBlindTest, ValidlyLoadedEmptyClipRemainsUntouchedAfterFailedLoad)
{
    // Empty name + zero channels/curves/events traps any pristine-field heuristic on Load failure.
    AnimationClip emptyClip(Name{});
    emptyClip.SetFrameRate(60.f);
    emptyClip.SetSourceFrameCount(30u);

    AnimationClipAssetData built;
    AnimAclBuildHint       hint;
    hint.enabled = false;
    ASSERT_TRUE(static_cast<bool>(built.PopulateFromClip(emptyClip, Uuid::CreateWithSeed(404), hint)));
    std::vector<uint8_t> bulk;
    ASSERT_TRUE(static_cast<bool>(built.BuildBulk(bulk)));
    const auto validBytes = SerializeClipData(built);

    AnimationClipAssetData loadedEmpty;
    {
        IMemoryArchive     mem(validBytes.data(), validBytes.size());
        BinaryInputArchive in(mem);
        const auto         status = loadedEmpty.Load(in);
        ASSERT_TRUE(static_cast<bool>(status)) << status.message;
        ASSERT_TRUE(in.IsValid());
    }
    ASSERT_TRUE(loadedEmpty.IsLoadValid());
    ASSERT_TRUE(loadedEmpty.name.empty());
    ASSERT_TRUE(loadedEmpty.channels.empty());
    ASSERT_TRUE(loadedEmpty.curves.empty());
    ASSERT_FLOAT_EQ(loadedEmpty.frameRate, 60.f);
    ASSERT_EQ(loadedEmpty.sourceFrameCount, 30u);

    const auto snapshot = loadedEmpty;

    // Empty stream.
    {
        const std::vector<uint8_t> emptyBytes;
        IMemoryArchive             mem(emptyBytes.data(), emptyBytes.size());
        BinaryInputArchive         in(mem);
        const auto                 status = loadedEmpty.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(loadedEmpty, snapshot);
    }

    // Legacy v4 stream.
    {
        auto           v4Bytes = validBytes;
        const uint32_t v4      = 4u;
        std::memcpy(v4Bytes.data(), &v4, sizeof(uint32_t));
        IMemoryArchive     mem(v4Bytes.data(), v4Bytes.size());
        BinaryInputArchive in(mem);
        const auto         status = loadedEmpty.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_EQ(status.error, AnimationError::UnsupportedVersion);
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(loadedEmpty, snapshot);
    }

    // Truncated stream.
    {
        IMemoryArchive     mem(validBytes.data(), validBytes.size() / 2u);
        BinaryInputArchive in(mem);
        const auto         status = loadedEmpty.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(loadedEmpty, snapshot);
    }

    // All-0xFF garbage stream.
    {
        const std::vector<uint8_t> garbage(96u, 0xFFu);
        IMemoryArchive             mem(garbage.data(), garbage.size());
        BinaryInputArchive         in(mem);
        const auto                 status = loadedEmpty.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(loadedEmpty, snapshot);
    }
}

TEST(AnimationClipLoadStagingBlindTest, EmptyAndWrongVersionStreamsPreserveExistingValidState)
{
    std::vector<uint8_t>       bulk;
    const auto                 baseline   = MakeValidRawClipAssetData(bulk);
    const std::vector<uint8_t> validBytes = SerializeClipData(baseline);
    const std::vector<uint8_t> emptyBytes;

    {
        auto               target = baseline;
        IMemoryArchive     mem(emptyBytes.data(), emptyBytes.size());
        BinaryInputArchive in(mem);
        const auto         status = target.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(target, baseline);
    }

    // Legacy v4 and unsupported future versions must fail without clobbering pre-existing valid state.
    for (const uint32_t badVersion : {0u, 4u, 99u}) {
        auto badData    = baseline;
        badData.version = badVersion;
        auto bytes      = SerializeClipData(badData);
        if (bytes == validBytes && bytes.size() >= sizeof(uint32_t)) {
            std::memcpy(bytes.data(), &badVersion, sizeof(uint32_t));
        }

        auto               target = baseline;
        IMemoryArchive     mem(bytes.data(), bytes.size());
        BinaryInputArchive in(mem);
        const auto         status = target.Load(in);
        EXPECT_FALSE(static_cast<bool>(status)) << "version=" << badVersion;
        EXPECT_EQ(status.error, AnimationError::UnsupportedVersion) << "version=" << badVersion;
        EXPECT_FALSE(in.IsValid()) << "version=" << badVersion;
        ExpectClipStateUnchanged(target, baseline);
    }
}

TEST(AnimationClipLoadStagingBlindTest, TruncatedStreamsAtEveryStagePreserveExistingValidState)
{
    std::vector<uint8_t>       bulk;
    const auto                 baseline   = MakeValidRawClipAssetData(bulk);
    const std::vector<uint8_t> validBytes = SerializeClipData(baseline);
    ASSERT_GT(validBytes.size(), 32u);

    const std::vector<size_t> cutPoints = {
        1u,
        4u,
        12u,
        validBytes.size() / 4u,
        validBytes.size() / 2u,
        (validBytes.size() * 3u) / 4u,
        validBytes.size() - 1u,
    };

    for (const size_t cut : cutPoints) {
        auto               target = baseline;
        IMemoryArchive     mem(validBytes.data(), cut);
        BinaryInputArchive in(mem);
        const auto         status = target.Load(in);
        EXPECT_FALSE(static_cast<bool>(status)) << "cut=" << cut;
        EXPECT_FALSE(in.IsValid()) << "cut=" << cut;
        ExpectClipStateUnchanged(target, baseline);
    }
}

TEST(AnimationClipLoadStagingBlindTest, CorruptSemanticFieldsAndOversizedCountsPreserveExistingValidState)
{
    std::vector<uint8_t>       bulk;
    const auto                 baseline   = MakeValidRawClipAssetData(bulk);
    const std::vector<uint8_t> validBytes = SerializeClipData(baseline);

    // Locate ClipTrackEncoding byte offset by diffing two valid clips (Raw vs Acl) and patch invalid enum values.
    {
        auto rawBase = baseline;
        rawBase.channels.clear();
        rawBase.curves.clear();
        rawBase.events.clear();
        rawBase.notifyStates.clear();
        auto aclBase     = rawBase;
        aclBase.encoding = ClipTrackEncoding::Acl;
        aclBase.aclBlob  = AnimBulkSlice{0u, 16u};

        const auto rawBytes  = SerializeClipData(rawBase);
        const auto aclBytes  = SerializeClipData(aclBase);
        size_t     encOffset = 0;
        ASSERT_TRUE(FindFirstDiffOffset(rawBytes, aclBytes, encOffset));

        for (const uint8_t badEnc : {static_cast<uint8_t>(ClipTrackEncoding::END), static_cast<uint8_t>(255u)}) {
            auto patched       = rawBytes;
            patched[encOffset] = badEnc;

            auto               target = baseline;
            IMemoryArchive     mem(patched.data(), patched.size());
            BinaryInputArchive in(mem);
            const auto         status = target.Load(in);
            EXPECT_FALSE(static_cast<bool>(status)) << "encoding=" << static_cast<uint32_t>(badEnc);
            EXPECT_FALSE(in.IsValid()) << "encoding=" << static_cast<uint32_t>(badEnc);
            ExpectClipStateUnchanged(target, baseline);
        }
    }

    // Locate the serialized channel-count field via differential serialization and patch an OOM count.
    {
        auto emptyChannels = baseline;
        emptyChannels.channels.clear();
        const auto withoutChannels = SerializeClipData(emptyChannels);
        size_t     countOffset     = 0;
        ASSERT_TRUE(FindFirstDiffOffset(validBytes, withoutChannels, countOffset));
        ASSERT_LE(countOffset + sizeof(uint32_t), withoutChannels.size());

        auto           corruptCount = withoutChannels;
        const uint32_t hugeCount    = 0x7FFFFFFFu;
        std::memcpy(corruptCount.data() + countOffset, &hugeCount, sizeof(uint32_t));

        auto               target = baseline;
        IMemoryArchive     mem(corruptCount.data(), corruptCount.size());
        BinaryInputArchive in(mem);
        const auto         status = target.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(target, baseline);
    }

    // All-0xFF garbage buffer must fail cleanly without mutating pre-existing valid state.
    {
        const std::vector<uint8_t> garbage(128u, 0xFFu);
        auto                       target = baseline;
        IMemoryArchive             mem(garbage.data(), garbage.size());
        BinaryInputArchive         in(mem);
        const auto                 status = target.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(target, baseline);
    }
}

TEST(AnimationClipLoadStagingBlindTest, ValidLoadCleanlyReplacesPreExistingClipState)
{
    std::vector<uint8_t> bulkA;
    const auto           clipA = MakeValidRawClipAssetData(bulkA);

    uint64_t   bulkSizeB = 0;
    const auto clipB     = MakeValidAclClipAssetData(bulkSizeB);
    const auto bytesB    = SerializeClipData(clipB);

    auto               target = clipA;
    IMemoryArchive     mem(bytesB.data(), bytesB.size());
    BinaryInputArchive in(mem);
    const auto         status = target.Load(in);

    EXPECT_TRUE(static_cast<bool>(status)) << status.message;
    EXPECT_TRUE(in.IsValid());
    EXPECT_TRUE(target.IsLoadValid());
    EXPECT_EQ(target.name, "HeroAclIdle");
    EXPECT_EQ(target.encoding, ClipTrackEncoding::Acl);
    EXPECT_EQ(target.aclBlob.size, 256u);
    EXPECT_TRUE(target.channels.empty());
    EXPECT_TRUE(target.curves.empty());
    EXPECT_TRUE(target.events.empty());
    EXPECT_TRUE(target.notifyStates.empty());
}

TEST(AnimationFrameRateUniformBlindTest, RejectsNonPositiveAndNonFiniteFrameRatesAcrossAllFiveEntrypoints)
{
    const std::vector<float> badRates = {
        0.f,
        -0.0f,
        -0.001f,
        -1.f,
        -60.f,
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
    };

    // 1 & 3. AnimationClip::Validate() and PopulateFromClip() reject every invalid frameRate.
    for (const float badRate : badRates) {
        AnimationClip emptyClip(Name("BadEmpty"));
        emptyClip.SetFrameRate(badRate);
        EXPECT_FALSE(static_cast<bool>(emptyClip.Validate()));

        AnimationClip trackedClip(Name("BadTracked"));
        trackedClip.SetFrameRate(badRate);
        AnimBoneTrack track;
        track.boneName        = Name("Root");
        track.position.times  = {0, 30};
        track.position.values = {Vector3(0.f), Vector3(1.f, 0.f, 0.f)};
        ASSERT_TRUE(static_cast<bool>(trackedClip.AddTrack(std::move(track))));
        EXPECT_FALSE(static_cast<bool>(trackedClip.Validate()));

        AnimationClipAssetData popData;
        AnimAclBuildHint       hint;
        hint.enabled = false;
        const auto popStatus = popData.PopulateFromClip(trackedClip, Uuid::CreateWithSeed(901), hint);
        EXPECT_FALSE(static_cast<bool>(popStatus));
        EXPECT_FALSE(popData.IsLoadValid());
    }

    // 2. ParseAnimJsonSource() rejects 0, negative, and non-finite frameRate literals.
    const std::vector<std::string> badJsonRates = {
        "0",
        "0.0",
        "-0.0",
        "-0.001",
        "-1.0",
        "-30",
        "1e40",
        "-1e40",
        "NaN",
        "Infinity",
        "-Infinity",
    };
    for (const auto &rateLiteral : badJsonRates) {
        const std::string json = std::string(R"({"version":5,"name":"BadJson","frameRate":)") + rateLiteral +
                                 R"(,"frameCount":10,"tracks":[]})";
        AnimationClip    outClip;
        Uuid             outSkel;
        AnimAclBuildHint outHint;
        const auto       st = ParseAnimJsonSource(json, outClip, outSkel, outHint);
        EXPECT_FALSE(static_cast<bool>(st)) << "rate=" << rateLiteral;
        EXPECT_FALSE(st.message.empty()) << "rate=" << rateLiteral;
    }

    // 4. BuildBulk() rejects every invalid frameRate directly on AnimationClipAssetData.
    for (const float badRate : badRates) {
        AnimationClipAssetData data;
        data.name             = "DirectBuildBadRate";
        data.frameRate        = badRate;
        data.sourceFrameCount = 30u;
        AnimBoneTrack track;
        track.boneName        = Name("Root");
        track.position.times  = {0, 30};
        track.position.values = {Vector3(0.f), Vector3(1.f, 0.f, 0.f)};
        data.sourceTracks.push_back(std::move(track));
        data.aclHint.enabled = false;

        std::vector<uint8_t> bulk;
        const auto           buildStatus = data.BuildBulk(bulk);
        EXPECT_FALSE(static_cast<bool>(buildStatus));
        EXPECT_FALSE(data.IsLoadValid());
    }

    // 5. Load() rejects every invalid frameRate patched into a v5 stream without mutating *this.
    std::vector<uint8_t>       validBulk;
    const auto                 baseline   = MakeValidRawClipAssetData(validBulk);
    const std::vector<uint8_t> validBytes = SerializeClipData(baseline);
    auto                       altRate    = baseline;
    altRate.frameRate                     = 24.f;
    const auto altBytes                   = SerializeClipData(altRate);
    size_t     rateOffset                 = 0;
    ASSERT_TRUE(FindFirstDiffOffset(validBytes, altBytes, rateOffset));
    const float expectedRate = baseline.frameRate;
    while (rateOffset > 0u && std::memcmp(validBytes.data() + rateOffset, &expectedRate, sizeof(float)) != 0) {
        --rateOffset;
    }
    ASSERT_LE(rateOffset + sizeof(float), validBytes.size());
    ASSERT_EQ(std::memcmp(validBytes.data() + rateOffset, &expectedRate, sizeof(float)), 0);

    for (const float badRate : badRates) {
        auto patched = validBytes;
        std::memcpy(patched.data() + rateOffset, &badRate, sizeof(float));

        auto               target = baseline;
        IMemoryArchive     mem(patched.data(), patched.size());
        BinaryInputArchive in(mem);
        const auto         status = target.Load(in);
        EXPECT_FALSE(static_cast<bool>(status));
        EXPECT_FALSE(in.IsValid());
        ExpectClipStateUnchanged(target, baseline);
    }
}

TEST(AnimationFrameRateUniformBlindTest, AcceptsSmallPositiveFiniteFrameRateAcrossAllEntrypoints)
{
    AnimationClip clip(Name("PositiveSmallRate"));
    clip.SetFrameRate(0.25f);
    clip.SetSourceFrameCount(4u);
    ASSERT_TRUE(static_cast<bool>(clip.Validate()));

    std::string json;
    ASSERT_TRUE(static_cast<bool>(WriteAnimJsonSource(clip, Uuid::CreateWithSeed(12), AnimAclBuildHint{}, json)));

    AnimationClip    parsed;
    Uuid             skel;
    AnimAclBuildHint hint;
    ASSERT_TRUE(static_cast<bool>(ParseAnimJsonSource(json, parsed, skel, hint)));
    EXPECT_FLOAT_EQ(parsed.GetFrameRate(), 0.25f);

    AnimationClipAssetData data;
    hint.enabled = false;
    ASSERT_TRUE(static_cast<bool>(data.PopulateFromClip(parsed, skel, hint)));
    std::vector<uint8_t> bulk;
    ASSERT_TRUE(static_cast<bool>(data.BuildBulk(bulk)));

    const auto         bytes = SerializeClipData(data);
    AnimationClipAssetData loaded;
    IMemoryArchive     mem(bytes.data(), bytes.size());
    BinaryInputArchive in(mem);
    const auto         loadStatus = loaded.Load(in);
    EXPECT_TRUE(static_cast<bool>(loadStatus)) << loadStatus.message;
    EXPECT_TRUE(in.IsValid());
    EXPECT_TRUE(loaded.IsLoadValid());
    EXPECT_FLOAT_EQ(loaded.frameRate, 0.25f);
}
