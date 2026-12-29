//
// Created on 2026/12/17.
//

#include <aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <framework/interface/IModule.h>
#include <water/adaptor/WaterFrameEvaluator.h>
#include <water/adaptor/WaterRenderSource.h>

namespace sky::water {
    class WaterRenderModule final : public IModule {
    public:
        bool Init(const StartArguments &) override
        {
            if (source)
                return false;
            const auto featureId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("aurora.water");
            if (!featureId.IsValid())
                return false;
            auto candidate = std::make_unique<WaterRenderSource>(featureId, evaluator);
            if (!aurora::SceneRenderExtensionSourceRegistry::Get()->Register(*candidate))
                return false;
            source = std::move(candidate);
            return true;
        }

        void Shutdown() override
        {
            if (!source)
                return;
            source->RequestRetire();
            aurora::SceneRenderExtensionSourceRegistry::Get()->UnRegister(*source);
            source.reset();
        }

    private:
        std::shared_ptr<WaterFrameEvaluator> evaluator = std::make_shared<WaterFrameEvaluator>();
        std::unique_ptr<WaterRenderSource>   source;
    };
} // namespace sky::water
REGISTER_MODULE_TAGGED(sky::water::WaterRenderModule)
