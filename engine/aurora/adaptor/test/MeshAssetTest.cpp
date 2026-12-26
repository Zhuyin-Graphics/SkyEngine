//
// MeshAssetData round-trip, material slot resolution and version-guard tests.
//

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/LodGroupAsset.h>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/assets/SkinAsset.h>
#include <aurora/adaptor/components/AuroraComponentData.h>
#include <aurora/rhi/VertexSemantic.h>

#include <core/archive/MemoryStreamArchive.h>
#include <core/hash/Fnv1a.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/world/ComponentFactory.h>

#include <cstring>
#include <limits>

#include <gtest/gtest.h>

using namespace sky;

namespace {

    void RoundTrip(const aurora::MeshAssetData &in, aurora::MeshAssetData &out)
    {
        OMemoryArchive      outArchive;
        BinaryOutputArchive writer(outArchive);
        in.Save(writer);

        IMemoryArchive     inArchive(outArchive.Data(), outArchive.Size());
        BinaryInputArchive reader(inArchive);
        out.Load(reader);
    }

    aurora::MeshAssetData MakeData()
    {
        aurora::MeshAssetData data;
        data.vertexOffset = 0;
        data.vertexStride = 16;
        data.vertexCount  = 3;
        data.vertexSize   = uint64_t(data.vertexCount) * data.vertexStride;
        data.attributes.push_back({uint8_t(aurora::VertexSemantic::POSITION), 0, 0, uint32_t(aurora::Format::F_RGB32), 0});
        data.indexOffset  = data.vertexSize;
        data.indexType    = uint32_t(aurora::IndexType::U16);
        data.indexCount   = 6;
        data.indexSize    = uint64_t(data.indexCount) * sizeof(uint16_t);

        aurora::MeshSubMeshData first;
        first.indexOffset   = 0;
        first.indexCount    = 3;
        first.materialIndex = 0;
        data.subMeshes.push_back(first);

        aurora::MeshSubMeshData second;
        second.indexOffset   = 3;
        second.indexCount    = 3;
        second.materialIndex = 1;
        data.subMeshes.push_back(second);

        data.materials.push_back(Uuid::CreateWithSeed(1));
        data.materials.push_back(Uuid::CreateWithSeed(2));
        return data;
    }

} // namespace

namespace {
    aurora::MeshAssetData MakeTransientMesh(std::vector<uint8_t> &bulk, bool wide)
    {
        aurora::MeshAssetData data;
        data.vertexCount  = 3;
        data.vertexStride = 12;
        data.vertexSize   = 36;
        data.indexOffset  = data.vertexSize;
        data.indexCount   = 3;
        data.indexType    = uint32_t(wide ? aurora::IndexType::U32 : aurora::IndexType::U16);
        data.indexSize    = wide ? 12 : 6;
        data.attributes.push_back({0, 0, 0, uint32_t(aurora::Format::F_RGB32), 0});
        data.subMeshes.push_back({0, 3, 0});
        data.materials.push_back(Uuid::CreateWithSeed(31));
        bulk.resize(data.vertexSize + data.indexSize);
        for (uint32_t i = 0; i < 3; ++i) {
            if (wide) {
                std::memcpy(bulk.data() + data.indexOffset + i * 4, &i, sizeof(i));
            } else {
                const auto value = uint16_t(i);
                std::memcpy(bulk.data() + data.indexOffset + i * 2, &value, sizeof(value));
            }
        }
        return data;
    }
} // namespace

