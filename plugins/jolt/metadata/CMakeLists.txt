sky_add_library(TARGET JoltPhysics.Metadata.Static STATIC
    SOURCES
        src/PhysicsAssets.cpp
        src/PhysicsMetadata.cpp
        src/PhysicsSubSystemConfig.cpp
        include/jolt/PhysicsAssets.h
        include/jolt/PhysicsBodyData.h
        include/jolt/PhysicsMetadata.h
        include/jolt/PhysicsSubSystemConfig.h
    PUBLIC_INC
        include
        ../shared
    LINK_LIBS
        Physics
        Framework
        JoltPhysics.AssetCodec.Static
)
set_target_properties(JoltPhysics.Metadata.Static PROPERTIES POSITION_INDEPENDENT_CODE ON)

sky_add_module(TARGET JoltPhysics.Metadata
    SOURCES
        module/JoltMetadataModule.cpp
    LINK_LIBS
        JoltPhysics.Metadata.Static
)
