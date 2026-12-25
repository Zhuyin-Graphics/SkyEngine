// Stage 4 blind tests for zero-copy RenderUiSnapshot immutability, SceneOverlayRegistry ID recycling,
// and persistent-world incremental EditorPreviewSessions.

#include "EditorPreviewSessions.h"
#include "SceneAssetFixtures.h"
#include "ShaderArtifactTestHelper.h"

#include <aurora/adaptor/components/DirectLightComponent.h>
#include <aurora/adaptor/components/StaticMeshComponent.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/SceneEntityIdAllocator.h>
#include <aurora/resource/MeshBuilder.h>
#include <editor/render/SceneOverlayRegistry.h>
#include <editor/render/UiRenderFeature.h>
#include <editor/render/UiSnapshotProducer.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::editor;

static_assert(std::is_base_of_v<ISceneExtensionSnapshot, RenderUiSnapshot>);
static_assert(RenderUiSnapshot::kTypeId == kRenderUiSnapshotTypeId);
static_assert(kRenderUiSnapshotTypeId == MakeSceneExtensionTypeId("sky.editor.RenderUiSnapshot"));

// Stage 4 removes the legacy extraActors parameter from RenderSceneBridge::Append.
template <class Bridge>
concept HasLegacyExtraActorsAppend =
    requires(Bridge &bridge, FramePacket &packet, SceneId scene, ViewportId output, std::span<Actor *const> extra) {
        bridge.Append(packet, scene, output, extra);
    };
static_assert(!HasLegacyExtraActorsAppend<RenderSceneBridge>);

namespace {

    constexpr SceneExtensionTypeId kForeignUiSnapshotTypeId = MakeSceneExtensionTypeId("stage4.editor.ForeignUiSnapshot");

    struct ForeignUiSnapshot final : SceneExtensionSnapshot<ForeignUiSnapshot, kForeignUiSnapshotTypeId> {
        uint32_t value = 7u;
    };

    RenderTechniqueData MakeUiTestTechnique()
    {
        constexpr std::string_view source = R"MSL(
            #include <metal_stdlib>
            using namespace metal;
            struct UiInput { float2 position [[attribute(0)]]; float2 uv [[attribute(1)]]; float4 color [[attribute(2)]]; };
            struct UiVarying { float4 position [[position]]; float2 uv; float4 color; };
            vertex UiVarying VSMain(UiInput input [[stage_in]]) {
                return {float4(input.position, 0, 1), input.uv, input.color};
            }
            fragment float4 FSMain(UiVarying input [[stage_in]], texture2d<float> image [[texture(0)]], sampler imageSampler [[sampler(1)]]) {
                return image.sample(imageSampler, input.uv) * input.color;
            }
        )MSL";
        const std::span<const uint8_t> bytes{reinterpret_cast<const uint8_t *>(source.data()), source.size()};