TEST(MeshAssetTest, TransientValidatesBothIndexWidthsAndExtractsMaterialReferences)
{
    for (const bool wide : {false, true}) {
        std::vector<uint8_t>               bulk;
        const auto                         data = MakeTransientMesh(bulk, wide);
        std::vector<AssetProductReference> references;
        ASSERT_TRUE(AssetTraits<aurora::Mesh>::ValidateTransient(data, bulk, references));
        ASSERT_EQ(references.size(), 1u);
        EXPECT_EQ(references[0].uuid, data.materials[0]);
        EXPECT_EQ(references[0].type, "AuroraMaterial");
        bulk[data.indexOffset + data.indexSize - (wide ? 4 : 2)] = 3;
        std::vector<AssetProductReference> metadataReferences;
        ASSERT_TRUE(AssetTraits<aurora::Mesh>::ValidateTransientMetadata(data, bulk.size(), metadataReferences));
        ASSERT_EQ(metadataReferences.size(), 1u);
        EXPECT_EQ(metadataReferences[0].uuid, data.materials[0]);
        const auto sentinel = Uuid::CreateWithSeed(32);
        references          = {{sentinel, "unchanged"}};
        const auto status   = AssetTraits<aurora::Mesh>::ValidateTransient(data, bulk, references);
        EXPECT_EQ(status.error, ProductError::InvalidData);
        EXPECT_EQ(status.message, "Transient Mesh index exceeds the vertex count");
        ASSERT_EQ(references.size(), 1u);
        EXPECT_EQ(references[0].uuid, sentinel);
        EXPECT_EQ(references[0].type, "unchanged");
    }
}

TEST(MeshAssetTest, TransientRejectsMissingBulkInvalidAttributesAndNonfiniteVertices)
{
    std::vector<uint8_t> bulk;
    const auto           original = MakeTransientMesh(bulk, false);
    const auto           sentinel = Uuid::CreateWithSeed(32);
    const auto reject = [&](const aurora::MeshAssetData &data, std::span<const uint8_t> bytes, ProductError expected = ProductError::InvalidData) {
        for (const bool metadata : {false, true}) {
            SCOPED_TRACE(metadata ? "metadata" : "full");
            std::vector<AssetProductReference> references{{sentinel, "unchanged"}};
            const auto status = metadata ? AssetTraits<aurora::Mesh>::ValidateTransientMetadata(data, bytes.size(), references)
                                         : AssetTraits<aurora::Mesh>::ValidateTransient(data, bytes, references);
            EXPECT_EQ(status.error, expected);
            EXPECT_FALSE(status.message.empty());
            ASSERT_EQ(references.size(), 1u);
            EXPECT_EQ(references[0].uuid, sentinel);
            EXPECT_EQ(references[0].type, "unchanged");
        }
    };
    reject(original, std::span(bulk).first(bulk.size() - 1));
    auto data        = original;
    data.indexOffset = 0;
    reject(data, bulk);
    data                      = original;
    data.attributes[0].offset = 4;
    reject(data, bulk);
    data                        = original;
    data.attributes[0].semantic = UINT8_MAX;
    reject(data, bulk);
    data                      = original;
    data.attributes[0].format = UINT32_MAX;
    reject(data, bulk, ProductError::Unsupported);
    data                        = original;
    data.attributes[0].reserved = 1;
    reject(data, bulk);
    data                             = original;
    data.attributes[0].semanticIndex = 1;
    reject(data, bulk);
    data = original;
    data.attributes.push_back({uint8_t(aurora::VertexSemantic::UV1), 1, 0, uint32_t(aurora::Format::F_RG32), 0});
    reject(data, bulk);
    data              = original;
    data.vertexStride = UINT32_MAX;
    reject(data, bulk);
    data              = original;
    data.materials[0] = {};
    reject(data, bulk);
    const float invalid = std::numeric_limits<float>::infinity();
    std::memcpy(bulk.data() + original.vertexSize - sizeof(invalid), &invalid, sizeof(invalid));
    std::vector<AssetProductReference> metadataReferences;
    ASSERT_TRUE(AssetTraits<aurora::Mesh>::ValidateTransientMetadata(original, bulk.size(), metadataReferences));
    ASSERT_EQ(metadataReferences.size(), 1u);
    EXPECT_EQ(metadataReferences[0].uuid, original.materials[0]);
    std::vector<AssetProductReference> references{{sentinel, "unchanged"}};
    const auto                         status = AssetTraits<aurora::Mesh>::ValidateTransient(original, bulk, references);
    EXPECT_EQ(status.error, ProductError::InvalidData);
    EXPECT_EQ(status.message, "Transient Mesh vertex values must be finite");
    ASSERT_EQ(references.size(), 1u);
    EXPECT_EQ(references[0].uuid, sentinel);
    EXPECT_EQ(references[0].type, "unchanged");
}

