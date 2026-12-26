//
// Created on 2026/12/23.
//

#include <vegetation/VegetationComponentData.h>

#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <vegetation/VegetationAsset.h>

namespace sky::vegetation {

    void VegetationComponentData::Reflect(SerializationContext *context)
    {
        context->Register<VegetationComponentData>("VegetationComponentData")
            .Member<&VegetationComponentData::vegetationAsset>("vegetationAsset")
            .Member<&VegetationComponentData::seed>("seed")
            .Member<&VegetationComponentData::pointsPerSquareMeter>("pointsPerSquareMeter")
            .Member<&VegetationComponentData::loadRadius>("loadRadius")
            .Member<&VegetationComponentData::unloadRadius>("unloadRadius")
            .Member<&VegetationComponentData::loadBudget>("loadBudget");
    }

    void RegisterVegetationMetadata(SerializationContext *context)
    {
        VegetationComponentData::Reflect(context);
        const bool registered = ComponentFactory::Get()->RegisterPersistentDataType<VegetationComponentData>(kVegetationComponentName);
        SKY_ASSERT(registered);
        (void)registered;

        const bool subRegistered = WorldSubSystemRegistry::Get().RegisterConfiglessPersistentSchema(Name("Vegetation"));
        SKY_ASSERT(subRegistered);
        (void)subRegistered;

        RegisterVegetationAssetType();
    }

} // namespace sky::vegetation
