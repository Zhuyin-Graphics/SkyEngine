//
// Created on 2026/12/22.
//

#include <editor/core/asset/EditorCurvePreview.h>

#include <utility>

namespace sky::editor {

    void EditorCurvePreviewRegistry::SetProvider(EditorCurvePreviewProvider inProvider)
    {
        std::lock_guard<std::mutex> lock(mutex);
        provider = std::move(inProvider);
    }

    bool EditorCurvePreviewRegistry::Resolve(const Uuid &assetId, curve::Curve &outCurve) const
    {
        EditorCurvePreviewProvider active;
        {
            std::lock_guard<std::mutex> lock(mutex);
            active = provider;
        }
        return active && assetId && active(assetId, outCurve);
    }

    void SetEditorCurvePreviewProvider(EditorCurvePreviewProvider provider)
    {
        EditorCurvePreviewRegistry::Get()->SetProvider(std::move(provider));
    }

    bool TryResolveEditorCurvePreview(const Uuid &assetId, curve::Curve &outCurve)
    {
        return EditorCurvePreviewRegistry::Get()->Resolve(assetId, outCurve);
    }

} // namespace sky::editor
