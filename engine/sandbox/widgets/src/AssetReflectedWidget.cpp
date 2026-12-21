//
// Created on 2026/10/04.
//

#include <editor/widgets/AssetReflectedWidget.h>

#include "PackedTooltipId.h"

#include <editor/core/asset/EditorCurvePreview.h>
#include <editor/core/command/CommandService.h>
#include <editor/ui/UiDraw.h>

#include <core/util/Uuid.h>
#include <framework/asset/AssetRef.h>
#include <framework/serialization/ReflectionVisitor.h>

#include <ui/UIPaintContext.h>
#include <ui/text/UITextSystem.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

namespace sky::editor {

    namespace {
        namespace uc = uidraw;

        const Uuid *ReadAssetUuid(const Any &value)
        {
            if (!value || value.Info() == nullptr || value.Data() == nullptr) {
                return nullptr;
            }
            if (const auto *refInfo = GetAssetRefInfo(value.Info()); refInfo != nullptr && refInfo->readUuid != nullptr) {
                return &refInfo->readUuid(value.Data());
            }
            return value.GetAsConst<Uuid>();
        }

        Any MakeAssetEditValue(const TypeInfoRT *targetType, const Uuid &id)
        {
            if (const auto *refInfo = GetAssetRefInfo(targetType); refInfo != nullptr && refInfo->writeUuid != nullptr) {
                Any out = MakeDefaultReflectedAny(targetType);
                if (out) {
                    refInfo->writeUuid(out.Data(), id);
                    return out;
                }
            }
            return Any(id);
        }
        const std::string &PickerType(const EditorControl &control)
        {
            return !control.assetType.empty() ? control.assetType : control.editorHint;
        }

        void PaintMiniCurveSparkline(sky::ui::UIPaintContext &context,
                                     const sky::ui::UIRect   &rect,
                                     const curve::Curve      &curve,
                                     const UiTheme           &theme)
        {
            if (rect.Width() <= 4.0f || rect.Height() <= 4.0f || curve.keys.empty()) {
                return;
            }
            const uint32_t ch   = std::clamp(curve.channels, 1u, 4u);
            float          minV = 0.0f;
            float          maxV = 1.0f;
            bool           any  = false;
            for (const auto &key : curve.keys) {
                for (uint32_t c = 0; c < ch; ++c) {
                    const float v = key.value.v[c];
                    if (std::isfinite(v)) {
                        minV = any ? std::min(minV, v) : v;
                        maxV = any ? std::max(maxV, v) : v;
                        any  = true;
                    }
                }
            }
            if (!any) {
                minV = 0.0f;
                maxV = 1.0f;
            }
            if (maxV - minV < 1e-4f) {
                minV -= 0.5f;
                maxV += 0.5f;
            }
            const float span = std::max(1e-5f, maxV - minV);
            uc::RoundedField(context, rect, theme.colors.window, theme.colors.borderSoft, 2.0f);
            const sky::ui::UIRect plot{rect.left + 2.0f, rect.top + 2.0f, rect.right - 2.0f, rect.bottom - 2.0f};
            if (plot.Width() <= 1.0f || plot.Height() <= 1.0f) {
                return;
            }
            const uint32_t colors[4] = {theme.colors.accentHover, theme.colors.gizmoX, theme.colors.gizmoY, theme.colors.gizmoZ};
            context.PushClip(plot);
            constexpr int kSteps = 24;
            float         prevT  = 0.0f;
            Vector4       prevV  = curve.Evaluate(prevT);
            for (int i = 1; i <= kSteps; ++i) {
                const float   t  = static_cast<float>(i) / static_cast<float>(kSteps);
                const Vector4 v  = curve.Evaluate(t);
                const float   x0 = plot.left + prevT * plot.Width();
                const float   x1 = plot.left + t * plot.Width();
                for (uint32_t c = 0; c < ch; ++c) {
                    const float y0 = plot.bottom - std::clamp((prevV.v[c] - minV) / span, 0.0f, 1.0f) * plot.Height();
                    const float y1 = plot.bottom - std::clamp((v.v[c] - minV) / span, 0.0f, 1.0f) * plot.Height();
                    context.AddLine(x0, y0, x1, y1, std::max(1.0f, 1.2f * theme.scale), colors[c]);
                }
                prevT = t;
                prevV = v;
            }
            context.PopClip();
        }
    } // namespace

