file(GLOB_RECURSE TEST_FILES test/*)

# Tests here must stay device-free so headless CI can run them.
set(RHI_CPU_TEST_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/test/BackendCommonTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/CoreAndPipelineTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/DedupRhiContractCpuBlindTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/DeviceConcurrencyAndSharedResourceTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/DeviceFrameDispatcherBenchmark.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/DeviceFrameDispatcherTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/FrameBindingGroupTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/FrameContextAndParallelLaneTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/FrameGraphAnalysisTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/MockRenderBackendTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/RenderPassPlannerTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/RhiTbdrFormatsBlindTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/ShaderEnvironmentTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/ShaderParameterTransactionTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/SimplifyRhiContractTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/Stage1BackendContractCpuTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/Stage1HandleFrameGraphCpuTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/TimelineRetireTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/TransientHeapPlannerTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/UniformUploadPlanTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/VulkanBindingPlanTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/VulkanDeviceCapabilitiesTest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/VulkanMemoryTest.cpp
)
list(REMOVE_ITEM TEST_FILES ${RHI_CPU_TEST_FILES})

add_subdirectory(interface)
add_subdirectory(common)

if (WIN32)
    add_subdirectory(dx12)
endif()

# Vulkan is the runtime backend on desktop/Android; iOS uses Metal only (no
# Vulkan SDK / MoltenVK there).
if (NOT ${CMAKE_SYSTEM_NAME} STREQUAL "iOS")
    add_subdirectory(vulkan)
endif()

if (APPLE)
    add_subdirectory(metal)
endif()

if (SKY_BUILD_TEST)
    sky_add_test(TARGET Aurora.RHI.CpuTest
        SOURCES
            ${RHI_CPU_TEST_FILES}
            ${CMAKE_CURRENT_SOURCE_DIR}/test/main.cpp
        INCS
            ${CMAKE_CURRENT_SOURCE_DIR}/vulkan/include
        LIBS
            Aurora.RHI.Static
            Aurora.FrameBackend.Static
            Aurora.FrameBackend.Mock.Static
            3rdParty::googletest
    )
    if (TARGET Aurora.Vulkan)
        target_include_directories(Aurora.RHI.CpuTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vulkan/src)
        target_link_libraries(Aurora.RHI.CpuTest 3rdParty::vulkan_headers)
    endif()

    sky_add_test(TARGET Aurora.RHITest
        SOURCES
            ${TEST_FILES}
        LIBS
            Aurora.RHI.Static
            Aurora.FrameBackend.Static
            Aurora.Pipeline.Static
            3rdParty::googletest
        LABELS gpu
    )

    target_include_directories(Aurora.RHITest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vulkan/include)

    # backends are dlopen'd at runtime; only need them built, not linked
    if (TARGET Aurora.Vulkan)
        target_include_directories(Aurora.RHITest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vulkan/src)
        target_link_libraries(Aurora.RHITest 3rdParty::vulkan_headers 3rdParty::vma)
        add_dependencies(Aurora.RHITest Aurora.Vulkan)
    endif()
    if (TARGET Aurora.DX12)
        add_dependencies(Aurora.RHITest Aurora.DX12)
    endif()
    if (TARGET Aurora.Metal)
        target_include_directories(Aurora.RHITest PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/metal/include
            ${CMAKE_CURRENT_SOURCE_DIR}/metal/src
        )
        add_dependencies(Aurora.RHITest Aurora.Metal)
    endif()

    sky_set_dependency(TARGET Aurora.RHITest)
endif ()
