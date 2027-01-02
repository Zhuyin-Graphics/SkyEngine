sky_add_library(TARGET SoftBody.Assets.Static STATIC
    SOURCES
        src/SoftBodyAsset.cpp
        include/softbody/assets/SoftBodyAsset.h
        include/softbody/assets/SoftBodyComponentData.h
    PUBLIC_INC include
    LINK_LIBS Physics.SoftBody.Interface Framework
)
if (SKY_DEVELOP OR SKY_BUILD_TEST OR SKY_BUILD_SANDBOX)
    sky_add_library(TARGET SoftBody.Recipe.Static STATIC
        SOURCES
            src/SoftBodyRecipe.cpp
            include/softbody/assets/SoftBodyRecipe.h
        PUBLIC_INC include
        LINK_LIBS SoftBody.Assets.Static SoftBody.Authoring.Static Framework
    )
endif ()
sky_add_module(TARGET SoftBody.Assets
    SOURCES module/SoftBodyAssetsModule.cpp
    LINK_LIBS SoftBody.Assets.Static
)
if (SKY_BUILD_TEST)
    file(GLOB SOFTBODY_ASSET_TESTS test/*.cpp)
    sky_add_test(TARGET SoftBody.AssetsTest SOURCES ${SOFTBODY_ASSET_TESTS}
        LIBS SoftBody.Assets.Static SoftBody.Recipe.Static 3rdParty::googletest)
endif ()
