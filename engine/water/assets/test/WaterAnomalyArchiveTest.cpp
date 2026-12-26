//
// Created on 2026/12/22.
//

#include <core/archive/StreamArchive.h>
#include <cstring>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <gtest/gtest.h>
#include <limits>
#include <sstream>
#include <streambuf>
#include <string>
#include <type_traits>
#include <vector>
#include <water/assets/WaterArchive.h>
#include <water/body/OceanAnomaly.h>
#include <water/body/OceanWaterBody.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/wave/CompositeWaveSimulator.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

using namespace sky;
using namespace sky::water;

namespace {
    template <typename T>
    void PatchBytes(std::string &buf, size_t offset, const T &value)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        ASSERT_LE(offset + sizeof(T), buf.size());
        std::memcpy(buf.data() + offset, &value, sizeof(T));
    }

    struct WhirlpoolWireOffsets {
        bool   ok               = false;
        size_t countOffset      = 0;
        size_t modeOffset       = 0;
        size_t w1CenterXOffset  = 0;
        size_t coreRadiusOffset = 0;
        size_t ratioOffset      = 0;
    };

    std::string SaveBodyBytes(const IWaterBody &body);
    std::vector<size_t> DiffByteOffsets(const std::string &a, const std::string &b);

    std::vector<size_t> DiffByteOffsets(const std::string &a, const std::string &b)
    {
        std::vector<size_t> diffs;
        if (a.size() != b.size())
            return diffs;
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i] != b[i])
                diffs.push_back(i);
        }
        return diffs;
    }

    struct FailingStreamBuf final : public std::streambuf {
        explicit FailingStreamBuf(size_t inLimit) : limit(inLimit) {}
        int_type overflow(int_type ch) override
        {
            if (written >= limit)
                return traits_type::eof();
            ++written;
            return ch;
        }
        std::streamsize xsputn(const char *, std::streamsize count) override
        {
            if (written >= limit)
                return 0;
            const size_t avail = limit - written;
            const size_t take  = static_cast<size_t>(count) < avail ? static_cast<size_t>(count) : avail;
            written += take;
            return static_cast<std::streamsize>(take);
        }
        size_t limit   = 0;
        size_t written = 0;
    };

    struct SplicedLeafResult {
        bool        ok          = false;
        size_t      countOffset = 0;
        size_t      splicePos   = 0;
        std::string leafWire;
    };

    // Given two serialized buffers differing only by one appended child (same IDs/headers), extracts count offset & leaf bytes.
    SplicedLeafResult ExtractAppendedChildSlice(const std::string &smaller, const std::string &larger)
    {
        SplicedLeafResult res;
        if (larger.size() <= smaller.size())
            return res;
        const size_t leafLen  = larger.size() - smaller.size();
        size_t       countOff = std::string::npos;
        for (size_t i = 0; i < smaller.size(); ++i) {
            if (smaller[i] != larger[i]) {
                countOff = i;
                break;
            }
        }
        if (countOff == std::string::npos)
            return res;
        size_t suffixLen = 0;
        while (suffixLen < smaller.size() - countOff &&
               smaller[smaller.size() - 1u - suffixLen] == larger[larger.size() - 1u - suffixLen]) {
            ++suffixLen;
        }
        if (suffixLen > smaller.size() || larger.size() < suffixLen + leafLen)
            return res;
        res.ok          = true;
        res.countOffset = countOff;
        res.splicePos   = larger.size() - suffixLen;
        res.leafWire    = larger.substr(res.splicePos - leafLen, leafLen);
        return res;
    }

    OceanWhirlpoolFeature MakeSentinelWhirlpool(const Vector2 &center, WhirlpoolMode mode, uint32_t seed)
    {
        OceanWhirlpoolFeature w;
        w.enabled         = true;
        w.mode            = mode;
        w.centerXZ        = center;
        w.outerRadius     = 32.125f;
        w.coreRadius      = 3.625f;
        w.seamRadiusRatio = 0.78125f;
        w.tangentialSpeed = 9.25f;
        w.inflowSpeed     = 2.75f;
        w.drawdownDepth   = 6.5f;
        w.spiralArms      = 5u;
        w.spiralTwist     = 2.75f;
        w.spiralWaveAmp   = 0.45f;
        w.foamIntensity   = 0.88f;
        w.throatMist      = 0.62f;
        w.seed            = seed;
        return w;
    }

    OceanBreakingWaveFeature MakeSentinelBreakingWave(const Vector2 &center)
    {
        OceanBreakingWaveFeature b;
        b.enabled          = true;
        b.mode             = BreakingWaveMode::PLUNGING_RIBBON;
        b.centerXZ         = center;
        b.directionXZ      = {0.6f, 0.8f};
        b.crestLength      = 38.5f;
        b.wavelength       = 19.25f;
        b.waveHeight       = 4.75f;
        b.curlStrength     = 0.82f;
        b.barrelThickness  = 0.68f;
        b.phase            = 0.42f;
        b.cycleDuration    = 7.5f;
        b.phaseOffset      = 0.15f;
        b.autoLoop         = true;
        b.foamIntensity    = 0.91f;
        b.sprayIntensity   = 0.72f;
        b.trailLength      = 16.5f;
        b.emitImpactRipple = true;
        return b;
    }

    std::string SaveBodyBytes(const IWaterBody &body)
    {
        std::stringstream ss;
        {
            OStreamArchive      os(ss);
            BinaryOutputArchive out(os);
            EXPECT_FALSE(SaveWaterBody(out, body).has_value());
        }
        return ss.str();
    }

    // Derives exact serialized field offsets by differential byte comparison against identical-header copies.
    WhirlpoolWireOffsets ResolveWhirlpoolWireOffsets(const Uuid                  &bodyId,
                                                     const OceanBodyParams       &baseParams,
                                                     const OceanWhirlpoolFeature &w0,
                                                     const OceanWhirlpoolFeature &w1)
    {
        auto save = [&](std::vector<OceanWhirlpoolFeature> list) {
            OceanBodyParams p = baseParams;
            p.whirlpools      = std::move(list);
            OceanWaterBody body(bodyId, p, std::make_unique<GerstnerWaveSimulator>(), std::make_unique<InfiniteOceanGeometry>());
            return SaveBodyBytes(body);
        };

        const std::string base = save({w0, w1});
        auto              w0Mode = w0;
        w0Mode.mode              = WhirlpoolMode::HEIGHTFIELD;
        const auto modeDiff      = DiffByteOffsets(base, save({w0Mode, w1}));

        auto       w1Center = w1;
        w1Center.centerXZ.x = 123.456f;
        const auto cxDiff   = DiffByteOffsets(base, save({w0, w1Center}));

        auto       w0Core   = w0;
        w0Core.coreRadius   = 1.23456f;
        const auto coreDiff = DiffByteOffsets(base, save({w0Core, w1}));

        auto       w0Ratio   = w0;
        w0Ratio.seamRadiusRatio = 0.654321f;
        const auto ratioDiff = DiffByteOffsets(base, save({w0Ratio, w1}));

        const auto oneWp = save({w0});
        size_t     countOff = std::string::npos;
        for (size_t i = 0; i < oneWp.size(); ++i) {
            if (oneWp[i] != base[i]) {
                countOff = i;
                break;
            }
        }

        auto verifyFloatAt = [&](const std::vector<size_t> &diff, float expected) -> size_t {
            if (diff.empty() || diff.front() + sizeof(float) > base.size())
                return std::string::npos;
            float actual = 0.f;
            std::memcpy(&actual, base.data() + diff.front(), sizeof(float));
            return actual == expected ? diff.front() : std::string::npos;
        };

        WhirlpoolWireOffsets out;
        out.countOffset      = countOff;
        out.modeOffset       = modeDiff.empty() ? std::string::npos : modeDiff.front();
        out.w1CenterXOffset  = verifyFloatAt(cxDiff, w1.centerXZ.x);
        out.coreRadiusOffset = verifyFloatAt(coreDiff, w0.coreRadius);
        out.ratioOffset      = verifyFloatAt(ratioDiff, w0.seamRadiusRatio);
        out.ok               = out.countOffset != std::string::npos && out.modeOffset != std::string::npos &&
                 out.w1CenterXOffset != std::string::npos && out.coreRadiusOffset != std::string::npos &&
                 out.ratioOffset != std::string::npos;
        return out;
    }

    std::string SaveSyncBytes(const WaterSessionSyncState &sync)
    {
        std::stringstream ss;
        {
            OStreamArchive      os(ss);
            BinaryOutputArchive out(os);
            EXPECT_FALSE(SaveWaterSyncState(out, sync).has_value());
        }
        return ss.str();
    }

    std::string SaveCheckpointBytes(const WaterCheckpoint &cp)
    {
        std::stringstream ss;
        {
            OStreamArchive      os(ss);
            BinaryOutputArchive out(os);
            EXPECT_FALSE(SaveWaterCheckpoint(out, cp).has_value());
        }
        return ss.str();
    }
} // namespace

