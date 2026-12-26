//
// Created on 2026/12/23.
//

#include <particle/world/ParticleComponentData.h>

#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>

namespace sky::particle {

    bool RegisterParticleComponentMetadata(SerializationContext *context)
    {
        if (context == nullptr) {
            return false;
        }

        const ParticleComponentData defaults;
        const auto                  compReflection =
            context->Register<ParticleComponentData>("ParticleComponentData")
                .Member<&ParticleComponentData::effect>("effect")
                .Member<&ParticleComponentData::autoplay>("autoplay")
                .Member<&ParticleComponentData::visible>("visible")
                .Member<&ParticleComponentData::rateScale>("rateScale")
                .Member<&ParticleComponentData::budget>("budget")
                .Member<&ParticleComponentData::cameraRelative>("cameraRelative")
                .Property(static_cast<uint32_t>(CommonPropertyKey::PERSISTENCE_DEFAULT), Any(defaults.cameraRelative))
                .Member<&ParticleComponentData::cameraOffset>("cameraOffset")
                .Property(static_cast<uint32_t>(CommonPropertyKey::PERSISTENCE_DEFAULT), Any(defaults.cameraOffset))
                .Member<&ParticleComponentData::userParamOverrides>("userParamOverrides")
                .Property(static_cast<uint32_t>(CommonPropertyKey::PERSISTENCE_DEFAULT), Any(defaults.userParamOverrides))
                .VerifyAllMembersRegistered();
        if (!compReflection.GetStatus()) {
            return false;
        }

        context->Register<ParticleCueMode>("ParticleCueMode")
            .Enum(ParticleCueMode::BurstAtSignal, "BurstAtSignal")
            .Enum(ParticleCueMode::StateWindowFollow, "StateWindowFollow")
            .Enum(ParticleCueMode::ToggleActorComponent, "ToggleActorComponent")
            .EnumRange(ParticleCueMode::BurstAtSignal, ParticleCueMode::END);

        const auto cueEntryReflection =
            context->Register<ParticleCueEntry>("ParticleCueEntry")
                .Member<&ParticleCueEntry::signalTag>("signalTag")
                .Member<&ParticleCueEntry::effect>("effect")
                .Member<&ParticleCueEntry::mode>("mode")
                .Member<&ParticleCueEntry::localOffset>("localOffset")
                .Member<&ParticleCueEntry::rateScale>("rateScale")
                .Member<&ParticleCueEntry::burstDuration>("burstDuration")
                .Member<&ParticleCueEntry::cooldownSeconds>("cooldownSeconds")
                .Member<&ParticleCueEntry::maxConcurrent>("maxConcurrent")
                .Member<&ParticleCueEntry::followStateTransform>("followStateTransform")
                .Member<&ParticleCueEntry::scaleRateByIntensity>("scaleRateByIntensity")
                .VerifyAllMembersRegistered();
        if (!cueEntryReflection.GetStatus()) {
            return false;
        }

        const auto cueBankReflection =
            context->Register<ParticleCueBankData>("ParticleCueBankData")
                .Member<&ParticleCueBankData::enabled>("enabled")
                .Member<&ParticleCueBankData::listenSelf>("listenSelf")
                .Member<&ParticleCueBankData::listenParentActor>("listenParentActor")
                .Member<&ParticleCueBankData::listenActor>("listenActor")
                .Member<&ParticleCueBankData::cues>("cues")
                .VerifyAllMembersRegistered();
        if (!cueBankReflection.GetStatus()) {
            return false;
        }

        auto      *factory        = ComponentFactory::Get();
        const bool particleSchema = factory->RegisterPersistentDataType<ParticleComponentData>(kParticleComponentName);
        const bool cueSchema      = factory->RegisterPersistentDataType<ParticleCueBankData>(kParticleCueComponentName);
        return particleSchema && cueSchema;
    }

} // namespace sky::particle
