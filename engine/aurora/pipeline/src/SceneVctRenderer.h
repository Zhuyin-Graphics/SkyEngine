//
// Created on 2026/11/29.
//

#pragma once

#include "SceneGiPass.h"
#include <array>
#include <aurora/pipeline/SceneGi.h>
#include <aurora/renderer/IRenderFeature.h>
#include <memory>
#include <vector>

namespace sky::aurora {
    class PassResourceBindings;
    struct SceneGiGeometry;
    struct SceneVctRegions {
        std::vector<Rect2D> rectangles;
        uint32_t            voxels = 0;
        bool                full   = false;
    };
    Extent2D        SceneVctAtlasExtent(uint32_t resolution);
    Extent2D        SceneVctPackedAtlasExtent(uint32_t resolution);
    Offset2D        SceneVctLevelOffset(uint32_t resolution, uint32_t level);
    SceneVctRegions BuildSceneVctRegions(const SceneGiSettings &, const SceneGiGeometry *previous, const SceneGiGeometry &current);

    class SceneVctRenderer {
    public:
        static constexpr size_t LEVEL_COUNT = 7;
        struct Programs {
            ShaderHandle voxelize, relight, filter, pack;
        };
        bool HasContentChanges(const SceneGiSettings &, const std::shared_ptr<const SceneGiGeometry> &, const shared::SceneGiParams &) const;
        bool NeedsUpdate(const SceneGiSettings &, const std::shared_ptr<const SceneGiGeometry> &, const shared::SceneGiParams &) const;
        FrameOperationResult Build(FrameGraphBuildContext &,
                                   const SceneGiSettings &,
                                   std::shared_ptr<const SceneGiGeometry>,
                                   shared::SceneGiParams &,
                                   const PassResourceBindings &traceResources,
                                   const Programs &,
                                   GraphImageHandle &outRadiance);
        void                 OnFrameSubmitted(uint64_t sequence);

    private:
        struct Snapshot {
            uint64_t                               sequence = 0;
            SceneGiSettings                        settings;
            shared::SceneGiParams                  lighting{};
            std::shared_ptr<const SceneGiGeometry> geometry;
        };
        FramePersistentImage surface;
        FramePersistentImage radiance;
        uint32_t             allocatedResolution = 0;
        Snapshot             committed, pending;
    };
} // namespace sky::aurora
