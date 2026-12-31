#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <particle/world/ParticleComponent.h>
#include <particle/world/ParticleCueComponent.h>
#include <particle/world/ParticleSystem.h>

#include <memory>

namespace sky::particle {
    class ParticleWorldModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            auto *ctx = SerializationContext::Get();
            ParticleComponent::Reflect(ctx);
            ParticleCueComponent::Reflect(ctx);
        }
        bool Init(const StartArguments &) override
        {
            auto      &registry = WorldSubSystemRegistry::Get();
            const auto schema   = registry.GetPersistentSchema(Name(ParticleSystem::NAME.data()), false);
            if (registered || registry.IsRegistered(Name(ParticleSystem::NAME.data())) || !schema ||
                schema->configType != TypeInfoObj<ParticleWorldConfig>::Get()->RtInfo() || !schema->makeDefaultConfig || !schema->validate)
                return false;
            registered = registry.RegisterWithSchema<ParticleWorldConfig>(
                Name(ParticleSystem::NAME.data()),
                [](World &, const ParticleWorldConfig &cfg) -> std::unique_ptr<IWorldSubSystem> {
                    auto system = std::make_unique<ParticleSystem>();
                    if (!system->SetConfig(cfg))
                        return {};
                    return system;
                },
                &ValidateParticleWorldConfig);
            return registered;
        }
        void Shutdown() override
        {
            if (registered) {
                WorldSubSystemRegistry::Get().Unregister(Name(ParticleSystem::NAME.data()));
                registered = false;
            }
        }

    private:
        bool registered = false;
    };
} // namespace sky::particle
REGISTER_MODULE_TAGGED(sky::particle::ParticleWorldModule)
