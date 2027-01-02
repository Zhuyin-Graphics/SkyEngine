file(GLOB_RECURSE TEST_FILES test/*)

# Pure L2/L3 vegetation render feature (zero Framework or Aurora.Adaptor.Static dependency).
sky_add_library(TARGET Vegetation.RenderFeature.Static STATIC
    SOURCES
        src/VegetationCellManager.cpp
        src/VegetationGeometry.cpp
        src/VegetationRenderFeature.cpp
        include/vegetation/adaptor/VegetationCellManager.h
        include/vegetation/adaptor/VegetationGeometry.h
        include/vegetation/adaptor/VegetationRenderFeature.h
        decl/VegetationCullPass.h
        decl/VegetationPass.h
    PRIVATE_INC
        src
        decl
    PUBLIC_INC
        include
    LINK_LIBS
        Vegetation
        Aurora.Core.Static
        Aurora.Pipeline.Static
)

# World-reading VegetationRenderSource consuming Aurora.WorldBridge.Interface (zero Aurora.Adaptor.Static).
sky_add_library(TARGET Vegetation.Adaptor STATIC
    SOURCES
        src/VegetationRenderSource.cpp
        include/vegetation/adaptor/VegetationRenderSource.h
    PRIVATE_INC
        src
    PUBLIC_INC
        include
    LINK_LIBS
        Vegetation.RenderFeature.Static
        Aurora.WorldBridge.Interface
        Framework
)

sky_add_module(TARGET Vegetation.AuroraRender
    SOURCES
        module/VegetationRenderModule.cpp
    LINK_LIBS
        Vegetation.Adaptor
)

if (SKY_BUILD_TEST)
    sky_add_test(TARGET VegetationAdaptorTest
        SOURCES
            ${TEST_FILES}
        INCS
            decl
        LIBS
            Vegetation.Adaptor
            Vegetation.Static
            Vegetation
            Aurora.Core.Static
            Aurora.FrameBackend.Static
            Aurora.FrameBackend.Mock.Static
            Aurora.Pipeline.Static
            Aurora.ShaderCompiler.Static
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:VegetationAdaptorTest>
    )
    target_compile_definitions(VegetationAdaptorTest PRIVATE
        AURORA_SHADER_ASSET_DIR="${PROJECT_SOURCE_DIR}/engine/aurora/assets/shaders"
        VEGETATION_SHADER_ASSET_DIR="${PROJECT_SOURCE_DIR}/plugins/vegetation/assets/shaders"
    )

    sky_add_test(TARGET Vegetation.ModuleTest
        SOURCES
            module_test/VegetationRenderModuleTest.cpp
        LIBS
            Vegetation
            Aurora.WorldBridge.Interface
            Aurora.Core.Static
            Framework
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:Vegetation.ModuleTest>
    )
    add_dependencies(Vegetation.ModuleTest Vegetation.AuroraRender)

    if (WIN32 AND SKY_BUILD_TERRAIN)
        sky_add_test(TARGET Vegetation.NativeTest
            SOURCES
                native_test/VegetationNativeDemoTest.cpp
            LIBS
                Vegetation.Adaptor
                Vegetation.Static
                Vegetation
                VegetationTerrain
                Terrain.Adaptor
                Terrain.Static
                Terrain
                Aurora.Pipeline.Static
                Aurora.Adaptor.Static
                Aurora.ShaderCompiler.Static
                Aurora.Core.Static
                Framework
                3rdParty::googletest
            WORKING_DIR
                $<TARGET_FILE_DIR:Vegetation.NativeTest>
            LABELS
                gpu
        )
        target_compile_definitions(Vegetation.NativeTest PRIVATE
            VEGETATION_TEST_BUNDLE="$<TARGET_FILE_DIR:Vegetation.NativeTest>"
        )
        add_dependencies(Vegetation.NativeTest Aurora.Vulkan Aurora.DX12)
        sky_set_dependency(TARGET Vegetation.NativeTest)
    endif ()
endif ()
