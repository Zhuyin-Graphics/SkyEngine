set(CURRENT_FOLDER Plugins)

file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)
file(GLOB_RECURSE TEST_FILES test/*)

sky_add_library(TARGET TerrainWater STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
    PRIVATE_INC
        src
    PUBLIC_INC
        include
    LINK_LIBS
        Terrain
        Water.Interface
        Framework
)

if (SKY_BUILD_TEST)
    sky_add_test(TARGET TerrainWaterTest
        SOURCES
            ${TEST_FILES}
        LIBS
            TerrainWater
            Terrain.Static
            Water
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:TerrainWaterTest>
        )
endif ()
