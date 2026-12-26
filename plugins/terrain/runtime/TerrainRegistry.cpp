//
// Terrain feature plugin module: registers the terrain component and asset handling.
//

#include <terrain/TerrainSystem.h>
#include <terrain/components/TerrainComponent.h>

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/WorldSubSystemRegistry.h>

namespace sky::terrain {

    class TerrainModule : public IModule {
    public:
        TerrainModule()           = default;
        ~TerrainModule() override = default;

        void RegisterMeta() override
        {
            TerrainComponent::Reflect(SerializationContext::Get());
        }

        bool Init(const StartArguments &args) override
        {
            (void)args;
            auto       &registry = WorldSubSystemRegistry::Get();
            const auto schema   = registry.GetPersistentSchema(Name(TerrainSystem::NAME.data()), false);
            WorldSubSystemRegistration registration = schema ? *schema : WorldSubSystemRegistration{};
            registration.factory                    = [](World &, const Any &config) -> std::unique_ptr<IWorldSubSystem> {
                if (config) {
                    return {};
                }
                return std::make_unique<TerrainSystem>();
            };
            worldRegistered = registry.Register(Name(TerrainSystem::NAME.data()), std::move(registration));
            return worldRegistered;
        }

        void Shutdown() override
        {
            if (worldRegistered) {
                WorldSubSystemRegistry::Get().Unregister(Name(TerrainSystem::NAME.data()));
                worldRegistered = false;
            }
        }

    private:
        bool worldRegistered = false;
    };

} // namespace sky::terrain
REGISTER_MODULE_TAGGED(sky::terrain::TerrainModule)