TEST(WaterAnomalyArchive, V5RoundTripsBodyCheckpointAndSyncStateWithAnomalies)
{
    OceanBodyParams params;
    params.whirlpools = {
        MakeSentinelWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 0x51A2B3C4u),
        MakeSentinelWhirlpool({80.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 0x51A2B3C5u),
        MakeSentinelWhirlpool({10.f, 5.f}, WhirlpoolMode::HEIGHTFIELD, 0x51A2B3C6u),
    };
    params.breakingWaves = {
        MakeSentinelBreakingWave({-20.f, 15.f}),
    };

    OceanWaterBody body(Uuid::Create(), params, std::make_unique<GerstnerWaveSimulator>(), std::make_unique<InfiniteOceanGeometry>());
    const std::string bodyBytes = SaveBodyBytes(body);
    ASSERT_GT(bodyBytes.size(), 16u);
    uint32_t version = 0;
    std::memcpy(&version, bodyBytes.data() + 4, sizeof(version));
    EXPECT_EQ(version, 5u);

    std::unique_ptr<IWaterBody> loadedBody;
    {
        std::istringstream isRaw(bodyBytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        ASSERT_FALSE(LoadWaterBody(in, loadedBody).has_value());
    }
    ASSERT_NE(loadedBody, nullptr);
    const auto &loadedParams = static_cast<const OceanWaterBody &>(*loadedBody).GetParams();
    ASSERT_EQ(loadedParams.whirlpools.size(), 3u);
    EXPECT_EQ(loadedParams.whirlpools[0].mode, WhirlpoolMode::POLAR_FUNNEL);
    EXPECT_FLOAT_EQ(loadedParams.whirlpools[0].seamRadiusRatio, 0.78125f);
    EXPECT_EQ(loadedParams.whirlpools[0].seed, 0x51A2B3C4u);
    EXPECT_EQ(loadedParams.whirlpools[1].centerXZ.x, 80.f);
    EXPECT_EQ(loadedParams.whirlpools[2].mode, WhirlpoolMode::HEIGHTFIELD);
    ASSERT_EQ(loadedParams.breakingWaves.size(), 1u);
    EXPECT_EQ(loadedParams.breakingWaves[0].mode, BreakingWaveMode::PLUNGING_RIBBON);
    EXPECT_FLOAT_EQ(loadedParams.breakingWaves[0].trailLength, 16.5f);
    EXPECT_TRUE(loadedParams.breakingWaves[0].emitImpactRipple);

    // WaterCheckpoint v5 round-trip.
    WaterCheckpoint cp;
    cp.config.defaultOcean = params;
    cp.tick                = 77u;
    const std::string cpBytes = SaveCheckpointBytes(cp);
    std::memcpy(&version, cpBytes.data() + 4, sizeof(version));
    EXPECT_EQ(version, 5u);
    WaterCheckpoint loadedCp;
    {
        std::istringstream isRaw(cpBytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        ASSERT_FALSE(LoadWaterCheckpoint(in, loadedCp).has_value());
    }
    EXPECT_EQ(loadedCp.tick, 77u);
    ASSERT_EQ(loadedCp.config.defaultOcean.whirlpools.size(), 3u);
    EXPECT_EQ(loadedCp.config.defaultOcean.breakingWaves.size(), 1u);

    // WaterSessionSyncState v5 round-trip with oceanAnomalies.
    WaterSessionSyncState sync;
    sync.clock.authorityTick = 123u;
    WaterBodySyncState bodySync;
    bodySync.bodyId   = Uuid::Create();
    bodySync.bodyType = WaterBodyType::OCEAN;
    WaterWaveSimulatorSyncState waveSync;
    waveSync.kind           = WaterWaveSimulatorKind::GERSTNER;
    waveSync.capability     = {true, false};
    waveSync.gerstner       = GerstnerWaveConfig{};
    bodySync.wave           = std::move(waveSync);
    OceanAnomalySyncState anomalySync;
    anomalySync.whirlpools    = params.whirlpools;
    anomalySync.breakingWaves = params.breakingWaves;
    bodySync.oceanAnomalies   = std::move(anomalySync);
    sync.bodies.push_back(std::move(bodySync));

    const std::string syncBytes = SaveSyncBytes(sync);
    std::memcpy(&version, syncBytes.data() + 4, sizeof(version));
    EXPECT_EQ(version, 5u);

    WaterSessionSyncState loadedSync;
    {
        std::istringstream isRaw(syncBytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        ASSERT_FALSE(LoadWaterSyncState(in, loadedSync).has_value());
    }
    EXPECT_EQ(loadedSync.clock.authorityTick, 123u);
    ASSERT_EQ(loadedSync.bodies.size(), 1u);
    ASSERT_TRUE(loadedSync.bodies[0].oceanAnomalies.has_value());
    ASSERT_EQ(loadedSync.bodies[0].oceanAnomalies->whirlpools.size(), 3u);
    ASSERT_EQ(loadedSync.bodies[0].oceanAnomalies->breakingWaves.size(), 1u);
    EXPECT_FLOAT_EQ(loadedSync.bodies[0].oceanAnomalies->whirlpools[0].outerRadius, 32.125f);
    EXPECT_FLOAT_EQ(loadedSync.bodies[0].oceanAnomalies->breakingWaves[0].waveHeight, 4.75f);
}

TEST(WaterAnomalyArchive, V5RejectsTruncationLegacyVersionBadFieldsAndOverlapWithoutMutatingOut)
{
    OceanBodyParams params;
    auto            w0 = MakeSentinelWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 0x13572468u);
    auto            w1 = MakeSentinelWhirlpool({80.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 0x24681357u);
    params.whirlpools    = {w0, w1};
    params.breakingWaves = {MakeSentinelBreakingWave({20.f, 20.f})};

    const Uuid bodyId = Uuid::Create();
    OceanWaterBody body(bodyId, params, std::make_unique<GerstnerWaveSimulator>(), std::make_unique<InfiniteOceanGeometry>());
    const std::string validBody = SaveBodyBytes(body);

    auto expectBodyRejected = [&](const std::string &bytes, const char *label) {
        std::unique_ptr<IWaterBody> sentinel = std::make_unique<OceanWaterBody>(
            Uuid::Create(), OceanBodyParams{}, std::make_unique<GerstnerWaveSimulator>(), std::make_unique<InfiniteOceanGeometry>());
        const IWaterBody *origPtr = sentinel.get();
        std::istringstream isRaw(bytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterBody(in, sentinel).has_value()) << label;
        EXPECT_EQ(sentinel.get(), origPtr) << label;
    };

    // Legacy v4 header rejected.
    {
        std::string    v4 = validBody;
        const uint32_t oldVer = 4u;
        PatchBytes(v4, 4, oldVer);
        expectBodyRejected(v4, "legacy v4 body");
    }

    // Truncations at multiple offsets rejected.
    for (const size_t cut : {size_t{0}, size_t{4}, size_t{8}, validBody.size() / 4, validBody.size() / 2, validBody.size() - 1}) {
        expectBodyRejected(validBody.substr(0, cut), "truncated body");
    }

    // Resolve exact serialized field offsets without scanning heuristics.
    const auto wpOff = ResolveWhirlpoolWireOffsets(bodyId, params, w0, w1);
    ASSERT_TRUE(wpOff.ok);

    // Invalid seamRadiusRatio rejected.
    {
        std::string bad = validBody;
        const float invalidRatio = 0.95f;
        PatchBytes(bad, wpOff.ratioOffset, invalidRatio);
        expectBodyRejected(bad, "bad seamRadiusRatio");
    }

    // Invalid coreRadius >= seamRadius rejected.
    {
        std::string bad = validBody;
        const float tooLargeCore = 30.f;
        PatchBytes(bad, wpOff.coreRadiusOffset, tooLargeCore);
        expectBodyRejected(bad, "coreRadius >= seamRadius");
    }

    // Overlapping POLAR_FUNNEL seamRadius rejected.
    {
        std::string bad = validBody;
        const float overlapX = 10.f;
        PatchBytes(bad, wpOff.w1CenterXOffset, overlapX);
        expectBodyRejected(bad, "overlapping polar funnel");
    }

    // Enum == END and 99 rejected at exact whirlpools[0].mode offset.
    for (const uint32_t badEnum : {static_cast<uint32_t>(WhirlpoolMode::END), 99u}) {
        std::string bad = validBody;
        PatchBytes(bad, wpOff.modeOffset, badEnum);
        expectBodyRejected(bad, "bad whirlpool mode enum");
    }

    // Count > MAX_OCEAN_WHIRLPOOLS rejected at exact whirlpoolCount offset.
    {
        std::string    bad     = validBody;
        const uint32_t overCap = WaterStateLimits::MAX_OCEAN_WHIRLPOOLS + 1u;
        PatchBytes(bad, wpOff.countOffset, overCap);
        expectBodyRejected(bad, "whirlpool count > cap");
    }

    // Legacy v4 sync state and truncated sync state preserve destination out.
    WaterSessionSyncState sync;
    WaterBodySyncState    bs;
    bs.bodyId         = Uuid::Create();
    bs.bodyType       = WaterBodyType::OCEAN;
    WaterWaveSimulatorSyncState ws;
    ws.kind           = WaterWaveSimulatorKind::GERSTNER;
    ws.capability     = {true, false};
    ws.gerstner       = GerstnerWaveConfig{};
    bs.wave           = std::move(ws);
    bs.oceanAnomalies = OceanAnomalySyncState{{w0}, {MakeSentinelBreakingWave({20.f, 20.f})}};
    sync.bodies.push_back(std::move(bs));
    const std::string validSync = SaveSyncBytes(sync);

    WaterSessionSyncState preservedSync;
    preservedSync.clock.authorityTick = 888u;
    {
        std::string    v4 = validSync;
        const uint32_t oldVer = 4u;
        PatchBytes(v4, 4, oldVer);
        std::istringstream isRaw(v4);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterSyncState(in, preservedSync).has_value());
        EXPECT_EQ(preservedSync.clock.authorityTick, 888u);
    }
    {
        std::string        trunc = validSync.substr(0, validSync.size() / 2u);
        std::istringstream isRaw(trunc);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterSyncState(in, preservedSync).has_value());
        EXPECT_EQ(preservedSync.clock.authorityTick, 888u);
    }

    // Legacy v4 checkpoint preserves destination out.
    WaterCheckpoint cp;
    cp.config.defaultOcean = params;
    cp.tick                = 55u;
    const std::string validCp = SaveCheckpointBytes(cp);
    WaterCheckpoint   preservedCp;
    preservedCp.tick = 444u;
    {
        std::string    v4 = validCp;
        const uint32_t oldVer = 4u;
        PatchBytes(v4, 4, oldVer);
        std::istringstream isRaw(v4);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterCheckpoint(in, preservedCp).has_value());
        EXPECT_EQ(preservedCp.tick, 444u);
    }
}

