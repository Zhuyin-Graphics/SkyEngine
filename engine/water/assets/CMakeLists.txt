file(GLOB_RECURSE SRC_FILES src/* include/*)
sky_add_library(TARGET Water.Assets.Static STATIC
    SOURCES ${SRC_FILES}
    PUBLIC_INC include
    LINK_LIBS Water.Interface Framework)
sky_add_module(TARGET Water.Metadata
    SOURCES module/WaterMetadataModule.cpp
    LINK_LIBS Water.Assets.Static)
sky_add_dependency(TARGET Water.Metadata DEPENDENCIES Launcher SandboxEditor AssetTool)

if (SKY_BUILD_TEST)
    file(GLOB TEST_FILES test/*.cpp)
    sky_add_test(TARGET Water.AssetsTest
        SOURCES ${TEST_FILES}
        LIBS Water.Assets.Static 3rdParty::googletest)
endif ()
