#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <particle/ParticleCompiled.h>
#include <particle/ParticleGpuLayout.h>
#include <particle/ParticleRenderTypes.h>
#include <particle/ParticleState.h>
#include <particle/render/ParticleRenderPayload.h>
#include <particle/render/ParticleRenderSource.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

namespace sky::particle::blind_test {
    namespace {

        aurora::MeshGeometryData MakeCubeMesh(float halfExtent)
        {
            const float                  h   = halfExtent;
            const std::array<Vector3, 8> pos = {
                Vector3{-h, -h, -h}, Vector3{h, -h, -h}, Vector3{h, h, -h}, Vector3{-h, h, -h},
                Vector3{-h, -h, h},  Vector3{h, -h, h},  Vector3{h, h, h},  Vector3{-h, h, h},
            };
            const std::array<uint32_t, 36> idx = {
                0u, 1u, 2u, 0u, 2u, 3u, 4u, 6u, 5u, 4u, 7u, 6u, 0u, 4u, 5u, 0u, 5u, 1u,
                2u, 6u, 7u, 2u, 7u, 3u, 0u, 3u, 7u, 0u, 7u, 4u, 1u, 5u, 6u, 1u, 6u, 2u,
            };
            aurora::MeshBuilder builder;
            builder.SetPositions(pos).SetIndices(idx).AddSubMesh(0u, static_cast<uint32_t>(idx.size()));
            auto built = builder.Build();
            EXPECT_TRUE(std::holds_alternative<aurora::MeshGeometryData>(built));
            return std::get<aurora::MeshGeometryData>(std::move(built));
        }

    } // namespace