TEST(WaterAnomalyArchive, MetadataRegistersAnomalyEnumsStructsAndDebugViewEnd13)
{
    auto *ctx = SerializationContext::Get();
    ASSERT_NE(ctx, nullptr);

    auto checkEnum = [&](std::string_view name, uint64_t expectedEnd, size_t expectedCount) {
        auto *node = ctx->FindType(name);
        ASSERT_NE(node, nullptr) << name;
        ASSERT_TRUE(node->enumRange.has_value()) << name;
        EXPECT_EQ(node->enumRange->first, 0u) << name;
        EXPECT_EQ(node->enumRange->end, expectedEnd) << name;
        EXPECT_EQ(node->enums.size(), expectedCount) << name;
    };
    checkEnum("BreakingWaveMode", static_cast<uint64_t>(BreakingWaveMode::END), 2u);
    checkEnum("WhirlpoolMode", static_cast<uint64_t>(WhirlpoolMode::END), 2u);
    checkEnum("WaterAnomalyEmitterKind", static_cast<uint64_t>(WaterAnomalyEmitterKind::END), 4u);
    checkEnum("WaterDebugView", static_cast<uint64_t>(WaterDebugView::END), 13u);

    auto *wpNode = ctx->FindType("OceanWhirlpoolFeature");
    ASSERT_NE(wpNode, nullptr);
    for (const std::string_view m : {"enabled", "mode", "centerXZ", "outerRadius", "coreRadius", "seamRadiusRatio",
                                     "tangentialSpeed", "inflowSpeed", "drawdownDepth", "spiralArms", "spiralTwist",
                                     "spiralWaveAmp", "foamIntensity", "throatMist", "seed"}) {
        EXPECT_TRUE(wpNode->members.contains(m)) << "OceanWhirlpoolFeature::" << m;
    }

    auto *bwNode = ctx->FindType("OceanBreakingWaveFeature");
    ASSERT_NE(bwNode, nullptr);
    for (const std::string_view m : {"enabled", "mode", "centerXZ", "directionXZ", "crestLength", "wavelength",
                                     "waveHeight", "curlStrength", "barrelThickness", "phase", "cycleDuration",
                                     "phaseOffset", "autoLoop", "foamIntensity", "sprayIntensity", "trailLength",
                                     "emitImpactRipple"}) {
        EXPECT_TRUE(bwNode->members.contains(m)) << "OceanBreakingWaveFeature::" << m;
    }

    const auto waveHeightIt = bwNode->members.find("waveHeight");
    ASSERT_NE(waveHeightIt, bwNode->members.end());
    const auto rangeMinIt = waveHeightIt->second.properties.find(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN));
    ASSERT_NE(rangeMinIt, waveHeightIt->second.properties.end());
    float minWaveHeight = 0.f;
    if (const auto *fv = rangeMinIt->second.GetAsConst<float>()) {
        minWaveHeight = *fv;
    } else if (const auto *dv = rangeMinIt->second.GetAsConst<double>()) {
        minWaveHeight = static_cast<float>(*dv);
    } else {
        FAIL() << "RANGE_MIN property on OceanBreakingWaveFeature::waveHeight is not numeric";
    }
    EXPECT_GT(minWaveHeight, 0.f);
    OceanBreakingWaveFeature bw;
    bw.enabled    = true;
    bw.waveHeight = minWaveHeight;
    EXPECT_FALSE(ValidateOceanBreakingWaveFeature(bw).has_value());
}

