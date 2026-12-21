#include <content/assets/CurveAsset.h>
#include <framework/serialization/SerializationContext.h>
#include <gtest/gtest.h>
#include <particle/assets/ParticleEffectAsset.h>
#include <particle/editor/ParticleEditor.h>
#include <particle/world/ParticleWorldConfig.h>

int main(int argc, char **argv)
{
    testing::InitGoogleTest(&argc, argv);
    sky::curve::RegisterCurveAssets(sky::SerializationContext::Get());
    if (!sky::particle::RegisterParticleAssets(sky::SerializationContext::Get()))
        return 1;
    if (!sky::particle::RegisterParticleWorldConfig(sky::SerializationContext::Get()))
        return 1;
    sky::particle::editor::RegisterParticleCurveUiMeta();
    const int result = RUN_ALL_TESTS();
    sky::particle::editor::UnregisterParticleCurveUiMeta();
    return result;
}
