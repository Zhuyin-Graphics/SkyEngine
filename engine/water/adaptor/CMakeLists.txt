add_library(Water.PhysicsBridge.Interface INTERFACE)
target_include_directories(Water.PhysicsBridge.Interface INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(Water.PhysicsBridge.Interface INTERFACE Physics Framework)

file(GLOB_RECURSE SRC_FILES src/* include/*)
sky_add_library(TARGET Water.Adaptor.Static STATIC
    SOURCES ${SRC_FILES}
    PUBLIC_INC include)
target_link_libraries(Water.Adaptor.Static
    PUBLIC Water.Interface Water.Assets.Static Framework Physics
    PRIVATE Water Weather.Interface)
sky_add_module(TARGET Water.World
    SOURCES module/WaterWorldModule.cpp
    LINK_LIBS Water.Adaptor.Static)
sky_add_dependency(TARGET Water.World DEPENDENCIES Launcher SandboxEditor)

if (SKY_BUILD_TEST)
    file(GLOB TEST_FILES test/*.cpp)
    sky_add_test(TARGET Water.WorldTest
        SOURCES ${TEST_FILES}
        LIBS Water.Adaptor.Static Water.Assets.Static Content.Assets.Static 3rdParty::googletest)
    sky_add_test(TARGET Water.ModuleTest
        SOURCES module_test/WaterModuleTest.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../../aurora/rhi/test/main.cpp
        LIBS Water.Interface Framework Aurora.Adaptor.Static 3rdParty::googletest)
    add_dependencies(Water.ModuleTest Water.Metadata Water.World Water.Render Aurora.Render Aurora.Metadata)
    if (SKY_BUILD_WEATHER)
        target_link_libraries(Water.ModuleTest Weather.Interface)
        target_compile_definitions(Water.ModuleTest PRIVATE WATER_TEST_WEATHER=1)
        add_dependencies(Water.ModuleTest Weather.Metadata Weather.World)
    endif ()
endif ()
