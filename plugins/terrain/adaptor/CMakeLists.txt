set(CURRENT_FOLDER Plugins)

file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/* decl/*)
file(GLOB_RECURSE TEST_FILES test/*)

# Aurora render adaptor for Terrain: clipmap geometry, per-LOD GPU height/splat atlases,
# GPU-driven compute culling + indirect draw, CPU fallback, and legacy chunk mesh bridge.
sky_add_library(TARGET Terrain.Adaptor STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
    PRIVATE_INC
        src
        decl
    PUBLIC_INC
        include
    LINK_LIBS
        Terrain
        Framework
        Aurora.Core.Static
        Aurora.Adaptor.Static
        Aurora.ShaderCompiler.Static
)

sky_add_module(TARGET Terrain.AuroraRender
    SOURCES
        module/TerrainRenderModule.cpp
    LINK_LIBS
        Terrain.Adaptor
)

if (SKY_BUILD_TEST)
    sky_add_test(TARGET TerrainAdaptorTest
        SOURCES
            ${TEST_FILES}
        INCS
            decl
        LIBS
            Terrain.Adaptor
            Terrain.Static
            Terrain
            Aurora.Core.Static
            Aurora.Adaptor.Static
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:TerrainAdaptorTest>
    )

    sky_add_test(TARGET Terrain.ModuleTest
        SOURCES
            module_test/TerrainRenderModuleTest.cpp
        LIBS
            Terrain
            Framework
            Aurora.Adaptor.Static
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:Terrain.ModuleTest>
    )
    add_dependencies(Terrain.ModuleTest Terrain.AuroraRender)
    target_compile_definitions(Terrain.ModuleTest PRIVATE
        TERRAIN_RENDER_MODULE_PATH="$<TARGET_FILE:Terrain.AuroraRender>"
    )

    if (WIN32)
        sky_add_test(TARGET Terrain.NativeTest
            SOURCES
                native_test/TerrainNativeDemoTest.cpp
            INCS
                decl
                ${PROJECT_SOURCE_DIR}/engine/aurora/core/test
                ${PROJECT_SOURCE_DIR}/engine/aurora/core/test/renderer
            LIBS
                Terrain.Adaptor
                Terrain.Static
                Terrain
                Aurora.Pipeline.Static
                Aurora.Adaptor.Static
                Aurora.ShaderCompiler.Static
                3rdParty::googletest
            WORKING_DIR
                $<TARGET_FILE_DIR:Terrain.NativeTest>
            LABELS gpu
        )
        target_compile_definitions(Terrain.NativeTest PRIVATE
            TERRAIN_TEST_BUNDLE="$<TARGET_FILE_DIR:Terrain.NativeTest>"
        )
        add_dependencies(Terrain.NativeTest Aurora.Vulkan Aurora.DX12)
        sky_set_dependency(TARGET Terrain.NativeTest)
    endif ()
endif ()
