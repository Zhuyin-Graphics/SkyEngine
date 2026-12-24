file(GLOB_RECURSE CONTRACT_HEADERS include/*)
sky_add_library(TARGET Water.Interface STATIC
    SOURCES
        src/WaterCommon.cpp
        src/WaterSnapshot.cpp
        src/WaterPhysics.cpp
        src/WaterRendering.cpp
        src/WaterIntegration.cpp
        src/WaterSync.cpp
        src/WaterTypes.cpp
        src/WaterValidation.h
        src/wave/GerstnerWaveSimulator.cpp
        src/wave/WaveParticleSimulator.cpp
        src/wave/CompositeWaveSimulator.cpp
        src/wave/WaterFftSpectrum.cpp
        src/geometry/InfiniteOceanGeometry.cpp
        src/geometry/SimpleMeshGeometry.cpp
        src/geometry/CustomMeshGeometry.cpp
        src/body/OceanAnomaly.cpp
        src/body/OceanWaterBody.cpp
        src/body/RiverWaterBody.cpp
        src/body/LakeWaterBody.cpp
        src/body/WaterfallWaterBody.cpp
        ${CONTRACT_HEADERS}
    PRIVATE_INC ${CMAKE_CURRENT_SOURCE_DIR}/src
    LINK_LIBS Core)
target_compile_features(Water.Interface PUBLIC cxx_std_20)
target_include_directories(Water.Interface PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

sky_add_library(TARGET Water STATIC
    SOURCES src/WaterSession.cpp host/include/water/WaterSession.h
    LINK_LIBS Water.Interface)
target_include_directories(Water PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/host/include>
    $<INSTALL_INTERFACE:include/water-host>)

install(TARGETS Water.Interface Water EXPORT SkyEngineExport ARCHIVE DESTINATION lib INCLUDES DESTINATION include)
install(DIRECTORY include/ DESTINATION include FILES_MATCHING PATTERN "*.h")
install(DIRECTORY host/include/ DESTINATION include/water-host FILES_MATCHING PATTERN "*.h")

if (SKY_BUILD_TEST)
    file(GLOB TEST_FILES test/*.cpp)
    sky_add_test(TARGET WaterTest
        SOURCES ${TEST_FILES}
        LIBS Water 3rdParty::googletest)
    sky_add_test(TARGET Water.InterfaceTest
        SOURCES contract_test/WaterInterfaceTest.cpp
        LIBS Water.Interface 3rdParty::googletest)
endif ()
