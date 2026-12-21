set(CURRENT_FOLDER Engine/Foundation/Tests/Core)

file(GLOB TEST_SRC ./*.cpp ./*.h)

sky_add_test(TARGET CoreTest
    SOURCES
        ${TEST_SRC}
    LIBS
        Core
        3rdParty::googletest
    )

if (SKY_USE_CUSTOM_MEMORY AND NOT SKY_MODULE_PACKAGING STREQUAL "static" AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    sky_add_library(TARGET MemoryRuntimeProbe SHARED
        SOURCES
            probe/MemoryRuntimeProbe.cpp
        LINK_LIBS
            Core
        )
    add_dependencies(CoreTest MemoryRuntimeProbe)
endif ()