    void AssetReflectedWidget::FormatLabel(const PropertyField &field, std::string &outLabel, bool &outValid) const
    {
        outLabel          = "(none)";
        outValid          = true;
        Any         value = field.descriptor.GetValue();
        const Uuid *id    = ReadAssetUuid(value);
        if (id == nullptr || !(*id)) {
            return;
        }
        outLabel                     = id->ToString();
        IEditorAssetCatalog *catalog = source ? source : GetEditorAssetCatalog();
        if (catalog == nullptr) {
            return;
        }
        EditorAssetItem item;
        const bool      found = catalog->Find(*id, item);
        if (found && (!item.path.empty() || !item.name.empty()))
            outLabel = item.path.empty() ? item.name : item.path;
        const std::string &expectedType = PickerType(field.control);
        if (!expectedType.empty())
            outValid = found && item.type == expectedType;
    }

    void AssetReflectedWidget::Paint(ReflectedWidgetHost &host, sky::ui::UIPaintContext &context, PropertyField &field, const sky::ui::UIRect &rect)
    {
        const UiTheme   &th = host.Skin().Theme();
        const UiMetrics &m  = th.metrics;
        std::string      label;
        bool             valid = true;
        FormatLabel(field, label, valid);
        const float           browseW = m.indentSmall + m.checkboxPad;
        const sky::ui::UIRect box{rect.left, rect.top, std::max(rect.left, rect.right - browseW - m.checkboxPad * 2.0f), rect.bottom};
        const sky::ui::UIRect browse{box.right + m.checkboxPad * 2.0f, rect.top, rect.right, rect.bottom};
        host.Skin().DrawField(context, box, false, !valid);

        float textRight = box.right - m.checkboxPad * 2.0f;
        if (PickerType(field.control) == "Curve") {
            const Any   value = field.descriptor.GetValue();
            const Uuid *id    = ReadAssetUuid(value);
            curve::Curve preview;
            if (id != nullptr && *id && TryResolveEditorCurvePreview(*id, preview) && !preview.keys.empty()) {
                const float previewW = std::min(56.0f * th.scale, box.Width() * 0.35f);
                if (previewW >= 24.0f * th.scale) {
                    const sky::ui::UIRect spark{box.right - previewW - 2.0f, box.top + 2.0f, box.right - 2.0f, box.bottom - 2.0f};
                    PaintMiniCurveSparkline(context, spark, preview, th);
                    textRight = spark.left - m.checkboxPad * 2.0f;
                }
            }
        }
        uc::Text(context, label, th.fonts.value, sky::ui::UIRect{box.left + m.cellPadding, box.top, std::max(box.left + m.cellPadding, textRight), box.bottom},
                 valid ? th.colors.text : th.colors.error, host.Text());
        host.Skin().DrawField(context, browse, host.IsHovered(field), false);
        uc::Text(context, "...", th.fonts.value, browse, th.colors.text, host.Text(), uc::HAlign::Center);
    }

    void AssetReflectedWidget::ResetInteraction(ReflectedWidgetHost &host, ReflectedInteractionReset mode)
    {
        (void)host;
        (void)mode;
        openField = nullptr;
        hoverItem = -1;
        itemRects.clear();
        items.clear();
    }

    bool AssetReflectedWidget::QueryTooltip(
        const ReflectedWidgetHost &host, const PropertyField &, const sky::ui::UIRect &rect, float x, float y, sky::ui::UITooltipTarget &out) const
    {
        const auto           &metrics = host.Skin().Theme().metrics;
        const sky::ui::UIRect value{rect.left, rect.top, std::max(rect.left, rect.right - metrics.indentSmall - metrics.checkboxPad * 3.f),
                                    rect.bottom};
        if (!value.Contains(x, y))
            return false;
        out = {1, value, host.BindingLifetime()};
        return true;
    }

