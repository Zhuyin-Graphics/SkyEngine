#include <aurora/backend/BackendTypes.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/RendererHost.h>
#include <aurora/renderer/SceneEntityIdAllocator.h>
#include <aurora/renderer/SceneExtensionRetirementQueue.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderCacheHost.h>
#include <core/math/GeometryGenerator.h>
#include <core/math/Matrix4.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    AABB ComputeExpectedBounds(std::span<const Vector3> positions)
    {
        AABB box;
        if (positions.empty()) {
            return box;
        }
        box.min = positions[0];
        box.max = positions[0];
        for (const auto &p : positions) {
            box.min.x = std::min(box.min.x, p.x);
            box.min.y = std::min(box.min.y, p.y);
            box.min.z = std::min(box.min.z, p.z);
            box.max.x = std::max(box.max.x, p.x);
            box.max.y = std::max(box.max.y, p.y);
            box.max.z = std::max(box.max.z, p.z);
        }
        return box;
    }

    const RasterVertexAttribute *FindAttribute(const MeshGeometryData &geom, std::string_view semantic, uint32_t semanticIndex = 0)
    {
        for (const auto &attr : geom.attributes) {
            if (attr.semantic == semantic && attr.semanticIndex == semanticIndex) {
                return &attr;
            }
        }
        return nullptr;
    }

    uint32_t ReadIndexAt(const MeshGeometryData &geom, uint32_t byteOffset, IndexType type, uint32_t i)
    {
        if (type == IndexType::U16) {
            uint16_t v = 0;
            std::memcpy(&v, geom.indexBytes.data() + byteOffset + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(uint16_t));
            return static_cast<uint32_t>(v);
        }
        uint32_t v = 0;
        std::memcpy(&v, geom.indexBytes.data() + byteOffset + static_cast<size_t>(i) * sizeof(uint32_t), sizeof(uint32_t));
        return v;
    }

    MeshGeometryData MakeValidTriangleMesh()
    {
        const std::array<Vector3, 3>  positions = {Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 0.f, 0.f}, Vector3{0.f, 1.f, 0.f}};
        const std::array<uint32_t, 3> indices   = {0u, 1u, 2u};
        auto built = MeshBuilder{}.SetPositions(positions).SetIndices(std::span<const uint32_t>(indices)).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    DecodedTextureData MakeValidRgba8Texture(uint32_t width, uint32_t height, uint8_t fill = 0xAAu)
    {
        DecodedTextureData data;
        data.desc.imageType   = ImageType::IMAGE_2D;
        data.desc.format      = PixelFormat::RGBA8_UNORM;
        data.desc.extent      = {width, height, 1u};
        data.desc.mipLevels   = 1u;
        data.desc.arrayLayers = 1u;
        data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC;
        DecodedImageMip mip;
        mip.mipLevel   = 0u;
        mip.arrayLayer = 0u;
        mip.extent     = {width, height, 1u};
        mip.rowPitch   = width * 4u;
        mip.bytes.assign(static_cast<size_t>(width) * height * 4u, fill);
        data.mips.push_back(std::move(mip));
        return data;
    }

    size_t CountOps(std::span<const ResourceOp> ops, ResourceOpKind kind)
    {
        size_t n = 0;
        for (const auto &op : ops) {
            if (op.kind == kind) {
                ++n;
            }
        }
        return n;
    }

    // Minimal zero-Framework IRenderer stub for ActiveRendererRegistry, RendererHost, and DrainRenderer tests.
    class StubCoreRenderer final : public IRenderer {
    public:
        explicit StubCoreRenderer(uint32_t pollsUntilStop = 3u) : remainingPolls(pollsUntilStop)
        {
            info.backend        = API::VULKAN;
            info.deviceEpoch    = 42u;
            info.inflightFrames = 2u;
        }

        PacketSubmitResult TrySubmit(std::unique_ptr<FramePacket> &packet) override
        {
            if (state != RendererState::RUNNING) {
                return {PacketSubmitStatus::REJECTED, {RendererErrorCode::NOT_READY, "Not running"}};
            }
            packet.reset();
            return {PacketSubmitStatus::ACCEPTED, {}};
        }

        size_t PollEvents(std::span<RendererEvent> destination) override
        {
            ++pollCalls;
            if (destination.empty()) {
                return 0u;
            }
            if (state == RendererState::STOPPING) {
                if (remainingPolls > 0u) {
                    --remainingPolls;
                }
                if (remainingPolls == 0u) {
                    state          = RendererState::STOPPED;
                    destination[0] = RendererStopped{};
                    return 1u;
                }
            }
            return 0u;
        }

        RendererState GetState() const override
        {
            return state;
        }

        RendererInfo GetInfo() const override
        {
            return info;
        }

        void RequestShutdown() override
        {
            ++shutdownCalls;
            if (state == RendererState::RUNNING || state == RendererState::STARTING) {
                state = RendererState::STOPPING;
                if (resourceHost) {
                    resourceHost->Close();
                }
            }
        }

        std::shared_ptr<RenderResourceHost> GetResourceHost() override
        {
            return resourceHost;
        }

        RendererState                       state = RendererState::RUNNING;
        RendererInfo                        info;
        std::shared_ptr<RenderResourceHost> resourceHost = RenderResourceHost::Create();
        uint32_t                            remainingPolls = 3u;
        uint32_t                            pollCalls      = 0u;
        uint32_t                            shutdownCalls  = 0u;
    };

    class StubCoreRendererProvider final : public IRendererProvider {
    public:
        bool                   shouldFail     = false;
        uint32_t               pollsUntilStop = 3u;
        uint32_t               createCalls    = 0u;
        StubCoreRenderer      *lastCreated    = nullptr;

        RendererCreateResult Create(const RendererInitInfo &) override
        {
            ++createCalls;
            if (shouldFail) {
                return RendererError{RendererErrorCode::DEVICE_LOST, "Simulated provider init failure"};
            }
            auto r      = std::make_unique<StubCoreRenderer>(pollsUntilStop);
            lastCreated = r.get();
            return std::unique_ptr<IRenderer>(std::move(r));
        }
    };

} // namespace

// --- Group A: L0 MeshBuilder & MeshGeometryData ---

TEST(Stage2MeshBuilderCpuTest, FromStreamsPackagesAllGeometryGeneratorsDeterministically)
{
    struct PrimitiveCase {
        const char     *name;
        GeometryStreams streams;
    };

    const std::array<PrimitiveCase, 6> cases = {{
        {"Cube", GenerateCube(2.0f)},
        {"Plane", GeneratePlane(4.0f, 6.0f, 3u, 5u)},
        {"Sphere", GenerateSphere(2.5f, 12u, 24u)},
        {"Cylinder", GenerateCylinder(0.8f, 1.6f, 3.0f, 20u)},
        {"Cone", GenerateCone(1.5f, 4.0f, 20u)},
        {"Capsule", GenerateCapsule(0.75f, 2.0f, 10u, 18u)},
    }};

    for (const auto &tc : cases) {
        SCOPED_TRACE(tc.name);
        auto res1 = MeshBuilder::FromStreams(tc.streams);
        ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res1));
        const auto &geom = std::get<MeshGeometryData>(res1);

        EXPECT_TRUE(geom.IsValid());
        EXPECT_EQ(geom.vertexCount, static_cast<uint32_t>(tc.streams.positions.size()));
        EXPECT_GT(geom.vertexStride, 0u);
        EXPECT_EQ(geom.vertexStride % 4u, 0u);
        EXPECT_GE(geom.vertexBytes.size(), static_cast<size_t>(geom.vertexCount) * geom.vertexStride);

        EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::POSITION));
        EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::NORMAL));
        EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::TANGENT));
        EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::UV1));
        EXPECT_FALSE(geom.semanticMask.Test(VertexSemantic::COLOR));
        EXPECT_FALSE(geom.semanticMask.Test(VertexSemantic::JOINTS));
        EXPECT_FALSE(geom.semanticMask.Test(VertexSemantic::WEIGHTS));

        for (const auto &attr : geom.attributes) {
            EXPECT_EQ(attr.offset % 4u, 0u);
            EXPECT_LT(attr.offset, geom.vertexStride);
        }

        EXPECT_EQ(geom.indexType, IndexType::U16);
        ASSERT_EQ(geom.lods.size(), 1u);
        EXPECT_EQ(geom.lods[0].indexOffset % 4u, 0u);
        EXPECT_EQ(geom.lods[0].indexCount, static_cast<uint32_t>(tc.streams.indices.size()));
        EXPECT_EQ(geom.lods[0].indexType, IndexType::U16);
        ASSERT_FALSE(geom.lods[0].subMeshes.empty());
        EXPECT_EQ(geom.lods[0].subMeshes[0].firstIndex, 0u);
        EXPECT_EQ(geom.lods[0].subMeshes[0].indexCount, static_cast<uint32_t>(tc.streams.indices.size()));

        const AABB expectedBounds = ComputeExpectedBounds(tc.streams.positions);
        EXPECT_NEAR(geom.bounds.min.x, expectedBounds.min.x, 1e-5f);
        EXPECT_NEAR(geom.bounds.min.y, expectedBounds.min.y, 1e-5f);
        EXPECT_NEAR(geom.bounds.min.z, expectedBounds.min.z, 1e-5f);
        EXPECT_NEAR(geom.bounds.max.x, expectedBounds.max.x, 1e-5f);
        EXPECT_NEAR(geom.bounds.max.y, expectedBounds.max.y, 1e-5f);
        EXPECT_NEAR(geom.bounds.max.z, expectedBounds.max.z, 1e-5f);

        // Unpack interleaved positions and indices to verify bit-exact data packaging.
        const auto *posAttr = FindAttribute(geom, "POSITION");
        ASSERT_NE(posAttr, nullptr);
        for (uint32_t v = 0; v < geom.vertexCount; ++v) {
            Vector3 decoded{};
            std::memcpy(&decoded, geom.vertexBytes.data() + static_cast<size_t>(v) * geom.vertexStride + posAttr->offset, sizeof(Vector3));
            EXPECT_FLOAT_EQ(decoded.x, tc.streams.positions[v].x);
            EXPECT_FLOAT_EQ(decoded.y, tc.streams.positions[v].y);
            EXPECT_FLOAT_EQ(decoded.z, tc.streams.positions[v].z);
        }
        for (uint32_t i = 0; i < geom.lods[0].indexCount; ++i) {
            EXPECT_EQ(ReadIndexAt(geom, geom.lods[0].indexOffset, geom.lods[0].indexType, i), tc.streams.indices[i]);
        }

        // Verify deterministic output across repeated calls.
        auto res2 = MeshBuilder::FromStreams(tc.streams);
        ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res2));
        const auto &geom2 = std::get<MeshGeometryData>(res2);
        EXPECT_EQ(geom.vertexStride, geom2.vertexStride);
        EXPECT_EQ(geom.semanticMask.mask, geom2.semanticMask.mask);
        EXPECT_EQ(geom.attributes, geom2.attributes);
        EXPECT_EQ(geom.vertexBytes, geom2.vertexBytes);
        EXPECT_EQ(geom.indexBytes, geom2.indexBytes);
        EXPECT_EQ(geom.lods, geom2.lods);

        // Verify RenderMeshData conversion aligns streams, attributes, LODs, and semantic mask.
        const RenderMeshData rmd = geom.ToRenderMeshData();
        ASSERT_EQ(rmd.streams.size(), 1u);
        EXPECT_EQ(rmd.streams[0].stride, geom.vertexStride);
        EXPECT_EQ(rmd.streams[0].size, geom.vertexBytes.size());
        EXPECT_EQ(rmd.streams[0].rate, VertexInputRate::PER_VERTEX);
        EXPECT_EQ(rmd.attributes, geom.attributes);
        ASSERT_EQ(rmd.lods.size(), 1u);
        EXPECT_EQ(rmd.lods[0].type, IndexType::U16);
        EXPECT_EQ(rmd.lods[0].command.indexCount, geom.lods[0].indexCount);
        EXPECT_EQ(rmd.lods[0].sections.size(), geom.lods[0].subMeshes.size());
        EXPECT_EQ(RenderVertexMask(rmd.streams, rmd.attributes).mask, geom.semanticMask.mask);
    }
}