TEST(MeshAssetTest, ReflectedPersistentSchemasReportTypedResourcesAndValidateWithoutRuntimeComponents)
{
    const auto *factory        = ComponentFactory::Get();
    const auto *meshType       = factory->GetPersistentDataType(Uuid::CreateWithSeed(Fnv1a32("StaticMeshComponent")));
    const auto *skeletalType   = factory->GetPersistentDataType(Uuid::CreateWithSeed(Fnv1a32("SkeletalMeshComponent")));
    const auto *lodType        = factory->GetPersistentDataType(Uuid::CreateWithSeed(Fnv1a32("LodGroupComponent")));
    const auto  cameraValidate = factory->GetPersistentDataValidator(Uuid::CreateWithSeed(Fnv1a32("CameraComponent")));
    const auto  lightValidate  = factory->GetPersistentDataValidator(Uuid::CreateWithSeed(Fnv1a32("DirectLightComponent")));
    ASSERT_NE(meshType, nullptr);
    ASSERT_NE(skeletalType, nullptr);
    ASSERT_NE(lodType, nullptr);
    ASSERT_NE(cameraValidate, nullptr);
    ASSERT_NE(lightValidate, nullptr);

    aurora::StaticMeshComponentData data;
    data.mesh     = TaggedAssetRef<"AuroraMesh">(Uuid::CreateWithSeed(35));
    data.material = TaggedAssetRef<"AuroraMaterial">(Uuid::CreateWithSeed(36));
    std::vector<ComponentAssetReference> references;
    CollectPersistentAssetReferences(meshType, &data, references);
    ASSERT_EQ(references.size(), 2u);
    EXPECT_EQ(references[0].uuid, data.mesh.GetId());
    EXPECT_EQ(references[0].type, "AuroraMesh");
    EXPECT_EQ(references[1].uuid, data.material.GetId());
    EXPECT_EQ(references[1].type, "AuroraMaterial");
    references.clear();
    data.material = {};
    CollectPersistentAssetReferences(meshType, &data, references);
    ASSERT_EQ(references.size(), 1u);

    aurora::SkeletalMeshComponentData skelData;
    skelData.mesh     = TaggedAssetRef<"AuroraMesh">(Uuid::CreateWithSeed(41));
    skelData.skin     = TaggedAssetRef<"AuroraSkin">(Uuid::CreateWithSeed(42));
    skelData.skeleton = TaggedAssetRef<"AuroraSkeleton">(Uuid::CreateWithSeed(43));
    skelData.material = TaggedAssetRef<"AuroraMaterial">(Uuid::CreateWithSeed(44));
    references.clear();
    CollectPersistentAssetReferences(skeletalType, &skelData, references);
    EXPECT_EQ(references.size(), 4u);

    aurora::CameraComponentData cameraData;
    aurora::DirectLightData     lightData;
    std::string                 error;
    ASSERT_TRUE(cameraValidate(&cameraData, error));
    ASSERT_TRUE(lightValidate(&lightData, error));
    cameraData.farZ = cameraData.nearZ;
    EXPECT_FALSE(cameraValidate(&cameraData, error));
    lightData.intensity = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(lightValidate(&lightData, error));
}