        ShaderResource image{"image", ShaderResourceType::SAMPLED_IMAGE, 3u, 0u, 1u};
        image.texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4u, false, false};
        image.stages           = ShaderStageFlagBit::FS;
        image.declarationOwner = "stage4-ui-test/Ui.metal";

        ShaderResource sampler{"imageSampler", ShaderResourceType::SAMPLER, 3u, 1u, 1u};
        sampler.sampler          = ShaderSamplerType::REGULAR;
        sampler.stages           = ShaderStageFlagBit::FS;
        sampler.declarationOwner = image.declarationOwner;

        ShaderReflection vsRefl, fsRefl;
        vsRefl.declarations = fsRefl.declarations = {image, sampler};
        fsRefl.resources                          = {image, sampler};
        fsRefl.nativeBindings                     = {{3u, 0u, ShaderStageFlagBit::FS, 0u}, {3u, 1u, ShaderStageFlagBit::FS, 1u}};
        fsRefl.nativeBindings[0].category         = ShaderNativeCategory::METAL_TEXTURE;
        fsRefl.nativeBindings[1].category         = ShaderNativeCategory::METAL_SAMPLER;

        RenderTechniqueData prog;
        prog.backend = API::METAL;
        prog.vertex =
            test::MakeTestShaderArtifact(ShaderTarget::MSL, ShaderStageFlagBit::VS, bytes, "VSMain", std::move(vsRefl), image.declarationOwner);
        prog.fragment =
            test::MakeTestShaderArtifact(ShaderTarget::MSL, ShaderStageFlagBit::FS, bytes, "FSMain", std::move(fsRefl), image.declarationOwner);
        std::string err;
        EXPECT_TRUE(MergeShaderReflections(prog.vertex->reflection, prog.reflection, err)) << err;
        EXPECT_TRUE(MergeShaderReflections(prog.fragment->reflection, prog.reflection, err)) << err;
        return prog;
    }

    class SelectiveUiBuildCapture final : public FrameGraphBuildContext {
    public:
        explicit SelectiveUiBuildCapture(RenderResourceKey validKey, ViewOutputRef validView, std::shared_ptr<const ShaderReflection> sharedRefl = {})
            : resolvedKey(validKey), resolvedView(validView), shaderReflection(std::move(sharedRefl))
        {
            inputs.slot               = {0u, 1u, 1u};
            target.output.viewport    = {0u, 1u};
            target.output.extent      = {256u, 128u};
            target.color              = {1u, 0u};
            target.logicalToClip.v[5] = -1.f; // Forces Y-flip transform in UiRenderFeature::BuildFrame.
        }

        const FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }
        std::optional<FrameRenderTarget> GetOutput(ViewportId id) const override
        {
            return id == target.output.viewport ? std::optional{target} : std::nullopt;
        }
        std::optional<GraphImageHandle> ResolveViewOutput(ViewOutputRef ref) const override
        {
            if (ref == resolvedView) {
                return GraphImageHandle{1u, 20u};
            }
            return std::nullopt;
        }
        std::optional<GraphImageHandle> ResolveImage(const RenderResourceKey &key) const override
        {
            if (key == resolvedKey) {
                return GraphImageHandle{1u, 10u};
            }
            return std::nullopt;
        }
        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &code) override
        {
            shaderReflection = std::make_shared<ShaderReflection>(code.reflection);
            return ShaderHandle{1u, 1u, 1u};
        }
        std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle) const noexcept override
        {
            return shaderReflection;
        }
        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &) override
        {
            return SamplerHandle{1u, 1u, 1u};
        }
        std::optional<BackendSamplerDesc> GetSamplerDesc(SamplerHandle) const noexcept override
        {
            return BackendSamplerDesc{};
        }
        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte> bytes, BufferUsageFlags usage, uint64_t = 0) override
        {
            if (usage.TestBit(BufferUsageFlagBit::VERTEX)) {
                uploadedVertices.resize(bytes.size() / sizeof(RenderUiVertex));
                std::memcpy(uploadedVertices.data(), bytes.data(), bytes.size());
            }
            return RasterBufferRange{{1u, nextBuffer++}, 0u, bytes.size()};
        }
        std::variant<FrameError, RasterUniformBinding> WriteUniform(uint32_t, uint32_t, std::span<const std::byte>, ShaderResourceType) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        std::variant<FrameError, GraphBufferHandle> CreateBuffer(const Buffer::Descriptor &) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        std::variant<FrameError, GraphImageHandle> CreateImage(const Image::Descriptor &) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Copy(BufferCopyPass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Copy(BufferImageCopyPass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Custom(FrameCustomPass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult ClearImage(ClearImagePass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Export(GraphBufferExport) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Export(GraphImageHandle image) override
        {
            if (image != target.color) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            }
            target.exportRequested = true;
            return FrameOperationComplete{};
        }
        FrameOperationResult Raster(FrameRasterPass pass) override
        {
            rasters.push_back(std::move(pass));
            return FrameOperationComplete{};
        }
        FrameOperationResult Compute(FrameComputePass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }

        RenderResourceKey                       resolvedKey;
        ViewOutputRef                           resolvedView;
        std::shared_ptr<const ShaderReflection> shaderReflection;
        FrameBuildInputs                        inputs;
        FrameRenderTarget                       target;
        std::vector<RenderUiVertex>             uploadedVertices;
        std::vector<FrameRasterPass>            rasters;
        uint32_t                                nextBuffer = 1u;
    };

    bool UiVerticesEqual(const RenderUiVertex &a, const RenderUiVertex &b)
    {
        return std::memcmp(&a, &b, sizeof(RenderUiVertex)) == 0;
    }

    bool UiDrawsEqual(const RenderUiDraw &a, const RenderUiDraw &b)
    {
        return a.texture == b.texture &&
               a.firstIndex == b.firstIndex && a.indexCount == b.indexCount && a.clip == b.clip && a.image == b.image;
    }

    class RecyclingProbeOverlay final : public ISceneOverlay {
    public:
        void Append(FramePacket &packet, const SceneOverlayContext &context) override
        {
            if (created && currentEntity != context.entity) {
                packet.commands.push_back(DestroyRenderEntity{currentEntity});
                created = false;
            }
            assignedHistory.push_back(context.entity);
            currentEntity = context.entity;
            if (!created) {
                packet.commands.push_back(CreateRenderEntity{.id = context.entity});
                created = true;
            }
        }
        void Retire(FramePacket &packet) override
        {
            if (created) {
                packet.commands.push_back(DestroyRenderEntity{currentEntity});
                created = false;
            }
        }
        void OnEvent(const RendererEvent &) override
        {
        }
        void OnRendererStopped() override
        {
            created = false;
        }

        RenderEntityRef              currentEntity;
        std::vector<RenderEntityRef> assignedHistory;
        bool                         created = false;
    };

    struct Stage4PreviewSource final : ISceneResourceSource {
        std::shared_ptr<RenderResourceHost> host    = RenderResourceHost::Create();
        Uuid                                subject = Uuid::Create();
        AABB                                local{{-1.f, 2.f, -2.f}, {3.f, 6.f, 2.f}};

        std::shared_ptr<RenderResourceHost> GetResourceHost() const noexcept override
        {
            return host;
        }
        std::optional<AABB> MeshBounds(const Uuid &id) const override
        {
            return id == subject ? std::optional{local} : std::nullopt;
        }
        std::map<std::pair<Uuid, Uuid>, std::shared_ptr<SceneMeshResources>> meshCache;

        SceneResourceResult ResolveMesh(const Uuid &id, const Uuid &material, RendererInfo info) override
        {
            const Uuid matId = material ? material : SceneLitMaterialId();
            if (const auto it = meshCache.find({id, matId}); it != meshCache.end()) {
                return it->second;
            }
            auto                    result = std::make_shared<SceneMeshResources>();
            const RenderResourceKey meshKey{id, 1u, 0u, info.deviceEpoch};
            const RenderResourceKey matKey{matId, 1u, 0u, info.deviceEpoch};
            const std::array<Vector3, 3>  pos{{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}}};
            const std::array<uint32_t, 3> idx{0u, 1u, 2u};
            auto                          built = MeshBuilder().SetPositions(pos).SetIndices(idx).Build();
            auto meshProxy = host->CreateMeshWithMetadata(std::get<MeshGeometryData>(std::move(built)), id, 1u, 0u, info.deviceEpoch);
            auto matProxy  = host->CreateMaterialWithData({}, matKey.product, 1u, 0u, info.deviceEpoch);
            auto instProxy = matProxy.GetDefaultInstance();
            result->parts.push_back({.part           = 0u,
                                     .mesh           = {.resource = meshKey, .bindingRevision = 1u},
                                     .material       = {.resource = matKey, .bindingRevision = 1u},
                                     .meshHandle     = meshProxy.GetHandle(),
                                     .materialHandle = instProxy.GetHandle()});
            result->meshes.push_back(std::move(meshProxy));
            result->materials.push_back(std::move(matProxy));
            result->materialInstances.push_back(std::move(instProxy));
            result->lod0SubMeshCount = 1u;
            meshCache[{id, matId}]   = result;
            return result;
        }
    };

    template <typename T>
    std::vector<T> FilterCommands(const FramePacket &packet)
    {
        std::vector<T> out;
        for (const auto &cmd : packet.commands) {
            if (const auto *v = std::get_if<T>(&cmd)) {
                out.push_back(*v);
            }
        }
        return out;
    }

} // namespace

