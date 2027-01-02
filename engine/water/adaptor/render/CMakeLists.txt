file(GLOB_RECURSE SRC_FILES src/* include/*)
sky_add_library(TARGET Water.RenderAdaptor.Static STATIC
    SOURCES ${SRC_FILES}
    PUBLIC_INC include
    LINK_LIBS Water.Render.Static Framework Aurora.WorldBridge.Interface Weather.Interface)
sky_add_module(TARGET Water.Render
    SOURCES module/WaterRenderModule.cpp
    LINK_LIBS Water.RenderAdaptor.Static)
sky_add_dependency(TARGET Water.Render DEPENDENCIES Launcher SandboxEditor)

if (SKY_BUILD_TEST)
    file(GLOB TEST_FILES test/*.cpp)
    sky_add_test(TARGET Water.RenderAdaptorTest
        SOURCES ${TEST_FILES}
        LIBS Water.RenderAdaptor.Static Water.Adaptor.Static Water.Assets.Static Content.Assets.Static Aurora.Adaptor.Static 3rdParty::googletest)
endif ()