TEST(Stage2MeshBuilderCpuTest, FromStreamsAcceptsPositionOnlyGeometry)
{
    GeometryStreams streams;
    streams.positions = {Vector3{-2.f, 1.f, 0.f}, Vector3{3.f, -4.f, 5.f}, Vector3{0.f, 2.f, -1.f}};
    streams.indices   = {0u, 1u, 2u};

    auto res = MeshBuilder::FromStreams(streams);
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res));
    const auto &geom = std::get<MeshGeometryData>(res);
    EXPECT_TRUE(geom.IsValid());
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::POSITION));
    EXPECT_FALSE(geom.semanticMask.Test(VertexSemantic::NORMAL));
    EXPECT_FALSE(geom.semanticMask.Test(VertexSemantic::TANGENT));
    EXPECT_FALSE(geom.semanticMask.Test(VertexSemantic::UV1));
    EXPECT_FLOAT_EQ(geom.bounds.min.x, -2.f);
    EXPECT_FLOAT_EQ(geom.bounds.min.y, -4.f);
    EXPECT_FLOAT_EQ(geom.bounds.min.z, -1.f);
    EXPECT_FLOAT_EQ(geom.bounds.max.x, 3.f);
    EXPECT_FLOAT_EQ(geom.bounds.max.y, 2.f);
    EXPECT_FLOAT_EQ(geom.bounds.max.z, 5.f);
}

TEST(Stage2MeshBuilderCpuTest, IndexTypeAutoSelectsU16UpTo65535AndU32Above65535)
{
    // Exact upper U16 boundary: 65535 vertices (max valid index 65534).
    {
        std::vector<Vector3> positions(65535u, Vector3{0.f, 0.f, 0.f});
        positions[65534u]                     = Vector3{10.f, 20.f, 30.f};
        const std::array<uint32_t, 3> indices = {0u, 1u, 65534u};

        auto res = MeshBuilder{}.SetPositions(positions).SetIndices(std::span<const uint32_t>(indices)).Build();
        ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res));
        const auto &geom = std::get<MeshGeometryData>(res);
        EXPECT_TRUE(geom.IsValid());
        EXPECT_EQ(geom.indexType, IndexType::U16);
        EXPECT_EQ(geom.lods[0].indexType, IndexType::U16);
        EXPECT_EQ(ReadIndexAt(geom, geom.lods[0].indexOffset, IndexType::U16, 2u), 65534u);
    }

    // Just above U16 boundary: 65536 vertices forces U32.
    {
        std::vector<Vector3> positions(65536u, Vector3{0.f, 0.f, 0.f});
        const std::array<uint32_t, 3> indices = {0u, 1u, 65535u};

        auto res = MeshBuilder{}.SetPositions(positions).SetIndices(std::span<const uint32_t>(indices)).Build();
        ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res));
        const auto &geom = std::get<MeshGeometryData>(res);
        EXPECT_TRUE(geom.IsValid());
        EXPECT_EQ(geom.indexType, IndexType::U32);
        EXPECT_EQ(geom.lods[0].indexType, IndexType::U32);
        EXPECT_EQ(ReadIndexAt(geom, geom.lods[0].indexOffset, IndexType::U32, 2u), 65535u);
    }

    // Large mesh with index 65536 requires U32 and preserves exact 32-bit index values.
    {
        std::vector<Vector3> positions(65537u, Vector3{0.f, 0.f, 0.f});
        positions[65536u]                     = Vector3{-5.f, 7.f, 9.f};
        const std::array<uint32_t, 3> indices = {0u, 65535u, 65536u};

        auto res = MeshBuilder{}.SetPositions(positions).SetIndices(std::span<const uint32_t>(indices)).Build();
        ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res));
        const auto &geom = std::get<MeshGeometryData>(res);
        EXPECT_TRUE(geom.IsValid());
        EXPECT_EQ(geom.indexType, IndexType::U32);
        EXPECT_EQ(geom.lods[0].indexType, IndexType::U32);
        EXPECT_GE(geom.indexBytes.size(), 3u * sizeof(uint32_t));
        EXPECT_EQ(ReadIndexAt(geom, geom.lods[0].indexOffset, IndexType::U32, 1u), 65535u);
        EXPECT_EQ(ReadIndexAt(geom, geom.lods[0].indexOffset, IndexType::U32, 2u), 65536u);
    }

    // Explicit uint16_t SetIndices overload.
    {
        const std::array<Vector3, 4>  positions = {Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 0.f, 0.f}, Vector3{1.f, 1.f, 0.f}, Vector3{0.f, 1.f, 0.f}};
        const std::array<uint16_t, 6> indices16 = {0u, 1u, 2u, 0u, 2u, 3u};

        auto res = MeshBuilder{}.SetPositions(positions).SetIndices(std::span<const uint16_t>(indices16)).Build();
        ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res));
        const auto &geom = std::get<MeshGeometryData>(res);
        EXPECT_TRUE(geom.IsValid());
        EXPECT_EQ(geom.indexType, IndexType::U16);
        EXPECT_EQ(geom.lods[0].indexCount, 6u);
        EXPECT_EQ(ReadIndexAt(geom, geom.lods[0].indexOffset, IndexType::U16, 5u), 3u);
    }
}

