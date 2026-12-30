add_library(Aurora.FrameBackend.Static STATIC
    BackendValidationUtils.h
    BindingGroupCache.h
    BindlessSlotTable.h
    FrameContext.cpp
    FrameContext.h
    FrameEncodingDispatcher.h
    FrameGraphArena.cpp
    FrameGraphArena.h
    FrameObjectCache.h
    FrameTransientPool.cpp
    FrameTransientPool.h
    GraphicsPipelineKey.h
    PagedHandleTable.h
    RenderPassPlanner.cpp
    RenderPassPlanner.h
    RhiFrameContextBase.cpp
    RhiFrameContextBase.h
    RhiRenderBackendBase.cpp
    RhiRenderBackendBase.h
    TimelineRegistry.cpp
    TimelineRegistry.h
    TimelineRingAllocator.h
    TransientHeapPlanner.cpp
    TransientHeapPlanner.h
)
target_include_directories(Aurora.FrameBackend.Static PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(Aurora.FrameBackend.Static PUBLIC Aurora.RHI.Interface)
set_target_properties(Aurora.FrameBackend.Static PROPERTIES FOLDER "${CURRENT_FOLDER}" POSITION_INDEPENDENT_CODE ON)

if (SKY_BUILD_TEST)
    add_library(Aurora.FrameBackend.Mock.Static STATIC
        MockRenderBackend.cpp
        MockRenderBackend.h
    )
    target_link_libraries(Aurora.FrameBackend.Mock.Static PUBLIC Aurora.FrameBackend.Static)
    set_target_properties(Aurora.FrameBackend.Mock.Static PROPERTIES FOLDER "${CURRENT_FOLDER}" POSITION_INDEPENDENT_CODE ON)
endif()
