sky_add_library(TARGET PVS.Assets.Static STATIC
    SOURCES
        src/PVSAsset.cpp
        include/pvs/PVSAsset.h
    PUBLIC_INC
        include
    LINK_LIBS
        PVS.Core
        Framework
)
set_target_properties(PVS.Assets.Static PROPERTIES POSITION_INDEPENDENT_CODE ON)

sky_add_module(TARGET PVS.Metadata
    SOURCES
        module/PVSMetadataModule.cpp
    LINK_LIBS
        PVS.Assets.Static
)