    TEST(ParticleWhiteTextureRetry, FailedCreationIsNotLatchedAndSucceedsOnNextFrame)
    {
        class SwitchableHostResourceSource final : public aurora::ISceneResourceSource {
        public:
            std::shared_ptr<aurora::RenderResourceHost> activeHost;

            std::shared_ptr<aurora::RenderResourceHost> GetResourceHost() const noexcept override { return activeHost; }

            aurora::SceneResourceResult ResolveMesh(const Uuid &, const Uuid &, aurora::RendererInfo) override
            {
                return aurora::RendererError{aurora::RendererErrorCode::UNSUPPORTED, "unused"};
            }
        };

        auto closedHost = aurora::RenderResourceHost::Create();
        closedHost->Close(); // Forces CreateTextureWithMetadata to return an invalid RenderTexture.
        auto openHost = aurora::RenderResourceHost::Create();

        auto resources        = std::make_shared<SwitchableHostResourceSource>();
        resources->activeHost = closedHost;

        const aurora::RenderFeatureId sceneFeatId{aurora::BuiltinRenderFeatureIndex::RUNTIME_SCENE, 1u};
        const aurora::RenderFeatureId particleFeatId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("blind.particle.white_retry");
        ParticleRenderSource          source(particleFeatId);

        const Uuid               worldId = Uuid::Create();
        const aurora::ViewportId vp{0u, 1u};
        aurora::ShaderResources  shaderRes{.mode = aurora::ShaderResourceMode::DEVELOPMENT, .sources = std::make_shared<aurora::ShaderFileSystem>()};

        auto makeSpriteFrame = [&](uint64_t rev) {
            auto frame      = std::make_shared<ParticleRenderFrame>();
            frame->world    = worldId;
            frame->revision = rev;

            CpuParticleSimFrame cpu;
            cpu.instanceId = Uuid::Create();
            cpu.states.push_back(ParticleState{.position = Vector3{0.f, 0.f, -5.f}, .age = 0.1f, .lifetime = 1.f, .size = 1.f});

            CompiledRenderer ren;
            ren.name = Name("sprite0");
            ren.type = ParticleRendererType::SPRITE;
            // Empty texture UUID forces fallback white texture creation.
            AppendGpuParamBlock(ren.paramBlock, GpuSpriteRenderParams{});
            cpu.renderers.push_back(std::move(ren));
            frame->cpuFrames.push_back(std::move(cpu));
            return frame;
        };

        const std::array<aurora::SceneExtensionSourceView, 1> views = {aurora::SceneExtensionSourceView{worldId, vp, Vector3{0.f, 0.f, 0.f}}};
        const aurora::RendererInfo                            info{.backend = aurora::API::VULKAN};
        aurora::SceneExtensionSourceContext                   ctx{
            .scene     = sceneFeatId,
            .hostEpoch = 1u,
            .renderer  = info,
            .resources = resources,
            .views     = views,
            .shaders   = shaderRes,
        };

        // Frame 1: closed host -> white texture creation fails; must not latch whiteKey.
        source.Submit(makeSpriteFrame(1u));
        aurora::FramePacket pkt1;
        pkt1.sequence = 1u;
        (void)source.Append(pkt1, ctx);
        EXPECT_TRUE(openHost->DrainPendingOps().empty());

        // Frame 2: open host -> retries white texture creation and succeeds.
        resources->activeHost = openHost;
        source.Submit(makeSpriteFrame(2u));
        aurora::FramePacket pkt2;
        pkt2.sequence = 2u;
        const auto err2 = source.Append(pkt2, ctx);
        EXPECT_FALSE(err2.has_value()) << (err2 ? err2->message : "");

        const auto opsAfterFrame2 = openHost->DrainPendingOps();
        uint32_t   texCreates2    = 0u;
        for (const auto &op : opsAfterFrame2) {
            if (op.kind == aurora::ResourceOpKind::CREATE_TEXTURE) {
                ++texCreates2;
            }
        }
        EXPECT_EQ(texCreates2, 1u);
        ASSERT_FALSE(pkt2.extensions.empty());
        EXPECT_FALSE(pkt2.extensions.front().resources.empty());

        // Frame 3: now latched -> must not create a duplicate white texture.
        source.Submit(makeSpriteFrame(3u));
        aurora::FramePacket pkt3;
        pkt3.sequence = 3u;
        EXPECT_FALSE(source.Append(pkt3, ctx).has_value());
        uint32_t texCreates3 = 0u;
        for (const auto &op : openHost->DrainPendingOps()) {
            if (op.kind == aurora::ResourceOpKind::CREATE_TEXTURE) {
                ++texCreates3;
            }
        }
        EXPECT_EQ(texCreates3, 0u);
    }

    TEST(ParticleWhiteTextureRetry, Frame1MeshEmitterUsesResolveMeshGeometryWithoutResolveMesh)
    {
        class MeshOnlyResourceSource final : public aurora::ISceneResourceSource {
        public:
            explicit MeshOnlyResourceSource(std::shared_ptr<aurora::RenderResourceHost> inHost) : host(std::move(inHost))
            {
                mesh            = host->CreateMesh(MakeCubeMesh(0.5f), Uuid::Create(), 1u);
                auto geom       = std::make_shared<aurora::CpuPickableGeometry>();
                geom->positions = {Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 0.f, 0.f}, Vector3{0.f, 1.f, 0.f}};
                geom->indices   = {0u, 1u, 2u};
                geom->subMeshes = {aurora::CpuSubMeshRange{0u, 3u, 0u, 0u}};
                geom->bounds    = AABB{Vector3{0.f, 0.f, 0.f}, Vector3{1.f, 1.f, 0.f}};
                host->PublishCpuGeometry(mesh.GetHandle(), std::move(geom));
            }

            std::shared_ptr<aurora::RenderResourceHost> GetResourceHost() const noexcept override { return host; }

            aurora::SceneResourceResult ResolveMesh(const Uuid &, const Uuid &, aurora::RendererInfo) override
            {
                resolveMeshCalls.fetch_add(1u, std::memory_order_relaxed);
                return aurora::RendererError{aurora::RendererErrorCode::UNSUPPORTED, "ResolveMesh must not be called"};
            }

            aurora::SceneMeshGeometryResult ResolveMeshGeometry(const Uuid &, aurora::RendererInfo) override
            {
                resolveMeshGeometryCalls.fetch_add(1u, std::memory_order_relaxed);
                return aurora::SceneMeshGeometryHandle{.mesh = mesh, .revision = 1u};
            }

            std::shared_ptr<aurora::RenderResourceHost> host;
            aurora::RenderMesh                          mesh;
            std::atomic<uint32_t>                       resolveMeshCalls{0u};
            std::atomic<uint32_t>                       resolveMeshGeometryCalls{0u};
        };

