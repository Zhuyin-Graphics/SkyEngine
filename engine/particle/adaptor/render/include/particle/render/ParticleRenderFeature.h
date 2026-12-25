#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <particle/render/IParticleRendererBackend.h>

#include <array>
#include <memory>
#include <optional>

namespace sky::particle {

    class GpuParticleSimulator;

    class ParticleRenderFeature final : public aurora::ISceneRenderExtension, public aurora::IRenderStageContributor {
    public:
        explicit ParticleRenderFeature(aurora::ShaderResources resources = {});
        ~ParticleRenderFeature() override;

        aurora::IRenderStageContributor *AsStageContributor() noexcept override
        {
            return this;
        }
        Name GetName() const override
        {
            return Name("particle");
        }
        uint32_t GetOrder() const override
        {
            return 100u;
        }
        aurora::RenderStageMask GetStageMask() const override
        {
            return aurora::StageBit(aurora::RenderStage::PRE_VIEW_COMPUTE) | aurora::StageBit(aurora::RenderStage::TRANSPARENT);
        }
        bool SupportsReverseDepth() const override
        {
            return true;
        }
        aurora::SceneTemporalResponse GetTemporalResponse() const override
        {
            return aurora::SceneTemporalResponse::REACTIVE;
        }
        bool RequiresDepth() const override
        {
            return true;
        }
        bool RequiresSampledDepth() const override
        {
            return true;
        }
        std::optional<aurora::RendererError> Validate(const aurora::FrameExtensionPayload &) const override;
        aurora::FrameOperationResult         Prepare(aurora::FrameFeaturePrepareContext &) override;
        aurora::FrameOperationResult         OnPrepare(aurora::FrameFeaturePrepareContext &) override;
        aurora::FrameOperationResult
             Build(aurora::FrameGraphBuildContext &, const aurora::SceneRenderStageContext &, const aurora::FrameExtensionPayload &) override;
        aurora::FrameOperationResult OnBuildStage(aurora::RenderStage,
                                                  aurora::FrameGraphBuildContext &,
                                                  const aurora::SceneStageViewContext &,
                                                  const aurora::FrameExtensionPayload &) override;
        void OnFrameCommitted(uint64_t sequence) override;
        void OnFrameDiscarded(uint64_t sequence) override;
        void OnDeviceReset() override;
        void OnRetired() override;

    private:
        struct ViewStageState;

        aurora::FrameOperationResult BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                                                         const aurora::SceneStageViewContext &viewStage,
                                                         const aurora::FrameExtensionPayload &payload);
        aurora::FrameOperationResult BuildTransparentStage(aurora::FrameGraphBuildContext      &context,
                                                           const aurora::SceneStageViewContext &viewStage,
                                                           const aurora::FrameExtensionPayload &payload);

        aurora::ShaderResources                                                                               files;
        std::unique_ptr<GpuParticleSimulator>                                                                 gpuSimulator;
        std::array<std::unique_ptr<IParticleRendererBackend>, static_cast<size_t>(ParticleRendererType::END)> backends;
    };

} // namespace sky::particle

#if defined(SKY_AURORA_WORLD_BRIDGE)
#include <particle/render/ParticleRenderSource.h>
#endif
