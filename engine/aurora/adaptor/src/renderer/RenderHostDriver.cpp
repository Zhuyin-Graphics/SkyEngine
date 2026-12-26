#include <aurora/adaptor/renderer/RenderHostDriver.h>

#include <aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h>
#include <aurora/renderer/SceneExtensionRetirementQueue.h>
#include <aurora/shader/ShaderCacheService.h>
#include <framework/interface/IModule.h>
#include <framework/interface/Interface.h>
#include <framework/platform/PlatformBase.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace sky::aurora {

    void ParseShaderCacheHostArgs(const sky::StartArguments &args, ShaderCacheHostConfig &out)
    {
        ParseShaderCacheHostArgs(std::span<const char *const>(args.args.data(), args.args.size()), out);
    }

    bool ConfigureHostDevelopmentShaderCache(const ShaderCacheHostConfig &config, ShaderCacheOptions options)
    {
        std::string platformCachePath;
        if (Platform::Get()->GetImpl() != nullptr) {
            platformCachePath = Platform::Get()->GetCachePath();
        }
        return ConfigureShaderCacheHost(config, platformCachePath, options);
    }

    RendererHostHooks MakePlatformRendererHostHooks()
    {
        return RendererHostHooks{
            .onPublish = [](IRenderer &renderer) { Interface<IRenderer>::Get()->Register(renderer); },
            .onUnpublish =
                [](IRenderer &renderer) {
                    auto *service = Interface<IRenderer>::Get();
                    if (service->GetApi() == &renderer) {
                        service->UnRegister();
                    }
                },
            .pumpEvents =
                []() {
                    if (Platform::Get()->GetImpl() != nullptr) {
                        bool exit = false;
                        Platform::Get()->PoolEvent(exit, EventPollMode::NON_BLOCKING);
                    }
                },
        };
    }

    RenderHostDriver::RenderHostDriver(uint32_t maxInFlightPackets) : maxInFlight(maxInFlightPackets)
    {
        if (maxInFlight > 0u) {
            inFlightSequences.assign(maxInFlight, 0u);
        }
    }

    void RenderHostDriver::SetMaxInFlightPackets(uint32_t limit)
    {
        maxInFlight = limit;
        inFlightSequences.assign(maxInFlight, 0u);
    }

    bool RenderHostDriver::CanBuildPacket() const
    {
        if (maxInFlight == 0u) {
            return true;
        }
        return std::find(inFlightSequences.begin(), inFlightSequences.end(), 0u) != inFlightSequences.end();
    }

    void RenderHostDriver::AccumulateDelta(float delta)
    {
        constexpr double kMaxFloatSeconds = static_cast<double>(std::numeric_limits<float>::max());
        const double     safeDelta        = (std::isfinite(delta) && delta > 0.f) ? static_cast<double>(delta) : 0.0;
        pendingDeltaSeconds =
            (safeDelta <= kMaxFloatSeconds - pendingDeltaSeconds) ? (pendingDeltaSeconds + safeDelta) : kMaxFloatSeconds;
    }

    std::unique_ptr<FramePacket> RenderHostDriver::CreateBootstrapPacket()
    {
        auto packet      = std::make_unique<FramePacket>();
        packet->sequence = ++sequence;
        return packet;
    }

    std::unique_ptr<FramePacket> RenderHostDriver::CreateFramePacket()
    {
        constexpr double kMaxFloatSeconds = static_cast<double>(std::numeric_limits<float>::max());
        const double     step             = std::min(pendingDeltaSeconds, kMaxFloatSeconds - elapsedSeconds);
        elapsedSeconds += step;
        const float frameDelta = static_cast<float>(step);
        pendingDeltaSeconds    = 0.0;

        auto packet          = std::make_unique<FramePacket>();
        packet->sequence     = ++sequence;
        packet->timeSeconds  = elapsedSeconds;
        packet->deltaSeconds = frameDelta;
        return packet;
    }

    PacketSubmitResult RenderHostDriver::TrySubmit(IRenderer &renderer, std::unique_ptr<FramePacket> &packet)
    {
        if (maxInFlight == 0u) {
            return renderer.TrySubmit(packet);
        }
        const auto slot = std::find(inFlightSequences.begin(), inFlightSequences.end(), 0u);
        if (slot == inFlightSequences.end()) {
            return {PacketSubmitStatus::BUSY};
        }
        const uint64_t packetSequence = packet ? packet->sequence : 0u;
        const auto     result         = renderer.TrySubmit(packet);
        if (result.status == PacketSubmitStatus::ACCEPTED) {
            *slot = packetSequence;
        }
        return result;
    }

    void RenderHostDriver::ObserveEvent(const RendererEvent &event)
    {
        if (maxInFlight == 0u) {
            return;
        }
        const auto releaseSequence = [&](uint64_t seq) {
            if (seq == 0u) {
                return;
            }
            for (auto &slot : inFlightSequences) {
                if (slot == seq) {
                    slot = 0u;
                }
            }
        };
        if (const auto *completed = std::get_if<FrameCompleted>(&event)) {
            releaseSequence(completed->sequence);
            return;
        }
        if (const auto *failure = std::get_if<RendererFailure>(&event)) {
            if (failure->packetSequence == 0u) {
                std::fill(inFlightSequences.begin(), inFlightSequences.end(), 0u);
            } else {
                releaseSequence(failure->packetSequence);
            }
            return;
        }
        if (std::holds_alternative<RendererStopped>(event)) {
            std::fill(inFlightSequences.begin(), inFlightSequences.end(), 0u);
        }
    }

    void RenderHostDriver::EnsureDevelopmentShaderCache(const ShaderCacheHostConfig &config)
    {
        if (!ShaderCacheService::Get().GetDefaultLocalCache()) {
            ownsLocalShaderCache = ConfigureHostDevelopmentShaderCache(config);
        }
    }

    void RenderHostDriver::ShutdownDevelopmentShaderCache(const char *logTag)
    {
        if (!ownsLocalShaderCache) {
            return;
        }
        LogShaderCacheSummary(logTag, "shutdown");
        ShaderCacheService::Get().ShutdownLocalCache();
        ownsLocalShaderCache = false;
    }

    std::variant<RendererError, std::unique_ptr<ISceneLightInputExtraction>> RenderHostDriver::BeginLightInputExtraction(double timeSeconds)
    {
        if (auto *provider = Interface<ISceneLightInputProvider>::Get()->GetApi()) {
            return provider->BeginExtraction(timeSeconds);
        }
        return std::unique_ptr<ISceneLightInputExtraction>{};
    }

    std::optional<RendererError> RenderHostDriver::AppendSceneExtensions(FramePacket                                 &packet,
                                                                         RenderFeatureId                              sceneFeature,
                                                                         uint64_t                                     hostEpoch,
                                                                         RendererInfo                                 info,
                                                                         const std::shared_ptr<ISceneResourceSource> &resources,
                                                                         std::span<const SceneExtensionSourceView>    views,
                                                                         const ShaderResources                       &shaders)
    {
        std::vector<SceneExtensionRetirement> retirements;
        SceneExtensionRetirementQueue::Get()->Drain(sceneFeature, retirements);
        for (const auto &retirement : retirements) {
            packet.featureCommands.push_back(RetireSceneExtension{retirement.extension, retirement.scene});
        }
        auto *extensionSources = SceneRenderExtensionSourceRegistry::Get();
        if (!extensionSources->Empty()) {
            return extensionSources->Append(packet, {sceneFeature, hostEpoch, info, resources, views, shaders});
        }
        return {};
    }

    void RenderHostDriver::Reset()
    {
        sequence            = 0;
        elapsedSeconds      = 0.0;
        pendingDeltaSeconds = 0.0;
        std::fill(inFlightSequences.begin(), inFlightSequences.end(), 0u);
    }

} // namespace sky::aurora
