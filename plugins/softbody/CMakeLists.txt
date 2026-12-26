if (NOT SKY_BUILD_ANIMATION)
    message(FATAL_ERROR "SKY_BUILD_SOFTBODY requires SKY_BUILD_ANIMATION")
endif ()

include(${ENGINE_ROOT}/cmake/plugin_config.cmake)

add_subdirectory(core/solver)
add_subdirectory(core/authoring)
add_subdirectory(core/assets)
add_subdirectory(adaptor)
if (SKY_DEVELOP AND NOT SKY_MOBILE)
    add_subdirectory(builder)
endif ()
if (SKY_BUILD_SANDBOX)
    add_subdirectory(editor)
endif ()

sky_plugin_apply_target_dependencies(CONFIG "${CMAKE_CURRENT_LIST_DIR}/plugin.json")