TEST(Stage2MeshBuilderCpuTest, ChainableBuilderAllAttributesMultiSubMeshAndMultiLod)
{
    constexpr uint32_t kVerts = 6u;
    const std::array<Vector3, kVerts> positions = {
        Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 0.f, 0.f}, Vector3{1.f, 1.f, 0.f},
        Vector3{0.f, 1.f, 0.f}, Vector3{2.f, 0.f, 1.f}, Vector3{2.f, 2.f, -3.f},
    };
    const std::array<Vector3, kVerts> normals  = {VEC3_Y, VEC3_Y, VEC3_Y, VEC3_Y, VEC3_Z, VEC3_Z};
    const std::array<Vector4, kVerts> tangents = {
        Vector4{1.f, 0.f, 0.f, 1.f}, Vector4{1.f, 0.f, 0.f, 1.f}, Vector4{1.f, 0.f, 0.f, 1.f},
        Vector4{1.f, 0.f, 0.f, 1.f}, Vector4{1.f, 0.f, 0.f, -1.f}, Vector4{1.f, 0.f, 0.f, -1.f},
    };
    const std::array<Vector2, kVerts> uv0 = {Vector2{0.f, 0.f}, Vector2{1.f, 0.f}, Vector2{1.f, 1.f},
                                             Vector2{0.f, 1.f}, Vector2{0.5f, 0.f}, Vector2{0.5f, 1.f}};
    const std::array<Vector2, kVerts> uv1 = uv0;
    const std::array<Vector2, kVerts> uv2 = uv0;
    const std::array<Vector2, kVerts> uv3 = uv0;
    const std::array<Vector4, kVerts> colors = {
        Vector4{1.f, 0.f, 0.f, 1.f}, Vector4{0.f, 1.f, 0.f, 1.f}, Vector4{0.f, 0.f, 1.f, 1.f},
        Vector4{1.f, 1.f, 0.f, 1.f}, Vector4{1.f, 0.f, 1.f, 1.f}, Vector4{0.f, 1.f, 1.f, 1.f},
    };
    const std::array<std::array<uint8_t, 4>, kVerts> joints = {{
        {0, 1, 0, 0}, {1, 2, 0, 0}, {2, 3, 0, 0}, {3, 0, 0, 0}, {0, 2, 0, 0}, {1, 3, 0, 0},
    }};
    const std::array<Vector4, kVerts> weights = {
        Vector4{0.7f, 0.3f, 0.f, 0.f}, Vector4{0.5f, 0.5f, 0.f, 0.f}, Vector4{1.f, 0.f, 0.f, 0.f},
        Vector4{0.25f, 0.75f, 0.f, 0.f}, Vector4{0.8f, 0.2f, 0.f, 0.f}, Vector4{0.6f, 0.4f, 0.f, 0.f},
    };

    const std::array<uint32_t, 9> lod0Indices = {0u, 1u, 2u, 0u, 2u, 3u, 0u, 1u, 2u};
    const std::array<uint32_t, 6> lod1Indices = {0u, 1u, 2u, 3u, 4u, 5u};
    const std::array<uint32_t, 3> lod2Indices = {0u, 2u, 4u};
    const std::array<uint32_t, 3> lod3Indices = {0u, 1u, 5u};
    const std::array<MeshSubMeshRange, 2> lod1SubMeshes = {{
        {.firstIndex = 0u, .indexCount = 3u, .vertexOffset = 0u, .materialSlot = 0u},
        {.firstIndex = 3u, .indexCount = 3u, .vertexOffset = 0u, .materialSlot = 2u},
    }};

    MeshBuilder builder;
    builder.SetPositions(positions)
        .SetNormals(normals)
        .SetTangents(tangents)
        .SetUV0(uv0)
        .SetUV1(uv1)
        .SetUV2(uv2)
        .SetUV3(uv3)
        .SetColors(colors)
        .SetSkinWeights(joints, weights)
        .SetIndices(std::span<const uint32_t>(lod0Indices))
        .AddSubMesh(0u, 6u, 0u, 0u)
        .AddSubMesh(6u, 3u, 2u, 2u)
        .AddLod(lod1Indices, 0.5f, lod1SubMeshes)
        .AddLod(lod2Indices, 0.2f)
        .AddLod(lod3Indices, 0.0f);

    auto res1 = builder.Build();
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res1));
    const auto &geom = std::get<MeshGeometryData>(res1);

    EXPECT_TRUE(geom.IsValid());
    EXPECT_EQ(geom.vertexCount, kVerts);
    EXPECT_EQ(geom.vertexStride % 4u, 0u);
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::POSITION));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::NORMAL));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::TANGENT));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::UV1));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::UV2));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::UV3));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::UV4));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::COLOR));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::JOINTS));
    EXPECT_TRUE(geom.semanticMask.Test(VertexSemantic::WEIGHTS));
    EXPECT_FALSE(geom.semanticMask.Test(VertexSemantic::INSTANCE));

    ASSERT_EQ(geom.lods.size(), 4u);
    EXPECT_EQ(geom.lods[0].indexCount, 9u);
    ASSERT_EQ(geom.lods[0].subMeshes.size(), 2u);
    EXPECT_EQ(geom.lods[0].subMeshes[1].vertexOffset, 2u);
    EXPECT_EQ(geom.lods[0].subMeshes[1].materialSlot, 2u);

    EXPECT_EQ(geom.lods[1].indexCount, 6u);
    EXPECT_FLOAT_EQ(geom.lods[1].screenSizeThreshold, 0.5f);
    ASSERT_EQ(geom.lods[1].subMeshes.size(), 2u);
    EXPECT_EQ(geom.lods[1].subMeshes[1].materialSlot, 2u);

    EXPECT_EQ(geom.lods[2].indexCount, 3u);
    EXPECT_FLOAT_EQ(geom.lods[2].screenSizeThreshold, 0.2f);
    ASSERT_EQ(geom.lods[2].subMeshes.size(), 1u);
    EXPECT_EQ(geom.lods[2].subMeshes[0].indexCount, 3u);

    EXPECT_EQ(geom.lods[3].indexCount, 3u);
    EXPECT_FLOAT_EQ(geom.lods[3].screenSizeThreshold, 0.0f);

    // Every LOD index byte offset is 4-byte aligned and strictly non-overlapping.
    uint32_t prevEnd = 0u;
    for (const auto &lod : geom.lods) {
        const uint32_t elemBytes = (lod.indexType == IndexType::U16) ? 2u : 4u;
        EXPECT_EQ(lod.indexOffset % 4u, 0u);
        EXPECT_GE(lod.indexOffset, prevEnd);
        prevEnd = lod.indexOffset + lod.indexCount * elemBytes;
        EXPECT_LE(prevEnd, geom.indexBytes.size());
    }

    // Const Build() is idempotent and yields identical bytes and RenderMeshData.
    auto res2 = builder.Build();
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(res2));
    EXPECT_EQ(std::get<MeshGeometryData>(res2).vertexBytes, geom.vertexBytes);
    EXPECT_EQ(std::get<MeshGeometryData>(res2).indexBytes, geom.indexBytes);

    const RenderMeshData rmd = geom.ToRenderMeshData();
    ASSERT_EQ(rmd.lods.size(), 4u);
    EXPECT_EQ(rmd.lods[0].sections.size(), 2u);
    EXPECT_EQ(rmd.lods[0].sections[1].vertexOffset, 2);
    EXPECT_EQ(rmd.lods[1].sections.size(), 2u);
    EXPECT_EQ(rmd.lods[2].sections.size(), 1u);
    EXPECT_EQ(RenderVertexMask(rmd.streams, rmd.attributes).mask, geom.semanticMask.mask);
}

TEST(Stage2MeshBuilderCpuTest, RejectsInvalidInputsNaNInfMismatchedCountsAndOutOfRangeIndices)
{
    const float kNan = std::numeric_limits<float>::quiet_NaN();
    const float kInf = std::numeric_limits<float>::infinity();
    const std::array<Vector3, 3>  goodPos = {Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 0.f, 0.f}, Vector3{0.f, 1.f, 0.f}};
    const std::array<uint32_t, 3> goodIdx = {0u, 1u, 2u};

    auto expectInvalid = [](const std::variant<FrameError, MeshGeometryData> &res, const char *label) {
        SCOPED_TRACE(label);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        const auto &err = std::get<FrameError>(res);
        EXPECT_EQ(err.code, FrameErrorCode::INVALID_ARGUMENT);
        EXPECT_FALSE(err.message.empty());
    };

    // Empty positions and empty indices.
    expectInvalid(MeshBuilder{}.Build(), "default empty builder");
    expectInvalid(MeshBuilder{}.SetPositions({}).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "empty positions");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).Build(), "missing indices");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetIndices(std::span<const uint32_t>{}).Build(), "empty u32 indices");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetIndices(std::span<const uint16_t>{}).Build(), "empty u16 indices");
    expectInvalid(MeshBuilder::FromStreams(GeometryStreams{}), "empty GeometryStreams");

    // Non-finite values in positions, normals, tangents, UV0..3, colors, skin weights.
    for (float bad : {kNan, kInf, -kInf}) {
        std::array<Vector3, 3> badPos = goodPos;
        badPos[1].y                   = bad;
        expectInvalid(MeshBuilder{}.SetPositions(badPos).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "non-finite position");

        std::array<Vector3, 3> badNorm = {VEC3_Y, Vector3{0.f, bad, 0.f}, VEC3_Y};
        expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetNormals(badNorm).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                      "non-finite normal");

        std::array<Vector4, 3> badTan = {Vector4{1.f, 0.f, 0.f, 1.f}, Vector4{1.f, 0.f, 0.f, bad}, Vector4{1.f, 0.f, 0.f, 1.f}};
        expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetTangents(badTan).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                      "non-finite tangent");

        std::array<Vector2, 3> badUv = {Vector2{0.f, 0.f}, Vector2{bad, 0.f}, Vector2{1.f, 1.f}};
        expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetUV0(badUv).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "non-finite UV0");
        expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetUV1(badUv).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "non-finite UV1");
        expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetUV2(badUv).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "non-finite UV2");
        expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetUV3(badUv).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "non-finite UV3");

        std::array<Vector4, 3> badCol = {Vector4{1.f, 1.f, 1.f, 1.f}, Vector4{bad, 1.f, 1.f, 1.f}, Vector4{1.f, 1.f, 1.f, 1.f}};
        expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetColors(badCol).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                      "non-finite color");

        const std::array<std::array<uint8_t, 4>, 3> joints = {{{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}}};
        std::array<Vector4, 3>                      badW   = {Vector4{1.f, 0.f, 0.f, 0.f}, Vector4{bad, 0.f, 0.f, 0.f}, Vector4{1.f, 0.f, 0.f, 0.f}};
        expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetSkinWeights(joints, badW).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                      "non-finite skin weight");
    }

    // Mismatched attribute counts.
    const std::array<Vector3, 2>                  shortVec3   = {VEC3_Y, VEC3_Y};
    const std::array<Vector4, 2>                  shortVec4   = {Vector4{1.f, 0.f, 0.f, 1.f}, Vector4{1.f, 0.f, 0.f, 1.f}};
    const std::array<Vector2, 2>                  shortVec2   = {Vector2{0.f, 0.f}, Vector2{1.f, 1.f}};
    const std::array<std::array<uint8_t, 4>, 2>   shortJoints = {{{0, 0, 0, 0}, {1, 0, 0, 0}}};
    const std::array<std::array<uint8_t, 4>, 3>   fullJoints  = {{{0, 0, 0, 0}, {1, 0, 0, 0}, {2, 0, 0, 0}}};
    const std::array<Vector4, 3>                  fullWeights = {Vector4{1.f, 0.f, 0.f, 0.f}, Vector4{1.f, 0.f, 0.f, 0.f},
                                                                 Vector4{1.f, 0.f, 0.f, 0.f}};

    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetNormals(shortVec3).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                  "mismatched normals");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetTangents(shortVec4).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                  "mismatched tangents");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetUV0(shortVec2).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "mismatched UV0");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetUV1(shortVec2).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "mismatched UV1");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetUV2(shortVec2).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "mismatched UV2");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetUV3(shortVec2).SetIndices(std::span<const uint32_t>(goodIdx)).Build(), "mismatched UV3");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetColors(shortVec4).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                  "mismatched colors");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetSkinWeights(shortJoints, fullWeights).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                  "mismatched joints");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetSkinWeights(fullJoints, shortVec4).SetIndices(std::span<const uint32_t>(goodIdx)).Build(),
                  "mismatched weights");

    // Out-of-range indices (both uint32_t and uint16_t).
    const std::array<uint32_t, 3> oobIdx32   = {0u, 1u, 3u};
    const std::array<uint32_t, 3> maxIdx32   = {0u, 1u, UINT32_MAX};
    const std::array<uint16_t, 3> oobIdx16   = {0u, 1u, 3u};
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetIndices(std::span<const uint32_t>(oobIdx32)).Build(), "oob u32 index");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetIndices(std::span<const uint32_t>(maxIdx32)).Build(), "UINT32_MAX index");
    expectInvalid(MeshBuilder{}.SetPositions(goodPos).SetIndices(std::span<const uint16_t>(oobIdx16)).Build(), "oob u16 index");
}

