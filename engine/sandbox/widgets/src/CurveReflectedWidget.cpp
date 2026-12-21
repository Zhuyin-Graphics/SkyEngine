//
// Created on 2026/12/22.
//

#include <editor/widgets/CurveReflectedWidget.h>

#include <editor/ui/UiDraw.h>
#include <ui/UIPaintContext.h>
#include <ui/text/UITextSystem.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace sky::editor {

    namespace {
        namespace uc = uidraw;

        constexpr uint32_t kKeyBackspace = 0x08;
        constexpr uint32_t kKeyDelete    = 0x2E;
        constexpr uint32_t kKeyF         = 0x46;

        bool ReadCurveValue(const PropertyField &field, curve::Curve &out)
        {
            const Any value = field.descriptor.GetValue();
            if (const auto *curve = value.GetAsConst<curve::Curve>()) {
                out = *curve;
                return true;
            }
            return false;
        }

        bool IsColorHint(const PropertyField &field)
        {
            return field.control.editorHint == "color";
        }

        curve::Curve SeedEditableCurve(const curve::Curve &source, bool isColor)
        {
            curve::Curve out = source;
            if (out.channels < 1u || out.channels > 4u) {
                out.channels = isColor ? 4u : 1u;
            }
            if (!out.keys.empty()) {
                return out;
            }
            curve::CurveKey k0;
            curve::CurveKey k1;
            k0.time = 0.0f;
            k1.time = 1.0f;
            if (isColor || out.channels == 4u) {
                out.channels = 4u;
                k0.value     = {1.0f, 1.0f, 1.0f, 1.0f};
                k1.value     = {1.0f, 1.0f, 1.0f, 0.0f};
            } else if (out.channels == 3u) {
                k0.value = {0.0f, 0.0f, 0.0f, 0.0f};
                k1.value = {1.0f, 1.0f, 1.0f, 0.0f};
            } else {
                k0.value = {1.0f, 0.0f, 0.0f, 0.0f};
                k1.value = {1.0f, 0.0f, 0.0f, 0.0f};
            }
            out.keys = {k0, k1};
            return out;
        }

        const char *ShortInterpLabel(curve::CurveInterpolation interp)
        {
            switch (interp) {
            case curve::CurveInterpolation::CUBIC: return "Cub";
            case curve::CurveInterpolation::STEP: return "Stp";
            case curve::CurveInterpolation::LINEAR:
            default: return "Lin";
            }
        }

        const char *FullInterpLabel(curve::CurveInterpolation interp)
        {
            switch (interp) {
            case curve::CurveInterpolation::CUBIC: return "Cubic";
            case curve::CurveInterpolation::STEP: return "Step";
            case curve::CurveInterpolation::LINEAR:
            default: return "Linear";
            }
        }

        uint32_t PackRgba(const Vector4 &v)
        {
            const auto q = [](float c) -> uint32_t { return static_cast<uint32_t>(std::clamp(c, 0.0f, 1.0f) * 255.0f + 0.5f); };
            return uc::RGB(q(v.x), q(v.y), q(v.z), q(v.w));
        }

        void ComputeCurveBounds(const curve::Curve &curve, float &outMin, float &outMax)
        {
            const uint32_t ch = std::clamp(curve.channels, 1u, 4u);
            bool           any = false;
            outMin             = 0.0f;
            outMax             = 1.0f;
            for (const auto &key : curve.keys) {
                for (uint32_t c = 0; c < ch; ++c) {
                    const float v = key.value.v[c];
                    if (std::isfinite(v)) {
                        outMin = any ? std::min(outMin, v) : v;
                        outMax = any ? std::max(outMax, v) : v;
                        any    = true;
                    }
                }
            }
            if (!any) {
                outMin = 0.0f;
                outMax = 1.0f;
            }
            if (outMax - outMin < 1e-4f) {
                outMin -= 0.5f;
                outMax += 0.5f;
            } else {
                const float pad = (outMax - outMin) * 0.1f;
                outMin -= pad;
                outMax += pad;
            }
        }

        void DrawSparkline(sky::ui::UIPaintContext &context,
                           const sky::ui::UIRect   &plot,
                           const curve::Curve      &curve,
                           bool                     isColor,
                           const UiTheme           &theme)
        {
            if (plot.Width() <= 2.0f || plot.Height() <= 2.0f || curve.keys.empty()) {
                return;
            }
            const uint32_t ch = std::clamp(curve.channels, 1u, 4u);
            float          minV = 0.0f;
            float          maxV = 1.0f;
            if (isColor && ch == 4u) {
                minV = 0.0f;
                maxV = 1.0f;
            } else {
                ComputeCurveBounds(curve, minV, maxV);
            }
            const float span = std::max(1e-5f, maxV - minV);

            const float midY = plot.top + plot.Height() * 0.5f;
            context.AddRect({plot.left, midY, plot.right, midY + 1.0f}, theme.colors.guide);

            const uint32_t defaultColors[4] = {theme.colors.accentHover, theme.colors.gizmoX, theme.colors.gizmoY, theme.colors.gizmoZ};
            const uint32_t rgbaColors[4]    = {uc::RGB(0xE0, 0x48, 0x48), uc::RGB(0x48, 0xC8, 0x48), uc::RGB(0x48, 0x88, 0xE8), theme.colors.text};
            const uint32_t *colors          = (isColor && ch == 4u) ? rgbaColors : defaultColors;

            context.PushClip(plot);
            constexpr int kSamples = 48;
            float         prevT    = 0.0f;
            Vector4       prevVal  = curve.Evaluate(prevT);
            const float   stroke   = std::max(1.2f, 1.5f * theme.scale);
            for (int i = 1; i <= kSamples; ++i) {
                const float   t   = static_cast<float>(i) / static_cast<float>(kSamples);
                const Vector4 val = curve.Evaluate(t);
                const float   x0  = plot.left + prevT * plot.Width();
                const float   x1  = plot.left + t * plot.Width();
                for (uint32_t c = 0; c < ch; ++c) {
                    const float y0 = plot.bottom - std::clamp((prevVal.v[c] - minV) / span, 0.0f, 1.0f) * plot.Height();
                    const float y1 = plot.bottom - std::clamp((val.v[c] - minV) / span, 0.0f, 1.0f) * plot.Height();
                    context.AddLine(x0, y0, x1, y1, stroke, colors[c]);
                }
                prevT   = t;
                prevVal = val;
            }
            const float dotR = std::max(1.8f, 2.0f * theme.scale);
            for (const auto &key : curve.keys) {
                const float kx = plot.left + std::clamp(key.time, 0.0f, 1.0f) * plot.Width();
                const float ky = plot.bottom - std::clamp((key.value.v[0] - minV) / span, 0.0f, 1.0f) * plot.Height();
                context.AddRoundedRect({kx - dotR, ky - dotR, kx + dotR, ky + dotR}, theme.colors.text, dotR);
            }
            context.PopClip();
        }

        void DrawGradientStrip(sky::ui::UIPaintContext &context, const sky::ui::UIRect &strip, const curve::Curve &curve)
        {
            if (strip.Width() <= 2.0f || strip.Height() <= 2.0f) {
                return;
            }
            uc::Checker(context, strip, std::max(4.0f, strip.Height() * 0.5f));
            if (curve.keys.empty()) {
                return;
            }
            constexpr int kSteps = 32;
            const float   stepW  = strip.Width() / static_cast<float>(kSteps);
            for (int i = 0; i < kSteps; ++i) {
                const float t  = (static_cast<float>(i) + 0.5f) / static_cast<float>(kSteps);
                const float x0 = strip.left + stepW * static_cast<float>(i);
                const float x1 = (i + 1 == kSteps) ? strip.right : x0 + stepW + 0.5f;
                context.AddRect({x0, strip.top, x1, strip.bottom}, PackRgba(curve.Evaluate(t)));
            }
        }

    } // namespace

    void CurveReflectedWidget::ResetInteraction(ReflectedWidgetHost &host, ReflectedInteractionReset mode)
    {
        (void)host;
        (void)mode;
        popupEditor.reset();
        openField   = nullptr;
        hoverButton = -1;
        buttons.clear();
        popupTitle.clear();
    }

    void CurveReflectedWidget::Paint(ReflectedWidgetHost &host, sky::ui::UIPaintContext &context, PropertyField &field, const sky::ui::UIRect &rect)
    {
        const UiTheme &th      = host.Skin().Theme();
        const bool     hovered = host.IsHovered(field) || openField == &field;
        host.Skin().DrawField(context, rect, hovered, false);

        curve::Curve curve;
        const bool   hasCurve = ReadCurveValue(field, curve);
        const bool   isColor  = IsColorHint(field) && curve.channels == 4u;
        const float  pad      = std::max(3.0f, th.metrics.hairline);
        const float  badgeW   = std::min(56.0f * th.scale, rect.Width() * 0.35f);

        const sky::ui::UIRect preview{rect.left + pad, rect.top + pad, std::max(rect.left + pad, rect.right - badgeW - pad), rect.bottom - pad};
        const sky::ui::UIRect badge{preview.right + pad, rect.top + pad, rect.right - pad, rect.bottom - pad};

        if (hasCurve && !curve.keys.empty()) {
            if (isColor) {
                const float           splitY = preview.top + preview.Height() * 0.48f;
                const sky::ui::UIRect strip{preview.left, preview.top, preview.right, splitY - 1.0f};
                const sky::ui::UIRect plot{preview.left, splitY + 1.0f, preview.right, preview.bottom};
                DrawGradientStrip(context, strip, curve);
                DrawSparkline(context, plot, curve, true, th);
            } else {
                DrawSparkline(context, preview, curve, false, th);
            }
        } else {
            uc::Text(context, "(empty curve)", th.fonts.small, preview, th.colors.textMuted, host.Text(), uc::HAlign::Center);
        }

        char info[32];
        if (hasCurve && !curve.keys.empty()) {
            std::snprintf(info, sizeof(info), "%s %zuk", ShortInterpLabel(curve.interpolation), curve.keys.size());
        } else {
            std::snprintf(info, sizeof(info), "Edit");
        }
        uc::Text(context, info, th.fonts.small, badge, hovered ? th.colors.text : th.colors.textMuted, host.Text(), uc::HAlign::Right);
    }

    bool CurveReflectedWidget::QueryTooltip(const ReflectedWidgetHost &host,
                                            const PropertyField &,
                                            const sky::ui::UIRect     &rect,
                                            float                      x,
                                            float                      y,
                                            sky::ui::UITooltipTarget  &out) const
    {
        if (!rect.Contains(x, y)) {
            return false;
        }
        out = {1, rect, host.BindingLifetime()};
        return true;
    }

    bool CurveReflectedWidget::BuildTooltip(const PropertyField &field, uint64_t id, std::string &out) const
    {
        if (id != 1) {
            return false;
        }
        curve::Curve curve;
        if (!ReadCurveValue(field, curve)) {
            return false;
        }
        char buf[160];
        if (curve.keys.empty()) {
            std::snprintf(buf, sizeof(buf), "Empty %uch curve\nClick to edit", std::clamp(curve.channels, 1u, 4u));
        } else {
            float minV = 0.0f;
            float maxV = 1.0f;
            ComputeCurveBounds(curve, minV, maxV);
            std::snprintf(buf, sizeof(buf), "%uch %s curve (%zu keys)\nClick to open curve editor", std::clamp(curve.channels, 1u, 4u),
                          FullInterpLabel(curve.interpolation), curve.keys.size());
        }
        out = buf;
        if (!field.control.tooltip.empty()) {
            out += "\n" + field.control.tooltip;
        }
        return true;
    }

    void CurveReflectedWidget::LayoutPopup(const UiTheme &theme)
    {
        const float pad  = theme.metrics.controlPad;
        const float barH = theme.metrics.headerHeight;
        headerRect       = {popupRect.left + pad, popupRect.top + 2.0f, popupRect.right - pad, popupRect.top + barH};
        editorRect       = {popupRect.left + pad, popupRect.top + barH + 2.0f, popupRect.right - pad, popupRect.bottom - pad};

        struct ButtonSpec {
            HeaderAction action;
            const char  *label;
            float        width;
        };
        const float      s      = theme.scale;
        const ButtonSpec spec[] = {
            {HeaderAction::SetLinear, "Lin", 32.0f * s},
            {HeaderAction::SetCubic, "Cub", 34.0f * s},
            {HeaderAction::SetStep, "Stp", 32.0f * s},
            {HeaderAction::AddKey, "+Key", 38.0f * s},
            {HeaderAction::RemoveSelected, "-Key", 38.0f * s},
            {HeaderAction::FrameAll, "Fit", 30.0f * s},
            {HeaderAction::Close, "X", 24.0f * s},
        };
        const float gap  = 4.0f * s;
        float       curR = headerRect.right;
        buttons.resize(std::size(spec));
        for (int i = static_cast<int>(std::size(spec)) - 1; i >= 0; --i) {
            const float w = spec[i].width;
            buttons[i]    = {spec[i].action, spec[i].label,
                             {curR - w, headerRect.top + 3.0f, curR, headerRect.bottom - 3.0f}};
            curR -= w + gap;
        }
        if (popupEditor) {
            popupEditor->Arrange(editorRect);
        }
    }

    void CurveReflectedWidget::OpenPopup(ReflectedWidgetHost &host, PropertyField &field, const sky::ui::UIRect &controlRect)
    {
        popupEditor.reset();
        openField  = &field;
        popupTitle = field.label.empty() ? field.descriptor.GetDisplayName() : field.label;
        popupColor = IsColorHint(field);
        hoverButton = -1;

        curve::Curve initial;
        if (ReadCurveValue(field, initial)) {
            cachedCurve = SeedEditableCurve(initial, popupColor);
        } else {
            cachedCurve = SeedEditableCurve(curve::Curve{}, popupColor);
        }

        const UiTheme        &theme  = host.Skin().Theme();
        const sky::ui::UIRect bounds = host.ViewBounds();
        const float           pad    = theme.metrics.controlPad;
        const float           maxW   = std::max(280.0f * theme.scale, bounds.Width() - pad * 2.0f);
        const float           maxH   = std::max(220.0f * theme.scale, bounds.Height() - pad * 2.0f);
        const float           w      = std::min(540.0f * theme.scale, maxW);
        const float           h      = std::min(340.0f * theme.scale, maxH);

        float left = controlRect.left;
        float top  = controlRect.bottom + pad * 0.5f;
        if (top + h > bounds.bottom - pad) {
            top = controlRect.top - h - pad * 0.5f;
        }
        top  = std::clamp(top, bounds.top + pad, std::max(bounds.top + pad, bounds.bottom - h - pad));
        left = std::clamp(left, bounds.left + pad, std::max(bounds.left + pad, bounds.right - w - pad));
        popupRect = {left, top, left + w, top + h};

        ReflectedWidgetHost *hostPtr  = &host;
        PropertyField       *f        = &field;
        const auto           lifetime = host.BindingLifetime();
        const bool           isColor  = popupColor;

        CurveEditorCallbacks callbacks;
        callbacks.makeEdit = [hostPtr, f, lifetime](std::string, curve::Curve next) -> UndoCommandPtr {
            if (lifetime.expired()) {
                return {};
            }
            std::string error;
            if (!next.Validate(error)) {
                return {};
            }
            return hostPtr->Form().MakeEditCommand(*f, Any(std::move(next)));
        };
        callbacks.current = [this, hostPtr, f, lifetime, isColor]() -> const curve::Curve & {
            if (!lifetime.expired()) {
                hostPtr->Form().SyncFieldStorage(*f);
                curve::Curve fresh;
                if (ReadCurveValue(*f, fresh)) {
                    cachedCurve = fresh.keys.empty() ? SeedEditableCurve(fresh, isColor) : std::move(fresh);
                }
            }
            return cachedCurve;
        };
        callbacks.onCommitted = [hostPtr, lifetime]() {
            if (!lifetime.expired()) {
                hostPtr->Form().NotifyChanged();
                hostPtr->MarkDirty();
            }
        };

        popupEditor = std::make_unique<CurveEditorWidget>(host.Text(), host.Commands(), std::move(callbacks));
        popupEditor->SetColorPreview(popupColor);
        popupEditor->SetCurve(cachedCurve);
        LayoutPopup(theme);
    }

    void CurveReflectedWidget::ClosePopup(ReflectedWidgetHost &host, bool refresh)
    {
        popupEditor.reset();
        openField   = nullptr;
        hoverButton = -1;
        buttons.clear();
        if (refresh) {
            host.RefreshForm();
        } else {
            host.MarkDirty();
        }
    }

    bool CurveReflectedWidget::OnDown(ReflectedWidgetHost        &host,
                                      PropertyField              &field,
                                      const sky::ui::UIPointerEvent &,
                                      const sky::ui::UIRect      &rect)
    {
        OpenPopup(host, field, rect);
        host.MarkDirty();
        return true;
    }

    void CurveReflectedWidget::PaintPopup(ReflectedWidgetHost &host, sky::ui::UIPaintContext &context)
    {
        if (!popupEditor || !openField) {
            return;
        }
        popupEditor->Tick(0.0f);
        const UiTheme &th = host.Skin().Theme();
        LayoutPopup(th);

        host.Skin().DrawPopup(context, popupRect);
        const float titleRight = buttons.empty() ? headerRect.right : buttons.front().rect.left - 6.0f;
        uc::Text(context, popupTitle, th.fonts.title, {headerRect.left, headerRect.top, titleRight, headerRect.bottom}, th.colors.text, host.Text());

        const auto interp = popupEditor->GetCurve().interpolation;
        for (int i = 0; i < static_cast<int>(buttons.size()); ++i) {
            const auto &btn = buttons[i];
            bool        active  = false;
            bool        enabled = true;
            switch (btn.action) {
            case HeaderAction::SetLinear: active = interp == curve::CurveInterpolation::LINEAR; break;
            case HeaderAction::SetCubic: active = interp == curve::CurveInterpolation::CUBIC; break;
            case HeaderAction::SetStep: active = interp == curve::CurveInterpolation::STEP; break;
            case HeaderAction::AddKey: enabled = popupEditor->CanExecute(CurveEditorCommand::AddKey); break;
            case HeaderAction::RemoveSelected: enabled = popupEditor->CanExecute(CurveEditorCommand::RemoveSelected); break;
            case HeaderAction::FrameAll:
            case HeaderAction::Close: break;
            }
            const uint32_t bg = active                ? th.colors.accent
                                : (i == hoverButton)  ? th.colors.fieldHover
                                                      : th.colors.field;
            const uint32_t fg = active ? th.colors.textOnAccent : (enabled ? th.colors.text : th.colors.textDisabled);
            uc::RoundedField(context, btn.rect, bg, active ? th.colors.accentHover : th.colors.borderSoft, th.metrics.buttonRadius);
            uc::Text(context, btn.label, th.fonts.small, btn.rect, fg, host.Text(), uc::HAlign::Center);
        }

        popupEditor->Paint(context);
    }

    bool CurveReflectedWidget::OnPopupPointer(ReflectedWidgetHost &host, const sky::ui::UIPointerEvent &event)
    {
        if (!popupEditor || !openField) {
            return false;
        }
        popupEditor->Tick(0.0f);
        LayoutPopup(host.Skin().Theme());

        if (event.action == sky::ui::UIPointerAction::MOVE) {
            int hover = -1;
            for (int i = 0; i < static_cast<int>(buttons.size()); ++i) {
                if (buttons[i].rect.Contains(event.x, event.y)) {
                    hover = i;
                    break;
                }
            }
            if (hover != hoverButton) {
                hoverButton = hover;
                host.MarkDirty();
            }
        }

        if (event.action == sky::ui::UIPointerAction::DOWN) {
            if (!popupRect.Contains(event.x, event.y) && !popupEditor->WantsPointerCapture()) {
                ClosePopup(host, true);
                return true;
            }
            for (const auto &btn : buttons) {
                if (!btn.rect.Contains(event.x, event.y)) {
                    continue;
                }
                switch (btn.action) {
                case HeaderAction::SetLinear: popupEditor->Execute(CurveEditorCommand::SetLinear); break;
                case HeaderAction::SetCubic: popupEditor->Execute(CurveEditorCommand::SetCubic); break;
                case HeaderAction::SetStep: popupEditor->Execute(CurveEditorCommand::SetStep); break;
                case HeaderAction::AddKey: popupEditor->Execute(CurveEditorCommand::AddKey); break;
                case HeaderAction::RemoveSelected: popupEditor->Execute(CurveEditorCommand::RemoveSelected); break;
                case HeaderAction::FrameAll: popupEditor->Execute(CurveEditorCommand::FrameAll); break;
                case HeaderAction::Close: ClosePopup(host, true); return true;
                }
                host.MarkDirty();
                return true;
            }
        }

        if (popupEditor->WantsPointerCapture() || editorRect.Contains(event.x, event.y)) {
            (void)popupEditor->OnPointerEvent(event);
            host.MarkDirty();
            return true;
        }
        return true;
    }

    bool CurveReflectedWidget::OnPopupKey(ReflectedWidgetHost &host, const sky::ui::UIKeyEvent &event)
    {
        if (!popupEditor || !openField) {
            return false;
        }
        popupEditor->Tick(0.0f);
        if (popupEditor->OnKeyEvent(event) == sky::ui::UIEventResult::HANDLED) {
            host.MarkDirty();
            return true;
        }
        if (event.action == sky::ui::UIKeyAction::DOWN && popupEditor->AcceptsCommandShortcuts()) {
            if (event.keyCode == kKeyDelete || event.keyCode == kKeyBackspace) {
                popupEditor->Execute(CurveEditorCommand::RemoveSelected);
                host.MarkDirty();
                return true;
            }
            if (event.keyCode == kKeyF) {
                popupEditor->Execute(CurveEditorCommand::FrameAll);
                host.MarkDirty();
                return true;
            }
        }
        return true;
    }

    bool CurveReflectedWidget::OnPopupTextInput(ReflectedWidgetHost &host, const sky::ui::UITextInputEvent &event)
    {
        if (!popupEditor || !openField) {
            return false;
        }
        popupEditor->Tick(0.0f);
        if (popupEditor->OnTextInput(event) == sky::ui::UIEventResult::HANDLED) {
            host.MarkDirty();
            return true;
        }
        return false;
    }

    bool CurveReflectedWidget::OnEscape(ReflectedWidgetHost &host)
    {
        if (!popupEditor || !openField) {
            return false;
        }
        if (popupEditor->Editing()) {
            popupEditor->Cancel();
            host.MarkDirty();
            return true;
        }
        ClosePopup(host, true);
        return true;
    }

} // namespace sky::editor
