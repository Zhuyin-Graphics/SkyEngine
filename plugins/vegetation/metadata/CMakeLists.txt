sky_add_library(TARGET Vegetation.Assets.Static STATIC
    SOURCES
        src/VegetationAsset.cpp
        src/VegetationComponentData.cpp
        include/vegetation/VegetationAsset.h
        include/vegetation/VegetationComponentData.h
    PUBLIC_INC
        include
    LINK_LIBS
        Vegetation
        Framework
)
set_target_properties(Vegetation.Assets.Static PROPERTIES POSITION_INDEPENDENT_CODE ON)

sky_add_module(TARGET Vegetation.Metadata
    SOURCES
        module/VegetationMetadataModule.cpp
    LINK_LIBS
        Vegetation.Assets.Static
)