TEST(Stage2MeshBuilderCpuTest, RejectsInvalidSubMeshesLodThresholdsAndCorruptedMeshGeometryData)
{
    const float kNan = std::numeric_limits<float>::quiet_NaN();
    const float kInf = std::numeric_limits<float>::infinity();
    const std::array<Vector3, 4>  pos = {Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 0.f, 0.f}, Vector3{1.f, 1.f, 0.f}, Vector3{0.f, 1.f, 0.f}};
    const std::array<uint32_t, 6> idx = {0u, 1u, 2u, 0u, 2u, 3u};

    auto expectInvalid = [](const std::variant<FrameError, MeshGeometryData> &res, const char *label) {
        SCOPED_TRACE(label);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
    };

    // SubMesh errors: zero count, out-of-range span, uint32 overflow, vertexOffset overflow.
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddSubMesh(0u, 0u).Build(), "zero submesh count");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddSubMesh(4u, 3u).Build(), "submesh span oob");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddSubMesh(UINT32_MAX, 3u).Build(),
                  "submesh overflow");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddSubMesh(0u, 6u, 2u, 0u).Build(),
                  "submesh vertexOffset oob");

    // LOD errors: empty indices, oob vertex index, invalid LOD submesh, non-finite/negative/non-descending thresholds.
    const std::array<uint32_t, 3> goodLod = {0u, 1u, 2u};
    const std::array<uint32_t, 3> badLod  = {0u, 1u, 9u};
    const std::array<MeshSubMeshRange, 1> zeroSub = {{{0u, 0u, 0u, 0u}}};
    const std::array<MeshSubMeshRange, 1> oobSub  = {{{2u, 3u, 0u, 0u}}};

    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod({}, 0.5f).Build(), "empty lod indices");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(badLod, 0.5f).Build(), "lod index oob");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, 0.5f, zeroSub).Build(),
                  "lod zero submesh");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, 0.5f, oobSub).Build(),
                  "lod oob submesh");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, kNan).Build(), "lod NaN threshold");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, kInf).Build(), "lod +Inf threshold");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, -kInf).Build(), "lod -Inf threshold");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, -0.05f).Build(),
                  "lod negative threshold");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, 1.0f).Build(),
                  "lod equal to LOD0 1.0");
    expectInvalid(MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, 1.5f).Build(),
                  "lod greater than LOD0 1.0");
    expectInvalid(
        MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, 0.4f).AddLod(goodLod, 0.4f).Build(),
        "lod duplicate threshold");
    expectInvalid(
        MeshBuilder{}.SetPositions(pos).SetIndices(std::span<const uint32_t>(idx)).AddLod(goodLod, 0.2f).AddLod(goodLod, 0.5f).Build(),
        "lod ascending threshold");
    expectInvalid(MeshBuilder{}
                      .SetPositions(pos)
                      .SetIndices(std::span<const uint32_t>(idx))
                      .AddLod(goodLod, 0.5f)
                      .AddLod(goodLod, 0.2f)
                      .AddLod(goodLod, 0.35f)
                      .Build(),
                  "lod zigzag non-monotonic threshold");

    // MeshGeometryData::IsValid rejects default and corrupted instances.
    EXPECT_FALSE(MeshGeometryData{}.IsValid());

    MeshGeometryData corrupted = MakeValidTriangleMesh();
    ASSERT_TRUE(corrupted.IsValid());
    corrupted.vertexCount = 0u;
    EXPECT_FALSE(corrupted.IsValid());

    corrupted              = MakeValidTriangleMesh();
    corrupted.vertexStride = 0u;
    EXPECT_FALSE(corrupted.IsValid());

    corrupted = MakeValidTriangleMesh();
    corrupted.vertexBytes.clear();
    EXPECT_FALSE(corrupted.IsValid());

    corrupted = MakeValidTriangleMesh();
    corrupted.lods.clear();
    EXPECT_FALSE(corrupted.IsValid());

    corrupted              = MakeValidTriangleMesh();
    corrupted.bounds.max.x = kNan;
    EXPECT_FALSE(corrupted.IsValid());
}

// --- Group B: L2 Demoted Zero-Framework Infrastructure ---

TEST(Stage2L2InfrastructureCpuTest, RenderContributorRegistryDistinctDynamicIndicesAndMonotonicRestartGeneration)
{
    EXPECT_EQ(BuiltinRenderFeatureIndex::RUNTIME_SCENE, 0u);
    EXPECT_EQ(BuiltinRenderFeatureIndex::EDITOR_UI, 0u);
    EXPECT_EQ(BuiltinRenderFeatureIndex::EDITOR_SCENE, 1u);
    EXPECT_EQ(BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 16u);

    auto *registry = RenderContributorRegistry::Get();
    ASSERT_NE(registry, nullptr);

    EXPECT_FALSE(registry->AcquireFeatureId("").IsValid());
    EXPECT_FALSE(registry->FindFeatureIndex("stage2.nonexistent." + Uuid::Create().ToString()).has_value());

    const std::string tag  = Uuid::Create().ToString();
    const std::string keyA = "stage2.terrain." + tag;
    const std::string keyB = "stage2.weather." + tag;
    const std::string keyC = "stage2.particle." + tag;

    const uint32_t        countBefore = registry->Count();
    const RenderFeatureId idA1        = registry->AcquireFeatureId(keyA);
    const RenderFeatureId idB1        = registry->AcquireFeatureId(keyB);
    const RenderFeatureId idC1        = registry->AcquireFeatureId(keyC);

    EXPECT_TRUE(idA1.IsValid());
    EXPECT_TRUE(idB1.IsValid());
    EXPECT_TRUE(idC1.IsValid());
    EXPECT_GE(idA1.index, BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR);
    EXPECT_GE(idB1.index, BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR);
    EXPECT_GE(idC1.index, BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR);
    EXPECT_NE(idA1.index, idB1.index);
    EXPECT_NE(idB1.index, idC1.index);
    EXPECT_NE(idA1.index, idC1.index);
    EXPECT_EQ(idA1.generation, 1u);
    EXPECT_EQ(registry->Count(), countBefore + 3u);
    EXPECT_EQ(registry->FindFeatureIndex(keyA), idA1.index);
    EXPECT_EQ(registry->FindFeatureIndex(keyB), idB1.index);

    // Re-acquiring preserves slot index and strictly increments generation.
    const RenderFeatureId idA2 = registry->AcquireFeatureId(keyA);
    const RenderFeatureId idA3 = registry->AcquireFeatureId(keyA);
    EXPECT_EQ(idA2.index, idA1.index);
    EXPECT_EQ(idA2.generation, 2u);
    EXPECT_EQ(idA3.index, idA1.index);
    EXPECT_EQ(idA3.generation, 3u);
    EXPECT_EQ(registry->Count(), countBefore + 3u);

    // Multi-threaded concurrent acquisition stays collision-free and monotonic.
    const std::string                   sharedKey = "stage2.concurrent." + tag;
    std::array<std::vector<RenderFeatureId>, 8> threadIds;
    std::vector<std::thread>            workers;
    for (uint32_t t = 0; t < 8u; ++t) {
        workers.emplace_back([&, t]() {
            for (uint32_t i = 0; i < 32u; ++i) {
                threadIds[t].push_back(registry->AcquireFeatureId(sharedKey));
            }
        });
    }
    for (auto &w : workers) {
        w.join();
    }
    std::set<uint32_t> gens;
    const uint32_t     expectedIndex = threadIds[0][0].index;
    for (const auto &vec : threadIds) {
        for (const auto &fid : vec) {
            EXPECT_EQ(fid.index, expectedIndex);
            EXPECT_TRUE(gens.insert(fid.generation).second);
        }
    }
    EXPECT_EQ(gens.size(), 8u * 32u);
}

