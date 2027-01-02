#include "FrameOrchestrator.h"
#include "RendererRuntime.h"
#include "graph/FrameFeatureRegistry.h"

#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/rhi/Instance.h>
#include <common/MockRenderBackend.h>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

static_assert(!std::is_aggregate_v<FramePersistentImage>);
static_assert(!std::is_constructible_v<FramePersistentImage, ImageHandle, std::shared_ptr<const void>, uint32_t>);

namespace {
    std::vector<RendererEvent> DrainOrchestratorEvents(FrameOrchestrator &orch)
    {
        std::vector<RendererEvent>  out;
        std::array<RendererEvent, 16> buf;
        for (;;) {
            const size_t n = orch.PollEvents(buf);
            if (n == 0u) {
                break;
            }
            for (size_t i = 0; i < n; ++i) {
                out.push_back(std::move(buf[i]));
            }
        }
        return out;
    }

    template <typename Pred>
    bool WaitUntil(Pred &&pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    }
} // namespace

TEST(RendererRuntimeEvents, DeviceLostPublishesFailureBeforeRendererStopped)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames    = 2;
    init.maxPendingPackets = 4;
    init.frameWorkers      = 2;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    backend.InjectDeviceLost();
    auto packet      = std::make_unique<FramePacket>();
    packet->sequence = 1;
    packet->commands.emplace_back(CreateScene{{0, 1}, {}});
    packet->commands.emplace_back(CreateViewport{{0, 1}, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}});
    ASSERT_EQ(orch.TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);

    ASSERT_TRUE(WaitUntil([&] { return orch.GetState() == OrchestratorState::FAILED; }));
    orch.RequestShutdown();
    orch.Join();
    ASSERT_EQ(orch.GetState(), OrchestratorState::STOPPED);

    const auto events = DrainOrchestratorEvents(orch);
    bool       sawFailure = false;
    bool       sawStopped = false;
    size_t     failureIdx = 0;
    size_t     stoppedIdx = 0;
    for (size_t i = 0; i < events.size(); ++i) {
        if (const auto *f = std::get_if<RendererFailure>(&events[i])) {
            if (!sawFailure && f->error.code == RendererErrorCode::DEVICE_LOST) {
                sawFailure = true;
                failureIdx = i;
            }
        } else if (std::holds_alternative<RendererStopped>(events[i])) {
            sawStopped = true;
            stoppedIdx = i;
        }
    }
    EXPECT_TRUE(sawFailure);
    EXPECT_TRUE(sawStopped);
    EXPECT_LT(failureIdx, stoppedIdx);
}

TEST(RendererRuntimeEvents, PacketFailureKeepsItsPriorityAndLaterStoppedRemainsDeliverable)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames    = 2;
    init.maxPendingPackets = 4;
    init.frameWorkers      = 2;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    auto bad      = std::make_unique<FramePacket>();
    bad->sequence = 7;
    bad->commands.emplace_back(CreateScene{SceneId{0, 0}, {}});
    ASSERT_EQ(orch.TrySubmit(bad).status, PacketSubmitStatus::ACCEPTED);

    std::vector<RendererEvent> seen;
    ASSERT_TRUE(WaitUntil([&] {
        auto batch = DrainOrchestratorEvents(orch);
        for (auto &ev : batch) {
            seen.push_back(std::move(ev));
        }
        return std::any_of(seen.begin(), seen.end(), [](const RendererEvent &ev) {
            const auto *f = std::get_if<RendererFailure>(&ev);
            return f && f->packetSequence == 7u;
        });
    }));

    orch.RequestShutdown();
    orch.Join();
    const auto tail = DrainOrchestratorEvents(orch);
    EXPECT_TRUE(std::any_of(tail.begin(), tail.end(), [](const RendererEvent &ev) { return std::holds_alternative<RendererStopped>(ev); }));
}

TEST(RendererRuntimeEvents, EmptyOrchestratorQueueDoesNotInventAPublicEvent)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.frameWorkers      = 1;
    auto created           = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    EXPECT_TRUE(DrainOrchestratorEvents(orch).empty());
    orch.RequestShutdown();
    orch.Join();
    const auto tail = DrainOrchestratorEvents(orch);
    ASSERT_EQ(tail.size(), 1u);
    EXPECT_TRUE(std::holds_alternative<RendererStopped>(tail[0]));
}

