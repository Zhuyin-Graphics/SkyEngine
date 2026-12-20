//
// Created on 2026/12/19.
//

#include <particle/world/ParticleCueComponent.h>

#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <particle/world/ParticleSystem.h>

namespace sky::particle {

    void ParticleCueComponent::Reflect(SerializationContext *context)
    {
        context->Register<ParticleCueMode>("ParticleCueMode")
            .Enum(ParticleCueMode::BurstAtSignal, "BurstAtSignal")
            .Enum(ParticleCueMode::StateWindowFollow, "StateWindowFollow")
            .Enum(ParticleCueMode::ToggleActorComponent, "ToggleActorComponent")
            .EnumRange(ParticleCueMode::BurstAtSignal, ParticleCueMode::END);

        context->Register<ParticleCueEntry>("ParticleCueEntry")
            .Member<&ParticleCueEntry::signalTag>("signalTag")
            .Member<&ParticleCueEntry::effect>("effect")
            .Property(static_cast<uint32_t>(CommonPropertyKey::ASSET_TYPE), Any(std::string("ParticleEffect")))
            .Member<&ParticleCueEntry::mode>("mode")
            .Member<&ParticleCueEntry::localOffset>("localOffset")
            .Member<&ParticleCueEntry::rateScale>("rateScale")
            .Member<&ParticleCueEntry::burstDuration>("burstDuration")
            .Member<&ParticleCueEntry::cooldownSeconds>("cooldownSeconds")
            .Member<&ParticleCueEntry::maxConcurrent>("maxConcurrent")
            .Member<&ParticleCueEntry::followStateTransform>("followStateTransform")
            .Member<&ParticleCueEntry::scaleRateByIntensity>("scaleRateByIntensity")
            .VerifyAllMembersRegistered();

        context->Register<ParticleCueBankData>("ParticleCueBankData")
            .Member<&ParticleCueBankData::enabled>("enabled")
            .Member<&ParticleCueBankData::listenSelf>("listenSelf")
            .Member<&ParticleCueBankData::listenParentActor>("listenParentActor")
            .Member<&ParticleCueBankData::listenActor>("listenActor")
            .Member<&ParticleCueBankData::cues>("cues")
            .VerifyAllMembersRegistered();

        context->Register<ParticleCueComponent>(kParticleCueComponentName);
        ComponentFactory::Get()->RegisterComponent<ParticleCueComponent>("Particle", {Name(ParticleSystem::NAME.data())});
    }

} // namespace sky::particle
