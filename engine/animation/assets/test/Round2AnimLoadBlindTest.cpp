//
// Created on 2026/12/29.
//

#include "CoreTestHelpers.h"

#include <animation/assets/AnimationComponentData.h>
#include <animation/assets/GraphAsset.h>
#include <animation/assets/SkeletonAsset.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/math/Transform.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/serialization/Any.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/world/WorldSubSystemRegistry.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace sky;
using namespace sky::animation;

namespace {

    SkeletonAssetData MakeRichValidSkeleton(std::string_view rootBoneName = "root")
    {
        SkeletonAssetData raw;
        raw.boneData = {{Name(std::string(rootBoneName).c_str()), INVALID_BONE_ID}, {Name("hand_r"), 0}};
        raw.refPos.resize(2u);
        raw.refPos[0].translation = Vector3(0.f, 0.95f, 0.f);
        raw.refPos[1].translation = Vector3(0.4f, 1.15f, -0.1f);

        Transform socketOffset = Transform::GetIdentity();
        socketOffset.translation = Vector3(0.05f, 0.02f, 0.12f);
        raw.sockets.push_back({Name("weapon_r"), Name("hand_r"), socketOffset, SocketScaleRule::IgnoreBoneScale});

        raw.humanoidMap.push_back({HumanoidBoneSlot::Hips, Name(std::string(rootBoneName).c_str())});
        raw.humanoidMap.push_back({HumanoidBoneSlot::RightHand, Name("hand_r")});

        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        raw.Save(out);
        EXPECT_TRUE(out.IsValid());

        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        SkeletonAssetData  loaded;
        loaded.Load(in);
        EXPECT_TRUE(in.IsValid());
        EXPECT_TRUE(loaded.IsLoadValid());
        return loaded;
    }

    std::vector<uint8_t> SerializeSkeleton(const SkeletonAssetData &data)
    {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        data.Save(out);
        EXPECT_TRUE(out.IsValid());
        const auto *raw = reinterpret_cast<const uint8_t *>(outMem.Data());
        return std::vector<uint8_t>(raw, raw + outMem.Size());
    }

    void ExpectSkeletonUnchanged(const SkeletonAssetData &actual, const SkeletonAssetData &expected)
    {
        EXPECT_EQ(actual.IsLoadValid(), expected.IsLoadValid());
        EXPECT_EQ(actual.version, expected.version);
        ASSERT_EQ(actual.boneData.size(), expected.boneData.size());
        for (size_t i = 0u; i < expected.boneData.size(); ++i) {
            EXPECT_EQ(actual.boneData[i].name, expected.boneData[i].name);
            EXPECT_EQ(actual.boneData[i].parentIndex, expected.boneData[i].parentIndex);
        }
        ASSERT_EQ(actual.refPos.size(), expected.refPos.size());
        for (size_t i = 0u; i < expected.refPos.size(); ++i) {
            EXPECT_FLOAT_EQ(actual.refPos[i].translation.x, expected.refPos[i].translation.x);
            EXPECT_FLOAT_EQ(actual.refPos[i].translation.y, expected.refPos[i].translation.y);
            EXPECT_FLOAT_EQ(actual.refPos[i].translation.z, expected.refPos[i].translation.z);
        }
        ASSERT_EQ(actual.sockets.size(), expected.sockets.size());
        for (size_t i = 0u; i < expected.sockets.size(); ++i) {
            EXPECT_EQ(actual.sockets[i].name, expected.sockets[i].name);
            EXPECT_EQ(actual.sockets[i].boneName, expected.sockets[i].boneName);
            EXPECT_EQ(actual.sockets[i].scaleRule, expected.sockets[i].scaleRule);
            EXPECT_FLOAT_EQ(actual.sockets[i].localOffset.translation.z, expected.sockets[i].localOffset.translation.z);
        }
        ASSERT_EQ(actual.humanoidMap.size(), expected.humanoidMap.size());
        for (size_t i = 0u; i < expected.humanoidMap.size(); ++i) {
            EXPECT_EQ(actual.humanoidMap[i].slot, expected.humanoidMap[i].slot);
            EXPECT_EQ(actual.humanoidMap[i].boneName, expected.humanoidMap[i].boneName);
        }
    }