TEST(Stage4EditorSnapshotsPreviewOverlayTest, EncodeRenderUiSnapshotEmitsZeroCopyTypedPayloadWithDeduplicatedResources)
{
    const RenderResourceKey texA{Uuid::CreateWithSeed(501u), 1u, 0u, 1u};
    const RenderResourceKey texB{Uuid::CreateWithSeed(502u), 2u, 0u, 1u};

    RenderUiSnapshot snapshot;
    snapshot.output   = ViewportId{0u, 1u};
    snapshot.vertices = {{0.1f, 0.2f}, {0.8f, 0.2f}, {0.1f, 0.9f}};
    snapshot.indices  = {0u, 1u, 2u};
    snapshot.draws    = {
        RenderUiDraw{.firstIndex = 0u, .indexCount = 3u, .clip = {0.f, 0.f, 1.f, 1.f}, .image = texA},
        RenderUiDraw{.firstIndex = 0u, .indexCount = 3u, .clip = {0.f, 0.f, 1.f, 1.f}, .image = texB},
        RenderUiDraw{.firstIndex = 0u, .indexCount = 3u, .clip = {0.f, 0.f, 1.f, 1.f}, .image = texA}, // Duplicate
        RenderUiDraw{.texture = ViewOutputRef{{5u, 1u}, 0u}, .firstIndex = 0u, .indexCount = 3u},      // No image key
    };

    // Copy overload
    const auto copyEncoded = EncodeRenderUiSnapshot(Name("ui.stage4"), snapshot);
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(copyEncoded));
    const auto &copyPayload = std::get<FrameExtensionPayload>(copyEncoded);
    EXPECT_TRUE(copyPayload.bytes.empty());
    ASSERT_NE(copyPayload.snapshot, nullptr);
    const auto *copySnap = CastExtensionSnapshot<RenderUiSnapshot>(copyPayload.snapshot);
    ASSERT_NE(copySnap, nullptr);
    EXPECT_EQ(static_cast<const ISceneExtensionSnapshot *>(copySnap), copyPayload.snapshot.get());
    EXPECT_EQ(copySnap->GetTypeId(), kRenderUiSnapshotTypeId);
    ASSERT_EQ(copyPayload.outputs.size(), 1u);
    EXPECT_EQ(copyPayload.outputs[0], snapshot.output);
    ASSERT_EQ(copyPayload.resources.size(), 2u);
    EXPECT_EQ(copyPayload.resources[0], texA);
    EXPECT_EQ(copyPayload.resources[1], texB);

    // Move overload
    RenderUiSnapshot movedCopy   = snapshot;
    const auto       moveEncoded = EncodeRenderUiSnapshot(Name("ui.stage4"), std::move(movedCopy));
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(moveEncoded));
    const auto &movePayload = std::get<FrameExtensionPayload>(moveEncoded);
    EXPECT_TRUE(movePayload.bytes.empty());
    ASSERT_NE(movePayload.snapshot, nullptr);
    const auto *moveSnap = CastExtensionSnapshot<RenderUiSnapshot>(movePayload.snapshot);
    ASSERT_NE(moveSnap, nullptr);
    EXPECT_EQ(moveSnap->vertices.size(), 3u);
    EXPECT_EQ(movePayload.resources.size(), 2u);
}