TEST(Stage2L2InfrastructureCpuTest, SceneExtensionRetirementQueueSelectiveDrainPreservesSiblings)
{
    auto *queue = SceneExtensionRetirementQueue::Get();
    ASSERT_NE(queue, nullptr);

    const RenderFeatureId sceneA{7001u, 1u};
    const RenderFeatureId sceneB{7002u, 1u};
    const RenderFeatureId ext1{101u, 1u};
    const RenderFeatureId ext2{102u, 2u};
    const RenderFeatureId ext3{103u, 1u};

    // Invalid handles are ignored.
    queue->Request({}, sceneA);
    queue->Request(ext1, {});

    queue->Request(ext1, sceneA);
    queue->Request(ext2, sceneB);
    queue->Request(ext3, sceneA);

    std::vector<SceneExtensionRetirement> invalidDrain;
    queue->Drain({}, invalidDrain);
    EXPECT_TRUE(invalidDrain.empty());

    std::vector<SceneExtensionRetirement> drainedA;
    queue->Drain(sceneA, drainedA);
    ASSERT_EQ(drainedA.size(), 2u);
    EXPECT_EQ(drainedA[0].extension, ext1);
    EXPECT_EQ(drainedA[0].scene, sceneA);
    EXPECT_EQ(drainedA[1].extension, ext3);
    EXPECT_EQ(drainedA[1].scene, sceneA);

    // Draining sceneA again yields nothing; sceneB remains intact.
    drainedA.clear();
    queue->Drain(sceneA, drainedA);
    EXPECT_TRUE(drainedA.empty());

    std::vector<SceneExtensionRetirement> drainedB;
    queue->Drain(sceneB, drainedB);
    ASSERT_EQ(drainedB.size(), 1u);
    EXPECT_EQ(drainedB[0].extension, ext2);
    EXPECT_EQ(drainedB[0].scene, sceneB);
}

TEST(Stage2L2InfrastructureCpuTest, SceneEntityIdAllocatorScalesPast8192RecyclesGenerationAndRejectsDoubleFree)
{
    SceneEntityIdAllocator allocator;
    constexpr uint32_t     kCount = 10000u;

    std::vector<RenderEntityId> allocated;
    allocated.reserve(kCount);
    std::unordered_set<uint32_t> uniqueIndices;
    uniqueIndices.reserve(kCount);

    for (uint32_t i = 0; i < kCount; ++i) {
        const auto id = allocator.Allocate();
        ASSERT_TRUE(id.has_value());
        EXPECT_TRUE(id->IsValid());
        EXPECT_EQ(id->generation, 1u);
        EXPECT_TRUE(uniqueIndices.insert(id->index).second);
        allocated.push_back(*id);
    }
    EXPECT_EQ(uniqueIndices.size(), kCount);

    // Release 500 IDs across boundaries (including > 8192) and inject double-free / invalid releases.
    std::unordered_set<uint32_t> releasedIndices;
    for (uint32_t i = 0; i < 500u; ++i) {
        const uint32_t idx = i * 19u;
        allocator.Release(allocated[idx]);
        releasedIndices.insert(allocated[idx].index);
        if (i % 5u == 0u) {
            allocator.Release(allocated[idx]); // Double-free must be rejected cleanly.
        }
    }
    allocator.Release(RenderEntityId{});
    allocator.Release(RenderEntityId{999999u, 1u});
    allocator.Release(RenderEntityId{allocated[1].index, 99u}); // Stale generation.

    // Reallocate 500 IDs: every index must come from releasedIndices once with generation == 2.
    std::unordered_set<uint32_t> recycledIndices;
    for (uint32_t i = 0; i < 500u; ++i) {
        const auto id = allocator.Allocate();
        ASSERT_TRUE(id.has_value());
        EXPECT_EQ(id->generation, 2u);
        EXPECT_TRUE(releasedIndices.contains(id->index));
        EXPECT_TRUE(recycledIndices.insert(id->index).second);
    }
    EXPECT_EQ(recycledIndices.size(), 500u);

    // Next allocation must grow fresh index >= kCount with generation 1.
    const auto fresh = allocator.Allocate();
    ASSERT_TRUE(fresh.has_value());
    EXPECT_GE(fresh->index, kCount);
    EXPECT_EQ(fresh->generation, 1u);

    allocator.Reset();
    const auto restarted = allocator.Allocate();
    ASSERT_TRUE(restarted.has_value());
    EXPECT_EQ(restarted->index, 0u);
    EXPECT_EQ(restarted->generation, 1u);
}

TEST(Stage2L2InfrastructureCpuTest, ShaderCacheHostParsesSpanArgsAndResolvesExplicitPlatformPath)
{
    {
        ShaderCacheHostConfig cfg;
        ParseShaderCacheHostArgs({}, cfg);
        EXPECT_TRUE(cfg.overrideDir.empty());
        EXPECT_FALSE(cfg.disabled);
    }
    {
        ShaderCacheHostConfig            cfg;
        const std::array<const char *, 4> args = {"app", "--unrelated", "--shader-cache", "/tmp/aurora_ddc_a"};
        ParseShaderCacheHostArgs(args, cfg);
        EXPECT_EQ(cfg.overrideDir, "/tmp/aurora_ddc_a");
        EXPECT_FALSE(cfg.disabled);
    }
    {
        ShaderCacheHostConfig            cfg;
        const std::array<const char *, 2> args = {"app", "--shader-cache=/tmp/aurora_ddc_b"};
        ParseShaderCacheHostArgs(args, cfg);
        EXPECT_EQ(cfg.overrideDir, "/tmp/aurora_ddc_b");
        EXPECT_FALSE(cfg.disabled);
    }
    {
        ShaderCacheHostConfig            cfg;
        const std::array<const char *, 3> args = {"app", "--shader-cache=/tmp/aurora_ddc_c", "--no-shader-cache"};
        ParseShaderCacheHostArgs(args, cfg);
        EXPECT_TRUE(cfg.disabled);
        EXPECT_TRUE(ResolveDevelopmentShaderCacheDir(cfg, "/tmp/platform_cache").empty());
    }
    {
        // Trailing --shader-cache without value must not crash or read out-of-bounds.
        ShaderCacheHostConfig            cfg;
        const std::array<const char *, 2> args = {"app", "--shader-cache"};
        ParseShaderCacheHostArgs(args, cfg);
        EXPECT_TRUE(cfg.overrideDir.empty());
    }
    {
        ShaderCacheHostConfig cfg;
        cfg.overrideDir = "/explicit/override/dir";
        EXPECT_EQ(ResolveDevelopmentShaderCacheDir(cfg, "/platform/cache"), "/explicit/override/dir");
    }
    {
        ShaderCacheHostConfig cfg;
        const char           *envDisabled = std::getenv("SKY_SHADER_CACHE");
        const char           *envDir      = std::getenv("SKY_SHADER_CACHE_DIR");
        const bool            envActive   = (envDisabled != nullptr && std::string_view(envDisabled) == "0") ||
                                            (envDir != nullptr && envDir[0] != '\0');
        if (!envActive) {
            const std::string resolved = ResolveDevelopmentShaderCacheDir(cfg, "/platform/cache_root");
            EXPECT_FALSE(resolved.empty());
            EXPECT_NE(resolved.find("cache_root"), std::string::npos);
            EXPECT_NE(resolved.find("shaders"), std::string::npos);
            EXPECT_TRUE(ResolveDevelopmentShaderCacheDir(cfg, "").empty());
        }
    }

    ShutdownShaderCacheHost();
}