TEST(WaterAnomalyArchive, LoadSyncStateRejectsNonSyncableInvalidPayloadNonCompositeChildrenAndNodeBudget)
{
    auto makeGerstnerLeaf = [](float amp0) {
        WaterWaveSimulatorSyncState leaf;
        leaf.kind       = WaterWaveSimulatorKind::GERSTNER;
        leaf.capability = {true, false};
        GerstnerWaveConfig g;
        g.waveCount          = 1u;
        g.waves[0].amplitude = amp0;
        leaf.gerstner        = g;
        return leaf;
    };

    auto makeSyncWithWave = [](WaterWaveSimulatorSyncState wave, bool syncable = true) {
        WaterSessionSyncState sync;
        sync.capability = {syncable, false};
        WaterBodySyncState bs;
        bs.bodyId     = Uuid::Create();
        bs.bodyType   = WaterBodyType::LAKE;
        bs.capability = {syncable, false};
        bs.wave       = std::move(wave);
        sync.bodies.push_back(std::move(bs));
        return sync;
    };

    auto expectSyncRejected = [](const std::string &bytes, const char *label) {
        WaterSessionSyncState out;
        out.clock.authorityTick = 919u;
        std::istringstream isRaw(bytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterSyncState(in, out).has_value()) << label;
        EXPECT_EQ(out.clock.authorityTick, 919u) << label;
    };

    const float nanVal = std::numeric_limits<float>::quiet_NaN();

    // Non-syncable node carrying NaN gerstner payload.
    {
        auto syncB = makeSyncWithWave(makeGerstnerLeaf(0.1234567f), false);
        auto syncC = syncB;
        syncC.bodies[0].wave->gerstner->waves[0].amplitude = 9.8765432f;
        std::string bytes   = SaveSyncBytes(syncB);
        const auto  ampDiff = DiffByteOffsets(bytes, SaveSyncBytes(syncC));
        ASSERT_EQ(ampDiff.size(), sizeof(float));
        PatchBytes(bytes, ampDiff.front(), nanVal);
        expectSyncRejected(bytes, "non-syncable NaN gerstner");
    }

    // Non-syncable node carrying NaN waveParticles payload.
    {
        WaterWaveSimulatorSyncState wp;
        wp.kind       = WaterWaveSimulatorKind::WAVE_PARTICLE;
        wp.capability = {false, false};
        WaveParticleSyncState wps;
        WaveParticleSyncRecord rec;
        rec.particleId = 1u;
        rec.amplitude  = 0.1234567f;
        wps.particles.push_back(rec);
        wps.nextParticleId = 2u;
        wp.waveParticles   = wps;

        auto syncBase = makeSyncWithWave(wp, false);
        auto syncMod  = syncBase;
        syncMod.bodies[0].wave->waveParticles->particles[0].amplitude = 9.8765432f;
        std::string bytes   = SaveSyncBytes(syncBase);
        const auto  ampDiff = DiffByteOffsets(bytes, SaveSyncBytes(syncMod));
        ASSERT_EQ(ampDiff.size(), sizeof(float));
        PatchBytes(bytes, ampDiff.front(), nanVal);
        expectSyncRejected(bytes, "non-syncable NaN waveParticles");
    }

    // Non-COMPOSITE node carrying childCount > 0 (spliced with a valid leaf).
    {
        const auto        syncLeaf  = makeSyncWithWave(makeGerstnerLeaf(0.5f), true);
        const std::string leafBytes = SaveSyncBytes(syncLeaf);

        WaterWaveSimulatorSyncState c1;
        c1.kind       = WaterWaveSimulatorKind::COMPOSITE;
        c1.capability = {true, false};
        c1.children   = {makeGerstnerLeaf(0.5f)};
        auto c2       = c1;
        c2.children.push_back(makeGerstnerLeaf(0.5f));
        auto s1           = syncLeaf;
        s1.bodies[0].wave = c1;
        auto s2           = syncLeaf;
        s2.bodies[0].wave = c2;
        const auto slice  = ExtractAppendedChildSlice(SaveSyncBytes(s1), SaveSyncBytes(s2));
        ASSERT_TRUE(slice.ok);

        // Locate trailing childCount == 0u on the GERSTNER leaf node.
        ASSERT_GE(leafBytes.size(), sizeof(uint32_t));
        uint32_t tailCount = 99u;
        std::memcpy(&tailCount, leafBytes.data() + leafBytes.size() - sizeof(uint32_t), sizeof(tailCount));
        if (tailCount == 0u) {
            std::string    bad = leafBytes;
            const uint32_t one = 1u;
            PatchBytes(bad, bad.size() - sizeof(uint32_t), one);
            bad.append(slice.leafWire);
            expectSyncRejected(bad, "non-COMPOSITE with childCount=1");
        } else {
            std::string bad = leafBytes + slice.leafWire;
            expectSyncRejected(bad, "non-COMPOSITE trailing child payload");
        }
    }

    // Composite tree exceeding total node budget (> 64 nodes across depth 2, fan-out <= 8).
    {
        auto buildTree = [&](uint32_t lastGroupLeaves) {
            WaterWaveSimulatorSyncState root;
            root.kind       = WaterWaveSimulatorKind::COMPOSITE;
            root.capability = {true, false};
            for (uint32_t g = 0; g < 8u; ++g) {
                WaterWaveSimulatorSyncState group;
                group.kind       = WaterWaveSimulatorKind::COMPOSITE;
                group.capability = {true, false};
                const uint32_t leaves = g < 7u ? 7u : lastGroupLeaves;
                for (uint32_t i = 0; i < leaves; ++i)
                    group.children.push_back(makeGerstnerLeaf(0.25f));
                root.children.push_back(std::move(group));
            }
            return root;
        };

        auto sync64 = makeSyncWithWave(buildTree(6u), true);
        auto sync63 = sync64;
        sync63.bodies[0].wave->children.back().children.pop_back();
        const std::string bytes63 = SaveSyncBytes(sync63);
        const std::string bytes64 = SaveSyncBytes(sync64);
        const auto        slice   = ExtractAppendedChildSlice(bytes63, bytes64);
        ASSERT_TRUE(slice.ok);

        // Exact 64-node tree round-trips cleanly.
        {
            WaterSessionSyncState ok;
            std::istringstream    isRaw(bytes64);
            IStreamArchive        is(isRaw);
            BinaryInputArchive    in(is);
            EXPECT_FALSE(LoadWaterSyncState(in, ok).has_value());
        }

        std::string    bytes65 = bytes64.substr(0, slice.splicePos) + slice.leafWire + bytes64.substr(slice.splicePos);
        const uint32_t seven   = 7u;
        PatchBytes(bytes65, slice.countOffset, seven);
        expectSyncRejected(bytes65, "sync composite tree 65 nodes");
    }
}