TEST(Stage4EditorSnapshotsPreviewOverlayTest, UiBuildFrameTwiceOnSameSnapshotNeverMutatesVerticesOrDraws)
{
    const RenderResourceKey validTex{Uuid::CreateWithSeed(601u), 1u, 0u, 1u};
    const RenderResourceKey missingTex{Uuid::CreateWithSeed(602u), 1u, 0u, 1u};
    const ViewOutputRef     validView{{7u, 1u}, 0u};
    const ViewOutputRef     missingView{{8u, 1u}, 0u};

    RenderUiSnapshot snapshot;
    snapshot.output   = ViewportId{0u, 1u};
    snapshot.vertices = {
        {0.10f, 0.15f, 0.f, 0.f, {1.f, 0.f, 0.f, 1.f}},
        {0.45f, 0.15f, 1.f, 0.f, {0.f, 1.f, 0.f, 1.f}},
        {0.10f, 0.45f, 0.f, 1.f, {0.f, 0.f, 1.f, 1.f}},
        {0.55f, 0.55f, 0.f, 0.f, {1.f, 1.f, 0.f, 1.f}},
        {0.90f, 0.55f, 1.f, 0.f, {0.f, 1.f, 1.f, 1.f}},
        {0.55f, 0.90f, 0.f, 1.f, {1.f, 0.f, 1.f, 1.f}},
        {0.20f, 0.60f, 0.f, 0.f, {0.5f, 0.5f, 0.5f, 1.f}},
        {0.40f, 0.60f, 1.f, 0.f, {0.5f, 0.5f, 0.5f, 1.f}},
        {0.20f, 0.85f, 0.f, 1.f, {0.5f, 0.5f, 0.5f, 1.f}},
    };
    snapshot.indices = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
    snapshot.draws   = {
        // Draw 0: resolved image at offset 0.
        RenderUiDraw{.firstIndex = 0u, .indexCount = 3u, .clip = {0.05f, 0.05f, 0.50f, 0.50f}, .image = validTex},
        // Draw 1: unresolved RenderResourceKey at offset 3 (must not mutate snapshot->draws).
        RenderUiDraw{.firstIndex = 3u, .indexCount = 3u, .clip = {0.50f, 0.50f, 0.95f, 0.95f}, .image = missingTex},
        // Draw 2: resolved image at non-zero offset 6 with non-trivial clip rect.
        RenderUiDraw{.firstIndex = 6u, .indexCount = 3u, .clip = {0.15f, 0.55f, 0.45f, 0.90f}, .image = validTex},
        // Draw 3: resolved ViewOutputRef at non-zero offset 6.
        RenderUiDraw{.texture = validView, .firstIndex = 6u, .indexCount = 3u, .clip = {0.20f, 0.60f, 0.40f, 0.85f}},
    };

    const auto encoded = EncodeRenderUiSnapshot(Name("ui.immut"), snapshot);
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));
    const auto &payload = std::get<FrameExtensionPayload>(encoded);
    ASSERT_TRUE(payload.bytes.empty());

    const auto *snapPtr = CastExtensionSnapshot<RenderUiSnapshot>(payload.snapshot);
    ASSERT_NE(snapPtr, nullptr);
    const std::vector<RenderUiVertex> originalVertices = snapPtr->vertices;
    const std::vector<RenderUiDraw>   originalDraws    = snapPtr->draws;

    auto created = CreateUiRenderFeature(Name("ui.immut"), MakeUiTestTechnique());
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<IFrameGraphFeature>>(created));
    auto feature = std::get<std::shared_ptr<IFrameGraphFeature>>(created);

    ASSERT_FALSE(feature->Validate(payload).has_value());

    // First and second BuildFrame calls on the EXACT SAME payload with unresolved image and non-zero offsets.
    SelectiveUiBuildCapture ctx1(validTex, validView);
    const auto              res1 = feature->BuildFrame(ctx1, payload);
    ASSERT_EQ(snapPtr->vertices.size(), originalVertices.size());
    for (size_t i = 0u; i < originalVertices.size(); ++i) {
        EXPECT_TRUE(UiVerticesEqual(snapPtr->vertices[i], originalVertices[i])) << "vertex mutated on call 1 at " << i;
    }
    ASSERT_EQ(snapPtr->draws.size(), originalDraws.size());
    for (size_t i = 0u; i < originalDraws.size(); ++i) {
        EXPECT_TRUE(UiDrawsEqual(snapPtr->draws[i], originalDraws[i])) << "draw mutated on call 1 at " << i;
    }

    SelectiveUiBuildCapture ctx2(validTex, validView, ctx1.shaderReflection);
    const auto              res2 = feature->BuildFrame(ctx2, payload);
    EXPECT_EQ(res1.index(), res2.index());
    ASSERT_EQ(snapPtr->vertices.size(), originalVertices.size());
    for (size_t i = 0u; i < originalVertices.size(); ++i) {
        EXPECT_TRUE(UiVerticesEqual(snapPtr->vertices[i], originalVertices[i])) << "vertex mutated on call 2 at " << i;
    }
    ASSERT_EQ(snapPtr->draws.size(), originalDraws.size());
    for (size_t i = 0u; i < originalDraws.size(); ++i) {
        EXPECT_TRUE(UiDrawsEqual(snapPtr->draws[i], originalDraws[i])) << "draw mutated on call 2 at " << i;
    }

    if (std::holds_alternative<FrameOperationComplete>(res1)) {
        ASSERT_EQ(ctx1.uploadedVertices.size(), ctx2.uploadedVertices.size());
        for (size_t i = 0u; i < ctx1.uploadedVertices.size(); ++i) {
            EXPECT_TRUE(UiVerticesEqual(ctx1.uploadedVertices[i], ctx2.uploadedVertices[i])) << "uploaded vertex diverged at " << i;
        }
        ASSERT_EQ(ctx1.rasters.size(), 1u);
        ASSERT_EQ(ctx2.rasters.size(), 1u);
        EXPECT_EQ(ctx1.rasters.front().draws.size(), ctx2.rasters.front().draws.size());
    }

    // All-resolved snapshot with non-zero offsets and Y-flip must succeed twice with identical uploads and zero snapshot mutation.
    RenderUiSnapshot resolvedSnap = snapshot;
    resolvedSnap.draws.erase(resolvedSnap.draws.begin() + 1);
    const auto resolvedEncoded = EncodeRenderUiSnapshot(Name("ui.immut"), resolvedSnap);
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(resolvedEncoded));
    const auto &resolvedPayload = std::get<FrameExtensionPayload>(resolvedEncoded);
    const auto *resolvedPtr     = CastExtensionSnapshot<RenderUiSnapshot>(resolvedPayload.snapshot);
    ASSERT_NE(resolvedPtr, nullptr);
    const std::vector<RenderUiVertex> resolvedOrigVerts = resolvedPtr->vertices;
    const std::vector<RenderUiDraw>   resolvedOrigDraws = resolvedPtr->draws;

    SelectiveUiBuildCapture rCtx1(validTex, validView, ctx1.shaderReflection);
    SelectiveUiBuildCapture rCtx2(validTex, validView, ctx1.shaderReflection);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(feature->BuildFrame(rCtx1, resolvedPayload)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(feature->BuildFrame(rCtx2, resolvedPayload)));
    ASSERT_EQ(resolvedPtr->vertices.size(), resolvedOrigVerts.size());
    for (size_t i = 0u; i < resolvedOrigVerts.size(); ++i) {
        EXPECT_TRUE(UiVerticesEqual(resolvedPtr->vertices[i], resolvedOrigVerts[i])) << "resolved vertex mutated at " << i;
    }
    ASSERT_EQ(resolvedPtr->draws.size(), resolvedOrigDraws.size());
    for (size_t i = 0u; i < resolvedOrigDraws.size(); ++i) {
        EXPECT_TRUE(UiDrawsEqual(resolvedPtr->draws[i], resolvedOrigDraws[i])) << "resolved draw mutated at " << i;
    }
    ASSERT_EQ(rCtx1.uploadedVertices.size(), rCtx2.uploadedVertices.size());
    ASSERT_EQ(rCtx1.uploadedVertices.size(), resolvedOrigVerts.size());
    for (size_t i = 0u; i < rCtx1.uploadedVertices.size(); ++i) {
        EXPECT_TRUE(UiVerticesEqual(rCtx1.uploadedVertices[i], rCtx2.uploadedVertices[i])) << "resolved upload diverged at " << i;
    }
    ASSERT_EQ(rCtx1.rasters.size(), 1u);
    ASSERT_EQ(rCtx2.rasters.size(), 1u);
    EXPECT_EQ(rCtx1.rasters.front().draws.size(), 3u);
    EXPECT_EQ(rCtx2.rasters.front().draws.size(), 3u);

    // Unresolved ViewOutputRef repeated twice also never mutates snapshot vertices or draws.
    RenderUiSnapshot missingViewSnap = snapshot;
    missingViewSnap.draws = {RenderUiDraw{.texture = missingView, .firstIndex = 3u, .indexCount = 3u, .clip = {0.2f, 0.2f, 0.8f, 0.8f}}};
    const auto mvEncoded = EncodeRenderUiSnapshot(Name("ui.immut"), missingViewSnap);
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(mvEncoded));
    const auto &mvPayload = std::get<FrameExtensionPayload>(mvEncoded);
    const auto *mvPtr     = CastExtensionSnapshot<RenderUiSnapshot>(mvPayload.snapshot);
    ASSERT_NE(mvPtr, nullptr);
    const auto mvOrigVerts = mvPtr->vertices;
    const auto mvOrigDraws = mvPtr->draws;
    SelectiveUiBuildCapture mvCtx1(validTex, validView, ctx1.shaderReflection);
    SelectiveUiBuildCapture mvCtx2(validTex, validView, ctx1.shaderReflection);
    const auto              mvRes1 = feature->BuildFrame(mvCtx1, mvPayload);
    const auto              mvRes2 = feature->BuildFrame(mvCtx2, mvPayload);
    EXPECT_EQ(mvRes1.index(), mvRes2.index());
    for (size_t i = 0u; i < mvOrigVerts.size(); ++i) {
        EXPECT_TRUE(UiVerticesEqual(mvPtr->vertices[i], mvOrigVerts[i]));
    }
    for (size_t i = 0u; i < mvOrigDraws.size(); ++i) {
        EXPECT_TRUE(UiDrawsEqual(mvPtr->draws[i], mvOrigDraws[i]));
    }

    // Legacy .bytes-only payload and foreign snapshot must be rejected cleanly.
    FrameExtensionPayload legacyBytes{};
    legacyBytes.feature = Name("ui.immut");
    legacyBytes.outputs = {snapshot.output};
    legacyBytes.bytes.assign(64u, 0x11u);
    EXPECT_TRUE(feature->Validate(legacyBytes).has_value());

    FrameExtensionPayload foreign{};
    foreign.feature  = Name("ui.immut");
    foreign.outputs  = {snapshot.output};
    foreign.snapshot = std::make_shared<ForeignUiSnapshot>();
    EXPECT_TRUE(feature->Validate(foreign).has_value());

    feature->OnRetired();
}