TEST(MeshAssetTest, RoundTripMaterialsAndVersion)
{
    const auto in = MakeData();

    aurora::MeshAssetData out;
    RoundTrip(in, out);

    EXPECT_EQ(out.version, aurora::MeshAssetData::CURRENT_VERSION);
    EXPECT_EQ(out.vertexOffset, in.vertexOffset);
    EXPECT_EQ(out.vertexSize, in.vertexSize);
    EXPECT_EQ(out.indexOffset, in.indexOffset);
    EXPECT_EQ(out.indexSize, in.indexSize);
    ASSERT_EQ(out.subMeshes.size(), 2u);
    EXPECT_EQ(out.subMeshes[1].materialIndex, 1u);
    ASSERT_EQ(out.materials.size(), 2u);
    EXPECT_EQ(out.materials[0], in.materials[0]);
    EXPECT_EQ(out.materials[1], in.materials[1]);
}

TEST(MeshAssetTest, GetMaterialUuidHit)
{
    const auto data = MakeData();

    ASSERT_NE(data.GetMaterialUuid(1), nullptr);
    EXPECT_EQ(*data.GetMaterialUuid(1), data.materials[1]);
}

TEST(MeshAssetTest, GetMaterialUuidEmptyTable)
{
    aurora::MeshAssetData data;

    EXPECT_EQ(data.GetMaterialUuid(0), nullptr);
}

TEST(MeshAssetTest, GetMaterialUuidOutOfRangeFallsBackToSlotZero)
{
    const auto data = MakeData();

    ASSERT_NE(data.GetMaterialUuid(7), nullptr);
    EXPECT_EQ(*data.GetMaterialUuid(7), data.materials[0]);
}

TEST(MeshAssetTest, VersionMismatchRejected)
{
    aurora::MeshAssetData in = MakeData();
    in.version               = aurora::MeshAssetData::CURRENT_VERSION + 1;

    aurora::MeshAssetData out;
    RoundTrip(in, out);

    // Load rejects a mismatched version and clears the payload.
    EXPECT_EQ(out.vertexSize, 0u);
    EXPECT_EQ(out.indexSize, 0u);
    EXPECT_TRUE(out.subMeshes.empty());
    EXPECT_TRUE(out.materials.empty());
}

TEST(MeshAssetTest, TaggedAssetRefsMatchConcreteAuroraAssetRefs)
{
    const auto checkParity = [](auto tagged, auto concrete) {
        using TaggedRef   = decltype(tagged);
        using ConcreteRef = decltype(concrete);
        static_assert(AssetTraits<typename TaggedRef::TargetType>::ASSET_TYPE ==
                      AssetTraits<typename ConcreteRef::TargetType>::ASSET_TYPE);
        EXPECT_EQ(TypeInfo<TaggedRef>::RegisteredId(), TypeInfo<ConcreteRef>::RegisteredId());
        const auto *taggedInfo   = TypeInfo<TaggedRef>::RtInfo();
        const auto *concreteInfo = TypeInfo<ConcreteRef>::RtInfo();
        ASSERT_NE(taggedInfo, nullptr);
        ASSERT_NE(concreteInfo, nullptr);
        const auto *taggedRefInfo   = GetAssetRefInfo(taggedInfo);
        const auto *concreteRefInfo = GetAssetRefInfo(concreteInfo);
        ASSERT_NE(taggedRefInfo, nullptr);
        ASSERT_NE(concreteRefInfo, nullptr);
        EXPECT_EQ(taggedRefInfo->assetType, concreteRefInfo->assetType);

        const Uuid  id = Uuid::Create();
        TaggedRef   t(id);
        ConcreteRef c = t;
        TaggedRef   roundTripped = c;
        EXPECT_EQ(c.GetId(), id);
        EXPECT_EQ(roundTripped.GetId(), id);
    };

    checkParity(TaggedAssetRef<"AuroraMesh">{}, AssetRef<aurora::Mesh>{});
    checkParity(TaggedAssetRef<"AuroraMaterial">{}, AssetRef<aurora::Material>{});
    checkParity(TaggedAssetRef<"AuroraTexture">{}, AssetRef<aurora::Texture>{});
    checkParity(TaggedAssetRef<"AuroraSkin">{}, AssetRef<aurora::Skin>{});
    checkParity(TaggedAssetRef<"AuroraLodGroup">{}, AssetRef<aurora::LodGroup>{});
}
