set(CURRENT_FOLDER Plugins/TexComp/ASTC)

if (NOT SKY_DEVELOP OR SKY_MOBILE)
    message(STATUS "[SkyEngine] Skipping TexComp.ASTC (requires SKY_DEVELOP=ON and non-mobile target)")
    return()
endif ()

sky_find_3rd(TARGET astc DIR astc)

sky_add_library(TARGET TexComp.ASTC.Static STATIC
    SOURCES
        include/texcomp/astc/AstcBlockEncoder.h
        src/AstcBlockEncoder.cpp
    PUBLIC_INC
        include
    PRIVATE_INC
        src
    LINK_LIBS
        Aurora.Cook.ImageEncoder.Interface
        Core
        3rdParty::astc
    )
set_target_properties(TexComp.ASTC.Static PROPERTIES POSITION_INDEPENDENT_CODE ON)

sky_add_module(TARGET TexComp.ASTC
    SOURCES
        module/AstcEncoderModule.cpp
    LINK_LIBS
        TexComp.ASTC.Static
        Framework
    )
sky_add_dependency(TARGET TexComp.ASTC DEPENDENCIES SandboxEditor AssetTool)

if (SKY_BUILD_TEST)
    file(GLOB_RECURSE TEXCOMP_ASTC_TESTS CONFIGURE_DEPENDS test/*.cpp)
    if (TEXCOMP_ASTC_TESTS)
        sky_add_test(TARGET TexComp.ASTCTest
            SOURCES
                ${TEXCOMP_ASTC_TESTS}
            LIBS
                TexComp.ASTC.Static
                AuroraCook.Static
                Core
                3rdParty::astc
                3rdParty::googletest
            )
        add_dependencies(TexComp.ASTCTest TexComp.ASTC)
    endif ()
endif ()
