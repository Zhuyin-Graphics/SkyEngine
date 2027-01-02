file(GLOB_RECURSE SRC_FILES src/* include/*)
sky_add_library(TARGET Water.Editor.Static STATIC
    SOURCES ${SRC_FILES}
    PUBLIC_INC include
    LINK_LIBS Water.Interface EditorCore Framework)
set_target_properties(Water.Editor.Static PROPERTIES POSITION_INDEPENDENT_CODE ON)

sky_add_module(TARGET Water.Editor
    SOURCES module/WaterEditorModule.cpp
    LINK_LIBS Water.Editor.Static)
sky_add_dependency(TARGET Water.Editor DEPENDENCIES SandboxEditor)

if (SKY_BUILD_TEST)
    sky_add_test(TARGET Water.EditorTest
        SOURCES test/main.cpp test/WaterEditorTest.cpp test/WaterAnomalyEditorTest.cpp
        LIBS Water.Editor.Static Water.RenderAdaptor.Static Water.Adaptor.Static Water.Assets.Static Aurora.Assets.Static Content.Assets.Static 3rdParty::googletest)
endif ()
