set(CURRENT_FOLDER Plugins)

file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)
file(GLOB_RECURSE TEST_FILES test/*)

# Aurora vegetation render adaptor (GPU-driven foliage feature, culling, wind, interaction, and legacy entity adaptor).
sky_add_library(TARGET Vegetation.Adaptor STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
    PRIVATE_INC
        src
        decl
    PUBLIC_INC
        include
    LINK_LIBS
        Vegetation.Static
        Vegetation
        Framework
        Aurora.Core.Static
        Aurora.Adaptor.Static
        Aurora.ShaderCompiler.Static
        Aurora.Pipeline.Static
)

sky_add_module(TARGET Vegetation.AuroraRender
    SOURCES
        module/VegetationRenderModule.cpp
    LINK_LIBS
        Vegetation.Adaptor
        Vegetation.Static
        Vegetation
        Aurora.Adaptor.Static
        Framework
)

if (SKY_BUILD_TEST)
    sky_add_test(TARGET VegetationAdaptorTest
        SOURCES
            ${TEST_FILES}
        LIBS
            Vegetation.Adaptor
            Vegetation.Static
            Vegetation
            Aurora.Core.Static
            Aurora.Adaptor.Static
            3rdParty::googletest
        WORKING_DIR
            $<TARGET_FILE_DIR:VegetationAdaptorTest>
    )

    sky_add_test(TARGET Vegetation.ModuleTest
        SOURCES
            module_test/VegetationRenderModuleTest.cpp
        LIBS
            Vegetation
            Aurora.Adaptor.Static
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
