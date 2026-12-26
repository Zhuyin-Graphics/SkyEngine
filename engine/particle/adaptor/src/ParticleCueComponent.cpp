//
// Created on 2026/12/19.
//

#include <particle/world/ParticleCueComponent.h>

#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <particle/world/ParticleSystem.h>

namespace sky::particle {

    void ParticleCueComponent::Reflect(SerializationContext *context)
    {
        context->Register<ParticleCueComponent>(kParticleCueComponentName);
        ComponentFactory::Get()->RegisterComponent<ParticleCueComponent>("Particle", {Name(ParticleSystem::NAME.data())});
    }

} // namespace sky::particle
