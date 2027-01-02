file(GLOB_RECURSE SRC_FILES src/* include/* decl/*)
sky_add_library(TARGET Water.Render.Static STATIC
    SOURCES ${SRC_FILES}
    PUBLIC_INC include
    PRIVATE_INC decl
    LINK_LIBS Water.Interface Aurora.Core.Static)

if (SKY_BUILD_TEST)
    file(GLOB TEST_FILES test/*.cpp)
    sky_add_test(TARGET Water.RenderTest
        NO_TEST
        SOURCES ${TEST_FILES}
        INCS src decl
        LIBS Water.Render.Static Aurora.ShaderCompiler.Static 3rdParty::googletest
        WORKING_DIR $<TARGET_FILE_DIR:Water.RenderTest>)
    # Split heavy Slang compilation suites so each CTest process stays well within the 180s CI timeout.
    add_test(NAME Water.RenderTest
        COMMAND Water.RenderTest --gtest_filter=-WaterAnomalyRender.*:WaterR11G11B10TileBudgetTest.*:WaterVariantDomainBlindTest.*
        WORKING_DIRECTORY $<TARGET_FILE_DIR:Water.RenderTest>)
    add_test(NAME Water.RenderTest.Anomaly
        COMMAND Water.RenderTest --gtest_filter=WaterAnomalyRender.*
        WORKING_DIRECTORY $<TARGET_FILE_DIR:Water.RenderTest>)
    add_test(NAME Water.RenderTest.TileBudget
        COMMAND Water.RenderTest --gtest_filter=WaterR11G11B10TileBudgetTest.*
        WORKING_DIRECTORY $<TARGET_FILE_DIR:Water.RenderTest>)
    add_test(NAME Water.RenderTest.VariantDomain
        COMMAND Water.RenderTest --gtest_filter=WaterVariantDomainBlindTest.*
        WORKING_DIRECTORY $<TARGET_FILE_DIR:Water.RenderTest>)
    target_compile_definitions(Water.RenderTest PRIVATE
        WATER_TEST_BUNDLE="$<TARGET_FILE_DIR:Water.RenderTest>")
endif ()

if (SKY_BUILD_TEST AND (APPLE OR WIN32))
    sky_add_test(TARGET Water.NativeTest
        SOURCES native_test/WaterNativeTest.cpp
                native_test/WaterAnomalyNativeTest.cpp
        INCS ${PROJECT_SOURCE_DIR}/engine/aurora/core/test
             ${PROJECT_SOURCE_DIR}/engine/aurora/core/test/renderer
             ${PROJECT_SOURCE_DIR}/engine/aurora/pipeline/shaders
        LIBS Water Water.Render.Static Aurora.Adaptor.Static Aurora.Pipeline.Static Aurora.ShaderCompiler.Static 3rdParty::googletest
        WORKING_DIR $<TARGET_FILE_DIR:Water.NativeTest>
        LABELS gpu)
    target_compile_definitions(Water.NativeTest PRIVATE
        SHADER_TEST_SOURCE_ROOT="$<TARGET_FILE_DIR:Water.NativeTest>/assets/shaders"
        WATER_TEST_BUNDLE="$<TARGET_FILE_DIR:Water.NativeTest>")
    if (TARGET Aurora.Metal)
        add_dependencies(Water.NativeTest Aurora.Metal)
    endif ()
    if (TARGET Aurora.Vulkan)
        add_dependencies(Water.NativeTest Aurora.Vulkan)
    endif ()
    if (TARGET Aurora.DX12)
        add_dependencies(Water.NativeTest Aurora.DX12)
    endif ()
    sky_set_dependency(TARGET Water.NativeTest)
endif ()
