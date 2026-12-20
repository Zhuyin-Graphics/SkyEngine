//
// Created on 2026/11/26.
//

#include <audio/AudioAssetReflection.h>

#include <audio/AudioClipAsset.h>
#include <audio/AudioComponentData.h>
#include <core/hash/Fnv1a.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/WorldSubSystemRegistry.h>

namespace sky {

    void RegisterAudioAssetTypes(SerializationContext *context)
    {
        context->Register<AudioLoadMode>("AudioLoadMode").Enum(AudioLoadMode::InMemory, "InMemory").Enum(AudioLoadMode::Streaming, "Streaming");

        context->Register<AttenuationModel>("AttenuationModel")
            .Enum(AttenuationModel::None, "None")
            .Enum(AttenuationModel::Inverse, "Inverse")
            .Enum(AttenuationModel::Linear, "Linear")
            .Enum(AttenuationModel::Exponential, "Exponential");

        context->Register<AudioClipDesc>("AudioClipDesc")
            .Member<&AudioClipDesc::source>("source")
            .Member<&AudioClipDesc::loadMode>("loadMode")
            .Member<&AudioClipDesc::defaultBus>("defaultBus")
            .Member<&AudioClipDesc::loop>("loop")
            .Member<&AudioClipDesc::duration>("duration")
            .Member<&AudioClipDesc::channels>("channels")
            .Member<&AudioClipDesc::sampleRate>("sampleRate");

        context->Register<AudioClipData>("AudioClipData")
            .Member<&AudioClipData::desc>("desc")
            .BinLoad<&AudioClipData::Load>()
            .BinSave<&AudioClipData::Save>();

        context->Register<AudioSourceData>("AudioSourceData")
            .Member<&AudioSourceData::clip>("clip")
            .Property(static_cast<uint32_t>(CommonPropertyKey::ASSET_TYPE), Any(AssetTraits<AudioClip>::ASSET_TYPE))
            .Member<&AudioSourceData::volume>("volume")
            .Member<&AudioSourceData::pitch>("pitch")
            .Member<&AudioSourceData::loop>("loop")
            .Member<&AudioSourceData::playOnStart>("playOnStart")
            .Member<&AudioSourceData::spatialBlend>("spatialBlend")
            .Member<&AudioSourceData::minDistance>("minDistance")
            .Member<&AudioSourceData::maxDistance>("maxDistance")
            .Member<&AudioSourceData::bus>("bus");
        context->Register<AudioListenerData>("AudioListenerData").Member<&AudioListenerData::active>("active");

        context->Register<AudioCueEntry>("AudioCueEntry")
            .Member<&AudioCueEntry::signalTag>("signalTag")
            .Member<&AudioCueEntry::clip>("clip")
            .Property(static_cast<uint32_t>(CommonPropertyKey::ASSET_TYPE), Any(AssetTraits<AudioClip>::ASSET_TYPE))
            .Member<&AudioCueEntry::bus>("bus")
            .Member<&AudioCueEntry::volume>("volume")
            .Member<&AudioCueEntry::volumeVariance>("volumeVariance")
            .Member<&AudioCueEntry::pitch>("pitch")
            .Member<&AudioCueEntry::pitchVariance>("pitchVariance")
            .Member<&AudioCueEntry::loop>("loop")
            .Member<&AudioCueEntry::spatialBlend>("spatialBlend")
            .Member<&AudioCueEntry::minDistance>("minDistance")
            .Member<&AudioCueEntry::maxDistance>("maxDistance")
            .Member<&AudioCueEntry::attenuation>("attenuation")
            .Member<&AudioCueEntry::dopplerFactor>("dopplerFactor")
            .Member<&AudioCueEntry::cooldownSeconds>("cooldownSeconds")
            .Member<&AudioCueEntry::maxConcurrent>("maxConcurrent")
            .Member<&AudioCueEntry::followStateTransform>("followStateTransform")
            .Member<&AudioCueEntry::stopOnStateEnd>("stopOnStateEnd")
            .Member<&AudioCueEntry::scaleVolumeByIntensity>("scaleVolumeByIntensity")
            .VerifyAllMembersRegistered();

        context->Register<AudioCueBankData>("AudioCueBankData")
            .Member<&AudioCueBankData::enabled>("enabled")
            .Member<&AudioCueBankData::listenSelf>("listenSelf")
            .Member<&AudioCueBankData::listenParentActor>("listenParentActor")
            .Member<&AudioCueBankData::listenActor>("listenActor")
            .Member<&AudioCueBankData::cues>("cues")
            .VerifyAllMembersRegistered();

        const bool source = ComponentFactory::Get()->RegisterPersistentDataType<AudioSourceData>(kAudioSourceComponentName);
        SKY_ASSERT(source);
        const bool listener = ComponentFactory::Get()->RegisterPersistentDataType<AudioListenerData>(kAudioListenerComponentName);
        SKY_ASSERT(listener);
        const bool cueBank = ComponentFactory::Get()->RegisterPersistentDataType<AudioCueBankData>(kAudioCueBankComponentName);
        SKY_ASSERT(cueBank);
        WorldSubSystemRegistration audioSchema;
        audioSchema.validate = [](const Any &config, std::string &error) {
            if (config) {
                error = "Audio World subsystem does not accept a config payload";
                return false;
            }
            return true;
        };
        audioSchema.collectAssetReferences = [](const Any &, std::vector<AssetProductReference> &out, std::string &) {
            out.clear();
            return true;
        };
        const bool subsystem = WorldSubSystemRegistry::Get().RegisterPersistentSchema(Name("Audio"), std::move(audioSchema));
        SKY_ASSERT(subsystem);

        AssetManager::Get()->RegisterAssetHandler<AudioClip>();
    }

} // namespace sky
