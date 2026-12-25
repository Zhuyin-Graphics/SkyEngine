//
// Created on 2026/10/30.
//

#include <recast/render/NavigationRenderBridge.h>

#include <aurora/renderer/RenderResourceHost.h>

#include <algorithm>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>

using namespace sky;
using namespace sky::ai;
using namespace sky::aurora;

namespace {
    class MaterialSource final : public ISceneResourceSource {
    public:
        std::shared_ptr<RenderResourceHost> host       = RenderResourceHost::Create();
        Uuid                                materialId = Uuid::Create();
        Uuid                                textureId  = Uuid::Create();
        uint64_t                            revision   = 1;
        bool                                textured = false, pending = false, failed = false;
        uint32_t                            loads = 0;

        std::shared_ptr<RenderResourceHost> GetResourceHost() const noexcept override
        {
            return host;
        }
        uint64_t Revision() const override
        {
            return revision;
        }
        SceneResourceResult ResolveMesh(const Uuid &, const Uuid &, RendererInfo) override
        {
            ADD_FAILURE() << "Navigation must not load mesh assets to resolve its material";
            return RendererError{RendererErrorCode::UNSUPPORTED, "No mesh assets available"};
        }
        SceneMaterialResult ResolveMaterial(const Uuid &id, RendererInfo info, VertexSemanticMask mask, bool skeletal) override
        {
            ++loads;
            EXPECT_EQ(id, materialId);
            EXPECT_EQ(mask.mask, 1u << uint32_t(VertexSemantic::POSITION));
            EXPECT_FALSE(skeletal);
            if (pending)
                return {};
            if (failed)
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Material failed"};
            auto resources      = std::make_shared<SceneMaterialResources>();
            resources->resource = {materialId, revision, 1, info.deviceEpoch};
            auto matData        = std::make_shared<RenderMaterialData>();
            auto &technique     = matData->techniques.emplace_back();
            technique.tag       = Name("opaque");
            technique.parameters.values = {{Name("gMaterial.tint"), MakeShaderData(Vector4{1, 1, 1, 1})}};
            resources->materialData     = matData;
            if (textured) {
                DecodedTextureData texData;
                texData.desc.imageType   = ImageType::IMAGE_2D;
                texData.desc.format      = PixelFormat::RGBA8_UNORM;
                texData.desc.extent      = {1u, 1u, 1u};
                texData.desc.mipLevels   = 1u;
                texData.desc.arrayLayers = 1u;
                texData.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
                texData.mips.push_back(DecodedImageMip{0u, 0u, {1u, 1u, 1u}, 4u, {128u, 64u, 32u, 255u}});
                resources->dependencyTextures.push_back(
                    host->CreateTextureWithMetadata(std::move(texData), textureId, revision, 3u, info.deviceEpoch));
            }
            return resources;
        }
    };
    NaviDebugGeometry Triangle(float x = 0)
    {
        return {{{{x, 0, 0}, {}}, {{x + 1, 0, 0}, {}}, {{x, 0, 1}, {}}}};
    }
    template <class T>
    size_t Count(const FramePacket &packet)
    {
        return std::ranges::count_if(packet.commands, [](const auto &command) { return std::holds_alternative<T>(command); });
    }
    size_t CountOps(const std::vector<ResourceOp> &ops, ResourceOpKind kind)
    {
        return std::ranges::count_if(ops, [kind](const ResourceOp &op) { return op.kind == kind; });
    }
    constexpr RendererInfo    INFO{API::VULKAN, 17};
    constexpr RenderEntityRef SLOT{{0, 1}, {8192, 1}};
} // namespace

