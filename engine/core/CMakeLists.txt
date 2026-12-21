set(CURRENT_FOLDER Engine/Foundation)

file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)
file(GLOB_RECURSE MEMORY_RT_SRC runtime/*)

file(GLOB_RECURSE UNIX_ASYNC_SRC platform/unix/async/*)
file(GLOB_RECURSE UNIX_FILE_SRC platform/unix/file/*)
file(GLOB_RECURSE UNIX_MEMORY_SRC platform/unix/memory/*)

if (${CMAKE_SYSTEM_NAME} STREQUAL "Windows")
    file(GLOB_RECURSE CORE_PLATFORM_SRC
        platform/windows/async/*
        platform/windows/file/*)
    file(GLOB_RECURSE CORE_MEMORY_PLATFORM_SRC
        platform/windows/memory/*)
elseif(${CMAKE_SYSTEM_NAME} STREQUAL "Darwin")
    file(GLOB_RECURSE CORE_PLATFORM_SRC
        platform/macos/async/*)
    list(APPEND CORE_PLATFORM_SRC ${UNIX_FILE_SRC})
    file(GLOB_RECURSE CORE_MEMORY_PLATFORM_SRC
        platform/macos/memory/*)
elseif(${CMAKE_SYSTEM_NAME} STREQUAL "iOS")
    # iOS reuses the macOS mach-based async primitives (Semaphore/Thread).
    file(GLOB_RECURSE CORE_PLATFORM_SRC
        platform/macos/async/*)
    list(APPEND CORE_PLATFORM_SRC ${UNIX_FILE_SRC})
    file(GLOB_RECURSE CORE_MEMORY_PLATFORM_SRC
        platform/macos/memory/*)
elseif(${CMAKE_SYSTEM_NAME} STREQUAL "Android")
    file(GLOB_RECURSE CORE_PLATFORM_SRC
        platform/android/*)
    list(APPEND CORE_PLATFORM_SRC ${UNIX_ASYNC_SRC} ${UNIX_FILE_SRC})
    set(CORE_MEMORY_PLATFORM_SRC ${UNIX_MEMORY_SRC})
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(CORE_PLATFORM_SRC ${UNIX_ASYNC_SRC} ${UNIX_FILE_SRC})
    set(CORE_MEMORY_PLATFORM_SRC ${UNIX_MEMORY_SRC})
elseif(CMAKE_SYSTEM_NAME STREQUAL "OHOS")
    file(GLOB_RECURSE CORE_PLATFORM_SRC platform/ohos/*)
    list(APPEND CORE_PLATFORM_SRC ${UNIX_ASYNC_SRC} ${UNIX_FILE_SRC})
    set(CORE_MEMORY_PLATFORM_SRC ${UNIX_MEMORY_SRC})
endif ()

if (NOT CMAKE_SYSTEM_NAME STREQUAL "OHOS")
    list(APPEND CORE_PLATFORM_SRC platform/common/PlatformLog.cpp)
endif ()

set(CORE_OPT_LIBS)
if (SKY_USE_TRACY)
    list(APPEND CORE_OPT_LIBS 3rdParty::tracy)
endif ()

set(CORE_MEMORY_LIBS)
if (SKY_USE_CUSTOM_MEMORY)
    set(MEMORY_PLATFORM_LIBS)
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND MEMORY_PLATFORM_LIBS Threads::Threads)
    endif ()

    # Process-wide memory anchor: SHARED in dynamic module packaging, STATIC on static/iOS packaging.
    if (SKY_MODULE_PACKAGING STREQUAL "static" OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
        set(SKY_MEMORY_LIB_TYPE STATIC)
        set(SKY_MEMORY_PUBLIC_DEFS SKY_MEMORY_STATIC=1)
        set(SKY_MEMORY_PRIVATE_DEFS)
    else ()
        set(SKY_MEMORY_LIB_TYPE SHARED)
        set(SKY_MEMORY_PUBLIC_DEFS)
        set(SKY_MEMORY_PRIVATE_DEFS SKY_MEMORY_EXPORTS=1)
    endif ()

    sky_add_library(TARGET SkyMemory ${SKY_MEMORY_LIB_TYPE} NO_MEMORY_OVERRIDE
        SOURCES
            ${MEMORY_RT_SRC}
            ${CORE_MEMORY_PLATFORM_SRC}
        PRIVATE_INC
            runtime
        PUBLIC_INC
            include
        PUBLIC_DEFS
            ${SKY_MEMORY_PUBLIC_DEFS}
        PRIVATE_DEFS
            ${SKY_MEMORY_PRIVATE_DEFS}
        LINK_LIBS
            ${CORE_OPT_LIBS}
            ${MEMORY_PLATFORM_LIBS}
        )
    list(APPEND CORE_MEMORY_LIBS SkyMemory)
else ()
    # Custom allocator disabled: keep L0 VirtualMemory in Core and skip SkyMemory binary/impl.
    list(APPEND CORE_PLATFORM_SRC ${CORE_MEMORY_PLATFORM_SRC})
    list(REMOVE_ITEM SRC_FILES "${CMAKE_CURRENT_SOURCE_DIR}/src/memory/Memory.cpp")
endif ()

# The LOG_* macros map to __android_log_print on Android; every artifact that
# uses them must link liblog. Attaching it to Core makes it propagate to all
# consumers (Aurora backends, plugins, launcher).
set(CORE_PLATFORM_LIBS)
if (${CMAKE_SYSTEM_NAME} STREQUAL "Android")
    list(APPEND CORE_PLATFORM_LIBS log)
elseif(${CMAKE_SYSTEM_NAME} STREQUAL "Linux")
    list(APPEND CORE_PLATFORM_LIBS ${CMAKE_DL_LIBS})
elseif(CMAKE_SYSTEM_NAME STREQUAL "OHOS")
    list(APPEND CORE_PLATFORM_LIBS hilog_ndk.z)
endif ()

sky_add_library(TARGET Core STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
        ${CORE_PLATFORM_SRC}
    PRIVATE_INC
        src
    PUBLIC_INC
        include
    LINK_LIBS
        ${CORE_MEMORY_LIBS}
        3rdParty::sfmt
        3rdParty::rapidjson
        ${CORE_OPT_LIBS}
        ${CORE_PLATFORM_LIBS}
    INSTALL_DIR
        include
    )

if (SKY_BUILD_TEST)
    add_subdirectory(test)
endif ()
