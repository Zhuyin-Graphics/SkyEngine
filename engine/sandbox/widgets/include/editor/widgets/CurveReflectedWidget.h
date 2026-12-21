//
// Created on 2026/12/22.
//

#pragma once

#include <core/math/Curve.h>
#include <editor/widgets/CurveEditorWidget.h>
#include <editor/widgets/ReflectedWidget.h>

#include <memory>
#include <string>
#include <vector>

namespace sky::editor {

    // Specialized widget for PropertyEditorKind::Curve: renders an inline sparkline
    // (or RGBA gradient strip when editorHint == "color") and opens a floating CurveEditorWidget popup.
    class CurveReflectedWidget final : public ReflectedWidget {
    public:
        PropertyEditorKind Kind() const override
        {
            return PropertyEditorKind::Curve;
        }
        int RowCount() const override
        {
            return 2;
        }

        void ResetInteraction(ReflectedWidgetHost &host, ReflectedInteractionReset mode) override;
        bool IsInteracting() const override
        {
            return openField != nullptr && popupEditor != nullptr;
        }

        void Paint(ReflectedWidgetHost &host, sky::ui::UIPaintContext &context, PropertyField &field, const sky::ui::UIRect &rect) override;
        bool QueryTooltip(const ReflectedWidgetHost &host,
                          const PropertyField       &field,
                          const sky::ui::UIRect     &rect,
                          float                      x,
                          float                      y,
                          sky::ui::UITooltipTarget  &out) const override;
        bool BuildTooltip(const PropertyField &field, uint64_t id, std::string &out) const override;

        bool OnDown(ReflectedWidgetHost &host, PropertyField &field, const sky::ui::UIPointerEvent &event, const sky::ui::UIRect &rect) override;

        bool HasPopup() const override
        {
            return openField != nullptr && popupEditor != nullptr;
        }
        void PaintPopup(ReflectedWidgetHost &host, sky::ui::UIPaintContext &context) override;
        bool OnPopupPointer(ReflectedWidgetHost &host, const sky::ui::UIPointerEvent &event) override;
        bool OnPopupKey(ReflectedWidgetHost &host, const sky::ui::UIKeyEvent &event) override;
        bool OnPopupTextInput(ReflectedWidgetHost &host, const sky::ui::UITextInputEvent &event) override;
        bool OnEscape(ReflectedWidgetHost &host) override;

    private:
        enum class HeaderAction : uint8_t { SetLinear, SetCubic, SetStep, AddKey, RemoveSelected, FrameAll, Close };

        struct HeaderButton {
            HeaderAction    action = HeaderAction::Close;
            const char     *label  = "";
            sky::ui::UIRect rect;
        };

        void OpenPopup(ReflectedWidgetHost &host, PropertyField &field, const sky::ui::UIRect &controlRect);
        void ClosePopup(ReflectedWidgetHost &host, bool refresh);
        void LayoutPopup(const UiTheme &theme);

        PropertyField                     *openField = nullptr;
        std::string                        popupTitle;
        bool                               popupColor = false;
        curve::Curve                       cachedCurve;
        sky::ui::UIRect                    popupRect;
        sky::ui::UIRect                    headerRect;
        sky::ui::UIRect                    editorRect;
        std::vector<HeaderButton>          buttons;
        int                                hoverButton = -1;
        std::unique_ptr<CurveEditorWidget> popupEditor;
    };

} // namespace sky::editor
