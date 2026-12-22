set(CURRENT_FOLDER Plugins)

file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)
file(GLOB_RECURSE TEST_FILES test/*)

sky_add_library(TARGET JoltWater STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
    PRIVATE_INC
        src
    PUBLIC_INC
        include
    LINK_LIBS
        JoltPhysics.Adaptor.Static
        Water.PhysicsBridge.Interface
)

if (SKY_BUILD_TEST)
    sky_add_test(TARGET JoltWaterTest
        SOURCES
            ${TEST_FILES}
        INCS ../adaptor/src/backend ../adaptor/src/assets ../shared
        LIBS
            JoltWater
            Water.Adaptor.Static
            Water.Assets.Static
            Content.Assets.Static
            3rdParty::jolt
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:JoltWaterTest>
        )
    if (TARGET Content.Editor.Documents AND TARGET Aurora.Adaptor.Static AND TARGET Weather.RenderAdaptor.Static AND TARGET Weather.Adaptor.Static AND TARGET Weather.Assets.Static)
        target_link_libraries(JoltWaterTest Content.Editor.Documents Aurora.Adaptor.Static Weather.RenderAdaptor.Static Weather.Adaptor.Static Weather.Assets.Static)
        target_compile_definitions(JoltWaterTest PRIVATE JOLT_WATER_TEST_SHOWCASE=1)
    endif ()
endif ()
