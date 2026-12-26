set(CURRENT_FOLDER Engine/Particle)

add_subdirectory(core)

if (SKY_BUILD_PARTICLE)
    add_subdirectory(assets)
    add_subdirectory(adaptor)
    if ((SKY_DEVELOP AND NOT SKY_MOBILE) OR SKY_BUILD_TEST)
        add_subdirectory(builder)
    endif ()
endif ()
