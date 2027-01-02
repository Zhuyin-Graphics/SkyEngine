//
// Blind TDD tests for FrameOrchestrator profile resolution, fail-closed validation,
// FeaturePrepareContext::GetBackendCapabilities(), RendererProvider validation,
// and MockRenderBackend supportsR11G11B10ColorTarget capability reporting.
//

#include "FrameOrchestrator.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/renderer/RendererTypes.h>
#include <aurora/rhi/Instance.h>
#include <common/MockRenderBackend.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    template <class Pred>
    bool WaitUntil(Pred &&pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    class DefaultPrepareContextStub final : public FrameFeaturePrepareContext {
    public:
        RendererInfo GetRendererInfo() const override
        {
            return {};
        }
        const FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }
        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED, "stub"};
        }

    private:
        FrameBuildInputs inputs;
    };

    class CapabilitiesProbeFeature final : public IFrameGraphFeature {
    public:
        Name GetName() const override
        {
            return Name("blind.caps.probe");
        }

        FrameOperationResult Prepare(FrameFeaturePrepareContext &context) override
        {
            std::lock_guard lock(mutex);
            observedCaps = context.GetBackendCapabilities();
            observedInfo = context.GetRendererInfo();
            prepared     = true;
            return FrameOperationComplete{};
        }

        FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &payload) override
        {
            for (const ViewportId vp : payload.outputs) {
                const auto out = context.GetOutput(vp);
                if (!out) {
                    continue;
                }
                ClearImagePass clear{};
                clear.image      = out->color;
                clear.color      = ClearValue(0.1f, 0.2f, 0.3f, 1.f);
                clear.sideEffect = true;
                if (const auto r = context.ClearImage(std::move(clear)); std::holds_alternative<FrameError>(r)) {
                    return r;
                }
                if (const auto r = context.Export(out->color); std::holds_alternative<FrameError>(r)) {
                    return r;
                }
            }
            return FrameOperationComplete{};
        }

        bool IsPrepared() const
        {
            std::lock_guard lock(mutex);
            return prepared;
        }
        BackendCapabilities GetObservedCapabilities() const
        {
            std::lock_guard lock(mutex);
            return observedCaps;
        }
        RendererInfo GetObservedInfo() const
        {
            std::lock_guard lock(mutex);
            return observedInfo;
        }

    private:
        mutable std::mutex  mutex;
        bool                prepared = false;
        BackendCapabilities observedCaps{};
        RendererInfo        observedInfo{};
    };

} // namespace

TEST(MockRenderBackendCapabilitiesBlindTest, SupportsR11G11B10ColorTargetDefaultsTrueAndMatchesFormatFlags)
{
    MockRenderBackend backend;
    EXPECT_TRUE(backend.GetCapabilities().supportsMemoryless);
    EXPECT_TRUE(backend.GetCapabilities().supportsR11G11B10ColorTarget);

    const PixelFormatFeatureFlags flags    = backend.GetFormatFeatureFlags(PixelFormat::R11G11B10_UFLOAT);
    const PixelFormatFeatureFlags required = PixelFormatFeatureFlagBit::COLOR | PixelFormatFeatureFlagBit::BLEND | PixelFormatFeatureFlagBit::SAMPLE |
                                             PixelFormatFeatureFlagBit::SAMPLE_FILTER;
    EXPECT_EQ(flags & required, required);

    MockRenderBackendConfig disabledCfg{};
    disabledCfg.capabilities.supportsR11G11B10ColorTarget = false;
    MockRenderBackend disabledBackend(disabledCfg);
    EXPECT_FALSE(disabledBackend.GetCapabilities().supportsR11G11B10ColorTarget);
}

TEST(PipelineProfileOrchestratorBlindTest, AutoResolvesByPlatformNotMemorylessAndExplicitProfilesPropagate)
{
    MockRenderBackend backend;
    ASSERT_TRUE(backend.GetCapabilities().supportsMemoryless);
    ASSERT_TRUE(backend.GetCapabilities().supportsR11G11B10ColorTarget);

    // AUTO must resolve strictly by OS target, never promoting desktop supportsMemoryless=true to MOBILE.
    {
        FrameOrchestratorInit init{};
        init.frameWorkers    = 2u;
        init.pipelineProfile = ScenePipelineProfile::AUTO;
        auto created         = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created))
            << (std::holds_alternative<RendererError>(created) ? std::get<RendererError>(created).message : "");
        auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);
        EXPECT_EQ(orch.GetInfo().pipelineProfile, ResolveScenePipelineProfile(ScenePipelineProfile::AUTO));
        if (!IsMobileTargetPlatform()) {
            EXPECT_EQ(orch.GetInfo().pipelineProfile, ScenePipelineProfile::DESKTOP);
        }
        orch.RequestShutdown();
        orch.Join();
        EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    }

    // Explicit MOBILE and DESKTOP propagate verbatim to RendererInfo::pipelineProfile.
    for (const ScenePipelineProfile explicitProfile : {ScenePipelineProfile::MOBILE, ScenePipelineProfile::DESKTOP}) {
        FrameOrchestratorInit init{};
        init.frameWorkers    = 2u;
        init.pipelineProfile = explicitProfile;
        auto created         = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
        auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);
        EXPECT_EQ(orch.GetInfo().pipelineProfile, explicitProfile);
        orch.RequestShutdown();
        orch.Join();
        EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    }
}

