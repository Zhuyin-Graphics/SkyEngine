include(${ENGINE_ROOT}/cmake/plugin_config.cmake)

file(GLOB_RECURSE RUNTIME_SRC_FILES runtime/src/*)
file(GLOB_RECURSE RUNTIME_INC_FILES runtime/include/*)
file(GLOB_RECURSE TEST_FILES test/*)

add_subdirectory(metadata)
add_subdirectory(navigation)

set(TERRAIN_CORE_SRC_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/src/TerrainSource.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/src/TerrainGenerator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/src/TerrainAssetBuilder.cpp
)
set(TERRAIN_CORE_INC_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include/terrain/TerrainSource.h
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include/terrain/TerrainGenerator.h
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include/terrain/TerrainAssetBuilder.h
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include/terrain/TerrainTileKey.h
)
list(REMOVE_ITEM RUNTIME_SRC_FILES ${TERRAIN_CORE_SRC_FILES})
list(REMOVE_ITEM RUNTIME_INC_FILES ${TERRAIN_CORE_INC_FILES})

# Runtime-free terrain source/generation core shared by Terrain.Static and TerrainBuilder.Static.
sky_add_library(TARGET Terrain.Core.Static STATIC
    SOURCES
        ${TERRAIN_CORE_SRC_FILES}
        ${TERRAIN_CORE_INC_FILES}
    PUBLIC_INC
        runtime/include
    LINK_LIBS
        Terrain
        Terrain.Assets.Static
        Framework
        Core
)
set_target_properties(Terrain.Core.Static PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Terrain feature implementation (field, sub-system, component, ...).
# Engine interfaces/data live in engine/terrain (target Terrain).
sky_add_library(TARGET Terrain.Static STATIC
    SOURCES
        ${RUNTIME_SRC_FILES}
        ${RUNTIME_INC_FILES}
    PRIVATE_INC
        runtime/src
    PUBLIC_INC
        runtime/include
    LINK_LIBS
        Terrain.Core.Static
        Terrain
        Terrain.Assets.Static
        NavigationTerrain
        Framework
)

sky_add_module(TARGET TerrainRender
    SOURCES
        runtime/TerrainRegistry.cpp
    LINK_LIBS
        Terrain.Static
)

if ((SKY_DEVELOP OR SKY_BUILD_TEST) AND NOT SKY_MOBILE)
    add_subdirectory(builder)
endif ()
add_subdirectory(physics)
add_subdirectory(adaptor)
add_subdirectory(water)

sky_plugin_apply_target_dependencies(CONFIG "${CMAKE_CURRENT_LIST_DIR}/plugin.json")

if (SKY_BUILD_TEST)
    set(TERRAIN_TEST_FILES ${TEST_FILES})
    set(TERRAIN_TEST_LIBS
        Terrain.Static
        Terrain
        Physics
        Navigation
        NavigationTerrain
        3rdParty::googletest
    )
    if (TARGET TerrainBuilder.Static)
        list(APPEND TERRAIN_TEST_LIBS TerrainBuilder.Static)
    endif ()
    if (TARGET VegetationTerrain OR SKY_BUILD_VEGETATION)
        list(APPEND TERRAIN_TEST_LIBS Vegetation VegetationTerrain)
    else ()
        list(REMOVE_ITEM TERRAIN_TEST_FILES "${CMAKE_CURRENT_SOURCE_DIR}/test/TerrainSurfaceProviderTest.cpp")
    endif ()
    sky_add_test(TARGET TerrainPluginTest
        SOURCES
            ${TERRAIN_TEST_FILES}
        LIBS
            ${TERRAIN_TEST_LIBS}
        WORKING_DIR
            $<TARGET_FILE_DIR:TerrainPluginTest>
        )
    if (TARGET RecastNavigation.Static AND TARGET RecastNavigation.Runtime.Static)
        sky_add_test(TARGET NavigationTerrainRecastTest
            SOURCES
                navigation/recast_test/TerrainNavRecastTest.cpp
            LIBS
                Terrain.Static
                Terrain
                Navigation
                NavigationTerrain
                RecastNavigation.Static
                RecastNavigation.Runtime.Static
                Physics
                3rdParty::googletest
            WORKING_DIR
                $<TARGET_FILE_DIR:NavigationTerrainRecastTest>
        )
    endif ()
endif ()
