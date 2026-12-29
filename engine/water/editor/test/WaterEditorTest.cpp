//
// Created on 2026/12/21.
//

#include <water/editor/WaterEditorService.h>

#include <array>
#include <editor/core/extension/EditorActionRegistry.h>
#include <editor/core/property/PropertyUiMetaRegistry.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <framework/world/Actor.h>
#include <framework/world/World.h>
#include <framework/world/WorldDesc.h>
#include <gtest/gtest.h>
#include <water/adaptor/WaterFrameEvaluator.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterSystem.h>

using namespace sky;
using namespace sky::editor;
using namespace sky::water;

namespace {
    constexpr std::array<const char *, 14> kCheckableActionIds = {{
        "water.debug.auto",
        "water.debug.none",
        "water.debug.depth",
        "water.debug.normal",
        "water.debug.flow",
        "water.debug.foam",
        "water.debug.quadtree",
        "water.debug.wireframe",
        "water.debug.octree",
        "water.debug.velocity",
        "water.debug.energy",
        "water.debug.particles",
        "water.debug.fft",
        "water.debug.anomalies",
    }};

    class WaterEditorTest : public testing::Test {
    protected:
        void SetUp() override
        {
            EditorActionRegistry::Get()->Clear();
            WaterDebugViewOverride::Get()->ClearOverride();
            std::string error;
            ASSERT_TRUE(RegisterWaterWorld(error)) << error;
        }
        void TearDown() override
        {
            UnregisterWaterWorld();
            WaterDebugViewOverride::Get()->ClearOverride();
            EditorActionRegistry::Get()->Clear();
        }
    };
} // namespace

TEST_F(WaterEditorTest, RegistersAllWaterDebugActionsAndCyclesCleanly)
{
    auto service = std::make_shared<WaterEditorService>();
    ASSERT_TRUE(service->Register());
    EXPECT_FALSE(service->Register());

    auto *registry = EditorActionRegistry::Get();
    for (const char *id : kCheckableActionIds) {
        const auto *action = registry->Find(id);
        ASSERT_NE(action, nullptr) << id;
        EXPECT_EQ(action->menu, EditorMenu::View);
        EXPECT_EQ(action->submenu, "Water Debug");
        EXPECT_TRUE(action->checkable);
    }
    const auto *cycleAction = registry->Find("water.debug.cycle");
    ASSERT_NE(cycleAction, nullptr);
    EXPECT_EQ(cycleAction->menu, EditorMenu::View);
    EXPECT_EQ(cycleAction->submenu, "Water Debug");

    // Default state: only "auto" is checked.
    EXPECT_TRUE(registry->ResolveState(registry->GetSnapshot("water.debug.auto")).checked);
    EXPECT_FALSE(registry->ResolveState(registry->GetSnapshot("water.debug.wireframe")).checked);

    ASSERT_TRUE(registry->Invoke("water.debug.wireframe"));
    EXPECT_EQ(WaterDebugViewOverride::Get()->GetOverride(), WaterDebugView::WIREFRAME);
    EXPECT_TRUE(registry->ResolveState(registry->GetSnapshot("water.debug.wireframe")).checked);
    EXPECT_FALSE(registry->ResolveState(registry->GetSnapshot("water.debug.auto")).checked);

    ASSERT_TRUE(registry->Invoke("water.debug.energy"));
    EXPECT_EQ(WaterDebugViewOverride::Get()->GetOverride(), WaterDebugView::WAVE_ENERGY);
    EXPECT_TRUE(registry->ResolveState(registry->GetSnapshot("water.debug.energy")).checked);
    EXPECT_FALSE(registry->ResolveState(registry->GetSnapshot("water.debug.wireframe")).checked);

    ASSERT_TRUE(registry->Invoke("water.debug.auto"));
    EXPECT_FALSE(WaterDebugViewOverride::Get()->GetOverride().has_value());

    // Cycle: auto -> NONE(0) -> ... -> FFT_CASCADES(11) -> auto
    for (uint32_t expected = 0u; expected < static_cast<uint32_t>(WaterDebugView::END); ++expected) {
        ASSERT_TRUE(registry->Invoke("water.debug.cycle"));
        EXPECT_EQ(WaterDebugViewOverride::Get()->GetOverride(), static_cast<WaterDebugView>(expected));
    }
    ASSERT_TRUE(registry->Invoke("water.debug.cycle"));
    EXPECT_FALSE(WaterDebugViewOverride::Get()->GetOverride().has_value());

    service->Deactivate();
    for (const char *id : kCheckableActionIds)
        EXPECT_EQ(registry->Find(id), nullptr) << id;
    EXPECT_EQ(registry->Find("water.debug.cycle"), nullptr);
    EXPECT_FALSE(service->Register());
}