TEST(Stage2L2InfrastructureCpuTest, ActiveRendererRegistryRendererHostAndDrainRendererZeroFramework)
{
    auto *registry = ActiveRendererRegistry::Get();
    ASSERT_NE(registry, nullptr);

    // Preserve any pre-existing active pointer even if an ASSERT_* exits early.
    struct ActiveRendererGuard {
        ActiveRendererRegistry *reg      = nullptr;
        IRenderer              *previous = nullptr;
        ~ActiveRendererGuard()
        {
            if (!reg) {
                return;
            }
            reg->Unregister(nullptr);
            if (previous != nullptr) {
                reg->Register(previous);
            }
        }
    } activeGuard{registry, registry->GetActive()};
    registry->Unregister(nullptr);
    EXPECT_EQ(registry->GetActive(), nullptr);

    // Direct ActiveRendererRegistry register / mismatched-unregister / clear behavior.
    {
        StubCoreRenderer r1;
        StubCoreRenderer r2;
        registry->Register(&r1);
        EXPECT_EQ(registry->GetActive(), &r1);
        registry->Unregister(&r2); // Mismatched pointer must not clear r1.
        EXPECT_EQ(registry->GetActive(), &r1);
        registry->Unregister(&r1);
        EXPECT_EQ(registry->GetActive(), nullptr);
        registry->Register(&r2);
        registry->Unregister(nullptr);
        EXPECT_EQ(registry->GetActive(), nullptr);
    }

    // Direct DrainRenderer callback invokes pump until renderer reaches STOPPED.
    {
        StubCoreRenderer renderer(4u);
        uint32_t         pumpCalls = 0u;
        DrainRenderer(renderer, [&]() { ++pumpCalls; });
        EXPECT_EQ(renderer.GetState(), RendererState::STOPPED);
        EXPECT_GE(renderer.shutdownCalls, 1u);
        EXPECT_GE(renderer.pollCalls, 4u);
        EXPECT_GE(pumpCalls, 1u);
    }

    // RendererHost hooks + failure + idempotent Shutdown.
    {
        uint32_t publishCount   = 0u;
        uint32_t unpublishCount = 0u;
        uint32_t pumpCount      = 0u;
        IRenderer *publishedPtr = nullptr;

        RendererHostHooks hooks;
        hooks.onPublish = [&](IRenderer &r) {
            ++publishCount;
            publishedPtr = &r;
        };
        hooks.onUnpublish = [&](IRenderer &r) {
            ++unpublishCount;
            EXPECT_EQ(&r, publishedPtr);
        };
        hooks.pumpEvents = [&]() { ++pumpCount; };

        RendererHost             host(std::move(hooks));
        StubCoreRendererProvider provider;
        provider.shouldFail = true;

        const auto failErr = host.Init(provider, RendererInitInfo{});
        ASSERT_TRUE(failErr.has_value());
        EXPECT_EQ(failErr->code, RendererErrorCode::DEVICE_LOST);
        EXPECT_EQ(host.Get(), nullptr);
        EXPECT_EQ(publishCount, 0u);
        EXPECT_EQ(registry->GetActive(), nullptr);

        provider.shouldFail     = false;
        provider.pollsUntilStop = 3u;
        const auto okErr        = host.Init(provider, RendererInitInfo{});
        ASSERT_FALSE(okErr.has_value());
        ASSERT_NE(host.Get(), nullptr);
        EXPECT_EQ(publishCount, 1u);
        EXPECT_EQ(publishedPtr, host.Get());
        EXPECT_EQ(registry->GetActive(), host.Get());

        // Second Init while already running fails without clobbering active renderer.
        const auto dupErr = host.Init(provider, RendererInitInfo{});
        EXPECT_TRUE(dupErr.has_value());
        EXPECT_EQ(publishCount, 1u);
        EXPECT_EQ(host.Get(), publishedPtr);

        host.Shutdown();
        EXPECT_EQ(host.Get(), nullptr);
        EXPECT_EQ(unpublishCount, 1u);
        EXPECT_GE(pumpCount, 1u);
        EXPECT_EQ(registry->GetActive(), nullptr);

        // Second Shutdown is a safe idempotent no-op.
        host.Shutdown();
        EXPECT_EQ(unpublishCount, 1u);
    }
}

// --- Group C: L2 RenderResourceHost & Thin OOP/RAII Proxies ---

