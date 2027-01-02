file(GLOB_RECURSE TEST_FILES test/*)

# Pure L2/L3 terrain render feature (zero Framework or Aurora.Adaptor.Static dependency).
sky_add_library(TARGET Terrain.RenderFeature.Static STATIC
    SOURCES
        src/TerrainAtlasManager.cpp
        src/TerrainClipmap.cpp
        src/TerrainRenderFeature.cpp
        include/terrain/adaptor/TerrainAtlasManager.h
        include/terrain/adaptor/TerrainClipmap.h
        include/terrain/adaptor/TerrainRenderFeature.h
        decl/TerrainCullPass.h
        decl/TerrainPass.h
    PRIVATE_INC
        src
        decl
    PUBLIC_INC
        include
    LINK_LIBS
        Terrain
        Aurora.Core.Static
        Aurora.Pipeline.Static
)

# World-reading TerrainRenderSource consuming Aurora.WorldBridge.Interface (zero Aurora.Adaptor.Static).
sky_add_library(TARGET Terrain.Adaptor STATIC
    SOURCES
        src/TerrainRenderSource.cpp
        include/terrain/adaptor/TerrainRenderSource.h
    PRIVATE_INC
        src
    PUBLIC_INC
        include
    LINK_LIBS
        Terrain.RenderFeature.Static
        Aurora.WorldBridge.Interface
        Framework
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
            Aurora.Pipeline.Static
            Aurora.ShaderCompiler.Static
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:TerrainAdaptorTest>
    )
    target_compile_definitions(TerrainAdaptorTest PRIVATE
        AURORA_SHADER_ASSET_DIR="${PROJECT_SOURCE_DIR}/engine/aurora/assets/shaders"
        TERRAIN_SHADER_ASSET_DIR="${PROJECT_SOURCE_DIR}/plugins/terrain/assets/shaders"
    )

    sky_add_test(TARGET Terrain.ModuleTest
        SOURCES
            module_test/TerrainRenderModuleTest.cpp
        LIBS
            Terrain
            Framework
            Aurora.WorldBridge.Interface
            Aurora.Core.Static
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
