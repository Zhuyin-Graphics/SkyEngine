#include <core/async/Task.h>
#include <core/math/Vector3.h>
#include <core/shapes/AABB.h>
#include <framework/world/World.h>
#include <vegetation/VegetationSurface.h>
#include <vegetation/VegetationSystem.h>
#include <vegetation/VegetationTypes.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::vegetation;

namespace {

    class DeterministicUniformSurface final : public IVegetationSurfaceProvider {
    public:
        float cellSize = 8.f;

        bool SampleSurface(const Vector3 &, VegetationSurfaceSample &out) const override
        {
            out.height          = 0.f;
            out.normal          = VEC3_Y;
            out.layerWeights[0] = 1.f;
            out.valid           = true;
            return true;
        }

        float GetCellSize() const override
        {
            return cellSize;
        }

        void GetCellRange(const AABB &bounds, int32_t &minX, int32_t &minY, int32_t &maxX, int32_t &maxY) const override
        {
            minX = static_cast<int32_t>(std::floor(bounds.min.x / cellSize));
            minY = static_cast<int32_t>(std::floor(bounds.min.z / cellSize));
            maxX = static_cast<int32_t>(std::floor(bounds.max.x / cellSize));
            maxY = static_cast<int32_t>(std::floor(bounds.max.z / cellSize));
        }

        AABB GetCellBounds(int32_t cellX, int32_t cellY) const override
        {
            const float x0 = static_cast<float>(cellX) * cellSize;
            const float y0 = static_cast<float>(cellY) * cellSize;
            return AABB(Vector3(x0, -1000.f, y0), Vector3(x0 + cellSize, 1000.f, y0 + cellSize));
        }
    };

    VegetationPalette MakeTestPalette()
    {
        VegetationBiome biome;
        biome.id          = 1;
        biome.maxSlopeDeg = 90.f;
        biome.layerIndex  = -1;
        biome.density     = 1.f;
        biome.species.push_back(VegetationSpecies{});
        return VegetationPalette{{biome}};
    }

    void DrainQueuedSync(std::vector<CounterPtr<Task>> &queued)
    {
        const auto batch = std::move(queued);
        queued.clear();
        for (const auto &task : batch) {
            ASSERT_NE(task, nullptr);
            task->RunSync();
        }
    }

} // namespace

TEST(VegetationHardeningBlindTest, VegetationCellTaskFinalizesWithSucceededFalseOnNullInputs)
{
    DeterministicUniformSurface surface;
    VegetationPlacementConfig   config;
    const auto                  palette = MakeTestPalette();

    struct NullCase {
        const IVegetationSurfaceProvider *provider;
        const VegetationPlacementConfig  *cfg;
        const VegetationPalette          *pal;
        const char                       *label;
    };

    const std::vector<NullCase> cases = {
        {nullptr,  &config, &palette, "null_provider"},
        {&surface, nullptr, &palette, "null_config"},
        {&surface, &config, nullptr,  "null_palette"},
        {nullptr,  nullptr, nullptr,  "all_null"},
    };

    for (const auto &c : cases) {
        CounterPtr<VegetationCellTask> syncTask = new VegetationCellTask();
        syncTask->Setup(c.provider, c.cfg, c.pal, 0, 0, 1.f);
        EXPECT_FALSE(syncTask->RunSync()) << c.label;
        EXPECT_TRUE(syncTask->IsFinished()) << c.label;
        EXPECT_FALSE(syncTask->Succeeded()) << c.label;

        CounterPtr<VegetationCellTask> asyncTask = new VegetationCellTask();
        asyncTask->Setup(c.provider, c.cfg, c.pal, 1, 1, 1.f);
        asyncTask->StartAsync();
        asyncTask->Wait();
        EXPECT_TRUE(asyncTask->IsFinished()) << c.label;
        EXPECT_FALSE(asyncTask->Succeeded()) << c.label;
    }

    // Valid inputs succeed synchronously via RunSync().
    CounterPtr<VegetationCellTask> validTask = new VegetationCellTask();
    validTask->Setup(&surface, &config, &palette, 0, 0, 1.f);
    EXPECT_TRUE(validTask->RunSync());
    EXPECT_TRUE(validTask->IsFinished());
    EXPECT_TRUE(validTask->Succeeded());
    EXPECT_FALSE(validTask->GetCell().instances.empty());
}

