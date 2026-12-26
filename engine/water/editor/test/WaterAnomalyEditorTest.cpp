//
// Created on 2026/12/22.
//

#include <water/editor/WaterEditorService.h>

#include <cstdlib>
#include <editor/core/extension/EditorActionRegistry.h>
#include <gtest/gtest.h>
#include <water/WaterRendering.h>

using namespace sky;
using namespace sky::editor;
using namespace sky::water;

namespace {
    void SetEnvVar(const char *name, const char *value)
    {
#if defined(_WIN32)
        _putenv_s(name, value ? value : "");
#else
        if (value)
            setenv(name, value, 1);
        else
            unsetenv(name);
#endif
    }

    class WaterAnomalyEditorTest : public testing::Test {
    protected:
        void SetUp() override
        {
            SetEnvVar("SKY_WATER_DEBUG_VIEW", nullptr);
            EditorActionRegistry::Get()->Clear();
            WaterDebugViewOverride::Get()->ClearOverride();
        }

        void TearDown() override
        {
            SetEnvVar("SKY_WATER_DEBUG_VIEW", nullptr);
            WaterDebugViewOverride::Get()->ClearOverride();
            EditorActionRegistry::Get()->Clear();
        }
    };
} // namespace

TEST_F(WaterAnomalyEditorTest, RegistersAnomalyPatchesActionAndCyclesAll13Views)
{
    auto service = std::make_shared<WaterEditorService>();
    ASSERT_TRUE(service->Register());

    auto       *registry = EditorActionRegistry::Get();
    const auto *action   = registry->Find("water.debug.anomalies");
    if (!action)
        action = registry->Find("water.debug.anomaly_patches");
    ASSERT_NE(action, nullptr);
    EXPECT_EQ(action->menu, EditorMenu::View);
    EXPECT_EQ(action->submenu, "Water Debug");
    EXPECT_TRUE(action->checkable);

    ASSERT_TRUE(registry->Invoke(action->id));
    EXPECT_EQ(WaterDebugViewOverride::Get()->GetOverride(), WaterDebugView::ANOMALY_PATCHES);
    EXPECT_TRUE(registry->ResolveState(registry->GetSnapshot(action->id)).checked);

    // Cycle from auto across all 13 enum values [0..12] and wrap back to auto.
    ASSERT_TRUE(registry->Invoke("water.debug.auto"));
    EXPECT_FALSE(WaterDebugViewOverride::Get()->GetOverride().has_value());

    ASSERT_EQ(static_cast<uint32_t>(WaterDebugView::END), 13u);
    for (uint32_t expected = 0u; expected < 13u; ++expected) {
        ASSERT_TRUE(registry->Invoke("water.debug.cycle"));
        EXPECT_EQ(WaterDebugViewOverride::Get()->GetOverride(), static_cast<WaterDebugView>(expected));
    }
    ASSERT_TRUE(registry->Invoke("water.debug.cycle"));
    EXPECT_FALSE(WaterDebugViewOverride::Get()->GetOverride().has_value());

    service->Deactivate();
}

TEST_F(WaterAnomalyEditorTest, HonorsSkyWaterDebugViewAnomalyPatchesEnvVar)
{
    SetEnvVar("SKY_WATER_DEBUG_VIEW", "anomaly_patches");

    auto service = std::make_shared<WaterEditorService>();
    ASSERT_TRUE(service->Register());
    EXPECT_EQ(WaterDebugViewOverride::Get()->GetOverride(), WaterDebugView::ANOMALY_PATCHES);

    service->Deactivate();
}
