add_library(Aurora.WorldBridge.Interface INTERFACE)
target_compile_features(Aurora.WorldBridge.Interface INTERFACE cxx_std_20)
target_compile_definitions(Aurora.WorldBridge.Interface INTERFACE SKY_AURORA_WORLD_BRIDGE=1)
target_include_directories(Aurora.WorldBridge.Interface INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(Aurora.WorldBridge.Interface INTERFACE Core Aurora.Renderer.Interface)
install(TARGETS Aurora.WorldBridge.Interface EXPORT SkyEngineExport)
