file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)
file(GLOB_RECURSE TEST_FILES test/*)

if (SKY_DEVELOP OR SKY_BUILD_TEST OR SKY_BUILD_TOOL)
    sky_find_3rd(TARGET slang DIR slang)

    set(AuroraShaderExtLibs 3rdParty::slang)
    if (${CMAKE_SYSTEM_NAME} STREQUAL "Windows")
        # slang's DXIL backend loads dxcompiler.dll / dxil.dll at runtime; declare
        # the dependency so the DLLs are copied next to the shader compiler module.
        if (NOT TARGET 3rdParty::dxcompiler)
            sky_find_3rd(TARGET dxcompiler DIR dxcompiler)
        endif ()
        list(APPEND AuroraShaderExtLibs 3rdParty::dxcompiler)
        if (TARGET Aurora.RHITest)
            target_link_libraries(Aurora.RHITest 3rdParty::dxcompiler)
        endif ()
    endif ()

    # Slang compiler implementation. Depends on aurora/core (ShaderRef / variants /
    # ShaderFileSystem) which stays slang-free.
    sky_add_library(TARGET Aurora.ShaderCompiler.Static STATIC
        SOURCES
            ${SRC_FILES}
            ${INC_FILES}
        PRIVATE_INC
            src
        PUBLIC_INC
            include
        PRIVATE_DEFS
            SLANG_STATIC
        LINK_LIBS
            Core
            Aurora.Core.Static
            Aurora.RHI.Static
            ${AuroraShaderExtLibs}
    )
endif ()

# Optional framework module: registers the compiler into ShaderCompilerFactory.
# Shipping builds (SKY_DEVELOP=OFF) omit it and fall back to cooked shader caches.
if (SKY_DEVELOP)
    sky_add_module(TARGET Aurora.ShaderCompiler
        SOURCES
            module/AuroraShaderCompilerModule.cpp
        LINK_LIBS
            Aurora.ShaderCompiler.Static
            Framework
    )
    sky_add_dependency(TARGET Aurora.ShaderCompiler DEPENDENCIES Launcher SandboxEditor AssetTool)
endif ()

# Offline tools are independent of C++ pass declarations and excluded from Shipping game builds.
if (NOT SKY_MOBILE AND (SKY_DEVELOP OR SKY_BUILD_TOOL))
    # offline shader cook: usage.json -> index/blobs
    sky_add_exe(TARGET ShaderCookTool
        SOURCES
            tool/ShaderCookTool.cpp
        INCS
            include
        LIBS
            Aurora.ShaderCompiler.Static
            Aurora.Core.Static
            Core
    )

    # offline shader metadata header generator: .slang -> C++ struct/slot header
    sky_add_exe(TARGET ShaderMetaTool
        SOURCES
            tool/ShaderMetaTool.cpp
        INCS
            include
        LIBS
            Aurora.ShaderCompiler.Static
            Aurora.Core.Static
            Core
    )
endif()

if (SKY_BUILD_TEST)
    set(GPU_TEST_FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/test/SlangVulkanTest.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/test/SlangD3D12Test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/test/SlangMetalTest.cpp
    )
    list(REMOVE_ITEM TEST_FILES ${GPU_TEST_FILES})

    sky_add_test(TARGET Aurora.ShaderTest
        SOURCES
            ${TEST_FILES}
        INCS
            ${CMAKE_CURRENT_SOURCE_DIR}/../rhi/test
        LIBS
            Aurora.ShaderCompiler.Static
            Aurora.RHI.Static
            3rdParty::googletest
    )
    target_include_directories(Aurora.ShaderTest PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/../core/test")
    target_compile_definitions(Aurora.ShaderTest PRIVATE
        SLANG_STATIC
        SHADER_TEST_BUNDLE_ROOT="$<TARGET_FILE_DIR:Aurora.ShaderTest>/test-assets/shaders")

    sky_add_test(TARGET Aurora.Shader.GpuTest
        SOURCES
            ${GPU_TEST_FILES}
            ${CMAKE_CURRENT_SOURCE_DIR}/../rhi/test/main.cpp
        INCS
            ${CMAKE_CURRENT_SOURCE_DIR}/../rhi/test
        LIBS
            Aurora.ShaderCompiler.Static
            Aurora.RHI.Static
            3rdParty::googletest
        LABELS gpu
    )

    # backends are dlopen'd at runtime; only need them built, not linked
    target_include_directories(Aurora.Shader.GpuTest PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/../core/test")
    target_compile_definitions(Aurora.Shader.GpuTest PRIVATE
        SLANG_STATIC
        SHADER_TEST_BUNDLE_ROOT="$<TARGET_FILE_DIR:Aurora.Shader.GpuTest>/test-assets/shaders")

    if (TARGET Aurora.Vulkan)
        add_dependencies(Aurora.Shader.GpuTest Aurora.Vulkan)
    endif()
    if (TARGET Aurora.DX12)
        add_dependencies(Aurora.Shader.GpuTest Aurora.DX12)
    endif()
    if (TARGET Aurora.Metal)
        add_dependencies(Aurora.Shader.GpuTest Aurora.Metal)
    endif()
endif ()