TEST(NavigationRenderBridgeTest, EmitsOwnedTrianglePayloadAndReusesUnchangedGeometry)
{
    NavigationRenderBridge bridge;
    MaterialSource         resources;
    auto                   geometry = Triangle();
    FramePacket            packet;
    ASSERT_TRUE(bridge.Append(packet, SLOT, INFO, geometry, resources, resources.materialId));
    ASSERT_EQ(Count<CreateRenderEntity>(packet), 1u);
    const auto entity =
        std::ranges::find_if(packet.commands, [](const auto &command) { return std::holds_alternative<CreateRenderEntity>(command); });
    ASSERT_NE(entity, packet.commands.end());
    const auto &createdEntity = std::get<CreateRenderEntity>(*entity);
    const auto  tags          = createdEntity.visibility.tags;
    const auto  ordinaryTags  = RenderVisibilityDesc{}.tags;
    EXPECT_GT(tags, ordinaryTags);
    EXPECT_EQ(tags & ordinaryTags, ordinaryTags);
    ASSERT_TRUE(createdEntity.mesh.has_value());
    EXPECT_TRUE(createdEntity.mesh->meshHandle.IsValid());
    EXPECT_TRUE(createdEntity.mesh->materialHandle.IsValid());

    const auto ops = resources.host->DrainPendingOps();
    EXPECT_EQ(CountOps(ops, ResourceOpKind::CREATE_MATERIAL_TEMPLATE), 1u);
    EXPECT_EQ(CountOps(ops, ResourceOpKind::CREATE_MESH), 1u);

    const auto matOp = std::ranges::find_if(ops, [](const ResourceOp &op) { return op.kind == ResourceOpKind::CREATE_MATERIAL_TEMPLATE; });
    ASSERT_NE(matOp, ops.end());
    ASSERT_TRUE(matOp->materialData);
    const auto &technique = matOp->materialData->techniques.front();
    EXPECT_TRUE(technique.program.depth.test);
    EXPECT_FALSE(technique.program.depth.write);
    EXPECT_TRUE(technique.program.blend.blendEn);
    EXPECT_EQ(technique.program.blend.srcColor, BlendFactor::SRC_ALPHA);
    EXPECT_EQ(technique.program.blend.dstColor, BlendFactor::ONE_MINUS_SRC_ALPHA);
    const auto &values    = technique.parameters.values;
    const auto  tintValue = std::ranges::find(values, Name("gMaterial.tint"), &RenderMaterialValue::name);
    ASSERT_NE(tintValue, values.end());
    ASSERT_EQ(tintValue->value.bytes.size(), sizeof(Vector4));
    Vector4 tint;
    std::memcpy(&tint, tintValue->value.bytes.data(), sizeof(tint));
    EXPECT_FLOAT_EQ(tint.x, .1f);
    EXPECT_FLOAT_EQ(tint.y, .85f);
    EXPECT_FLOAT_EQ(tint.z, .25f);
    EXPECT_FLOAT_EQ(tint.w, .6f);

    const auto meshOp = std::ranges::find_if(ops, [](const ResourceOp &op) { return op.kind == ResourceOpKind::CREATE_MESH; });
    ASSERT_NE(meshOp, ops.end());
    ASSERT_TRUE(meshOp->meshData);
    EXPECT_EQ(meshOp->meshData->vertexCount, 3u);
    EXPECT_EQ(meshOp->meshData->lods.front().indexCount, 3u);
    geometry.vertices.clear();
    Vector3 position;
    std::memcpy(&position, meshOp->meshData->vertexBytes.data(), sizeof(position));
    EXPECT_FLOAT_EQ(position.y, .02f);

    FramePacket unchanged;
    EXPECT_TRUE(bridge.Append(unchanged, SLOT, INFO, Triangle(), resources, resources.materialId));
    EXPECT_TRUE(unchanged.commands.empty());
    EXPECT_TRUE(resources.host->DrainPendingOps().empty());

    // While the previous mesh upload is still in flight, replacement defers until resident.
    FramePacket deferred;
    EXPECT_TRUE(bridge.Append(deferred, SLOT, INFO, Triangle(2), resources, resources.materialId));
    EXPECT_TRUE(deferred.commands.empty());
    EXPECT_TRUE(resources.host->DrainPendingOps().empty());

    bridge.OnEvent(ResourceStateChanged{createdEntity.mesh->mesh.resource, ResidencyState::RESIDENT});
    FramePacket updated;
    EXPECT_TRUE(bridge.Append(updated, SLOT, INFO, Triangle(2), resources, resources.materialId));
    EXPECT_EQ(Count<SetRenderMesh>(updated), 1u);
    const auto updateOps = resources.host->DrainPendingOps();
    EXPECT_EQ(CountOps(updateOps, ResourceOpKind::HOT_RELOAD_MESH), 1u);
}

TEST(NavigationRenderBridgeTest, DisableWaitsForRetirementBeforeRecreatingEntity)
{
    NavigationRenderBridge bridge;
    MaterialSource         resources;
    FramePacket            create;
    ASSERT_TRUE(bridge.Append(create, SLOT, INFO, Triangle(), resources, resources.materialId));
    (void)resources.host->DrainPendingOps();
    FramePacket hide;
    bridge.Clear(hide);
    EXPECT_EQ(Count<DestroyRenderEntity>(hide), 1u);
    const auto clearOps = resources.host->DrainPendingOps();
    EXPECT_EQ(CountOps(clearOps, ResourceOpKind::RELEASE_MESH), 1u);
    EXPECT_EQ(CountOps(clearOps, ResourceOpKind::RELEASE_MATERIAL_TEMPLATE), 1u);
    FramePacket waiting;
    EXPECT_TRUE(bridge.Append(waiting, SLOT, INFO, Triangle(), resources, resources.materialId));
    EXPECT_TRUE(waiting.commands.empty());
    bridge.OnEvent(EntityDestroyed{SLOT});
    FramePacket recreate;
    ASSERT_TRUE(bridge.Append(recreate, SLOT, INFO, Triangle(), resources, resources.materialId));
    const auto created =
        std::ranges::find_if(recreate.commands, [](const auto &command) { return std::holds_alternative<CreateRenderEntity>(command); });
    ASSERT_NE(created, recreate.commands.end());
    EXPECT_EQ(std::get<CreateRenderEntity>(*created).id.entity.generation, 2u);
}

