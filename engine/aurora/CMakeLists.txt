set(CURRENT_FOLDER Engine/Aurora/RHI)
add_subdirectory(rhi)

set(CURRENT_FOLDER Engine/Aurora/Core)
add_subdirectory(core)

set(CURRENT_FOLDER Engine/Aurora/Shader)
add_subdirectory(shader)

set(CURRENT_FOLDER Engine/Aurora/Pipeline)
add_subdirectory(pipeline)

set(CURRENT_FOLDER Engine/Aurora/Adaptor)
add_subdirectory(world_bridge)
add_subdirectory(adaptor)

set(CURRENT_FOLDER Engine/Aurora/Runtime)
add_subdirectory(runtime)

if ((SKY_DEVELOP) AND ((${CMAKE_SYSTEM_NAME} STREQUAL "Darwin") OR (${CMAKE_SYSTEM_NAME} STREQUAL "Windows") OR (${CMAKE_SYSTEM_NAME} STREQUAL "Linux")))
    set(CURRENT_FOLDER Engine/Aurora/Cook)
    add_subdirectory(cook)
endif ()

if (SKY_BUILD_TEST)
    set(CURRENT_FOLDER Engine/Aurora/Tests)
    add_subdirectory(core/test/renderer)
endif ()