TEST(VegetationHardeningBlindTest, DeterministicFailureReapsPendingMemoizesFailedCellsAndStopsReenqueue)
{
    DeterministicUniformSurface surface;
    VegetationSystem            system;
    system.SetSurfaceProvider(&surface);
    system.SetPalette(MakeTestPalette());

    std::vector<CounterPtr<Task>> queued;
    uint32_t                      populateCalls = 0u;

    system.SetTaskSubmitter([&queued](const CounterPtr<Task> &task) {
        queued.push_back(task);
    });
    system.SetCellPopulator([&populateCalls](int32_t, int32_t, float, VegetationCell &) -> bool {
        ++populateCalls;
        return false;
    });

    system.SetStreamingEnabled(true);
    system.SetStreamingFocus(Vector3(4.f, 0.f, 4.f));
    system.SetStreamingRadii(15.f, 23.f);
    system.SetLoadBudget(64u);

    // First Update submits pending cell tasks without executing them yet.
    system.Update();
    ASSERT_GT(system.GetPendingCellCount(), 0u);
    ASSERT_EQ(queued.size(), static_cast<size_t>(system.GetPendingCellCount()));
    EXPECT_EQ(system.GetFailedCellCount(), 0u);
    EXPECT_EQ(system.GetLoadedCellCount(), 0u);

    DrainQueuedSync(queued);
    EXPECT_GT(populateCalls, 0u);
    const uint32_t callsAfterFirstRun = populateCalls;

    // Second Update reaps all failed tasks cleanly and memoizes failed cells without re-enqueuing.
    system.Update();
    EXPECT_EQ(system.GetPendingCellCount(), 0u);
    EXPECT_EQ(system.GetLoadedCellCount(), 0u);
    EXPECT_GE(system.GetFailedCellCount(), 1u);
    EXPECT_TRUE(system.IsCellFailed(0, 0));
    EXPECT_TRUE(queued.empty());

    // Subsequent Update calls with unchanged focus must not re-enqueue or retry failed cells.
    for (int tick = 0; tick < 6; ++tick) {
        system.Update();
    }
    EXPECT_TRUE(queued.empty());
    EXPECT_EQ(system.GetPendingCellCount(), 0u);
    EXPECT_EQ(populateCalls, callsAfterFirstRun);
}

TEST(VegetationHardeningBlindTest, PartialCellFailureMemoizesOnlyBrokenCellWhileHealthySiblingsLoad)
{
    DeterministicUniformSurface surface;
    VegetationSystem            system;
    system.SetSurfaceProvider(&surface);
    system.SetPalette(MakeTestPalette());

    std::vector<CounterPtr<Task>> queued;
    system.SetTaskSubmitter([&queued](const CounterPtr<Task> &task) {
        queued.push_back(task);
    });
    system.SetCellPopulator([&surface](int32_t cellX, int32_t cellY, float densityScale, VegetationCell &outCell) -> bool {
        if (cellX == 0 && cellY == 0) {
            return false;
        }
        outCell.cellX        = cellX;
        outCell.cellY        = cellY;
        outCell.densityScale = densityScale;
        outCell.bounds       = surface.GetCellBounds(cellX, cellY);
        VegetationInstance inst;
        inst.position = Vector3(static_cast<float>(cellX) * 8.f + 4.f, 0.f, static_cast<float>(cellY) * 8.f + 4.f);
        inst.biomeId  = 1u;
        outCell.instances.push_back(inst);
        return true;
    });

    system.SetStreamingEnabled(true);
    system.SetStreamingFocus(Vector3(4.f, 0.f, 4.f));
    system.SetStreamingRadii(15.f, 23.f);
    system.SetLoadBudget(64u);

    system.Update();
    ASSERT_GT(system.GetPendingCellCount(), 1u);
    DrainQueuedSync(queued);

    system.Update();
    EXPECT_EQ(system.GetPendingCellCount(), 0u);
    EXPECT_EQ(system.GetFailedCellCount(), 1u);
    EXPECT_TRUE(system.IsCellFailed(0, 0));
    EXPECT_FALSE(system.IsCellLoaded(0, 0));
    EXPECT_FALSE(system.IsCellFailed(1, 0));
    EXPECT_TRUE(system.IsCellLoaded(1, 0));
    EXPECT_GT(system.GetLoadedCellCount(), 0u);

    // Further updates must submit zero retry tasks for the memoized broken cell.
    queued.clear();
    system.Update();
    system.Update();
    EXPECT_TRUE(queued.empty());
    EXPECT_EQ(system.GetFailedCellCount(), 1u);
}

