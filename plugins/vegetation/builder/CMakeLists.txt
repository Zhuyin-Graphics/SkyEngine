file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)

sky_add_library(TARGET VegetationBuilder.Static STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
    PRIVATE_INC
        src
    PUBLIC_INC
        include
    LINK_LIBS
        Vegetation.Assets.Static
        Framework
)

if (SKY_DEVELOP)
    file(GLOB_RECURSE MODULE_SRC module/*)

    sky_add_module(TARGET SkyVegetation.Builder
        SOURCES
            ${MODULE_SRC}
        LINK_LIBS
            VegetationBuilder.Static
    )

    sky_add_dependency(TARGET SkyVegetation.Builder DEPENDENCIES SandboxEditor AssetTool)
endif ()

if (SKY_BUILD_TEST)
    sky_add_test(TARGET Vegetation.BuilderTest
        SOURCES
            test/VegetationBuilderTest.cpp
            test/VegetationSourceCodecBlindTest.cpp
        LIBS
            VegetationBuilder.Static
            Vegetation.Assets.Static
            Framework
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:Vegetation.BuilderTest>
    )
endif ()
