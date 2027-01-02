//
// Created on 2026/12/17.
//

#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/adaptor/renderer/SceneExtensionSessionHelper.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>
#include <water/WaterRendering.h>
#include <water/render/WaterRenderFeature.h>

namespace sky::water {
    class WaterFrameEvaluator;

    struct WaterBindingIssue {
        Uuid       world;
        WaterError error;
        bool       authoredFallback = false;
    };

    class WaterRenderSource final : public aurora::ISceneRenderExtensionSource {
    public:
        explicit WaterRenderSource(aurora::RenderFeatureId featureId, std::shared_ptr<WaterFrameEvaluator> evaluator = {});
        ~WaterRenderSource() override;

        WaterRenderSource(const WaterRenderSource &)            = delete;
        WaterRenderSource &operator=(const WaterRenderSource &) = delete;

        std::optional<aurora::RendererError> Append(aurora::FramePacket &, const aurora::SceneExtensionSourceContext &) override;
        void                                 RequestRetire();
        std::span<const WaterBindingIssue>   GetIssues() const
        {
            return issues;
        }

    private:
        struct CachedWaterMesh {
            uint64_t                              revision = 0u;
            uint64_t                              meshKey  = 0u;
            aurora::RenderMesh                    mesh;
            std::shared_ptr<const WaterMeshPatch> patch;
        };

        void ClearMeshCache();
        void ReportIssues(std::vector<WaterBindingIssue> next);

        std::vector<WaterBindingIssue>                                  issues;
        std::shared_ptr<WaterFrameEvaluator>                            evaluator;
        aurora::SceneExtensionSessionHelper<WaterRenderFeature>         session;
        std::vector<std::shared_ptr<const aurora::SceneImageResources>> retainedFlowImages;
        std::unordered_map<Uuid, CachedWaterMesh>                       meshCache;
    };
} // namespace sky::water