TEST_F(WaterEditorTest, RegistersAndUnregistersAssetTypeUiMetaOverlays)
{
    auto  service = std::make_shared<WaterEditorService>();
    auto *uiMeta  = PropertyUiMetaRegistry::Get();

    ASSERT_TRUE(service->Register());
    auto expectAssetType = [&](const Uuid &typeId, std::string_view memberName, std::string_view expected) {
        const auto *meta = uiMeta->Find(typeId, memberName);
        ASSERT_NE(meta, nullptr) << memberName;
        ASSERT_TRUE(meta->assetType.has_value()) << memberName;
        EXPECT_EQ(*meta->assetType, expected) << memberName;
    };
    expectAssetType(TypeInfo<CustomMeshSettings>::RegisteredId(), "meshAsset", "AuroraMesh");
    expectAssetType(TypeInfo<RiverBodyParams>::RegisteredId(), "flowMapAsset", "AuroraTexture");
    expectAssetType(TypeInfo<RiverBodyParams>::RegisteredId(), "customMeshAsset", "AuroraMesh");
    expectAssetType(TypeInfo<WaterfallBodyParams>::RegisteredId(), "flowMapAsset", "AuroraTexture");
    expectAssetType(TypeInfo<WaterfallBodyParams>::RegisteredId(), "customMeshAsset", "AuroraMesh");

    service->Deactivate();
    EXPECT_EQ(uiMeta->Find(TypeInfo<CustomMeshSettings>::RegisteredId(), "meshAsset"), nullptr);
    EXPECT_EQ(uiMeta->Find(TypeInfo<RiverBodyParams>::RegisteredId(), "flowMapAsset"), nullptr);
    EXPECT_EQ(uiMeta->Find(TypeInfo<RiverBodyParams>::RegisteredId(), "customMeshAsset"), nullptr);
    EXPECT_EQ(uiMeta->Find(TypeInfo<WaterfallBodyParams>::RegisteredId(), "flowMapAsset"), nullptr);
    EXPECT_EQ(uiMeta->Find(TypeInfo<WaterfallBodyParams>::RegisteredId(), "customMeshAsset"), nullptr);
}

TEST_F(WaterEditorTest, DebugViewOverrideAppliesToAuthoredAndLiveFramesWithoutMutatingComponent)
{
    auto service = std::make_shared<WaterEditorService>();
    ASSERT_TRUE(service->Register());

    WorldPtr world(World::CreateWorld());
    ASSERT_NE(world, nullptr);
    auto *actor = world->CreateActor("Ocean");
    ASSERT_NE(actor, nullptr);
    auto *ocean = actor->AddComponent<OceanWaterComponent>();
    ASSERT_NE(ocean, nullptr);

    OceanWaterComponentData data = ocean->GetSettings();
    data.shading.debugView       = WaterDebugView::WATER_DEPTH;
    ASSERT_TRUE(ocean->SetSettings(data));

    WaterFrameEvaluator evaluator;

    // Authored fallback (edit mode, no WaterSystem attached).
    auto editEval = evaluator.Evaluate(world->GetRuntimeId(), 1.0);
    ASSERT_TRUE(editEval.frame.has_value());
    EXPECT_EQ(editEval.frame->compositeShading.debugView, WaterDebugView::WATER_DEPTH);

    service->SetDebugViewOverride(WaterDebugView::OCTREE_SPATIAL);
    editEval = evaluator.Evaluate(world->GetRuntimeId(), 1.0);
    ASSERT_TRUE(editEval.frame.has_value());
    EXPECT_EQ(editEval.frame->compositeShading.debugView, WaterDebugView::OCTREE_SPATIAL);
    EXPECT_EQ(editEval.frame->draws[0].shading.debugView, WaterDebugView::OCTREE_SPATIAL);
    EXPECT_EQ(ocean->GetSettings().shading.debugView, WaterDebugView::WATER_DEPTH);

    // Live simulation snapshot (play mode).
    WorldPtr playWorld(World::CreateWorld());
    ASSERT_NE(playWorld, nullptr);
    WorldDesc desc;
    desc.subSystems.push_back({Name("Water"), {}, true});
    ASSERT_TRUE(playWorld->Build(desc)) << playWorld->GetLastError();
    auto *playActor = playWorld->CreateActor("Ocean");
    ASSERT_NE(playActor, nullptr);
    auto *playOcean = playActor->AddComponent<OceanWaterComponent>();
    ASSERT_NE(playOcean, nullptr);
    ASSERT_TRUE(playOcean->SetSettings(data));
    playWorld->StartSimulation();
    playWorld->Tick(0.05f);

    auto playEval = evaluator.Evaluate(playWorld->GetRuntimeId(), 1.0);
    ASSERT_TRUE(playEval.frame.has_value());
    EXPECT_EQ(playEval.frame->compositeShading.debugView, WaterDebugView::OCTREE_SPATIAL);
    EXPECT_EQ(playEval.frame->draws[0].shading.debugView, WaterDebugView::OCTREE_SPATIAL);

    service->SetDebugViewOverride(std::nullopt);
    playEval = evaluator.Evaluate(playWorld->GetRuntimeId(), 1.0);
    ASSERT_TRUE(playEval.frame.has_value());
    EXPECT_EQ(playEval.frame->compositeShading.debugView, WaterDebugView::WATER_DEPTH);
    EXPECT_EQ(playEval.frame->draws[0].shading.debugView, WaterDebugView::WATER_DEPTH);

    playWorld->StopSimulation();
    playWorld = nullptr;
    world     = nullptr;
    service->Deactivate();
}
