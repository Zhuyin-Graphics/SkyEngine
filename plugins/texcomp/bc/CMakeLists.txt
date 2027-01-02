set(CURRENT_FOLDER Plugins/TexComp/BC)

if (NOT SKY_DEVELOP OR SKY_MOBILE)
    message(STATUS "[SkyEngine] Skipping TexComp.BC (requires SKY_DEVELOP=ON and non-mobile target)")
    return()
endif ()

sky_find_3rd(TARGET bc7enc_rdo DIR bc7enc_rdo)

sky_add_library(TARGET TexComp.BC.Static STATIC
    SOURCES
        include/texcomp/bc/BcBlockEncoder.h
        src/BcBlockEncoder.cpp
    PUBLIC_INC
        include
    PRIVATE_INC
        src
    LINK_LIBS
        Aurora.Cook.ImageEncoder.Interface
        Core
        3rdParty::bc7enc_rdo
    )
set_target_properties(TexComp.BC.Static PROPERTIES POSITION_INDEPENDENT_CODE ON)

sky_add_module(TARGET TexComp.BC
    SOURCES
        module/BcEncoderModule.cpp
    LINK_LIBS
        TexComp.BC.Static
        Framework
    )
sky_add_dependency(TARGET TexComp.BC DEPENDENCIES SandboxEditor AssetTool)

if (SKY_BUILD_TEST)
    file(GLOB_RECURSE TEXCOMP_BC_TESTS CONFIGURE_DEPENDS test/*.cpp)
    if (TEXCOMP_BC_TESTS)
        sky_add_test(TARGET TexComp.BCTest
            SOURCES
                ${TEXCOMP_BC_TESTS}
            LIBS
                TexComp.BC.Static
                AuroraCook.Static
                Core
                3rdParty::bc7enc_rdo
                3rdParty::googletest
            )
        add_dependencies(TexComp.BCTest TexComp.BC)
    endif ()
endif ()
