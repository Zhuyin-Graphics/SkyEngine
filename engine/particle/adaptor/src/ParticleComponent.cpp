#include <particle/world/ParticleComponent.h>

#include <framework/world/ComponentFactory.h>
#include <particle/world/ParticleSystem.h>

namespace sky::particle {
    void ParticleComponent::Reflect(SerializationContext *context)
    {
        context->Register<ParticleComponent>(kParticleComponentName);
        ComponentFactory::Get()->RegisterComponent<ParticleComponent>("Particle", {Name(ParticleSystem::NAME.data())});
    }
} // namespace sky::particle
