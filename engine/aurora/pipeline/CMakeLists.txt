file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)

file(GLOB SHARED_HEADERS shaders/*.h)

sky_add_library(TARGET Aurora.Pipeline.Static STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
        ${SHARED_HEADERS}
    PRIVATE_INC
        src
        shaders
    PUBLIC_INC
        include
    LINK_LIBS
        Core
        Aurora.RHI.Static
        Aurora.Core.Static
)

file(GLOB_RECURSE TEST_FILES test/*)
set(GPU_TEST_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/test/ResourceTiersTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/PipelinePreExposureHdrGpuBlindTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/PipelinePcMobileSplitGpuBlindTest.cpp
)
list(REMOVE_ITEM TEST_FILES ${GPU_TEST_FILES})

if (SKY_BUILD_TEST)
    sky_add_test(TARGET Aurora.PipelineTest
        NO_TEST
        SOURCES
            ${TEST_FILES}
            ${CMAKE_CURRENT_SOURCE_DIR}/../rhi/test/main.cpp
        INCS
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/../rhi/test
            ${CMAKE_CURRENT_SOURCE_DIR}/../core/test
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders
        LIBS
            Aurora.Pipeline.Static
            Aurora.ShaderCompiler.Static
            3rdParty::googletest
    )
    # Split heavy cross-target Slang compilation suites so each CTest process stays well within the 180s CI timeout.
    add_test(NAME Aurora.PipelineTest
        COMMAND Aurora.PipelineTest --gtest_filter=-ShaderTargets/*:Stage3BuiltinShaderSet3Test.*:ScenePostProcessTest.*:PipelineFullscreenDontCareTest.*)
    add_test(NAME Aurora.PipelineTest.Stage3Shaders
        COMMAND Aurora.PipelineTest --gtest_filter=Stage3BuiltinShaderSet3Test.*)
    add_test(NAME Aurora.PipelineTest.PostProcessShaders
        COMMAND Aurora.PipelineTest --gtest_filter=ScenePostProcessTest.*)
    add_test(NAME Aurora.PipelineTest.FullscreenDontCare
        COMMAND Aurora.PipelineTest --gtest_filter=PipelineFullscreenDontCareTest.*)
    foreach(SHARD_IDX RANGE 0 5)
        add_test(NAME Aurora.PipelineTest.ShaderTargets.${SHARD_IDX}
            COMMAND Aurora.PipelineTest --gtest_filter=ShaderTargets/*)
        set_tests_properties(Aurora.PipelineTest.ShaderTargets.${SHARD_IDX} PROPERTIES
            ENVIRONMENT "GTEST_TOTAL_SHARDS=6;GTEST_SHARD_INDEX=${SHARD_IDX}")
    endforeach()
    target_compile_definitions(Aurora.PipelineTest PRIVATE
        AURORA_SHADER_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../assets/shaders"
        AURORA_TEST_SHADER_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/assets/shaders"
        SHADER_TEST_SOURCE_ROOT="$<TARGET_FILE_DIR:Aurora.PipelineTest>/assets/shaders")

    sky_add_test(TARGET Aurora.Pipeline.GpuTest
        SOURCES
            ${GPU_TEST_FILES}
            ${CMAKE_CURRENT_SOURCE_DIR}/../rhi/test/main.cpp
        INCS
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/../rhi/test
            ${CMAKE_CURRENT_SOURCE_DIR}/../core/test
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders
        LIBS
            Aurora.Pipeline.Static
            Aurora.ShaderCompiler.Static
            3rdParty::googletest
        LABELS gpu
    )
    target_compile_definitions(Aurora.Pipeline.GpuTest PRIVATE
        AURORA_SHADER_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../assets/shaders"
        AURORA_TEST_SHADER_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/assets/shaders"
        SHADER_TEST_SOURCE_ROOT="$<TARGET_FILE_DIR:Aurora.Pipeline.GpuTest>/assets/shaders")
    if (TARGET Aurora.Vulkan)
        add_dependencies(Aurora.Pipeline.GpuTest Aurora.Vulkan)
    endif()
    if (TARGET Aurora.DX12)
        add_dependencies(Aurora.Pipeline.GpuTest Aurora.DX12)
    endif()
    if (TARGET Aurora.Metal)
        add_dependencies(Aurora.Pipeline.GpuTest Aurora.Metal)
    endif()
endif ()