TEST(RendererRuntimeEvents, RealStoppedOrchestratorDrainsAcceptedPacketsBeforePublishingStopped)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames    = 2;
    init.maxPendingPackets = 4;
    init.frameWorkers      = 2;
    auto created           = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    for (const auto sequence : {1U, 2U}) {
        auto packet      = std::make_unique<FramePacket>();
        packet->sequence = sequence;
        ASSERT_EQ(orch.TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
    }
    orch.RequestShutdown();
    orch.Join();
    ASSERT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    const auto events = DrainOrchestratorEvents(orch);
    ASSERT_FALSE(events.empty());
    EXPECT_TRUE(std::holds_alternative<RendererStopped>(events.back()));
    EXPECT_TRUE(DrainOrchestratorEvents(orch).empty());
}

TEST(RendererConfiguration, UnknownBackendsAreRejectedBeforeBackendAcquisition)
{
    auto *originalDevice = Instance::Get()->GetDevice();
    auto  provider       = CreateRendererProvider();
    for (const auto value : {-1, 255, INT32_MAX}) {
        RendererInitInfo info;
        info.backend  = static_cast<API>(value);
        auto provided = provider->Create(info);
        ASSERT_TRUE(std::holds_alternative<RendererError>(provided));
        EXPECT_EQ(std::get<RendererError>(provided).code, RendererErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(Instance::Get()->GetDevice(), originalDevice);
    }
}

TEST(FrameFeatureRegistryHardening, ReclaimsRetiredEntriesPastCapacityAndGuardsCrossTableGenerations)
{
    class DummyFeature final : public IFrameGraphFeature {
    public:
        explicit DummyFeature(Name n, bool scene = false) : name(n), scene(scene)
        {
        }
        Name GetName() const override
        {
            return name;
        }
        bool SupportsSceneExtensions() const override
        {
            return scene;
        }
        FrameOperationResult Prepare(FrameFeaturePrepareContext &) override
        {
            return FrameOperationComplete{};
        }
        FrameOperationResult BuildFrame(FrameGraphBuildContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }

    private:
        Name name;
        bool scene = false;
    };
    class DummyExtension final : public IRenderStageContributor {
    public:
        explicit DummyExtension(Name n) : name(n)
        {
        }
        Name GetName() const override
        {
            return name;
        }
        uint32_t GetOrder() const override
        {
            return 1;
        }
        RenderStageMask GetStageMask() const override
        {
            return StageBit(RenderStage::SKY_AND_MEDIUM);
        }
        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }
        FrameOperationResult OnBuildStage(RenderStage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }

    private:
        Name name;
    };

    FrameFeatureRegistry registry;
    // Register, retire, and collect more than 1024 distinct indices without exhausting capacity.
    for (uint32_t i = 1; i <= 1040; ++i) {
        auto        feat = std::make_shared<DummyFeature>(Name(("feat." + std::to_string(i)).c_str()));
        FramePacket reg;
        reg.featureCommands.push_back(RegisterRenderFeature{{i, 1}, feat->GetName(), feat});
        ASSERT_FALSE(registry.Validate(reg)) << i;
        registry.Apply(reg);
        FramePacket ret;
        ret.featureCommands.push_back(RetireRenderFeature{{i, 1}});
        ASSERT_FALSE(registry.Validate(ret)) << i;
        registry.Apply(ret);
        const auto retired = registry.CollectRetired();
        ASSERT_EQ(retired.size(), 1u);
    }

    // Retiring a feature at (index=5000, gen=10) must reject a scene extension reusing (5000, <=10) and accept (5000, 11).
    auto        scene = std::make_shared<DummyFeature>(Name("scene.host"), true);
    auto        temp  = std::make_shared<DummyFeature>(Name("temp.feat"));
    FramePacket setup;
    setup.featureCommands.push_back(RegisterRenderFeature{{4999, 1}, scene->GetName(), scene});
    setup.featureCommands.push_back(RegisterRenderFeature{{5000, 10}, temp->GetName(), temp});
    ASSERT_FALSE(registry.Validate(setup));
    registry.Apply(setup);

    FramePacket retireTemp;
    retireTemp.featureCommands.push_back(RetireRenderFeature{{5000, 10}});
    ASSERT_FALSE(registry.Validate(retireTemp));
    registry.Apply(retireTemp);
    ASSERT_EQ(registry.CollectRetired().size(), 1u);

    auto        ext = std::make_shared<DummyExtension>(Name("ext.cross"));
    FramePacket staleExt;
    staleExt.featureCommands.push_back(RegisterSceneExtension{{5000, 10}, {4999, 1}, ext});
    EXPECT_TRUE(registry.Validate(staleExt).has_value());

    FramePacket freshExt;
    freshExt.featureCommands.push_back(RegisterSceneExtension{{5000, 11}, {4999, 1}, ext});
    EXPECT_FALSE(registry.Validate(freshExt).has_value());
}
