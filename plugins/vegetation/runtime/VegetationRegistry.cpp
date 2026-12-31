//
// Vegetation feature plugin module: registers the vegetation component and asset handling.
//

#include <vegetation/VegetationSystem.h>
#include <vegetation/components/VegetationComponent.h>

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/WorldSubSystemRegistry.h>

namespace sky::vegetation {

    class VegetationModule : public IModule {
    public:
        VegetationModule()           = default;
        ~VegetationModule() override = default;

        void RegisterMeta() override
        {
            VegetationComponent::Reflect(SerializationContext::Get());
        }

        bool Init(const StartArguments &args) override
        {
            (void)args;
            worldRegistered = WorldSubSystemRegistry::Get().RegisterConfiglessWithSchema(
                Name(VegetationSystem::NAME.data()),
                [](World &) -> std::unique_ptr<IWorldSubSystem> { return std::make_unique<VegetationSystem>(); });
            return worldRegistered;
        }

        void Shutdown() override
        {
            if (worldRegistered) {
                WorldSubSystemRegistry::Get().Unregister(Name(VegetationSystem::NAME.data()));
                worldRegistered = false;
            }
        }

    private:
        bool worldRegistered = false;
    };

} // namespace sky::vegetation
REGISTER_MODULE_TAGGED(sky::vegetation::VegetationModule)