TEST(VegetationHardeningBlindTest, NotifyRegionChangedClearsOnlyOverlappingFailedCellsAndRetries)
{
    DeterministicUniformSurface surface;
    VegetationSystem            system;
    system.SetSurfaceProvider(&surface);
    system.SetPalette(MakeTestPalette());

    std::vector<CounterPtr<Task>> queued;
    system.SetTaskSubmitter([&queued](const CounterPtr<Task> &task) {
        queued.push_back(task);
    });
    system.SetCellPopulator([](int32_t, int32_t, float, VegetationCell &) -> bool {
        return false;
    });

    system.SetStreamingEnabled(true);
    system.SetStreamingFocus(Vector3(4.f, 0.f, 4.f));
    system.SetStreamingRadii(15.f, 23.f);
    system.SetLoadBudget(64u);

    system.Update();
    ASSERT_GT(system.GetPendingCellCount(), 0u);
    DrainQueuedSync(queued);
    system.Update();

    ASSERT_TRUE(system.IsCellFailed(0, 0));
    ASSERT_TRUE(system.IsCellFailed(1, 0));
    EXPECT_TRUE(queued.empty());

    // Restore default procedural populator and invalidate strictly inside cell (0, 0) [0,8]x[0,8].
    system.SetCellPopulator({});
    system.NotifyRegionChanged(AABB(Vector3(1.f, -10.f, 1.f), Vector3(7.f, 10.f, 7.f)));
    EXPECT_FALSE(system.IsCellFailed(0, 0));
    EXPECT_TRUE(system.IsCellFailed(1, 0));

    system.Update();
    ASSERT_GT(system.GetPendingCellCount(), 0u);
    DrainQueuedSync(queued);
    system.Update();

    EXPECT_TRUE(system.IsCellLoaded(0, 0));
    EXPECT_FALSE(system.IsCellFailed(0, 0));
    EXPECT_FALSE(system.IsCellLoaded(1, 0));
    EXPECT_TRUE(system.IsCellFailed(1, 0));
}