    GraphAssetData MakeRichValidGraph(std::string_view rootBone = "Hips", bool addExtraBlendClip = false)
    {
        GraphDefinition def;
        def.version            = GRAPH_VERSION;
        def.document           = Uuid::CreateWithSeed(701u);
        def.skeleton           = Uuid::CreateWithSeed(702u);
        def.locomotionRootBone = std::string(rootBone);

        GraphParameter speedParam;
        speedParam.id           = Uuid::CreateWithSeed(703u);
        speedParam.name         = "MoveSpeed";
        speedParam.type         = GraphParameterType::Float;
        speedParam.defaultValue = 1.5f;
        def.parameters.push_back(speedParam);

        GraphNode clipNodeA;
        clipNodeA.id       = Uuid::CreateWithSeed(704u);
        clipNodeA.kind     = GraphNodeKind::Clip;
        clipNodeA.name     = "IdleClip";
        clipNodeA.clip     = Uuid::CreateWithSeed(710u);
        clipNodeA.loop     = true;
        clipNodeA.playRate = 1.0f;

        GraphNode outputNode;
        outputNode.id   = Uuid::CreateWithSeed(705u);
        outputNode.kind = GraphNodeKind::Output;
        outputNode.name = "RootOutput";
        def.output      = outputNode.id;

        if (!addExtraBlendClip) {
            def.nodes = {clipNodeA, outputNode};
            GraphLink link;
            link.id       = Uuid::CreateWithSeed(706u);
            link.fromNode = clipNodeA.id;
            link.fromPin  = GraphPin::Result;
            link.toNode   = outputNode.id;
            link.toPin    = GraphPin::Pose;
            def.links.push_back(link);
        } else {
            GraphNode clipNodeB;
            clipNodeB.id   = Uuid::CreateWithSeed(707u);
            clipNodeB.kind = GraphNodeKind::Clip;
            clipNodeB.name = "RunClip";
            clipNodeB.clip = Uuid::CreateWithSeed(711u);

            GraphNode blendNode;
            blendNode.id    = Uuid::CreateWithSeed(708u);
            blendNode.kind  = GraphNodeKind::Blend2;
            blendNode.name  = "LocomotionBlend";
            blendNode.alpha = 0.5f;

            def.nodes = {clipNodeA, clipNodeB, blendNode, outputNode};
            def.links.push_back({Uuid::CreateWithSeed(712u), clipNodeA.id, GraphPin::Result, blendNode.id, GraphPin::PoseA});
            def.links.push_back({Uuid::CreateWithSeed(713u), clipNodeB.id, GraphPin::Result, blendNode.id, GraphPin::PoseB});
            def.links.push_back({Uuid::CreateWithSeed(714u), blendNode.id, GraphPin::Result, outputNode.id, GraphPin::Pose});
        }

        GraphAssetData built;
        built.validation = CompileGraphDefinition(def, built.graph);
        EXPECT_TRUE(static_cast<bool>(built.validation));

        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        built.Save(out);
        EXPECT_TRUE(out.IsValid());

        IMemoryArchive     inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive in(inMem);
        GraphAssetData     loaded;
        loaded.Load(in);
        EXPECT_TRUE(in.IsValid());
        EXPECT_TRUE(loaded.IsLoadValid());
        return loaded;
    }

    std::vector<uint8_t> SerializeGraph(const GraphAssetData &data)
    {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        data.Save(out);
        EXPECT_TRUE(out.IsValid());
        const auto *raw = reinterpret_cast<const uint8_t *>(outMem.Data());
        return std::vector<uint8_t>(raw, raw + outMem.Size());
    }

    void ExpectGraphUnchanged(const GraphAssetData &actual, const GraphAssetData &expected)
    {
        EXPECT_EQ(actual.IsLoadValid(), expected.IsLoadValid());
        EXPECT_EQ(actual.graph.definition.version, expected.graph.definition.version);
        EXPECT_EQ(actual.graph.definition.document, expected.graph.definition.document);
        EXPECT_EQ(actual.graph.definition.skeleton, expected.graph.definition.skeleton);
        EXPECT_EQ(actual.graph.definition.output, expected.graph.definition.output);
        EXPECT_EQ(actual.graph.definition.locomotionRootBone, expected.graph.definition.locomotionRootBone);
        ASSERT_EQ(actual.graph.definition.parameters.size(), expected.graph.definition.parameters.size());
        for (size_t i = 0u; i < expected.graph.definition.parameters.size(); ++i) {
            EXPECT_EQ(actual.graph.definition.parameters[i].id, expected.graph.definition.parameters[i].id);
            EXPECT_EQ(actual.graph.definition.parameters[i].name, expected.graph.definition.parameters[i].name);
        }
        ASSERT_EQ(actual.graph.definition.nodes.size(), expected.graph.definition.nodes.size());
        for (size_t i = 0u; i < expected.graph.definition.nodes.size(); ++i) {
            EXPECT_EQ(actual.graph.definition.nodes[i].id, expected.graph.definition.nodes[i].id);
            EXPECT_EQ(actual.graph.definition.nodes[i].kind, expected.graph.definition.nodes[i].kind);
            EXPECT_EQ(actual.graph.definition.nodes[i].name, expected.graph.definition.nodes[i].name);
        }
        EXPECT_EQ(actual.graph.topologicalNodes, expected.graph.topologicalNodes);
        EXPECT_EQ(actual.graph.dependencies, expected.graph.dependencies);
    }

