//
// Created on 2026/12/21.
//

#include <aurora/adaptor/renderer/RenderContributorRegistry.h>
#include <aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h>
#include <framework/interface/IModule.h>
#include <framework/interface/Interface.h>
#include <terrain/TerrainRenderSink.h>
#include <terrain/adaptor/TerrainRenderFeature.h>

#include <memory>

namespace sky::terrain {

    class TerrainAuroraRenderModule final : public IModule {
    public:
        TerrainAuroraRenderModule()           = default;
        ~TerrainAuroraRenderModule() override = default;

        bool Init(const StartArguments &) override
        {
            if (source || Interface<ITerrainRenderSink>::Get()->GetApi() != nullptr) {
                return false;
            }
            const auto featureId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("aurora.terrain");
            if (!featureId.IsValid()) {
                return false;
            }
            auto candidate = std::make_unique<TerrainRenderSource>(featureId);
            if (!aurora::SceneRenderExtensionSourceRegistry::Get()->Register(*candidate)) {
                return false;
            }
            source = std::move(candidate);
            Interface<ITerrainRenderSink>::Get()->Register(*source);
            return true;
        }

        void Shutdown() override
        {
            if (!source) {
                return;
            }
            auto *sink = Interface<ITerrainRenderSink>::Get();
            if (sink->GetApi() == source.get()) {
                sink->UnRegister();
            }
            source->RequestRetire();
            aurora::SceneRenderExtensionSourceRegistry::Get()->UnRegister(*source);
            source.reset();
        }

    private:
        std::unique_ptr<TerrainRenderSource> source;
    };

} // namespace sky::terrain
REGISTER_MODULE_TAGGED(sky::terrain::TerrainAuroraRenderModule)