TEST(Stage2ResourceProxiesCpuTest, ProxyValueSemanticsRefCountingMoveSelfAssignAndExactSingleRelease)
{
    static_assert(sizeof(RenderMesh) <= 32u);
    static_assert(sizeof(RenderTexture) <= 32u);
    static_assert(sizeof(RenderMaterial) <= 32u);
    static_assert(sizeof(RenderMaterialInstance) <= 32u);

    // Default-constructed proxies are invalid and reject mutations safely.
    {
        RenderMesh             emptyMesh;
        RenderTexture          emptyTex;
        RenderMaterial         emptyMat;
        RenderMaterialInstance emptyInst;
        EXPECT_FALSE(emptyMesh.IsValid());
        EXPECT_FALSE(emptyMesh.GetHandle().IsValid());
        EXPECT_FALSE(emptyTex.IsValid());
        EXPECT_FALSE(emptyMat.IsValid());
        EXPECT_FALSE(emptyInst.IsValid());
        EXPECT_EQ(emptyMesh.GetCpuGeometry(), nullptr);
        EXPECT_TRUE(std::holds_alternative<FrameError>(emptyMesh.Update(MakeValidTriangleMesh())));
        EXPECT_TRUE(std::holds_alternative<FrameError>(emptyMesh.SubscribeCpuGeometry()));
        EXPECT_TRUE(std::holds_alternative<FrameError>(emptyMesh.UnsubscribeCpuGeometry()));
        EXPECT_TRUE(std::holds_alternative<FrameError>(emptyTex.UpdateSubRegion({})));
        EXPECT_FALSE(emptyMat.CreateInstance().IsValid());
        EXPECT_FALSE(emptyMat.GetDefaultInstance().IsValid());
        EXPECT_TRUE(std::holds_alternative<FrameError>(emptyInst.SetFloat(Name("a"), 1.f)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(emptyInst.ResetOverride(Name("a"))));
    }

    auto host = RenderResourceHost::Create();
    ASSERT_NE(host, nullptr);
    EXPECT_FALSE(host->IsClosed());

    // Mesh copy / move / self-assign / last-destroy release count.
    MeshResHandle meshHandle;
    {
        RenderMesh m1 = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
        ASSERT_TRUE(m1.IsValid());
        meshHandle = m1.GetHandle();
        EXPECT_EQ(host->GetHostRefCount(meshHandle), 1u);
        auto ops = host->DrainPendingOps();
        EXPECT_EQ(CountOps(ops, ResourceOpKind::CREATE_MESH), 1u);
        EXPECT_TRUE(host->DrainPendingOps().empty());

        RenderMesh m2 = m1;
        EXPECT_EQ(m2.GetHandle(), meshHandle);
        EXPECT_EQ(host->GetHostRefCount(meshHandle), 2u);

        // Self-copy must preserve refCount and enqueue no release.
        RenderMesh &m2Ref = m2;
        m2                = m2Ref;
        EXPECT_EQ(host->GetHostRefCount(meshHandle), 2u);
        EXPECT_TRUE(host->DrainPendingOps().empty());

        // Move transfers ownership with zero refCount churn.
        RenderMesh m3(std::move(m2));
        EXPECT_FALSE(m2.IsValid());
        EXPECT_TRUE(m3.IsValid());
        EXPECT_EQ(m3.GetHandle(), meshHandle);
        EXPECT_EQ(host->GetHostRefCount(meshHandle), 2u);

        RenderMesh &m3Ref = m3;
        m3                = std::move(m3Ref);
        EXPECT_TRUE(m3.IsValid());
        EXPECT_EQ(host->GetHostRefCount(meshHandle), 2u);

        // Destroying non-last copy decrements refCount to 1 without enqueuing RELEASE_MESH.
        {
            RenderMesh temp = std::move(m3);
            EXPECT_EQ(host->GetHostRefCount(meshHandle), 2u);
        }
        EXPECT_EQ(host->GetHostRefCount(meshHandle), 1u);
        EXPECT_TRUE(host->DrainPendingOps().empty());
    }
    EXPECT_EQ(host->GetHostRefCount(meshHandle), 0u);
    {
        auto ops = host->DrainPendingOps();
        EXPECT_EQ(CountOps(ops, ResourceOpKind::RELEASE_MESH), 1u);
        EXPECT_EQ(ops.size(), 1u);
    }

    // Copy-assign over an existing proxy releases the replaced handle cleanly.
    MeshResHandle hOld;
    MeshResHandle hNew;
    {
        RenderMesh a = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
        RenderMesh b = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
        hOld         = a.GetHandle();
        hNew         = b.GetHandle();
        (void)host->DrainPendingOps();

        a = b;
        EXPECT_EQ(host->GetHostRefCount(hOld), 0u);
        EXPECT_EQ(host->GetHostRefCount(hNew), 2u);
        auto ops = host->DrainPendingOps();
        EXPECT_EQ(CountOps(ops, ResourceOpKind::RELEASE_MESH), 1u);
    }
    EXPECT_EQ(host->GetHostRefCount(hNew), 0u);
    EXPECT_EQ(CountOps(host->DrainPendingOps(), ResourceOpKind::RELEASE_MESH), 1u);

    // Texture lifecycle.
    TextureResHandle texHandle;
    {
        RenderTexture t1 = host->CreateTexture(MakeValidRgba8Texture(4u, 4u), Uuid::Create(), 1u);
        ASSERT_TRUE(t1.IsValid());
        texHandle = t1.GetHandle();
        EXPECT_EQ(host->GetHostRefCount(texHandle), 1u);
        EXPECT_EQ(CountOps(host->DrainPendingOps(), ResourceOpKind::CREATE_TEXTURE), 1u);
        RenderTexture t2 = t1;
        EXPECT_EQ(host->GetHostRefCount(texHandle), 2u);
    }
    EXPECT_EQ(host->GetHostRefCount(texHandle), 0u);
    EXPECT_EQ(CountOps(host->DrainPendingOps(), ResourceOpKind::RELEASE_TEXTURE), 1u);
}

TEST(Stage2ResourceProxiesCpuTest, PostCloseAndExpiredHostDestructionAndMutationsAreUafFree)
{
    // Phase 1: Close() while proxies remain alive.
    {
        auto                   host = RenderResourceHost::Create();
        RenderMesh             mesh = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
        RenderTexture          tex  = host->CreateTexture(MakeValidRgba8Texture(4u, 4u), Uuid::Create(), 1u);
        RenderMaterial         mat  = host->CreateMaterial(Uuid::Create(), 1u);
        RenderMaterialInstance inst = mat.CreateInstance(Uuid::Create(), 1u);
        ASSERT_TRUE(mesh.IsValid());
        ASSERT_TRUE(tex.IsValid());
        ASSERT_TRUE(mat.IsValid());
        ASSERT_TRUE(inst.IsValid());
        (void)host->DrainPendingOps();

        host->Close();
        EXPECT_TRUE(host->IsClosed());

        // Creating new proxies on a closed host fails cleanly.
        EXPECT_FALSE(host->CreateMesh(MakeValidTriangleMesh()).IsValid());
        EXPECT_FALSE(host->CreateTexture(MakeValidRgba8Texture(4u, 4u)).IsValid());
        EXPECT_FALSE(host->CreateMaterial().IsValid());
        EXPECT_FALSE(mat.CreateInstance().IsValid());
        EXPECT_FALSE(mat.GetDefaultInstance().IsValid());

        // Mutators on existing proxies return explicit FrameError without enqueuing ops.
        TextureSubRegionUpdate sub;
        sub.extent = {2u, 2u, 1u};
        sub.pixels = std::make_shared<std::vector<uint8_t>>(16u, 0xFFu);

        EXPECT_TRUE(std::holds_alternative<FrameError>(mesh.Update(MakeValidTriangleMesh())));
        EXPECT_TRUE(std::holds_alternative<FrameError>(mesh.SubscribeCpuGeometry()));
        EXPECT_TRUE(std::holds_alternative<FrameError>(mesh.UnsubscribeCpuGeometry()));
        EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(sub)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(inst.SetFloat(Name("roughness"), 0.5f)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(inst.SetVector(Name("tint"), Vector4{1.f, 0.f, 0.f, 1.f})));
        EXPECT_TRUE(std::holds_alternative<FrameError>(inst.SetInt(Name("mode"), 1)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(inst.SetMatrix(Name("uvMat"), RenderIdentityMatrix())));
        EXPECT_TRUE(std::holds_alternative<FrameError>(inst.SetTexture(Name("albedo"), tex)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(inst.ResetOverride(Name("roughness"))));
        EXPECT_TRUE(host->DrainPendingOps().empty());

        // Copying and destroying proxies after Close() enqueues zero release ops.
        {
            RenderMesh             mCopy = mesh;
            RenderTexture          tCopy = tex;
            RenderMaterial         aCopy = mat;
            RenderMaterialInstance iCopy = inst;
        }
        EXPECT_TRUE(host->DrainPendingOps().empty());
    }

    // Phase 2: Destroy shared_ptr<RenderResourceHost> completely while proxies outlive it.
    std::weak_ptr<RenderResourceHost> weakHost;
    RenderMesh                        danglingMesh;
    RenderTexture                     danglingTex;
    RenderMaterial                    danglingMat;
    RenderMaterialInstance            danglingInst;
    {
        auto host    = RenderResourceHost::Create();
        weakHost     = host;
        danglingMesh = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
        danglingTex  = host->CreateTexture(MakeValidRgba8Texture(4u, 4u), Uuid::Create(), 1u);
        danglingMat  = host->CreateMaterial(Uuid::Create(), 1u);
        danglingInst = danglingMat.CreateInstance(Uuid::Create(), 1u);
    }
    ASSERT_TRUE(weakHost.expired());

    TextureSubRegionUpdate sub;
    sub.extent = {2u, 2u, 1u};
    sub.pixels = std::make_shared<std::vector<uint8_t>>(16u, 0xCCu);

    EXPECT_EQ(danglingMesh.GetCpuGeometry(), nullptr);
    EXPECT_TRUE(std::holds_alternative<FrameError>(danglingMesh.Update(MakeValidTriangleMesh())));
    EXPECT_TRUE(std::holds_alternative<FrameError>(danglingMesh.SubscribeCpuGeometry()));
    EXPECT_TRUE(std::holds_alternative<FrameError>(danglingMesh.UnsubscribeCpuGeometry()));
    EXPECT_TRUE(std::holds_alternative<FrameError>(danglingTex.UpdateSubRegion(sub)));
    EXPECT_FALSE(danglingMat.CreateInstance().IsValid());
    EXPECT_FALSE(danglingMat.GetDefaultInstance().IsValid());
    EXPECT_TRUE(std::holds_alternative<FrameError>(danglingInst.SetFloat(Name("x"), 1.f)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(danglingInst.ResetOverride(Name("x"))));
    // Destructors of dangling* execute safely at scope exit with zero UAF.
}

TEST(Stage2ResourceProxiesCpuTest, UpdateSubRegionValidationAndCpuGeometrySubscription)
{
    auto host = RenderResourceHost::Create();

    // Invalid creations fail cleanly without enqueuing ops.
    EXPECT_FALSE(host->CreateMesh(MeshGeometryData{}).IsValid());
    EXPECT_FALSE(host->CreateTexture(DecodedTextureData{}).IsValid());
    EXPECT_TRUE(host->DrainPendingOps().empty());

    // RenderTexture::UpdateSubRegion valid + error boundaries.
    RenderTexture tex = host->CreateTexture(MakeValidRgba8Texture(8u, 8u), Uuid::Create(), 1u);
    ASSERT_TRUE(tex.IsValid());
    (void)host->DrainPendingOps();

    {
        TextureSubRegionUpdate nullPixels;
        nullPixels.extent = {2u, 2u, 1u};
        EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(nullPixels)));

        TextureSubRegionUpdate emptyPixels;
        emptyPixels.extent = {2u, 2u, 1u};
        emptyPixels.pixels = std::make_shared<std::vector<uint8_t>>();
        EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(emptyPixels)));

        TextureSubRegionUpdate zeroW;
        zeroW.extent = {0u, 2u, 1u};
        zeroW.pixels = std::make_shared<std::vector<uint8_t>>(16u, 1u);
        EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(zeroW)));

        TextureSubRegionUpdate zeroH = zeroW;
        zeroH.extent                 = {2u, 0u, 1u};
        EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(zeroH)));

        TextureSubRegionUpdate zeroD = zeroW;
        zeroD.extent                 = {2u, 2u, 0u};
        EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(zeroD)));

        TextureSubRegionUpdate negOffset = zeroW;
        negOffset.offset                 = {-1, 0, 0};
        negOffset.extent                 = {2u, 2u, 1u};
        EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(negOffset)));

        EXPECT_TRUE(host->DrainPendingOps().empty());
    }
    {
        TextureSubRegionUpdate valid;
        valid.offset = {2, 2, 0};
        valid.extent = {4u, 4u, 1u};
        valid.pixels = std::make_shared<std::vector<uint8_t>>(4u * 4u * 4u, 0x7Fu);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(tex.UpdateSubRegion(valid)));
        EXPECT_EQ(CountOps(host->DrainPendingOps(), ResourceOpKind::UPDATE_TEXTURE_SUBREGION), 1u);
    }

    // RenderMesh::Update + SubscribeCpuGeometry / PublishCpuGeometry / UnsubscribeCpuGeometry.
    RenderMesh mesh = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
    ASSERT_TRUE(mesh.IsValid());
    (void)host->DrainPendingOps();

    EXPECT_TRUE(std::holds_alternative<FrameError>(mesh.Update(MeshGeometryData{})));
    EXPECT_TRUE(host->DrainPendingOps().empty());

    auto cubeRes = MeshBuilder::FromStreams(GenerateCube(1.0f));
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(cubeRes));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(std::get<MeshGeometryData>(std::move(cubeRes)))));
    EXPECT_EQ(CountOps(host->DrainPendingOps(), ResourceOpKind::UPDATE_MESH), 1u);

    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 0u);
    EXPECT_EQ(mesh.GetCpuGeometry(), nullptr);

    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 1u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 2u);
    EXPECT_EQ(CountOps(host->DrainPendingOps(), ResourceOpKind::SUBSCRIBE_CPU_GEOMETRY), 2u);

    auto published         = std::make_shared<CpuPickableGeometry>();
    published->positions   = {Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 0.f, 0.f}, Vector3{0.f, 1.f, 0.f}};
    published->indices     = {0u, 1u, 2u};
    published->subMeshes   = {{0u, 3u, 0u, 0u}};
    published->bounds      = AABB{Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 1.f, 0.f}};
    host->PublishCpuGeometry(mesh.GetHandle(), published);
    EXPECT_EQ(mesh.GetCpuGeometry(), published);
    EXPECT_EQ(host->GetCpuGeometry(mesh.GetHandle()), published);

    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 1u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 0u);
    EXPECT_EQ(CountOps(host->DrainPendingOps(), ResourceOpKind::UNSUBSCRIBE_CPU_GEOMETRY), 2u);

    // Extra unsubscribe at 0 must fail cleanly without underflowing uint32_t.
    EXPECT_TRUE(std::holds_alternative<FrameError>(mesh.UnsubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 0u);
}