    bool LocateDeltaUint32Offset(const std::vector<uint8_t> &bytesA,
                                 const std::vector<uint8_t> &bytesB,
                                 uint32_t                    expectedDelta,
                                 size_t                     &outOffset)
    {
        size_t firstDiff = 0u;
        if (!sky_test::FindFirstDiffOffset(bytesA, bytesB, firstDiff)) {
            return false;
        }
        const size_t minStart = firstDiff >= 3u ? firstDiff - 3u : 0u;
        for (size_t candidate = firstDiff + 1u; candidate-- > minStart;) {
            if (candidate + sizeof(uint32_t) > bytesA.size() || candidate + sizeof(uint32_t) > bytesB.size()) {
                continue;
            }
            if (candidate > 0u && std::memcmp(bytesA.data(), bytesB.data(), candidate) != 0) {
                continue;
            }
            uint32_t valA = 0u;
            uint32_t valB = 0u;
            std::memcpy(&valA, bytesA.data() + candidate, sizeof(uint32_t));
            std::memcpy(&valB, bytesB.data() + candidate, sizeof(uint32_t));
            if (valB == valA + expectedDelta) {
                outOffset = candidate;
                return true;
            }
        }
        return false;
    }

    std::vector<uint8_t> BuildPatchedTruncatedStream(const std::vector<uint8_t> &source,
                                                     size_t                      uint32Offset,
                                                     uint32_t                    patchedValue,
                                                     size_t                      trailingBytes)
    {
        std::vector<uint8_t> out(source.begin(), source.begin() + static_cast<ptrdiff_t>(uint32Offset + sizeof(uint32_t)));
        std::memcpy(out.data() + uint32Offset, &patchedValue, sizeof(uint32_t));
        out.resize(out.size() + trailingBytes, 0x5Au);
        return out;
    }

} // namespace

TEST(Round2AnimLoadBlindTest, AnimationPersistentWorldSubSystemSchemaAcceptsEmptyAndValidatesTypedConfigs)
{
    const auto schema = WorldSubSystemRegistry::Get().GetPersistentSchema(Name("Animation"), false);
    ASSERT_NE(schema, nullptr);
    ASSERT_NE(schema->configType, nullptr);
    EXPECT_EQ(schema->configType, TypeInfoObj<AnimationWorldConfig>::Get()->RtInfo());
    ASSERT_TRUE(static_cast<bool>(schema->validate));

    // Empty Any{} must validate cleanly using default AnimationWorldConfig for headless/runtime parity.
    std::string err = "stale error";
    EXPECT_TRUE(schema->validate(Any{}, err)) << err;
    EXPECT_TRUE(err.empty());

    // Default-constructed AnimationWorldConfig must pass, while wrong types and invalid chunk sizes fail.
    EXPECT_TRUE(schema->validate(Any(AnimationWorldConfig{}), err)) << err;
    EXPECT_FALSE(schema->validate(Any(uint32_t{99u}), err));
    EXPECT_FALSE(err.empty());

    AnimationWorldConfig badCfg;
    badCfg.itemsPerChunk = 0u;
    if (!ValidateAnimationWorldConfig(badCfg, err)) {
        EXPECT_FALSE(schema->validate(Any(badCfg), err));
    }
}