    bool AssetReflectedWidget::FormatTooltip(const Uuid &id, const std::string &expectedType, std::string &out) const
    {
        std::string text;
        bool        showExpectedType = false;
        if (!id) {
            text             = "No asset selected";
            showExpectedType = true;
        } else {
            auto           *catalog = source ? source : GetEditorAssetCatalog();
            EditorAssetItem item;
            if (!catalog) {
                text             = "Asset catalog unavailable";
                showExpectedType = true;
            } else if (!catalog->Find(id, item)) {
                text             = "Missing asset";
                showExpectedType = true;
            } else {
                text = item.path.empty() ? item.name : item.path;
                if (text.empty())
                    text = "Asset path unavailable";
                if (!item.type.empty())
                    text += "\nType: " + item.type;
                if (item.type.empty())
                    showExpectedType = true;
                else if (!expectedType.empty() && item.type != expectedType)
                    text += "\nType mismatch: expected " + expectedType;
                if (item.state == AssetCookState::Cooking)
                    text += "\nCooking";
                else if (item.state == AssetCookState::Failed)
                    text += "\nCook failed";
                if (!item.error.empty())
                    text += "\nError: " + item.error;
            }
        }
        if (showExpectedType && !expectedType.empty())
            text += "\nExpected type: " + expectedType;
        if (expectedType == "Curve" && id) {
            curve::Curve preview;
            if (TryResolveEditorCurvePreview(id, preview) && !preview.keys.empty()) {
                const char *mode = preview.interpolation == curve::CurveInterpolation::CUBIC ? "cubic"
                                   : preview.interpolation == curve::CurveInterpolation::STEP ? "step"
                                                                                              : "linear";
                char summary[96];
                std::snprintf(summary, sizeof(summary), "\nCurve: %uch %s (%zu keys)", std::clamp(preview.channels, 1u, 4u), mode,
                              preview.keys.size());
                text += summary;
            }
        }
        if (id)
            text += "\nGUID: " + id.ToString();
        out = std::move(text);
        return true;
    }

    bool AssetReflectedWidget::BuildTooltip(const PropertyField &field, uint64_t id, std::string &out) const
    {
        if (id != 1)
            return false;
        const Any   value = field.descriptor.GetValue();
        const auto *asset = ReadAssetUuid(value);
        return asset && FormatTooltip(*asset, PickerType(field.control), out);
    }

    bool AssetReflectedWidget::QueryPopupTooltip(float x, float y, sky::ui::UITooltipTarget &out) const
    {
        if (!openField)
            return false;
        for (size_t i = 0; i < itemRects.size(); ++i) {
            if (itemRects[i].Contains(x, y)) {
                out = {PackTooltipId(popupGeneration, static_cast<uint32_t>(firstItem + i + 1)), itemRects[i], {}};
                return true;
            }
        }
        return false;
    }

    bool AssetReflectedWidget::BuildPopupTooltip(uint64_t id, std::string &out) const
    {
        const auto index = TooltipOrdinal(id);
        if (!openField || !TooltipGenerationMatches(id, popupGeneration) || !index || index > items.size())
            return false;
        return FormatTooltip(items[index - 1].uuid, PickerType(openField->control), out);
    }

    void AssetReflectedWidget::Open(PropertyField &field, const sky::ui::UIRect &control, const sky::ui::UIRect &bounds, const UiTheme &theme)
    {
        ++popupGeneration;
        openField = &field;
        hoverItem = -1;
        firstItem = 0;
        items.clear();
        IEditorAssetCatalog *catalog = source ? source : GetEditorAssetCatalog();
        if (catalog != nullptr) {
            items = catalog->Gather(PickerType(field.control));
        }
        const UiMetrics &m     = theme.metrics;
        const float      pad   = m.checkboxPad;
        const float      w     = std::max(control.Width() + m.padX * 8.0f, m.popupMinWidth);
        const int        count = static_cast<int>(items.size());
        const float      rowH  = m.popupItemHeight;
        const float      h     = std::min(m.popupMaxHeight, rowH * static_cast<float>(std::max(count, 1)) + pad * 3.0f);
        float            left  = control.left;
        float            top   = control.bottom + pad;
        if (top + h > bounds.bottom - pad * 2.0f) {
            top = control.top - h - pad;
        }
        left      = std::max(bounds.left + pad * 2.0f, std::min(left, bounds.right - w - pad * 2.0f));
        popupRect = sky::ui::UIRect{left, top, left + w, top + h};
        itemRects.clear();
        for (int i = 0; i < count; ++i) {
            const float iy = popupRect.top + pad * 1.5f + rowH * static_cast<float>(i);
            if (iy + rowH > popupRect.bottom - pad * 1.5f) {
                break;
            }
            itemRects.push_back(sky::ui::UIRect{popupRect.left + pad, iy, popupRect.right - pad, iy + rowH});
        }
    }

