file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)

sky_add_library(TARGET PVS.Builder.Static STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
    PRIVATE_INC
        src
    PUBLIC_INC
        include
    LINK_LIBS
        PVS.Assets.Static
        Framework
)

if (SKY_DEVELOP)
    file(GLOB_RECURSE MODULE_SRC module/*)

    sky_add_module(TARGET PVS.Builder
        SOURCES
            ${MODULE_SRC}
        LINK_LIBS
            PVS.Builder.Static
    )

    sky_add_dependency(TARGET PVS.Builder DEPENDENCIES SandboxEditor AssetTool)
endif ()
