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
            auto       &registry = WorldSubSystemRegistry::Get();
            const auto schema   = registry.GetPersistentSchema(Name(VegetationSystem::NAME.data()), false);
            WorldSubSystemRegistration registration = schema ? *schema : WorldSubSystemRegistration{};
            registration.factory                    = [](World &, const Any &config) -> std::unique_ptr<IWorldSubSystem> {
                if (config) {
                    return {};
                }
                return std::make_unique<VegetationSystem>();
            };
            worldRegistered = registry.Register(Name(VegetationSystem::NAME.data()), std::move(registration));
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
