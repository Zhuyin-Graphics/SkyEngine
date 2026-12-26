//
// Created on 2026/12/23.
//

#include <terrain/TerrainComponentData.h>

#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <terrain/TerrainAsset.h>

namespace sky::terrain {

    TerrainMeta TerrainComponentData::ToMeta() const
    {
        TerrainMeta meta;
        meta.tileSize = tileSize;
        meta.resolution = resolution;
        TerrainHeightFormat parsedFormat = TerrainHeightFormat::R16_UNORM;
        (void)TryParseTerrainHeightFormat(heightFormat, parsedFormat);
        meta.heightFormat = parsedFormat;
        meta.heightScale  = heightScale;
        meta.heightOffset = heightOffset;
        meta.tileCountX   = tileCountX;
        meta.tileCountY   = tileCountY;
        meta.layerCount   = layerCount;
        meta.lodCount     = lodCount > 0 ? lodCount : 1u;
        meta.origin       = Vector3(originX, originY, originZ);
        return meta;
    }

    void TerrainComponentData::Reflect(SerializationContext *context)
    {
        context->Register<TerrainComponentData>("TerrainComponentData")
            .Member<&TerrainComponentData::tileSize>("tileSize")
            .Member<&TerrainComponentData::resolution>("resolution")
            .Member<&TerrainComponentData::heightFormat>("heightFormat")
            .Member<&TerrainComponentData::heightScale>("heightScale")
            .Member<&TerrainComponentData::heightOffset>("heightOffset")
            .Member<&TerrainComponentData::tileCountX>("tileCountX")
            .Member<&TerrainComponentData::tileCountY>("tileCountY")
            .Member<&TerrainComponentData::layerCount>("layerCount")
            .Member<&TerrainComponentData::lodCount>("lodCount")
            .Member<&TerrainComponentData::originX>("originX")
            .Member<&TerrainComponentData::originY>("originY")
            .Member<&TerrainComponentData::originZ>("originZ")
            .Member<&TerrainComponentData::terrainAsset>("terrainAsset")
            .Member<&TerrainComponentData::material>("material")
            .Member<&TerrainComponentData::loadRadius>("loadRadius")
            .Member<&TerrainComponentData::unloadRadius>("unloadRadius")
            .Member<&TerrainComponentData::loadBudget>("loadBudget")
            .Member<&TerrainComponentData::generateSeed>("generateSeed")
            .Member<&TerrainComponentData::generationEnabled>("generationEnabled");
    }

    void RegisterTerrainMetadata(SerializationContext *context)
    {
        TerrainComponentData::Reflect(context);
        const bool registered = ComponentFactory::Get()->RegisterPersistentDataType<TerrainComponentData>(kTerrainComponentName);
        SKY_ASSERT(registered);
        (void)registered;

        const bool subRegistered = WorldSubSystemRegistry::Get().RegisterConfiglessPersistentSchema(Name("Terrain"));
        SKY_ASSERT(subRegistered);
        (void)subRegistered;

        RegisterTerrainAssetType();
    }

} // namespace sky::terrain
