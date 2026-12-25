#pragma once

#include <aurora/adaptor/renderer/ISceneLightInputProvider.h>
#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RendererHost.h>
#include <aurora/shader/ShaderCacheHost.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sky {
    struct StartArguments;
}

namespace sky::aurora {

    // Thin L4 Platform/Framework convenience wrappers over L2 ShaderCacheHost and RendererHost.
    void              ParseShaderCacheHostArgs(const sky::StartArguments &args, ShaderCacheHostConfig &out);
    bool              ConfigureHostDevelopmentShaderCache(const ShaderCacheHostConfig &config = {}, ShaderCacheOptions options = {});
    RendererHostHooks MakePlatformRendererHostHooks();

    // Shared host packet timing, backpressure pacing, shader cache lifecycle, and extension dispatch.
    class RenderHostDriver {
    public:
        explicit RenderHostDriver(uint32_t maxInFlightPackets = 0);
        ~RenderHostDriver() = default;

        RenderHostDriver(const RenderHostDriver &)            = delete;
        RenderHostDriver &operator=(const RenderHostDriver &) = delete;

        void SetMaxInFlightPackets(uint32_t limit);
        bool CanBuildPacket() const;

        void                         AccumulateDelta(float delta);
        std::unique_ptr<FramePacket> CreateBootstrapPacket();
        std::unique_ptr<FramePacket> CreateFramePacket();

        PacketSubmitResult TrySubmit(IRenderer &renderer, std::unique_ptr<FramePacket> &packet);
        void               ObserveEvent(const RendererEvent &event);

        void EnsureDevelopmentShaderCache(const ShaderCacheHostConfig &config);
        void ShutdownDevelopmentShaderCache(const char *logTag);

        static std::variant<RendererError, std::unique_ptr<ISceneLightInputExtraction>> BeginLightInputExtraction(double timeSeconds);

        // Drains queued retirements for sceneFeature and appends active extension sources.
        static std::optional<RendererError> AppendSceneExtensions(FramePacket                                 &packet,
                                                                  RenderFeatureId                              sceneFeature,
                                                                  uint64_t                                     hostEpoch,
                                                                  RendererInfo                                 info,
                                                                  const std::shared_ptr<ISceneResourceSource> &resources,
                                                                  std::span<const SceneExtensionSourceView>    views,
                                                                  const ShaderResources                       &shaders);

        void Reset();

    private:
        uint64_t              sequence             = 0;
        double                elapsedSeconds       = 0.0;
        double                pendingDeltaSeconds  = 0.0;
        uint32_t              maxInFlight          = 0;
        std::vector<uint64_t> inFlightSequences;
        bool                  ownsLocalShaderCache = false;
    };

} // namespace sky::aurora
