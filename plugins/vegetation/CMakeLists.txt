set(CURRENT_FOLDER Plugins)

include(${ENGINE_ROOT}/cmake/plugin_config.cmake)

file(GLOB_RECURSE RUNTIME_SRC_FILES runtime/src/*)
file(GLOB_RECURSE RUNTIME_INC_FILES runtime/include/*)
file(GLOB_RECURSE TEST_FILES test/*)

add_subdirectory(metadata)

# Vegetation feature implementation (placement, sub-system, component, ...).
# Engine interfaces/data live in engine/vegetation (target Vegetation).
sky_add_library(TARGET Vegetation.Static STATIC
    SOURCES
        ${RUNTIME_SRC_FILES}
        ${RUNTIME_INC_FILES}
    PRIVATE_INC
        runtime/src
    PUBLIC_INC
        runtime/include
    LINK_LIBS
        Vegetation
        Vegetation.Assets.Static
        Framework
)

sky_add_module(TARGET VegetationRender
    SOURCES
        runtime/VegetationRegistry.cpp
    LINK_LIBS
        Vegetation.Static
)

if ((SKY_DEVELOP OR SKY_BUILD_TEST) AND NOT SKY_MOBILE)
    add_subdirectory(builder)
endif ()
add_subdirectory(terrain)
add_subdirectory(adaptor)

sky_plugin_apply_target_dependencies(CONFIG "${CMAKE_CURRENT_LIST_DIR}/plugin.json")

if (SKY_BUILD_TEST)
    set(VEGETATION_TEST_LIBS
        Vegetation.Static
        Vegetation
        VegetationTerrain
        Terrain
        Physics
        3rdParty::googletest
    )
    if (TARGET Terrain.Static)
        list(APPEND VEGETATION_TEST_LIBS Terrain.Static)
    endif ()
    sky_add_test(TARGET VegetationPluginTest
        SOURCES
            ${TEST_FILES}
        LIBS
            ${VEGETATION_TEST_LIBS}
        WORKING_DIR
            $<TARGET_FILE_DIR:VegetationPluginTest>
        )
endif ()