TEST(Stage4EditorSnapshotsPreviewOverlayTest, SceneOverlayRegistryRecyclesEntityIdsAcrossDestroySceneChangeAndStop)
{
    auto *registry  = SceneOverlayRegistry::Get();
    struct OverlayRegistryGuard {
        SceneOverlayRegistry    *reg = nullptr;
        std::vector<std::string> keys;
        ~OverlayRegistryGuard()
        {
            if (!reg) {
                return;
            }
            for (const auto &key : keys) {
                reg->Remove(key);
            }
            reg->OnRendererStopped();
        }
    } registryGuard{registry};
    auto  allocator = std::make_shared<SceneEntityIdAllocator>();
    auto  source    = std::make_shared<Stage4PreviewSource>();
    WorldPtr world  = World::CreateWorld();
    const RendererInfo info{API::VULKAN, 1u};
    const SceneId      sceneA{0u, 1u};
    const SceneId      sceneB{1u, 1u};

    // 1. Repeatedly add -> append -> remove -> append -> EntityDestroyed across 64 cycles.
    uint32_t maxIndexSeen = 0u;
    uint32_t lastGenSeen  = 0u;
    for (uint32_t cycle = 0u; cycle < 64u; ++cycle) {
        const std::string key     = "stage4.recycle.cycle." + std::to_string(cycle);
        auto              overlay = std::make_shared<RecyclingProbeOverlay>();
        ASSERT_TRUE(registry->Add(key, overlay));
        registryGuard.keys.push_back(key);

        FramePacket createPkt;
        createPkt.sequence = static_cast<uint64_t>(cycle * 2u + 1u);
        registry->Append(createPkt, sceneA, world.Get(), info, source, allocator);
        ASSERT_EQ(overlay->assignedHistory.size(), 1u);
        const RenderEntityRef ref = overlay->assignedHistory.front();
        maxIndexSeen              = std::max(maxIndexSeen, ref.entity.index);
        if (cycle > 0u) {
            EXPECT_GT(ref.entity.generation, lastGenSeen);
        }
        lastGenSeen = ref.entity.generation;

        registry->Remove(key);
        FramePacket retirePkt;
        retirePkt.sequence = static_cast<uint64_t>(cycle * 2u + 2u);
        registry->Append(retirePkt, sceneA, world.Get(), info, source, allocator);
        ASSERT_EQ(FilterCommands<DestroyRenderEntity>(retirePkt).size(), 1u);

        registry->OnEvent(EntityDestroyed{ref});
    }
    // Peak index stays bounded to slot 0 because every destroyed entity ID recycled back to allocator.
    EXPECT_EQ(maxIndexSeen, 0u);
    EXPECT_GE(lastGenSeen, 64u);

    // 2. Scene switches recycle prior scene overlay entity IDs cleanly without unbounded growth.
    auto sceneSwitchOverlay = std::make_shared<RecyclingProbeOverlay>();
    ASSERT_TRUE(registry->Add("stage4.scene.switch", sceneSwitchOverlay));
    registryGuard.keys.push_back("stage4.scene.switch");
    uint32_t switchMaxIndex = 0u;
    for (uint32_t step = 0u; step < 16u; ++step) {
        const SceneId targetScene = (step % 2u == 0u) ? sceneA : sceneB;
        FramePacket   pkt;
        pkt.sequence = 200u + step;
        registry->Append(pkt, targetScene, world.Get(), info, source, allocator);
        ASSERT_FALSE(sceneSwitchOverlay->assignedHistory.empty());
        switchMaxIndex = std::max(switchMaxIndex, sceneSwitchOverlay->assignedHistory.back().entity.index);
        for (const auto &destroyed : FilterCommands<DestroyRenderEntity>(pkt)) {
            registry->OnEvent(EntityDestroyed{destroyed.id});
        }
    }
    EXPECT_LE(switchMaxIndex, 1u);
    registry->Remove("stage4.scene.switch");
    {
        FramePacket cleanup;
        cleanup.sequence = 300u;
        registry->Append(cleanup, sceneB, world.Get(), info, source, allocator);
        for (const auto &destroyed : FilterCommands<DestroyRenderEntity>(cleanup)) {
            registry->OnEvent(EntityDestroyed{destroyed.id});
        }
    }

    // 3. OnRendererStopped recycles all active overlay IDs immediately back to allocator.
    std::vector<std::string> batchKeys;
    for (uint32_t i = 0u; i < 8u; ++i) {
        const std::string key = "stage4.stop.batch." + std::to_string(i);
        batchKeys.push_back(key);
        ASSERT_TRUE(registry->Add(key, std::make_shared<RecyclingProbeOverlay>()));
        registryGuard.keys.push_back(key);
    }
    {
        FramePacket batchPkt;
        batchPkt.sequence = 400u;
        registry->Append(batchPkt, sceneA, world.Get(), info, source, allocator);
        EXPECT_EQ(FilterCommands<CreateRenderEntity>(batchPkt).size(), 8u);
    }
    registry->OnRendererStopped();
    for (const auto &key : batchKeys) {
        registry->Remove(key);
    }
    registry->OnRendererStopped();

    // All 8 slots must now be recycled in allocator: next 8 allocations reuse indices within [0..7].
    std::vector<RenderEntityId> probed;
    uint32_t                    probeMaxIndex = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        const auto allocated = allocator->Allocate();
        ASSERT_TRUE(allocated.has_value());
        probeMaxIndex = std::max(probeMaxIndex, allocated->index);
        EXPECT_GT(allocated->generation, 1u);
        probed.push_back(*allocated);
    }
    EXPECT_LT(probeMaxIndex, 8u);
    for (const auto id : probed) {
        allocator->Release(id);
    }
}

