set(CURRENT_FOLDER Sandbox/Render)

file(GLOB_RECURSE SRC_FILES src/*)
file(GLOB_RECURSE INC_FILES include/*)

set(UI_FEATURE_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/UiRenderFeature.cpp
)
set(UI_FEATURE_INC
    ${CMAKE_CURRENT_SOURCE_DIR}/include/editor/render/UiRenderFeature.h
)
list(REMOVE_ITEM SRC_FILES ${UI_FEATURE_SRC})
list(REMOVE_ITEM INC_FILES ${UI_FEATURE_INC})

# Pure L2 UI FrameGraph feature (zero Framework or Aurora.Adaptor.Static dependency).
sky_add_library(TARGET UiRenderFeature.Static STATIC
    SOURCES
        ${UI_FEATURE_SRC}
        ${UI_FEATURE_INC}
    PUBLIC_INC
        include
    LINK_LIBS
        Core
        Aurora.Core.Static
)

set(EDITOR_UI_FONT_LIBS)
if (SKY_BUILD_FREETYPE)
    list(APPEND EDITOR_UI_FONT_LIBS UI.FreeType)
endif ()

set(EDITOR_RENDER_LIBS Aurora.Adaptor.Static Aurora.Core.Static)
if (NOT WIN32)
    list(APPEND EDITOR_RENDER_LIBS Aurora.RHI.Static Aurora.Pipeline.Static)
endif ()
sky_add_library(TARGET EditorRender STATIC
    SOURCES
        ${SRC_FILES}
        ${INC_FILES}
    PRIVATE_INC
        src
    PUBLIC_INC
        include
    LINK_LIBS
        Core
        Framework
        EditorCore
        UI
        UiRenderFeature.Static
        ${EDITOR_UI_FONT_LIBS}
        Aurora.Renderer.Interface
        ${EDITOR_RENDER_LIBS}
)