TEST(PipelineProfileOrchestratorBlindTest, RejectsInvalidPipelineProfilesFailClosed)
{
    MockRenderBackend backend;
    for (const ScenePipelineProfile badProfile :
         {ScenePipelineProfile::END, static_cast<ScenePipelineProfile>(99u), static_cast<ScenePipelineProfile>(255u)}) {
        FrameOrchestratorInit init{};
        init.pipelineProfile = badProfile;
        auto created         = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<RendererError>(created));
        EXPECT_EQ(std::get<RendererError>(created).code, RendererErrorCode::INVALID_ARGUMENT);
    }

    auto *originalDevice = Instance::Get()->GetDevice();
    auto  provider       = CreateRendererProvider();
    ASSERT_NE(provider, nullptr);
    for (const ScenePipelineProfile badProfile :
         {ScenePipelineProfile::END, static_cast<ScenePipelineProfile>(99u), static_cast<ScenePipelineProfile>(255u)}) {
        RendererInitInfo info{};
        info.pipelineProfile = badProfile;
        auto res             = provider->Create(info);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(Instance::Get()->GetDevice(), originalDevice);
    }
}

TEST(PipelineProfileOrchestratorBlindTest, FeaturePrepareContextReturnsBackendCapabilitiesAndResolvedProfile)
{
    // Base default virtual implementation returns default-initialized BackendCapabilities{}.
    {
        DefaultPrepareContextStub stub;
        const BackendCapabilities defCaps = stub.GetBackendCapabilities();
        EXPECT_FALSE(defCaps.supportsR11G11B10ColorTarget);
        EXPECT_FALSE(defCaps.supportsMemoryless);
    }

    struct ProbeCase {
        bool                 supportsR11G11B10;
        bool                 supportsMemoryless;
        ScenePipelineProfile profile;
    };
    const std::array<ProbeCase, 2> cases{{
        {true, true, ScenePipelineProfile::MOBILE},
        {false, false, ScenePipelineProfile::DESKTOP},
    }};

    for (const auto &tc : cases) {
        MockRenderBackendConfig cfg{};
        cfg.capabilities.supportsR11G11B10ColorTarget = tc.supportsR11G11B10;
        cfg.capabilities.supportsMemoryless           = tc.supportsMemoryless;
        MockRenderBackend backend(cfg);

        FrameOrchestratorInit init{};
        init.inflightFrames     = 2u;
        init.maxInflightEncodes = 2u;
        init.maxPendingPackets  = 4u;
        init.frameWorkers       = 2u;
        init.pipelineProfile    = tc.profile;

        auto created = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
        auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

        auto                      feature = std::make_shared<CapabilitiesProbeFeature>();
        constexpr SceneId         kScene{0u, 1u};
        constexpr ViewportId      kVp{0u, 1u};
        constexpr RenderFeatureId kFeat{10u, 1u};

        auto pkt             = std::make_unique<FramePacket>();
        pkt->sequence        = 1u;
        pkt->commands        = {CreateScene{kScene, {}}, CreateViewport{kVp, {ViewportKind::OFFSCREEN, {8u, 8u}, PixelFormat::RGBA8_UNORM, 0u}}};
        pkt->featureCommands = {RegisterRenderFeature{kFeat, feature->GetName(), feature}};
        pkt->extensions      = {FrameExtensionPayload{.feature = feature->GetName(), .outputs = {kVp}}};

        ASSERT_EQ(orch.TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 1u; }));
        backend.CompleteUpTo(backend.GetLastSubmittedSerial());
        ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 1u; }));

        EXPECT_TRUE(feature->IsPrepared());
        const auto observedCaps = feature->GetObservedCapabilities();
        EXPECT_EQ(observedCaps.supportsR11G11B10ColorTarget, tc.supportsR11G11B10);
        EXPECT_EQ(observedCaps.supportsMemoryless, tc.supportsMemoryless);
        EXPECT_EQ(feature->GetObservedInfo().pipelineProfile, tc.profile);

        orch.RequestShutdown();
        orch.Join();
        EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
        EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
    }
}