TEST(Stage4EditorSnapshotsPreviewOverlayTest, PreviewSessionsKeepCallerWorldCleanAndAvoidSteadyStateFullResync)
{
    uint32_t           nextVp = 100u;
    UiSnapshotProducer textures{1u};
    auto               source = std::make_shared<Stage4PreviewSource>();
    EditorPreviewSessions host{{API::VULKAN, 1u}, source, textures, [&] { return ViewportId{nextVp++, 1u}; }};
    ASSERT_TRUE(host.SetGroundAssets(ScenePrimitiveId(ScenePrimitive::PLANE), SceneLitMaterialId()));

    // Part A: Two sessions sharing one empty WorldPtr (showGround=true vs showGround=false).
    const WorldPtr    sharedWorld = World::CreateWorld();
    AssetPreviewScene sceneDesc{};
    sceneDesc.world         = sharedWorld;
    sceneDesc.subjectBounds = AABB{{4.f, -2.f, -5.f}, {6.f, 1.f, -1.f}};
    sceneDesc.showGround    = true;

    const auto withGroundRes = host.CreateSession(sceneDesc);
    ASSERT_TRUE(std::holds_alternative<AssetPreviewHandle>(withGroundRes));
    const auto withGround = std::get<AssetPreviewHandle>(withGroundRes);

    sceneDesc.showGround     = false;
    const auto noGroundRes   = host.CreateSession(sceneDesc);
    ASSERT_TRUE(std::holds_alternative<AssetPreviewHandle>(noGroundRes));

    EXPECT_TRUE(sharedWorld->GetActors().empty());

    FramePacket frame1;
    frame1.sequence = 1u;
    ASSERT_FALSE(host.Append(frame1).has_value());
    EXPECT_TRUE(sharedWorld->GetActors().empty());
    EXPECT_TRUE(std::get<AssetPreviewStatus>(host.Status(withGround)).bounds.empty());

    const auto scenes1 = FilterCommands<CreateScene>(frame1);
    ASSERT_EQ(scenes1.size(), 2u);
    const auto created1 = FilterCommands<CreateRenderEntity>(frame1);
    ASSERT_EQ(created1.size(), 3u); // Ground + keyLight + fillLight in withGround session only.
    for (const auto &ent : created1) {
        EXPECT_EQ(ent.id.scene, scenes1.front().id);
    }

    // Secondary studio bridge must NOT emit duplicate SceneViewSnapshot extensions.
    size_t viewSnapshotCount = 0u;
    for (const auto &ext : frame1.extensions) {
        if (CastExtensionSnapshot<SceneViewSnapshot>(ext.snapshot) != nullptr) {
            ++viewSnapshotCount;
        }
    }
    EXPECT_LE(viewSnapshotCount, 2u);

    // Steady-state frames with studio props active emit ZERO CreateRenderEntity / DestroyRenderEntity / SetRenderTransform.
    for (uint64_t seq = 2u; seq <= 4u; ++seq) {
        FramePacket steady;
        steady.sequence = seq;
        ASSERT_FALSE(host.Append(steady).has_value());
        EXPECT_TRUE(FilterCommands<CreateRenderEntity>(steady).empty()) << "full resync CreateRenderEntity at seq=" << seq;
        EXPECT_TRUE(FilterCommands<DestroyRenderEntity>(steady).empty()) << "full resync DestroyRenderEntity at seq=" << seq;
        EXPECT_TRUE(FilterCommands<SetRenderTransform>(steady).empty()) << "spurious SetRenderTransform at seq=" << seq;
        EXPECT_TRUE(sharedWorld->GetActors().empty());
    }

    // Part B: Moving one subject actor emits ONLY incremental SetRenderTransform while studio props stay active.
    const WorldPtr subjectWorld = World::CreateWorld();
    auto          *subjectActor = subjectWorld->CreateActor("PreviewSubject");
    ASSERT_NE(subjectActor, nullptr);
    subjectActor->AddComponent<StaticMeshComponent>()->SetMeshUuid(source->subject);
    subjectActor->GetComponent<TransformComponent>()->SetLocalTranslation({0.f, 2.f, 0.f});

    AssetPreviewScene subjectScene{};
    subjectScene.world      = subjectWorld;
    subjectScene.showGround = true;
    const auto subjectHandleRes = host.CreateSession(subjectScene);
    ASSERT_TRUE(std::holds_alternative<AssetPreviewHandle>(subjectHandleRes));

    // Settle initial creation + ground fit.
    for (uint64_t seq = 10u; seq <= 12u; ++seq) {
        FramePacket settle;
        settle.sequence = seq;
        ASSERT_FALSE(host.Append(settle).has_value());
    }
    EXPECT_EQ(subjectWorld->GetActors().size(), 1u);

    // Steady state before moving subject: zero commands.
    {
        FramePacket preMove;
        preMove.sequence = 13u;
        ASSERT_FALSE(host.Append(preMove).has_value());
        EXPECT_TRUE(FilterCommands<CreateRenderEntity>(preMove).empty());
        EXPECT_TRUE(FilterCommands<DestroyRenderEntity>(preMove).empty());
        EXPECT_TRUE(FilterCommands<SetRenderTransform>(preMove).empty());
    }

    // Move subject actor: emits ONLY 1 incremental SetRenderTransform, 0 CreateRenderEntity, 0 DestroyRenderEntity.
    subjectActor->GetComponent<TransformComponent>()->SetLocalTranslation({9.f, 4.f, -3.f});
    {
        FramePacket movePkt;
        movePkt.sequence = 14u;
        ASSERT_FALSE(host.Append(movePkt).has_value());
        EXPECT_TRUE(FilterCommands<CreateRenderEntity>(movePkt).empty());
        EXPECT_TRUE(FilterCommands<DestroyRenderEntity>(movePkt).empty());
        EXPECT_TRUE(FilterCommands<SetRenderMesh>(movePkt).empty());
        const auto xforms = FilterCommands<SetRenderTransform>(movePkt);
        ASSERT_EQ(xforms.size(), 1u);
        EXPECT_FLOAT_EQ(xforms.front().world.v[12], 9.f);
        EXPECT_FLOAT_EQ(xforms.front().world.v[13], 4.f);
        EXPECT_FLOAT_EQ(xforms.front().world.v[14], -3.f);
    }
    EXPECT_EQ(subjectWorld->GetActors().size(), 1u);
}
