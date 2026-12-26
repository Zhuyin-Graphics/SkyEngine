#include <editor/render/EditorRenderer.h>

#include "EditorPreviewSessions.h"
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <editor/render/UiSnapshotProducer.h>
#include <framework/window/NativeWindow.h>

namespace sky::editor {
    EditorRenderer::EditorRenderer() : host(aurora::MakePlatformRendererHostHooks())
    {
    }

    EditorRenderer::~EditorRenderer()
    {
        Shutdown();
    }
} // namespace sky::editor
