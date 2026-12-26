//
// Created on 2026/12/21.
//

#include <water/editor/WaterEditorService.h>

#include <array>
#include <cstdlib>
#include <editor/core/extension/EditorActionRegistry.h>
#include <editor/core/property/PropertyUiMetaRegistry.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>

namespace sky::water {
    namespace {
        struct DebugActionSpec {
            const char                    *id;
            const char                    *label;
            int32_t                        order;
            std::optional<WaterDebugView>  view;
        };

        constexpr std::array<DebugActionSpec, 14> kDebugActions = {{
            {"water.debug.auto", "Use Component Setting", 0, std::nullopt},
            {"water.debug.none", "Shaded (Force None)", 1, WaterDebugView::NONE},
            {"water.debug.depth", "Water Depth", 2, WaterDebugView::WATER_DEPTH},
            {"water.debug.normal", "Surface Normal", 3, WaterDebugView::SURFACE_NORMAL},
            {"water.debug.flow", "Flow Velocity", 4, WaterDebugView::FLOW_VELOCITY},
            {"water.debug.foam", "Foam Mask", 5, WaterDebugView::FOAM_MASK},
            {"water.debug.quadtree", "Quadtree LOD", 6, WaterDebugView::QUADTREE_LOD},
            {"water.debug.wireframe", "Wireframe", 7, WaterDebugView::WIREFRAME},
            {"water.debug.octree", "Octree / Spatial Cells", 8, WaterDebugView::OCTREE_SPATIAL},
            {"water.debug.velocity", "Wave Velocity", 9, WaterDebugView::WAVE_VELOCITY},
            {"water.debug.energy", "Wave Energy", 10, WaterDebugView::WAVE_ENERGY},
            {"water.debug.particles", "Wave Particles", 11, WaterDebugView::WAVE_PARTICLES},
            {"water.debug.fft", "FFT Cascades", 12, WaterDebugView::FFT_CASCADES},
            {"water.debug.anomalies", "Anomaly Patches", 13, WaterDebugView::ANOMALY_PATCHES},
        }};
        static_assert(kDebugActions.size() == static_cast<size_t>(WaterDebugView::END) + 1u);

        constexpr const char *CYCLE_ACTION = "water.debug.cycle";
        constexpr const char *SUBMENU_NAME = "Water Debug";
    } // namespace

    bool WaterEditorService::Register()
    {
        const auto self = weak_from_this().lock();
        if (!active || registered || !self)
            return false;

        if (const char *env = std::getenv("SKY_WATER_DEBUG_VIEW"); env != nullptr && env[0] != '\0') {
            if (const auto parsed = ParseWaterDebugViewName(env))
                WaterDebugViewOverride::Get()->SetOverride(*parsed);
        }

        auto      *actions = editor::EditorActionRegistry::Get();
        const auto weak    = weak_from_this();

        for (const auto &spec : kDebugActions) {
            editor::EditorAction action;
            action.id        = spec.id;
            action.label     = spec.label;
            action.menu      = editor::EditorMenu::View;
            action.submenu   = SUBMENU_NAME;
            action.order     = spec.order;
            action.checkable = true;
            action.checked   = [weak, target = spec.view] {
                const auto service = weak.lock();
                return service && service->GetDebugViewOverride() == target;
            };
            action.invoke = [weak, target = spec.view] {
                if (const auto service = weak.lock())
                    service->SetDebugViewOverride(target);
            };
            actions->Add(std::move(action));
        }

        editor::EditorAction cycle;
        cycle.id      = CYCLE_ACTION;
        cycle.label   = "Cycle Water Debug View";
        cycle.menu    = editor::EditorMenu::View;
        cycle.submenu = SUBMENU_NAME;
        cycle.order   = 20;
        cycle.invoke  = [weak] {
            if (const auto service = weak.lock())
                service->CycleDebugView();
        };
        actions->Add(std::move(cycle));

        auto *uiMeta = editor::PropertyUiMetaRegistry::Get();
        uiMeta->ForType<CustomMeshSettings>().Member("meshAsset", editor::PropertyUiMeta{.assetType = "AuroraMesh"});
        uiMeta->ForType<RiverBodyParams>()
            .Member("flowMapAsset", editor::PropertyUiMeta{.assetType = "AuroraTexture"})
            .Member("customMeshAsset", editor::PropertyUiMeta{.assetType = "AuroraMesh"});
        uiMeta->ForType<WaterfallBodyParams>()
            .Member("flowMapAsset", editor::PropertyUiMeta{.assetType = "AuroraTexture"})
            .Member("customMeshAsset", editor::PropertyUiMeta{.assetType = "AuroraMesh"});

        registered = true;
        return true;
    }

    void WaterEditorService::Unregister()
    {
        if (!registered)
            return;
        auto *actions = editor::EditorActionRegistry::Get();
        for (const auto &spec : kDebugActions)
            actions->Remove("global", spec.id);
        actions->Remove("global", CYCLE_ACTION);
        auto *uiMeta = editor::PropertyUiMetaRegistry::Get();
        uiMeta->UnregisterType(TypeInfo<CustomMeshSettings>::RegisteredId());
        uiMeta->UnregisterType(TypeInfo<RiverBodyParams>::RegisteredId());
        uiMeta->UnregisterType(TypeInfo<WaterfallBodyParams>::RegisteredId());
        WaterDebugViewOverride::Get()->ClearOverride();
        registered = false;
    }

    void WaterEditorService::Deactivate()
    {
        Unregister();
        active = false;
    }

    void WaterEditorService::SetDebugViewOverride(std::optional<WaterDebugView> view) noexcept
    {
        WaterDebugViewOverride::Get()->SetOverride(view);
    }

    std::optional<WaterDebugView> WaterEditorService::GetDebugViewOverride() const noexcept
    {
        return WaterDebugViewOverride::Get()->GetOverride();
    }

    void WaterEditorService::CycleDebugView() noexcept
    {
        const auto current = GetDebugViewOverride();
        if (!current.has_value()) {
            SetDebugViewOverride(WaterDebugView::NONE);
            return;
        }
        const uint32_t next = static_cast<uint32_t>(*current) + 1u;
        if (next >= static_cast<uint32_t>(WaterDebugView::END))
            SetDebugViewOverride(std::nullopt);
        else
            SetDebugViewOverride(static_cast<WaterDebugView>(next));
    }
} // namespace sky::water
