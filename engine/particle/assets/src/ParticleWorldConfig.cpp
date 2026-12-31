//
// Created on 2026/12/03.
//

#include <particle/world/ParticleComponentData.h>
#include <particle/world/ParticleWorldConfig.h>

#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <particle/ParticleTypes.h>

#include <cmath>

namespace sky::particle {
    bool ValidateParticleWorldConfig(const ParticleWorldConfig &value, std::string &error)
    {
        if (value.maxParticles == 0 || value.maxParticles > MAX_PARTICLE_CAPACITY) {
            error = "Particle maxParticles must be between 1 and 16777216";
            return false;
        }
        if (value.maxGpuParticles == 0 || value.maxGpuParticles > MAX_PARTICLE_CAPACITY) {
            error = "Particle maxGpuParticles must be between 1 and 16777216";
            return false;
        }
        if (!std::isfinite(value.lodStart) || !std::isfinite(value.lodEnd) || !std::isfinite(value.lodMinRate) ||
            !std::isfinite(value.cullDistance) || value.lodStart < 0.f || value.lodEnd < value.lodStart || value.lodMinRate < 0.f ||
            value.lodMinRate > 1.f || value.cullDistance < value.lodEnd) {
            error = "Particle distance LOD requires finite ordered distances and a rate between zero and one";
            return false;
        }
        error.clear();
        return true;
    }

    bool RegisterParticleWorldConfig(SerializationContext *context)
    {
        const ParticleWorldConfig defaults;
        const auto                reflection =
            context->Register<ParticleWorldConfig>("ParticleWorldConfig")
                .Member<&ParticleWorldConfig::maxParticles>("maxParticles")
                .Member<&ParticleWorldConfig::maxGpuParticles>("maxGpuParticles")
                .Property(static_cast<uint32_t>(CommonPropertyKey::PERSISTENCE_DEFAULT), Any(defaults.maxGpuParticles))
                .Member<&ParticleWorldConfig::simulate>("simulate")
                .Member<&ParticleWorldConfig::lodStart>("lodStart")
                .Member<&ParticleWorldConfig::lodEnd>("lodEnd")
                .Member<&ParticleWorldConfig::lodMinRate>("lodMinRate")
                .Member<&ParticleWorldConfig::cullDistance>("cullDistance")
                .VerifyAllMembersRegistered();
        if (!reflection.GetStatus())
            return false;
        if (!RegisterParticleComponentMetadata(context))
            return false;
        return WorldSubSystemRegistry::Get().RegisterPersistentSchema<ParticleWorldConfig>(Name("Particle"), &ValidateParticleWorldConfig, true);
    }
} // namespace sky::particle