TEST(WaterAnomalyArchive, LoadBodyRejectsCompositeNodeBudgetOverflow)
{
    const Uuid bodyId = Uuid::Create();
    auto buildBody = [&](uint32_t lastGroupLeaves) {
        auto root = std::make_unique<CompositeWaveSimulator>();
        for (uint32_t g = 0; g < 8u; ++g) {
            auto group = std::make_unique<CompositeWaveSimulator>();
            const uint32_t leaves = g < 7u ? 7u : lastGroupLeaves;
            for (uint32_t i = 0; i < leaves; ++i)
                group->AddSimulator(std::make_unique<GerstnerWaveSimulator>());
            root->AddSimulator(std::move(group));
        }
        return std::make_unique<OceanWaterBody>(
            bodyId, OceanBodyParams{}, std::move(root), std::make_unique<InfiniteOceanGeometry>());
    };

    const auto        body63  = buildBody(5u);
    const auto        body64  = buildBody(6u);
    const std::string bytes63 = SaveBodyBytes(*body63);
    const std::string bytes64 = SaveBodyBytes(*body64);
    ASSERT_GT(bytes64.size(), bytes63.size());

    // Exact 64-node body loads cleanly.
    {
        std::unique_ptr<IWaterBody> loaded;
        std::istringstream          isRaw(bytes64);
        IStreamArchive              is(isRaw);
        BinaryInputArchive          in(is);
        EXPECT_FALSE(LoadWaterBody(in, loaded).has_value());
        EXPECT_NE(loaded, nullptr);
    }

    // Splice one additional leaf inside the last group to produce 65 nodes at depth 2, fan-out <= 8.
    const size_t leafLen = bytes64.size() - bytes63.size();
    size_t       countOffset = std::string::npos;
    for (size_t i = 0; i < bytes63.size(); ++i) {
        if (bytes63[i] != bytes64[i]) {
            countOffset = i;
            break;
        }
    }
    ASSERT_NE(countOffset, std::string::npos);
    size_t suffixLen = 0;
    while (suffixLen < bytes63.size() - countOffset &&
           bytes63[bytes63.size() - 1u - suffixLen] == bytes64[bytes64.size() - 1u - suffixLen]) {
        ++suffixLen;
    }
    const size_t      splicePos = bytes64.size() - suffixLen;
    const std::string leafWire  = bytes64.substr(splicePos - leafLen, leafLen);

    std::string    bytes65 = bytes64.substr(0, splicePos) + leafWire + bytes64.substr(splicePos);
    const uint32_t seven   = 7u;
    PatchBytes(bytes65, countOffset, seven);

    std::unique_ptr<IWaterBody> sentinel = std::make_unique<OceanWaterBody>(
        Uuid::Create(), OceanBodyParams{}, std::make_unique<GerstnerWaveSimulator>(), std::make_unique<InfiniteOceanGeometry>());
    const IWaterBody *origPtr = sentinel.get();
    std::istringstream isRaw(bytes65);
    IStreamArchive     is(isRaw);
    BinaryInputArchive in(is);
    EXPECT_TRUE(LoadWaterBody(in, sentinel).has_value());
    EXPECT_EQ(sentinel.get(), origPtr);
}