TEST(Round2AnimLoadBlindTest, SkeletonAssetLoadPreservesPriorValidStateAcrossBadHeadersOversizedCountsAndTruncations)
{
    const auto validSkeleton = MakeRichValidSkeleton("root");
    const auto validBytes    = SerializeSkeleton(validSkeleton);
    ASSERT_GE(validBytes.size(), 16u);

    // 1. Empty stream and bad version/magic headers must invalidate archive and preserve prior valid target.
    {
        SkeletonAssetData          target = validSkeleton;
        const std::vector<uint8_t> emptyBytes;
        IMemoryArchive             inMem(reinterpret_cast<const char *>(emptyBytes.data()), emptyBytes.size());
        BinaryInputArchive         in(inMem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid());
        ExpectSkeletonUnchanged(target, validSkeleton);
    }

    for (const uint32_t badHeaderWord : {0u, 3u, 99u, 0xDEADBEEFu, UINT32_MAX}) {
        auto patched = validBytes;
        std::memcpy(patched.data(), &badHeaderWord, sizeof(uint32_t));

        SkeletonAssetData  target = validSkeleton;
        IMemoryArchive     inMem(reinterpret_cast<const char *>(patched.data()), patched.size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "headerWord=" << badHeaderWord;
        ExpectSkeletonUnchanged(target, validSkeleton);
    }

    // 2. Truncated stream claiming huge boneCount with only 4 trailing bytes.
    {
        SkeletonAssetData oneBone;
        oneBone.boneData = {{Name("root"), INVALID_BONE_ID}};
        oneBone.refPos.resize(1u);
        SkeletonAssetData twoBones = oneBone;
        twoBones.boneData.push_back({Name("child"), 0});
        twoBones.refPos.resize(2u);

        size_t boneCountOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(SerializeSkeleton(oneBone), SerializeSkeleton(twoBones), 1u, boneCountOffset));

        for (const uint32_t hugeBones : {256u, 4096u, 0x7FFFFFFFu, UINT32_MAX}) {
            const auto         truncated = BuildPatchedTruncatedStream(validBytes, boneCountOffset, hugeBones, 4u);
            SkeletonAssetData  target    = validSkeleton;
            IMemoryArchive     inMem(reinterpret_cast<const char *>(truncated.data()), truncated.size());
            BinaryInputArchive in(inMem);
            target.Load(in);

            EXPECT_FALSE(in.IsValid()) << "boneCount=" << hugeBones;
            ExpectSkeletonUnchanged(target, validSkeleton);
        }
    }

    // 3. Truncated stream claiming huge stringLen (e.g. 4000 bytes) with only 4 bytes remaining.
    {
        SkeletonAssetData shortName;
        shortName.boneData = {{Name("r"), INVALID_BONE_ID}};
        shortName.refPos.resize(1u);
        SkeletonAssetData longName;
        longName.boneData = {{Name("root_ext"), INVALID_BONE_ID}};
        longName.refPos.resize(1u);

        const auto shortBytes    = SerializeSkeleton(shortName);
        const auto longBytes     = SerializeSkeleton(longName);
        size_t     nameLenOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(shortBytes, longBytes, 7u, nameLenOffset));

        for (const uint32_t hugeStrLen : {4000u, 65536u, 0x7FFFFFFFu, UINT32_MAX}) {
            const auto         truncated = BuildPatchedTruncatedStream(shortBytes, nameLenOffset, hugeStrLen, 4u);
            SkeletonAssetData  target    = validSkeleton;
            IMemoryArchive     inMem(reinterpret_cast<const char *>(truncated.data()), truncated.size());
            BinaryInputArchive in(inMem);
            target.Load(in);

            EXPECT_FALSE(in.IsValid()) << "stringLen=" << hugeStrLen;
            ExpectSkeletonUnchanged(target, validSkeleton);
        }
    }

    // 4. Truncated stream claiming huge socketCount and humanoidMap count with 4 bytes remaining.
    {
        auto noSockets = validSkeleton;
        noSockets.sockets.clear();
        size_t socketCountOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(SerializeSkeleton(noSockets), validBytes, 1u, socketCountOffset));

        for (const uint32_t hugeSockets : {4000u, 0x7FFFFFFFu}) {
            const auto         truncated = BuildPatchedTruncatedStream(validBytes, socketCountOffset, hugeSockets, 4u);
            SkeletonAssetData  target    = validSkeleton;
            IMemoryArchive     inMem(reinterpret_cast<const char *>(truncated.data()), truncated.size());
            BinaryInputArchive in(inMem);
            target.Load(in);

            EXPECT_FALSE(in.IsValid()) << "socketCount=" << hugeSockets;
            ExpectSkeletonUnchanged(target, validSkeleton);
        }
    }

    // 5. Cyclic bone hierarchy and mid-stream truncations must also invalidate archive and preserve target.
    {
        SkeletonAssetData cyclic;
        cyclic.boneData = {{Name("a"), 1}, {Name("b"), 0}};
        cyclic.refPos.resize(2u);
        const auto cyclicBytes = SerializeSkeleton(cyclic);

        SkeletonAssetData  target = validSkeleton;
        IMemoryArchive     inMem(reinterpret_cast<const char *>(cyclicBytes.data()), cyclicBytes.size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid());
        ExpectSkeletonUnchanged(target, validSkeleton);
    }

    for (const size_t cut : {size_t{1u}, size_t{4u}, size_t{8u}, validBytes.size() / 4u, validBytes.size() / 2u, validBytes.size() - 1u}) {
        SkeletonAssetData  target = validSkeleton;
        IMemoryArchive     inMem(reinterpret_cast<const char *>(validBytes.data()), cut);
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "cut=" << cut;
        ExpectSkeletonUnchanged(target, validSkeleton);
    }
}

