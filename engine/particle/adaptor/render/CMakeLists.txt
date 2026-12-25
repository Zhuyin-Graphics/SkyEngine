file(GLOB_RECURSE TEST_FILES test/*)

# Pure L2/L3 particle render feature (zero Framework or Aurora.Adaptor.Static dependency).
sky_add_library(TARGET Particle.RenderFeature.Static STATIC
    SOURCES
        src/GpuParticleSimulator.cpp
        src/GpuParticleSimulator.h
        src/MeshRendererBackend.cpp
        src/MeshRendererBackend.h
        src/ParticleMeshPrimitives.h
        src/ParticleRenderCommon.h
        src/ParticleRenderFeature.cpp
        src/ParticleRenderPayload.cpp
        src/RibbonRendererBackend.cpp
        src/RibbonRendererBackend.h
        src/SpriteRendererBackend.cpp
        src/SpriteRendererBackend.h
        include/particle/render/IParticleRendererBackend.h
        include/particle/render/ParticleRenderFeature.h
        include/particle/render/ParticleRenderPayload.h
        decl/ParticleMeshPass.h
        decl/ParticleRibbonPass.h
        decl/ParticleSpritePass.h
    PRIVATE_INC
        decl
    PUBLIC_INC
        include
    LINK_LIBS
        Particle
        Aurora.Core.Static
        Aurora.Pipeline.Static
)

# World-reading ParticleRenderSource consuming Aurora.WorldBridge.Interface (zero Aurora.Adaptor.Static).
sky_add_library(TARGET Particle.Render.Static STATIC
    SOURCES
        src/ParticleRenderSource.cpp
        include/particle/render/ParticleRenderSource.h
    PUBLIC_INC
        include
    LINK_LIBS
        Particle.RenderFeature.Static
        Aurora.WorldBridge.Interface
        Framework
)

sky_add_module(TARGET Particle.Render
    SOURCES
        module/ParticleRenderModule.cpp
    LINK_LIBS
        Particle.Render.Static
)
sky_add_dependency(TARGET Particle.Render DEPENDENCIES Launcher SandboxEditor)

if (SKY_BUILD_TEST)
    sky_add_test(TARGET Particle.RenderTest
        SOURCES
            ${TEST_FILES}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../../aurora/rhi/test/main.cpp
        INCS
            ${CMAKE_CURRENT_SOURCE_DIR}/decl
            ${CMAKE_CURRENT_SOURCE_DIR}/../../../aurora/rhi/test
        LIBS
            Particle.Render.Static
            Particle.Assets.Static
            Aurora.ShaderCompiler.Static
            3rdParty::googletest
    )
    target_compile_definitions(Particle.RenderTest PRIVATE
        PARTICLE_TEST_BUNDLE="$<TARGET_FILE_DIR:Particle.RenderTest>")
endif ()