TEST(NavigationRenderBridgeTest, SlotChangeRetiresOldEntityEvenForIdenticalGeometry)
{
    NavigationRenderBridge bridge;
    MaterialSource         resources;
    FramePacket            create;
    ASSERT_TRUE(bridge.Append(create, SLOT, INFO, Triangle(), resources, resources.materialId));
    const RenderEntityRef next{{2, 1}, {8193, 1}};
    FramePacket           change;
    EXPECT_TRUE(bridge.Append(change, next, INFO, Triangle(), resources, resources.materialId));
    EXPECT_EQ(Count<DestroyRenderEntity>(change), 1u);
    EXPECT_EQ(Count<CreateRenderEntity>(change), 0u);
    bridge.OnEvent(EntityDestroyed{SLOT});
    FramePacket recreate;
    ASSERT_TRUE(bridge.Append(recreate, next, INFO, Triangle(), resources, resources.materialId));
    EXPECT_EQ(Count<CreateRenderEntity>(recreate), 1u);
}

TEST(NavigationRenderBridgeTest, RejectsInvalidTrianglesAndRecoversOnNewRenderer)
{
    NavigationRenderBridge bridge;
    MaterialSource         resources;
    auto                   invalid      = Triangle();
    invalid.vertices.front().position.x = std::numeric_limits<float>::quiet_NaN();
    FramePacket rejected;
    EXPECT_FALSE(bridge.Append(rejected, SLOT, INFO, invalid, resources, resources.materialId));
    EXPECT_TRUE(rejected.commands.empty());
    invalid = Triangle();
    invalid.vertices.pop_back();
    EXPECT_FALSE(bridge.Append(rejected, SLOT, INFO, invalid, resources, resources.materialId));
    FramePacket create;
    ASSERT_TRUE(bridge.Append(create, SLOT, INFO, Triangle(), resources, resources.materialId));
    (void)resources.host->DrainPendingOps();
    bridge.OnRendererStopped();
    (void)resources.host->DrainPendingOps();
    FramePacket restarted;
    ASSERT_TRUE(bridge.Append(restarted, SLOT, {API::VULKAN, 18}, Triangle(), resources, resources.materialId));
    EXPECT_EQ(Count<CreateRenderEntity>(restarted), 1u);
    const auto ops = resources.host->DrainPendingOps();
    EXPECT_EQ(CountOps(ops, ResourceOpKind::CREATE_MESH), 1u);
    EXPECT_EQ(CountOps(ops, ResourceOpKind::CREATE_MATERIAL_TEMPLATE), 1u);
}

