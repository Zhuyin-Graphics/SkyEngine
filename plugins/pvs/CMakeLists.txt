include(${ENGINE_ROOT}/cmake/plugin_config.cmake)

file(GLOB_RECURSE CORE_SRC_FILES runtime/core/src/*)
file(GLOB_RECURSE CORE_INC_FILES runtime/core/include/*)
file(GLOB_RECURSE TEST_FILES test/*)

# PVS is a platform-neutral visibility core, SPVS v1 asset, and offline builder.
sky_add_library(TARGET PVS.Core STATIC
    SOURCES
        ${CORE_SRC_FILES}
        ${CORE_INC_FILES}
    PRIVATE_INC
        runtime/core/src
    PUBLIC_INC
        runtime/core/include
    LINK_LIBS
        Core
        Framework
)
set_target_properties(PVS.Core PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_subdirectory(metadata)

if ((SKY_DEVELOP OR SKY_BUILD_TEST) AND NOT SKY_MOBILE)
    add_subdirectory(builder)
endif ()

sky_plugin_apply_target_dependencies(CONFIG "${CMAKE_CURRENT_LIST_DIR}/plugin.json")

if (SKY_BUILD_TEST)
    set(PVS_TEST_LIBS
        PVS.Core
        PVS.Assets.Static
        3rdParty::googletest
    )
    if (TARGET PVS.Builder.Static)
        list(APPEND PVS_TEST_LIBS PVS.Builder.Static)
    endif ()
    sky_add_test(TARGET PVSTest
        SOURCES
            ${TEST_FILES}
        LIBS
            ${PVS_TEST_LIBS}
    )
    if (TARGET PVS.Builder.Static)
        target_compile_definitions(PVSTest PRIVATE SKY_HAS_PVS_BUILDER=1)
    endif ()
endif ()