TEST(Stage2ResourceProxiesCpuTest, MaterialDefaultInstanceIndependentInstancesAndAllOverrides)
{
    auto host = RenderResourceHost::Create();

    RenderTexture  tex = host->CreateTexture(MakeValidRgba8Texture(4u, 4u), Uuid::Create(), 1u);
    RenderMaterial mat = host->CreateMaterial(Uuid::Create(), 3u);
    ASSERT_TRUE(mat.IsValid());
    const MaterialTemplateResHandle tplHandle = mat.GetHandle();
    EXPECT_EQ(host->GetHostRefCount(tplHandle), 1u);

    RenderMaterialInstance def1 = mat.GetDefaultInstance();
    RenderMaterialInstance def2 = mat.GetDefaultInstance();
    ASSERT_TRUE(def1.IsValid());
    ASSERT_TRUE(def2.IsValid());
    EXPECT_EQ(def1.GetHandle(), def2.GetHandle());
    EXPECT_EQ(def1.GetTemplateHandle(), tplHandle);

    RenderMaterialInstance instA = mat.CreateInstance(Uuid::Create(), 1u);
    RenderMaterialInstance instB = mat.CreateInstance(Uuid::Create(), 2u);
    ASSERT_TRUE(instA.IsValid());
    ASSERT_TRUE(instB.IsValid());
    EXPECT_EQ(instA.GetTemplateHandle(), tplHandle);
    EXPECT_EQ(instB.GetTemplateHandle(), tplHandle);
    EXPECT_NE(instA.GetHandle(), instB.GetHandle());
    EXPECT_NE(instA.GetHandle(), def1.GetHandle());
    EXPECT_NE(instB.GetHandle(), def1.GetHandle());
    EXPECT_EQ(host->GetHostRefCount(instA.GetHandle()), 1u);
    EXPECT_EQ(host->GetHostRefCount(instB.GetHandle()), 1u);

    auto initOps = host->DrainPendingOps();
    EXPECT_EQ(CountOps(initOps, ResourceOpKind::CREATE_MATERIAL_TEMPLATE), 1u);
    EXPECT_GE(CountOps(initOps, ResourceOpKind::CREATE_MATERIAL_INSTANCE), 2u);

    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.SetFloat(Name("roughness"), 0.25f)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.SetVector(Name("baseColor"), Vector4{0.8f, 0.2f, 0.1f, 1.f})));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.SetInt(Name("shadingModel"), 2)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.SetMatrix(Name("uvTransform"), RenderIdentityMatrix())));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.SetTexture(Name("albedoMap"), tex)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.ResetOverride(Name("roughness"))));

    // Invalid texture handle must be rejected by SetTexture.
    EXPECT_TRUE(std::holds_alternative<FrameError>(instB.SetTexture(Name("albedoMap"), RenderTexture{})));

    auto overrideOps = host->DrainPendingOps();
    EXPECT_EQ(CountOps(overrideOps, ResourceOpKind::UPDATE_MATERIAL_OVERRIDE), 5u);
    EXPECT_EQ(CountOps(overrideOps, ResourceOpKind::RESET_MATERIAL_OVERRIDE), 1u);

    const MaterialInstanceResHandle handleA = instA.GetHandle();
    instA                                   = RenderMaterialInstance{};
    EXPECT_EQ(host->GetHostRefCount(handleA), 0u);
    EXPECT_EQ(host->GetHostRefCount(instB.GetHandle()), 1u);
    EXPECT_EQ(CountOps(host->DrainPendingOps(), ResourceOpKind::RELEASE_MATERIAL_INSTANCE), 1u);
}

TEST(Stage2ResourceProxiesCpuTest, MultiThreaded8ThreadProxyStressConcurrentCopyMutateDrainAndClose)
{
    // Wave 1: 8 threads concurrently copy, mutate, subscribe/unsubscribe, drain, and release.
    {
        auto           host       = RenderResourceHost::Create();
        RenderMesh     sharedMesh = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
        RenderTexture  sharedTex  = host->CreateTexture(MakeValidRgba8Texture(8u, 8u), Uuid::Create(), 1u);
        RenderMaterial sharedMat  = host->CreateMaterial(Uuid::Create(), 1u);
        RenderMaterialInstance sharedInst = sharedMat.CreateInstance(Uuid::Create(), 1u);
        const MeshResHandle    meshHandle = sharedMesh.GetHandle();
        const TextureResHandle texHandle  = sharedTex.GetHandle();

        std::atomic<bool>     stopDrainer{false};
        std::atomic<uint64_t> totalDrained{0u};
        std::atomic<uint64_t> transientCreated{0u};
        std::atomic<uint64_t> transientReleases{0u};

        std::vector<std::thread> threads;
        for (uint32_t t = 0; t < 6u; ++t) {
            threads.emplace_back([&, t]() {
                auto pixels = std::make_shared<std::vector<uint8_t>>(16u, static_cast<uint8_t>(t + 1u));
                for (uint32_t i = 0; i < 64u; ++i) {
                    RenderMesh             localMesh = sharedMesh;
                    RenderTexture          localTex  = sharedTex;
                    RenderMaterialInstance localInst = sharedInst;

                    if ((i + t) % 4u == 0u) {
                        (void)localMesh.SubscribeCpuGeometry();
                        (void)localMesh.GetCpuGeometry();
                        (void)localMesh.UnsubscribeCpuGeometry();
                    }
                    TextureSubRegionUpdate sub;
                    sub.offset = {static_cast<int32_t>((t + i) % 4u), 0, 0};
                    sub.extent = {2u, 2u, 1u};
                    sub.pixels = pixels;
                    (void)localTex.UpdateSubRegion(sub);
                    (void)localInst.SetFloat(Name("k"), static_cast<float>(i));
                    (void)localInst.ResetOverride(Name("k"));

                    RenderMesh transient = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
                    if (transient.IsValid()) {
                        transientCreated.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            });
        }
        // Thread 6: concurrent DrainPendingOps consumer.
        threads.emplace_back([&]() {
            while (!stopDrainer.load(std::memory_order_acquire)) {
                auto ops = host->DrainPendingOps();
                totalDrained.fetch_add(ops.size(), std::memory_order_relaxed);
                transientReleases.fetch_add(CountOps(ops, ResourceOpKind::RELEASE_MESH), std::memory_order_relaxed);
                std::this_thread::yield();
            }
        });
        // Thread 7: concurrent PublishCpuGeometry and read-only telemetry observer.
        threads.emplace_back([&]() {
            for (uint32_t i = 0; i < 64u; ++i) {
                auto g = std::make_shared<CpuPickableGeometry>();
                host->PublishCpuGeometry(meshHandle, g);
                (void)host->GetHostRefCount(meshHandle);
                (void)host->GetHostRefCount(texHandle);
                (void)host->GetCpuGeometry(meshHandle);
                std::this_thread::yield();
            }
        });

        for (size_t i = 0; i < 6u; ++i) {
            threads[i].join();
        }
        threads[7].join();
        stopDrainer.store(true, std::memory_order_release);
        threads[6].join();

        auto tail = host->DrainPendingOps();
        totalDrained.fetch_add(tail.size(), std::memory_order_relaxed);
        transientReleases.fetch_add(CountOps(tail, ResourceOpKind::RELEASE_MESH), std::memory_order_relaxed);

        EXPECT_EQ(host->GetHostRefCount(meshHandle), 1u);
        EXPECT_EQ(host->GetHostRefCount(texHandle), 1u);
        EXPECT_EQ(host->GetCpuGeometrySubscriberCount(meshHandle), 0u);
        EXPECT_EQ(transientReleases.load(), transientCreated.load());
        EXPECT_GT(totalDrained.load(), transientCreated.load());

        sharedMesh = RenderMesh{};
        sharedTex  = RenderTexture{};
        sharedInst = RenderMaterialInstance{};
        EXPECT_EQ(host->GetHostRefCount(meshHandle), 0u);
        EXPECT_EQ(host->GetHostRefCount(texHandle), 0u);
        const auto instDropOps = host->DrainPendingOps();
        EXPECT_EQ(CountOps(instDropOps, ResourceOpKind::RELEASE_MESH), 1u);
        EXPECT_EQ(CountOps(instDropOps, ResourceOpKind::RELEASE_TEXTURE), 1u);
        EXPECT_EQ(CountOps(instDropOps, ResourceOpKind::RELEASE_MATERIAL_INSTANCE), 1u);

        sharedMat = RenderMaterial{};
        const auto matDropOps = host->DrainPendingOps();
        EXPECT_EQ(CountOps(matDropOps, ResourceOpKind::RELEASE_MATERIAL_TEMPLATE), 1u);
    }

    // Wave 2: Concurrent host->Close() mid-flight across 8 threads must remain crash- and UAF-free.
    {
        auto                   host       = RenderResourceHost::Create();
        RenderMesh             sharedMesh = host->CreateMesh(MakeValidTriangleMesh(), Uuid::Create(), 1u);
        RenderTexture          sharedTex  = host->CreateTexture(MakeValidRgba8Texture(4u, 4u), Uuid::Create(), 1u);
        RenderMaterial         sharedMat  = host->CreateMaterial(Uuid::Create(), 1u);
        RenderMaterialInstance sharedInst = sharedMat.CreateInstance(Uuid::Create(), 1u);

        std::atomic<uint32_t>    started{0u};
        std::vector<std::thread> workers;
        for (uint32_t t = 0; t < 8u; ++t) {
            workers.emplace_back([&, t]() {
                started.fetch_add(1u, std::memory_order_release);
                auto pixels = std::make_shared<std::vector<uint8_t>>(16u, 0x55u);
                for (uint32_t i = 0; i < 80u; ++i) {
                    RenderMesh             m = sharedMesh;
                    RenderTexture          x = sharedTex;
                    RenderMaterialInstance k = sharedInst;
                    TextureSubRegionUpdate sub;
                    sub.extent = {2u, 2u, 1u};
                    sub.pixels = pixels;
                    (void)m.SubscribeCpuGeometry();
                    (void)x.UpdateSubRegion(sub);
                    (void)k.SetFloat(Name("p"), static_cast<float>(t + i));
                    (void)host->DrainPendingOps();
                }
            });
        }
        while (started.load(std::memory_order_acquire) < 8u) {
            std::this_thread::yield();
        }
        host->Close();
        for (auto &w : workers) {
            w.join();
        }
        EXPECT_TRUE(host->IsClosed());
    }
}
