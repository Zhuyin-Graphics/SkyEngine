//
// Created on 2026/12/17.
//

#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>
#include <water/WaterRendering.h>

namespace sky {
    class AssetBase;
}

namespace sky::water {
    class WaterRenderFeature;
    class WaterFrameEvaluator;

    struct WaterBindingIssue {
        Uuid       world;
        WaterError error;
        bool       authoredFallback = false;
    };

    class WaterRenderSource final : public aurora::ISceneRenderExtensionSource {
    public:
        explicit WaterRenderSource(aurora::RenderFeatureId featureId, std::shared_ptr<WaterFrameEvaluator> evaluator = {});
        std::optional<aurora::RendererError> Append(aurora::FramePacket &, const aurora::SceneExtensionSourceContext &) override;
        void                                 RequestRetire();
        std::span<const WaterBindingIssue>   GetIssues() const
        {
            return issues;
        }

    private:
        struct CachedWaterMesh {
            uint64_t                              revision = 0;
            Uuid                                  instanceId;
            uint64_t                              meshKey = 0;
            std::shared_ptr<AssetBase>            asset;
            std::shared_ptr<const WaterMeshPatch> patch;
        };

        struct CachedFallbackImage {
            uint64_t                                           revision = 0;
            Uuid                                               instanceId;
            std::shared_ptr<AssetBase>                         asset;
            std::shared_ptr<const aurora::SceneImageResources> image;
        };

        void                                                            ReportIssues(std::vector<WaterBindingIssue> next);
        std::vector<WaterBindingIssue>                                  issues;
        std::shared_ptr<WaterRenderFeature>                             feature;
        aurora::ShaderResources                                         shaders;
        std::shared_ptr<WaterFrameEvaluator>                            evaluator;
        aurora::RenderFeatureId                                         id;
        aurora::RenderFeatureId                                         registeredScene;
        uint64_t                                                        hostEpoch            = 0;
        uint64_t                                                        nextFallbackRevision = 0;
        std::vector<std::shared_ptr<const aurora::SceneImageResources>> retainedFlowImages;
        std::unordered_map<Uuid, CachedWaterMesh>                       meshCache;
        std::unordered_map<Uuid, CachedFallbackImage>                   fallbackImageCache;
    };
} // namespace sky::water
