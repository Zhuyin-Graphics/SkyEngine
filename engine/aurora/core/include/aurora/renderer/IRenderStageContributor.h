#pragma once

#include <array>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/SceneMedium.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#ifdef OPAQUE
    #undef OPAQUE
#endif
#ifdef TRANSPARENT
    #undef TRANSPARENT
#endif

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

    struct SceneStageMediumView {
        const SceneHeightFog        *medium = nullptr; // Non-owning pointer valid during OnBuildStage only.
        SceneMediumLightingResources lighting{};
        SceneMediumRenderQuality     quality{};
    };

    struct SceneStageShadowView {
        GraphImageHandle       atlas{};
        uint32_t               resolution   = 0u;
        uint32_t               cascadeCount = 0u;
        std::array<Matrix4, 4> cascadeProjections{};
    };

    struct ScenePrimaryDirectionalLight {
        Vector3 directionToLight{0.f, 1.f, 0.f}; // Unit vector pointing toward the directional light.
        Vector3 color{1.f, 1.f, 1.f};
        float   intensity = 0.f; // Pre-scaled by 1 / PHYSICAL_LUMINANCE_SCALE when PHOTOMETRIC.
        bool    valid     = false;
    };

    ScenePrimaryDirectionalLight ResolvePrimaryDirectionalLight(const PreparedViewData &view, const SceneHeightFog *medium = nullptr) noexcept;

    class SceneStageSlotTable {
    public:
        template <class T>
        void Set(SceneExtensionTypeId typeId, std::shared_ptr<T> value)
        {
            if (typeId == 0u) {
                return;
            }
            std::shared_ptr<const void> erased = std::move(value);
            for (auto &slot : slots) {
                if (slot.typeId == typeId) {
                    slot.data = std::move(erased);
                    return;
                }
            }
            slots.push_back({typeId, std::move(erased)});
        }

        template <class T>
        std::shared_ptr<const T> Get(SceneExtensionTypeId typeId) const noexcept
        {
            if (typeId == 0u) {
                return {};
            }
            for (const auto &slot : slots) {
                if (slot.typeId == typeId) {
                    return std::static_pointer_cast<const T>(slot.data);
                }
            }
            return {};
        }

        void Clear() noexcept
        {
            slots.clear();
        }

    private:
        struct Entry {
            SceneExtensionTypeId        typeId = 0u;
            std::shared_ptr<const void> data;
        };
        std::vector<Entry> slots;
    };

    // Borrowed per-view handles and matrices passed to stage contributors; valid only during OnBuildStage.
    struct SceneStageViewContext {
        const PreparedViewData      &view;
        GraphImageHandle             color{};
        GraphImageHandle             depth{};
        GraphImageHandle             stableDepth{};
        GraphImageHandle             temporalResponse{};
        GraphImageHandle             hiZ{};
        Extent2D                     extent{};
        Extent2D                     hiZExtent{};
        uint32_t                     hiZMipCount            = 0u;
        Matrix4                      sceneToLogical         = RenderIdentityMatrix();
        Matrix4                      logicalToClip          = RenderIdentityMatrix();
        Matrix4                      jitteredViewProjection = RenderIdentityMatrix();
        Matrix4                      stableViewProjection   = RenderIdentityMatrix();
        bool                         reverseDepth           = false;
        bool                         tsaaActive             = false;
        bool                         tbdrSkipDepthPrepass   = false;
        float                        preExposure            = 1.f;
        float                        invPreExposure         = 1.f;
        bool                         sceneMediumPassActive  = false;
        ScenePipelineProfile         pipelineProfile        = ScenePipelineProfile::DESKTOP;
        SceneStageMediumView         medium{};
        SceneStageShadowView         shadow{};
        ScenePrimaryDirectionalLight primaryLight{};
        SceneStageSlotTable         *slots = nullptr;

        template <class T>
        void SetSlot(SceneExtensionTypeId typeId, std::shared_ptr<T> value) const
        {
            if (slots != nullptr) {
                slots->Set(typeId, std::move(value));
            }
        }

        template <class T>
        std::shared_ptr<const T> GetSlot(SceneExtensionTypeId typeId) const noexcept
        {
            return slots != nullptr ? slots->Get<T>(typeId) : std::shared_ptr<const T>{};
        }
    };

    // Multi-stage scene contributor with deterministic stage ordering and complete lifecycle notifications.
    class IRenderStageContributor {
    public:
        virtual ~IRenderStageContributor() = default;
        // Zero-RTTI capability query for pipeline-level extension interfaces (e.g. ISceneMediumProvider).
        virtual const void *QueryExtensionInterface(SceneExtensionTypeId interfaceId) const noexcept
        {
            (void)interfaceId;
            return nullptr;
        }
        virtual Name     GetName() const = 0;
        virtual uint32_t GetOrder() const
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
        virtual bool WantsBuildWithoutPayload(ViewportId output) const noexcept
        {
            (void)output;
            return false;
        }
        virtual std::optional<RendererError> Validate(const FrameExtensionPayload &) const = 0;
        virtual FrameOperationResult         OnPrepare(FrameFeaturePrepareContext &)
        {
            return FrameOperationComplete{};
        }
        virtual FrameOperationResult
        OnBuildStage(RenderStage stage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) = 0;
        virtual FrameOperationResult OnMeasureSceneColor(FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &)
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
        virtual void OnRetired()
        {
        }
    };

} // namespace sky::aurora