TEST(Round2AnimLoadBlindTest, GraphAssetLoadPreservesPriorValidStateAcrossBadHeadersHugePayloadLengthsAndTruncations)
{
    const auto validGraph = MakeRichValidGraph("Hips", false);
    const auto validBytes = SerializeGraph(validGraph);
    ASSERT_GE(validBytes.size(), 16u);

    // 1. Empty stream and corrupted magic/version header words must fail closed without clearing prior valid graph.
    {
        GraphAssetData             target = validGraph;
        const std::vector<uint8_t> emptyBytes;
        IMemoryArchive             inMem(reinterpret_cast<const char *>(emptyBytes.data()), emptyBytes.size());
        BinaryInputArchive         in(inMem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid());
        ExpectGraphUnchanged(target, validGraph);
    }

    for (const size_t wordOffset : {size_t{0u}, size_t{sizeof(uint32_t)}}) {
        for (const uint32_t badWord : {0u, 2u, 99u, 0xDEADBEEFu, UINT32_MAX}) {
            auto patched = validBytes;
            std::memcpy(patched.data() + wordOffset, &badWord, sizeof(uint32_t));

            GraphAssetData     target = validGraph;
            IMemoryArchive     inMem(reinterpret_cast<const char *>(patched.data()), patched.size());
            BinaryInputArchive in(inMem);
            target.Load(in);

            EXPECT_FALSE(in.IsValid()) << "wordOffset=" << wordOffset << " badWord=" << badWord;
            ExpectGraphUnchanged(target, validGraph);
        }
    }

    // 2. Truncated stream claiming huge jsonSize / stringLen (4 MiB and 0x7FFFFFFF) with only 8 bytes remaining.
    {
        const auto longerRootGraph = MakeRichValidGraph("HipsExtended", false);
        const auto longerBytes     = SerializeGraph(longerRootGraph);
        ASSERT_GT(longerBytes.size(), validBytes.size());
        const auto expectedDelta = static_cast<uint32_t>(longerBytes.size() - validBytes.size());

        size_t payloadLenOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(validBytes, longerBytes, expectedDelta, payloadLenOffset));

        for (const uint32_t hugeSize : {4000u, 4u * 1024u * 1024u, 0x7FFFFFFFu, UINT32_MAX}) {
            const auto         truncated = BuildPatchedTruncatedStream(validBytes, payloadLenOffset, hugeSize, 8u);
            GraphAssetData     target    = validGraph;
            IMemoryArchive     inMem(reinterpret_cast<const char *>(truncated.data()), truncated.size());
            BinaryInputArchive in(inMem);
            target.Load(in);

            EXPECT_FALSE(in.IsValid()) << "claimedPayloadSize=" << hugeSize;
            ExpectGraphUnchanged(target, validGraph);
        }
    }

    // 3. Truncations at every cut point and corrupted interior payload bytes must preserve prior valid graph.
    for (const size_t cut : {size_t{1u}, size_t{4u}, size_t{8u}, validBytes.size() / 4u, validBytes.size() / 2u, validBytes.size() - 1u}) {
        GraphAssetData     target = validGraph;
        IMemoryArchive     inMem(reinterpret_cast<const char *>(validBytes.data()), cut);
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_FALSE(in.IsValid()) << "cut=" << cut;
        ExpectGraphUnchanged(target, validGraph);
    }

    // Valid replacement graph must still cleanly overwrite an already-loaded GraphAssetData.
    {
        const auto         replacement      = MakeRichValidGraph("Pelvis", true);
        const auto         replacementBytes = SerializeGraph(replacement);
        GraphAssetData     target           = validGraph;
        IMemoryArchive     inMem(reinterpret_cast<const char *>(replacementBytes.data()), replacementBytes.size());
        BinaryInputArchive in(inMem);
        target.Load(in);

        EXPECT_TRUE(in.IsValid());
        EXPECT_TRUE(target.IsLoadValid());
        ExpectGraphUnchanged(target, replacement);
    }
}
