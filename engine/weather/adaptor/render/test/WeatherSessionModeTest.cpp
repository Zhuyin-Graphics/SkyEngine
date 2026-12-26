#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/file/FileSystem.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <weather/adaptor/EnvironmentComponent.h>
#include <weather/adaptor/EnvironmentRenderSource.h>

#include <array>
#include <cstdint>
#include <memory>

namespace sky::weather::blind_test {
    namespace {

        // Minimal read-only filesystem stub for ShaderResources::products identity checks.
        class NullFileSystem final : public IFileSystem {
        public:
            bool    FileExist(const FilePath &) const override { return false; }
            FilePtr OpenFile(const FilePath &) override { return {}; }
            FilePtr CreateOrOpenFile(const FilePath &) override { return {}; }
        };

    } // namespace

    TEST(WeatherSessionModeCheck, ModeSwitchWithinSameHostEpochDetectedAndNewEpochAccepted)
    {
        const aurora::RenderFeatureId sceneFeatId{aurora::BuiltinRenderFeatureIndex::RUNTIME_SCENE, 1u};
        const aurora::RenderFeatureId weatherFeatId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("blind.weather.mode_check");
        EnvironmentRenderSource       source(weatherFeatId);

        const auto               shaderFs   = std::make_shared<aurora::ShaderFileSystem>();
        const FileSystemPtr      productsFs(new NullFileSystem());
        const Uuid               worldId = Uuid::Create();
        const aurora::ViewportId vp{0u, 1u};

        // Attach a valid EnvironmentComponent to worldId so EnvironmentRenderSource evaluates and registers the session.
        EnvironmentComponent envComp;
        ASSERT_TRUE(EnvironmentRegistry::Get()->Attach(worldId, envComp));
        struct ScopedEnvDetach final {
            Uuid                  world;
            EnvironmentComponent &comp;
            ~ScopedEnvDetach() { EnvironmentRegistry::Get()->Detach(world, comp); }
        } envDetachGuard{worldId, envComp};

        const std::array<aurora::SceneExtensionSourceView, 1> views = {aurora::SceneExtensionSourceView{worldId, vp, Vector3{0.f, 0.f, 0.f}}};

        auto makeCtx = [&](uint64_t hostEpoch, aurora::ShaderResourceMode mode) {
            aurora::ShaderResources sr;
            sr.mode     = mode;
            sr.sources  = shaderFs;
            sr.products = productsFs;
            return aurora::SceneExtensionSourceContext{
                .scene     = sceneFeatId,
                .hostEpoch = hostEpoch,
                .renderer  = aurora::RendererInfo{.backend = aurora::API::VULKAN},
                .resources = nullptr,
                .views     = views,
                .shaders   = sr,
            };
        };

        // Call 1 (hostEpoch=1, DEVELOPMENT): initializes session and registers EnvironmentRenderFeature.
        {
            aurora::FramePacket pkt;
            pkt.sequence   = 1u;
            const auto err = source.Append(pkt, makeCtx(1u, aurora::ShaderResourceMode::DEVELOPMENT));
            EXPECT_FALSE(err.has_value()) << (err ? err->message : "");
            EXPECT_FALSE(pkt.featureCommands.empty());
        }

        // Call 2 (identical hostEpoch=1, DEVELOPMENT): consistent session -> succeeds with no re-registration.
        {
            aurora::FramePacket pkt;
            pkt.sequence   = 2u;
            const auto err = source.Append(pkt, makeCtx(1u, aurora::ShaderResourceMode::DEVELOPMENT));
            EXPECT_FALSE(err.has_value()) << (err ? err->message : "");
            EXPECT_TRUE(pkt.featureCommands.empty());
        }

        // Call 3 (same hostEpoch=1, same sources/products/localCache, only mode changed to PRODUCTS): must detect.
        {
            aurora::FramePacket pkt;
            pkt.sequence   = 3u;
            const auto err = source.Append(pkt, makeCtx(1u, aurora::ShaderResourceMode::PRODUCTS));
            EXPECT_TRUE(err.has_value());
        }

        // Call 4 (new hostEpoch=2, mode=PRODUCTS): valid session transition -> succeeds & re-registers.
        {
            aurora::FramePacket pkt;
            pkt.sequence   = 4u;
            const auto err = source.Append(pkt, makeCtx(2u, aurora::ShaderResourceMode::PRODUCTS));
            EXPECT_FALSE(err.has_value()) << (err ? err->message : "");
            EXPECT_FALSE(pkt.featureCommands.empty());
        }

        // Call 5 (same hostEpoch=2, mode=PRODUCTS): consistent -> succeeds without duplicate registration.
        {
            aurora::FramePacket pkt;
            pkt.sequence   = 5u;
            const auto err = source.Append(pkt, makeCtx(2u, aurora::ShaderResourceMode::PRODUCTS));
            EXPECT_FALSE(err.has_value()) << (err ? err->message : "");
            EXPECT_TRUE(pkt.featureCommands.empty());
        }

        // Call 6 (same hostEpoch=2, flip mode back to DEVELOPMENT): must detect inconsistency again.
        {
            aurora::FramePacket pkt;
            pkt.sequence   = 6u;
            const auto err = source.Append(pkt, makeCtx(2u, aurora::ShaderResourceMode::DEVELOPMENT));
            EXPECT_TRUE(err.has_value());
        }
    }

} // namespace sky::weather::blind_test
