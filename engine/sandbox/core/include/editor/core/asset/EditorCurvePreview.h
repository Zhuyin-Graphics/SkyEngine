//
// Created on 2026/12/22.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/math/Curve.h>
#include <core/util/Uuid.h>

#include <functional>
#include <mutex>

namespace sky::editor {

    using EditorCurvePreviewProvider = std::function<bool(const Uuid &assetId, curve::Curve &outCurve)>;

    // Cross-DLL registry so Content.Editor can supply .curve asset previews to Sandbox widgets.
    class EditorCurvePreviewRegistry : public sky::Singleton<EditorCurvePreviewRegistry> {
        friend class sky::Singleton<EditorCurvePreviewRegistry>;

    public:
        void SetProvider(EditorCurvePreviewProvider inProvider);
        bool Resolve(const Uuid &assetId, curve::Curve &outCurve) const;

    private:
        mutable std::mutex         mutex;
        EditorCurvePreviewProvider provider;
    };

    void SetEditorCurvePreviewProvider(EditorCurvePreviewProvider provider);
    bool TryResolveEditorCurvePreview(const Uuid &assetId, curve::Curve &outCurve);

} // namespace sky::editor