TEST(WaterAnomalyArchive, SaveBodyAndSyncStateRejectInvalidCompositesAndInvalidateArchive)
{
    // SaveWaterBody: fan-out > 8.
    {
        auto root = std::make_unique<CompositeWaveSimulator>();
        for (uint32_t i = 0; i < 9u; ++i)
            root->AddSimulator(std::make_unique<GerstnerWaveSimulator>());
        OceanWaterBody body(Uuid::Create(), OceanBodyParams{}, std::move(root), std::make_unique<InfiniteOceanGeometry>());
        std::stringstream ss;
        OStreamArchive      os(ss);
        BinaryOutputArchive out(os);
        EXPECT_TRUE(SaveWaterBody(out, body).has_value());
        EXPECT_FALSE(out.IsValid());
    }

    // SaveWaterBody: depth > 4.
    {
        std::unique_ptr<IWaterWaveSimulator> node = std::make_unique<GerstnerWaveSimulator>();
        for (uint32_t d = 0; d < 5u; ++d) {
            auto parent = std::make_unique<CompositeWaveSimulator>();
            parent->AddSimulator(std::move(node));
            node = std::move(parent);
        }
        OceanWaterBody body(Uuid::Create(), OceanBodyParams{}, std::move(node), std::make_unique<InfiniteOceanGeometry>());
        std::stringstream ss;
        OStreamArchive      os(ss);
        BinaryOutputArchive out(os);
        EXPECT_TRUE(SaveWaterBody(out, body).has_value());
        EXPECT_FALSE(out.IsValid());
    }

    auto makeGerstnerLeaf = []() {
        WaterWaveSimulatorSyncState leaf;
        leaf.kind       = WaterWaveSimulatorKind::GERSTNER;
        leaf.capability = {true, false};
        leaf.gerstner   = GerstnerWaveConfig{};
        return leaf;
    };

    // SaveWaterSyncState: fan-out > 8.
    {
        WaterSessionSyncState sync;
        WaterBodySyncState    bs;
        bs.bodyId     = Uuid::Create();
        bs.bodyType   = WaterBodyType::LAKE;
        bs.capability = {true, false};
        WaterWaveSimulatorSyncState root;
        root.kind       = WaterWaveSimulatorKind::COMPOSITE;
        root.capability = {true, false};
        for (uint32_t i = 0; i < 9u; ++i)
            root.children.push_back(makeGerstnerLeaf());
        bs.wave = std::move(root);
        sync.bodies.push_back(std::move(bs));

        std::stringstream ss;
        OStreamArchive      os(ss);
        BinaryOutputArchive out(os);
        EXPECT_TRUE(SaveWaterSyncState(out, sync).has_value());
        EXPECT_TRUE(out.IsValid());
        EXPECT_TRUE(ss.str().empty());
    }

    // SaveWaterSyncState: depth > 8.
    {
        WaterWaveSimulatorSyncState node = makeGerstnerLeaf();
        for (uint32_t d = 0; d < 9u; ++d) {
            WaterWaveSimulatorSyncState parent;
            parent.kind       = WaterWaveSimulatorKind::COMPOSITE;
            parent.capability = {true, false};
            parent.children.push_back(std::move(node));
            node = std::move(parent);
        }
        WaterSessionSyncState sync;
        WaterBodySyncState    bs;
        bs.bodyId     = Uuid::Create();
        bs.bodyType   = WaterBodyType::LAKE;
        bs.capability = {true, false};
        bs.wave       = std::move(node);
        sync.bodies.push_back(std::move(bs));

        std::stringstream ss;
        OStreamArchive      os(ss);
        BinaryOutputArchive out(os);
        EXPECT_TRUE(SaveWaterSyncState(out, sync).has_value());
        EXPECT_TRUE(out.IsValid());
        EXPECT_TRUE(ss.str().empty());
    }

    // Mid-stream underlying write failure invalidates BinaryOutputArchive for both Save APIs.
    {
        OceanWaterBody body(Uuid::Create(), OceanBodyParams{}, std::make_unique<GerstnerWaveSimulator>(),
                            std::make_unique<InfiniteOceanGeometry>());
        FailingStreamBuf    failBuf(12u);
        std::ostream        failStream(&failBuf);
        OStreamArchive      os(failStream);
        BinaryOutputArchive out(os);
        EXPECT_TRUE(SaveWaterBody(out, body).has_value());
        EXPECT_FALSE(out.IsValid());
    }
    {
        WaterSessionSyncState sync;
        WaterBodySyncState    bs;
        bs.bodyId     = Uuid::Create();
        bs.bodyType   = WaterBodyType::LAKE;
        bs.capability = {true, false};
        bs.wave       = makeGerstnerLeaf();
        sync.bodies.push_back(std::move(bs));

        FailingStreamBuf    failBuf(12u);
        std::ostream        failStream(&failBuf);
        OStreamArchive      os(failStream);
        BinaryOutputArchive out(os);
        EXPECT_TRUE(SaveWaterSyncState(out, sync).has_value());
        EXPECT_FALSE(out.IsValid());
    }
}
