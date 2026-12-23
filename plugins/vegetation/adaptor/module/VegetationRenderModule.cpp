//
// Created on 2026/12/22.
//

#include <aurora/adaptor/renderer/RenderContributorRegistry.h>
#include <aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h>
#include <framework/interface/IModule.h>
#include <vegetation/VegetationRenderAdaptor.h>
#include <vegetation/adaptor/VegetationRenderFeature.h>

#include <memory>

namespace sky::vegetation {

    class VegetationAuroraRenderModule final : public IModule {
    public:
        VegetationAuroraRenderModule()           = default;
        ~VegetationAuroraRenderModule() override = default;

        bool Init(const StartArguments &) override
        {
            if (source) {
                return false;
            }
            const auto featureId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("aurora.vegetation");
            if (!featureId.IsValid()) {
                return false;
            }
            auto candidate = std::make_shared<VegetationRenderSource>(featureId);
            if (!aurora::SceneRenderExtensionSourceRegistry::Get()->Register(*candidate)) {
                return false;
            }
            source = std::move(candidate);
            VegetationRenderFactory::Get()->Register(std::make_shared<AuroraSceneVegetationRenderFactory>(source));
            return true;
        }

        void Shutdown() override
        {
            if (!source) {
                return;
            }
            VegetationRenderFactory::Get()->UnRegister();
            source->RequestRetire();
            aurora::SceneRenderExtensionSourceRegistry::Get()->UnRegister(*source);
            source.reset();
        }

    private:
        std::shared_ptr<VegetationRenderSource> source;
    };

} // namespace sky::vegetation

REGISTER_MODULE_TAGGED(sky::vegetation::VegetationAuroraRenderModule)
