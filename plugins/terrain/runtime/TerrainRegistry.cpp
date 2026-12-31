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
            worldRegistered = WorldSubSystemRegistry::Get().RegisterConfiglessWithSchema(
                Name(TerrainSystem::NAME.data()), [](World &) -> std::unique_ptr<IWorldSubSystem> { return std::make_unique<TerrainSystem>(); });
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