        auto openHost  = aurora::RenderResourceHost::Create();
        auto resources = std::make_shared<MeshOnlyResourceSource>(openHost);

        const aurora::RenderFeatureId sceneFeatId{aurora::BuiltinRenderFeatureIndex::RUNTIME_SCENE, 1u};
        const aurora::RenderFeatureId particleFeatId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("blind.particle.mesh_only");
        ParticleRenderSource          source(particleFeatId);

        const Uuid               worldId  = Uuid::Create();
        const Uuid               meshUuid = Uuid::Create();
        const aurora::ViewportId vp{0u, 1u};
        aurora::ShaderResources  shaderRes{.mode = aurora::ShaderResourceMode::DEVELOPMENT, .sources = std::make_shared<aurora::ShaderFileSystem>()};

        auto frame      = std::make_shared<ParticleRenderFrame>();
        frame->world    = worldId;
        frame->revision = 1u;
        CpuParticleSimFrame cpu;
        cpu.instanceId = Uuid::Create();
        cpu.states.push_back(ParticleState{.position = Vector3{0.f, 0.f, -5.f}, .age = 0.1f, .lifetime = 1.f, .size = 1.f});
        CompiledRenderer ren;
        ren.name = Name("mesh0");
        ren.type = ParticleRendererType::MESH;
        ren.mesh = meshUuid;
        GpuMeshRenderParams meshParams;
        meshParams.flags.x = static_cast<float>(ParticleMeshPrimitive::ASSET);
        AppendGpuParamBlock(ren.paramBlock, meshParams);
        cpu.renderers.push_back(std::move(ren));
        frame->cpuFrames.push_back(std::move(cpu));
        source.Submit(frame);

        const std::array<aurora::SceneExtensionSourceView, 1> views = {aurora::SceneExtensionSourceView{worldId, vp, Vector3{0.f, 0.f, 0.f}}};
        aurora::SceneExtensionSourceContext                   ctx{
            .scene     = sceneFeatId,
            .hostEpoch = 1u,
            .renderer  = aurora::RendererInfo{.backend = aurora::API::VULKAN},
            .resources = resources,
            .views     = views,
            .shaders   = shaderRes,
        };

        aurora::FramePacket pkt;
        pkt.sequence   = 1u;
        const auto err = source.Append(pkt, ctx);
        EXPECT_FALSE(err.has_value()) << (err ? err->message : "");
        EXPECT_EQ(resources->resolveMeshCalls.load(), 0u);
        EXPECT_GE(resources->resolveMeshGeometryCalls.load(), 1u);

        const auto *snap = aurora::FindExtensionSnapshot<ParticleFrameSnapshot>(pkt.extensions, Name("particle"));
        ASSERT_NE(snap, nullptr);
        ASSERT_EQ(snap->cpuEntries.size(), 1u);
        ASSERT_EQ(snap->cpuEntries[0].renderers.size(), 1u);
        ASSERT_NE(snap->cpuEntries[0].renderers[0].meshVertices, nullptr);
        EXPECT_FALSE(snap->cpuEntries[0].renderers[0].meshVertices->empty());
    }

} // namespace sky::particle::blind_test