    bool
    AssetReflectedWidget::OnDown(ReflectedWidgetHost &host, PropertyField &field, const sky::ui::UIPointerEvent &event, const sky::ui::UIRect &rect)
    {
        (void)event;
        Open(field, rect, host.ViewBounds(), host.Skin().Theme());
        host.MarkDirty();
        return true;
    }

    void AssetReflectedWidget::Select(ReflectedWidgetHost &host, int index)
    {
        if (openField == nullptr || index < 0 || index >= static_cast<int>(items.size())) {
            return;
        }
        PropertyField *field = openField;
        const Uuid     id    = items[index].uuid;
        openField            = nullptr;
        itemRects.clear();
        items.clear();
        host.Form().RequestEdit(*field, MakeAssetEditValue(field->descriptor.GetType(), id), host.Commands());
        host.RefreshForm();
    }

    void AssetReflectedWidget::PaintPopup(ReflectedWidgetHost &host, sky::ui::UIPaintContext &context)
    {
        if (openField == nullptr) {
            return;
        }
        const UiTheme &th = host.Skin().Theme();
        host.Skin().DrawPopup(context, popupRect);
        if (items.empty()) {
            uc::Text(context, "<no assets of type '" + PickerType(openField->control) + "'>", th.fonts.small,
                     sky::ui::UIRect{popupRect.left + 8.0f, popupRect.top + 3.0f, popupRect.right - 6.0f, popupRect.top + 23.0f}, th.colors.textMuted,
                     host.Text());
        }
        Any         value   = openField->descriptor.GetValue();
        const Uuid *current = ReadAssetUuid(value);
        for (size_t i = 0; i < itemRects.size(); ++i) {
            const auto &item     = items[firstItem + i];
            const bool  selected = current != nullptr && item.uuid == *current;
            host.Skin().DrawPopupItem(context, itemRects[i], static_cast<int>(i) == hoverItem, selected);
            const std::string &label = item.path.empty() ? item.name : item.path;
            uc::Text(context, label, th.fonts.small,
                     sky::ui::UIRect{itemRects[i].left + 8.0f, itemRects[i].top, itemRects[i].right - 6.0f, itemRects[i].bottom}, th.colors.text,
                     host.Text());
        }
    }

    bool AssetReflectedWidget::OnPopupPointer(ReflectedWidgetHost &host, const sky::ui::UIPointerEvent &event)
    {
        if (openField == nullptr) {
            return false;
        }
        if (event.action == sky::ui::UIPointerAction::WHEEL) {
            const auto maximum = items.size() - itemRects.size();
            if (event.wheelDelta > 0)
                firstItem = firstItem ? firstItem - 1 : 0;
            else if (event.wheelDelta < 0)
                firstItem = std::min(maximum, firstItem + 1);
            hoverItem = -1;
            host.MarkDirty();
            return true;
        }
        if (event.action == sky::ui::UIPointerAction::MOVE) {
            int hover = -1;
            for (size_t i = 0; i < itemRects.size(); ++i) {
                if (itemRects[i].Contains(event.x, event.y)) {
                    hover = static_cast<int>(i);
                    break;
                }
            }
            if (hover != hoverItem) {
                hoverItem = hover;
                host.MarkDirty();
            }
            return true;
        }
        // The release that opened the popup belongs to the original field click.
        if (event.action == sky::ui::UIPointerAction::DOWN) {
            for (size_t i = 0; i < itemRects.size(); ++i) {
                if (itemRects[i].Contains(event.x, event.y)) {
                    Select(host, static_cast<int>(firstItem + i));
                    return true;
                }
            }
            openField = nullptr;
            itemRects.clear();
            host.MarkDirty();
            return true;
        }
        return true;
    }

    bool AssetReflectedWidget::OnEscape(ReflectedWidgetHost &host)
    {
        (void)host;
        if (openField != nullptr) {
            openField = nullptr;
            return true;
        }
        return false;
    }

} // namespace sky::editor