TEST(NavigationRenderBridgeTest, MaterialOwnsDependenciesWithoutAnyPlaneAssetAndRefreshesWithSource)
{
    NavigationRenderBridge bridge;
    MaterialSource         resources;
    resources.textured = true;
    FramePacket create;
    ASSERT_TRUE(bridge.Append(create, SLOT, INFO, Triangle(), resources, resources.materialId));
    const auto createOps = resources.host->DrainPendingOps();
    EXPECT_EQ(CountOps(createOps, ResourceOpKind::CREATE_TEXTURE), 1u);
    EXPECT_EQ(CountOps(createOps, ResourceOpKind::CREATE_MATERIAL_TEMPLATE), 1u);
    EXPECT_EQ(CountOps(createOps, ResourceOpKind::CREATE_MESH), 1u);
    EXPECT_EQ(resources.loads, 1u);
    const auto texOp = std::ranges::find_if(createOps, [](const ResourceOp &op) { return op.kind == ResourceOpKind::CREATE_TEXTURE; });
    ASSERT_NE(texOp, createOps.end());
    EXPECT_EQ(texOp->assetKey, resources.textureId);
    const auto oldTexHandle = texOp->texture;

    const auto &createdEntity = std::get<CreateRenderEntity>(create.commands.front());
    bridge.OnEvent(ResourceStateChanged{createdEntity.mesh->mesh.resource, ResidencyState::RESIDENT});
    ++resources.revision;
    FramePacket update;
    ASSERT_TRUE(bridge.Append(update, SLOT, INFO, Triangle(), resources, resources.materialId));
    EXPECT_EQ(Count<SetRenderMesh>(update), 1u);
    const auto updateOps = resources.host->DrainPendingOps();
    EXPECT_EQ(CountOps(updateOps, ResourceOpKind::CREATE_TEXTURE), 1u);
    EXPECT_EQ(CountOps(updateOps, ResourceOpKind::RELEASE_TEXTURE), 1u);
    EXPECT_TRUE(std::ranges::any_of(updateOps, [&](const ResourceOp &op) {
        return op.kind == ResourceOpKind::RELEASE_TEXTURE && op.texture == oldTexHandle;
    }));
    EXPECT_EQ(resources.loads, 2u);

    FramePacket clear;
    bridge.Clear(clear);
    const auto clearOps = resources.host->DrainPendingOps();
    EXPECT_EQ(CountOps(clearOps, ResourceOpKind::RELEASE_TEXTURE), 1u);
    EXPECT_EQ(CountOps(clearOps, ResourceOpKind::RELEASE_MATERIAL_TEMPLATE), 1u);
    EXPECT_EQ(CountOps(clearOps, ResourceOpKind::RELEASE_MESH), 1u);
}

TEST(NavigationRenderBridgeTest, PendingOrFailedMaterialPublishesNoPartialResources)
{
    NavigationRenderBridge bridge;
    MaterialSource         resources;
    resources.pending = true;
    FramePacket packet;
    EXPECT_FALSE(bridge.Append(packet, SLOT, INFO, Triangle(), resources, resources.materialId));
    EXPECT_TRUE(packet.commands.empty());
    EXPECT_TRUE(bridge.GetError().empty());
    resources.pending = false;
    resources.failed  = true;
    EXPECT_FALSE(bridge.Append(packet, SLOT, INFO, Triangle(), resources, resources.materialId));
    EXPECT_TRUE(packet.commands.empty());
    EXPECT_EQ(bridge.GetError(), "Material failed");
    resources.failed = false;
    EXPECT_TRUE(bridge.Append(packet, SLOT, INFO, Triangle(), resources, resources.materialId));
}

TEST(NavigationRenderBridgeTest, BoundsReflectYOffsetAndSetTintRebindsMaterial)
{
    NavigationRenderBridge bridge;
    MaterialSource         resources;
    FramePacket            first;
    ASSERT_TRUE(bridge.Append(first, SLOT, INFO, Triangle(), resources, resources.materialId));
    const auto firstOps = resources.host->DrainPendingOps();
    const auto meshOp   = std::ranges::find_if(firstOps, [](const ResourceOp &op) { return op.kind == ResourceOpKind::CREATE_MESH; });
    ASSERT_NE(meshOp, firstOps.end());
    ASSERT_TRUE(meshOp->meshData);
    EXPECT_FLOAT_EQ(meshOp->meshData->bounds.min.y, 0.02f);
    EXPECT_FLOAT_EQ(meshOp->meshData->bounds.max.y, 0.02f);

    const auto &createdEntity = std::get<CreateRenderEntity>(first.commands.front());
    bridge.OnEvent(ResourceStateChanged{createdEntity.mesh->mesh.resource, ResidencyState::RESIDENT});
    bridge.SetTint({0.95f, 0.25f, 0.20f, 0.55f});
    FramePacket recolored;
    ASSERT_TRUE(bridge.Append(recolored, SLOT, INFO, Triangle(), resources, resources.materialId));
    const auto recolorOps = resources.host->DrainPendingOps();
    const auto matOp = std::ranges::find_if(recolorOps, [](const ResourceOp &op) { return op.kind == ResourceOpKind::CREATE_MATERIAL_TEMPLATE; });
    ASSERT_NE(matOp, recolorOps.end());
    ASSERT_TRUE(matOp->materialData);
    const auto &values    = matOp->materialData->techniques.front().parameters.values;
    const auto  tintValue = std::ranges::find(values, Name("gMaterial.tint"), &RenderMaterialValue::name);
    ASSERT_NE(tintValue, values.end());
    Vector4 tint;
    std::memcpy(&tint, tintValue->value.bytes.data(), sizeof(tint));
    EXPECT_FLOAT_EQ(tint.x, 0.95f);
    EXPECT_FLOAT_EQ(tint.y, 0.25f);
    EXPECT_FLOAT_EQ(tint.z, 0.20f);
    EXPECT_FLOAT_EQ(tint.w, 0.55f);
}