TEST(VegetationHardeningBlindTest, ConfigurationMutationsAndWorldDetachClearAllFailedCells)
{
    DeterministicUniformSurface   surface;
    VegetationSystem              system;
    std::vector<CounterPtr<Task>> queued;
    bool                          failPopulate = true;

    system.SetSurfaceProvider(&surface);
    system.SetPalette(MakeTestPalette());
    system.SetTaskSubmitter([&queued](const CounterPtr<Task> &task) {
        queued.push_back(task);
    });
    system.SetCellPopulator([&failPopulate, &surface](int32_t x, int32_t y, float density, VegetationCell &out) -> bool {
        if (failPopulate) {
            return false;
        }
        out.cellX        = x;
        out.cellY        = y;
        out.densityScale = density;
        out.bounds       = surface.GetCellBounds(x, y);
        return true;
    });

    system.SetStreamingEnabled(true);
    system.SetStreamingFocus(Vector3(4.f, 0.f, 4.f));
    system.SetStreamingRadii(15.f, 23.f);
    system.SetLoadBudget(64u);

    const auto induceFailure = [&]() {
        failPopulate = true;
        queued.clear();
        system.Update();
        ASSERT_GT(system.GetPendingCellCount(), 0u);
        DrainQueuedSync(queued);
        system.Update();
        ASSERT_GE(system.GetFailedCellCount(), 1u);
        ASSERT_TRUE(system.IsCellFailed(0, 0));
    };

    // 1. SetPalette clears failedCells and allows retry.
    induceFailure();
    failPopulate = false;
    system.SetPalette(MakeTestPalette());
    EXPECT_EQ(system.GetFailedCellCount(), 0u);
    EXPECT_FALSE(system.IsCellFailed(0, 0));
    system.Update();
    ASSERT_GT(system.GetPendingCellCount(), 0u);
    DrainQueuedSync(queued);
    system.Update();
    EXPECT_TRUE(system.IsCellLoaded(0, 0));

    // 2. SetPlacementConfig clears failedCells.
    system.SetPalette(MakeTestPalette());
    induceFailure();
    VegetationPlacementConfig cfg;
    cfg.seed = 42u;
    system.SetPlacementConfig(cfg);
    EXPECT_EQ(system.GetFailedCellCount(), 0u);
    EXPECT_FALSE(system.IsCellFailed(0, 0));

    // 3. SetInstances clears failedCells.
    induceFailure();
    system.SetInstances({});
    EXPECT_EQ(system.GetFailedCellCount(), 0u);
    EXPECT_FALSE(system.IsCellFailed(0, 0));

    // 4. SetSurfaceProvider clears failedCells.
    induceFailure();
    system.SetSurfaceProvider(&surface);
    EXPECT_EQ(system.GetFailedCellCount(), 0u);
    EXPECT_FALSE(system.IsCellFailed(0, 0));

    // 5. OnDetachFromWorld clears failedCells cleanly.
    induceFailure();
    const WorldPtr   world = World::CreateWorld();
    IWorldSubSystem &sub   = system;
    sub.OnAttachToWorld(*world);
    sub.OnDetachFromWorld(*world);
    EXPECT_EQ(system.GetFailedCellCount(), 0u);
    EXPECT_FALSE(system.IsCellFailed(0, 0));
}

TEST(VegetationHardeningBlindTest, StaleGenerationTaskFailureDoesNotPolluteNewGeneration)
{
    DeterministicUniformSurface   surface;
    VegetationSystem              system;
    std::vector<CounterPtr<Task>> queued;
    bool                          failPopulate = true;

    system.SetSurfaceProvider(&surface);
    system.SetPalette(MakeTestPalette());
    system.SetTaskSubmitter([&queued](const CounterPtr<Task> &task) {
        queued.push_back(task);
    });
    system.SetCellPopulator([&failPopulate, &surface](int32_t x, int32_t y, float density, VegetationCell &out) -> bool {
        if (failPopulate) {
            return false;
        }
        out.cellX        = x;
        out.cellY        = y;
        out.densityScale = density;
        out.bounds       = surface.GetCellBounds(x, y);
        return true;
    });

    system.SetStreamingEnabled(true);
    system.SetStreamingFocus(Vector3(4.f, 0.f, 4.f));
    system.SetStreamingRadii(15.f, 23.f);
    system.SetLoadBudget(64u);

    // Enqueue tasks under generation 1 while failing, but do not run them yet.
    system.Update();
    ASSERT_GT(system.GetPendingCellCount(), 0u);
    const auto staleTasks = std::move(queued);
    queued.clear();

    // Advance generation via SetPalette and switch populator to succeed before running stale tasks.
    failPopulate = false;
    system.SetPalette(MakeTestPalette());
    EXPECT_EQ(system.GetPendingCellCount(), 0u);
    EXPECT_EQ(system.GetFailedCellCount(), 0u);

    // Executing detached stale tasks after invalidation must not poison the new generation.
    for (const auto &stale : staleTasks) {
        ASSERT_NE(stale, nullptr);
        stale->RunSync();
    }

    system.Update();
    ASSERT_GT(system.GetPendingCellCount(), 0u);
    DrainQueuedSync(queued);
    system.Update();

    EXPECT_EQ(system.GetFailedCellCount(), 0u);
    EXPECT_TRUE(system.IsCellLoaded(0, 0));
}
