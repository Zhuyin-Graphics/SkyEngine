sky_add_library(TARGET Terrain.Assets.Static STATIC
    SOURCES
        src/TerrainAsset.cpp
        src/TerrainComponentData.cpp
        include/terrain/TerrainAsset.h
        include/terrain/TerrainComponentData.h
    PUBLIC_INC
        include
    LINK_LIBS
        Terrain
        Framework
)
set_target_properties(Terrain.Assets.Static PROPERTIES POSITION_INDEPENDENT_CODE ON)

sky_add_module(TARGET Terrain.Metadata
    SOURCES
        module/TerrainMetadataModule.cpp
    LINK_LIBS
        Terrain.Assets.Static
)
