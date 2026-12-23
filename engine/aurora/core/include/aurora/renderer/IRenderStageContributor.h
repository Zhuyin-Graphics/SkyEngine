#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <cstdint>
#include <optional>
#include <variant>

namespace sky::aurora {

    enum class RenderStage : uint8_t {
        PRE_VIEW_COMPUTE = 0,
        SHADOW,
        DEPTH_PREPASS,
        OPAQUE,
        DECAL,
        LIGHTING_AND_AO,
        SKY_AND_MEDIUM,
        TRANSPARENT,
        TEMPORAL_RESOLVE,
        POST_PROCESS,
        OVERLAY_AND_UI,
        END
    };

    using RenderStageMask = uint32_t;

    constexpr RenderStageMask StageBit(RenderStage stage) noexcept
    {
        if (stage >= RenderStage::END) {
            return 0u;
        }
        return 1u << static_cast<uint32_t>(stage);
    }

    constexpr bool HasStage(RenderStageMask mask, RenderStage stage) noexcept
    {
        return (mask & StageBit(stage)) != 0u;
    }

    // Borrowed per-view handles and matrices passed to stage contributors; valid only during OnBuildStage.
    struct SceneStageViewContext {
        const PreparedViewData       &view;
        GraphImageHandle              color{};
        GraphImageHandle              depth{};
        GraphImageHandle              stableDepth{};
        GraphImageHandle              temporalResponse{};
        GraphImageHandle              hiZ{};
        Extent2D                      extent{};
        Extent2D                      hiZExtent{};
        uint32_t                      hiZMipCount            = 0;
        Matrix4                       jitteredViewProjection = RenderIdentityMatrix();
        Matrix4                       stableViewProjection   = RenderIdentityMatrix();
        bool                          reverseDepth           = false;
        bool                          tsaaActive             = false;
        bool                          tbdrSkipDepthPrepass   = false;
        std::optional<SceneHeightFog> medium;
        SceneMediumLightingResources  mediumLighting{};
        SceneMediumRenderQuality      mediumQuality{};
        void                         *blackboard = nullptr;
    };

    // Multi-stage scene contributor with deterministic stage ordering and complete lifecycle notifications.
    class IRenderStageContributor {
    public:
        virtual ~IRenderStageContributor() = default;
        virtual Name            GetName() const = 0;
        virtual uint32_t        GetOrder() const
        {
            return 0;
        }
        virtual RenderStageMask GetStageMask() const = 0;
        virtual bool            RequiresDepth() const
        {
            return true;
        }
        virtual bool RequiresSampledDepth() const
        {
            return false;
        }
        virtual bool SupportsReverseDepth() const
        {
            return false;
        }
        virtual SceneTemporalResponse GetTemporalResponse() const
        {
            return SceneTemporalResponse::UNKNOWN;
        }
        virtual std::optional<RendererError> Validate(const FrameExtensionPayload &) const = 0;
        virtual std::variant<RendererError, std::optional<SceneHeightFog>> DescribeMedium(const FrameExtensionPayload &) const
        {
            return std::optional<SceneHeightFog>{};
        }
        virtual FrameOperationResult OnPrepare(FrameFeaturePrepareContext &)
        {
            return FrameOperationComplete{};
        }
        virtual FrameOperationResult
        OnBuildStage(RenderStage stage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) = 0;
        virtual FrameOperationResult
        OnMeasureSceneColor(FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &)
        {
            return FrameOperationComplete{};
        }
        virtual void OnFrameCommitted(uint64_t sequence)
        {
            (void)sequence;
        }
        virtual void OnFrameDiscarded(uint64_t sequence)
        {
            (void)sequence;
        }
        virtual void OnViewDestroyed(ViewId view)
        {
            (void)view;
        }
        virtual void OnSceneDestroyed(SceneId scene)
        {
            (void)scene;
        }
        virtual void OnDeviceReset()
        {
        }
        virtual void OnRetired()
        {
        }
    };

} // namespace sky::aurora
