//
// Created on 2026/10/16.
//

#pragma once

#include "prepare/ScenePrepareScheduler.h"
#include <aurora/renderer/PreparedFrameTypes.h>
#include <memory>

namespace sky::aurora {
    struct PreparedViewChunkBuckets {
        struct MeshChunk {
            std::vector<PreparedDrawPacket> draws;
            std::vector<PreparedDrawPacket> shadowCasters;
            std::vector<PreparedDrawPacket> sceneGeometry;
        };
        struct LightChunk {
            std::vector<PreparedPointLight> lights;
            std::vector<PreparedPointLight> sceneLights;
        };
        std::vector<MeshChunk>  meshChunks;
        std::vector<LightChunk> lightChunks;
    };

    struct PreparedSceneBuckets {
        uint64_t                              sequence = 0;
        std::vector<PreparedViewChunkBuckets> views;
    };

    struct PreparedSceneProgram {
        CpuPrepareProgram                         work;
        PreparedFrame                             frame;
        // Maps each view extract SystemId to its index in frame.views.
        std::vector<std::pair<SystemId, size_t>>  viewSystems;
        std::vector<std::pair<SystemId, SceneId>> sceneSystems;
        std::shared_ptr<PreparedSceneBuckets>     buckets;
    };

    std::variant<RendererError, PreparedSceneProgram>                 BuildPreparedSceneProgram(const FrozenCpuFrame &,
                                                                                                std::shared_ptr<const std::vector<ResolvedResourceBinding>>,
                                                                                                size_t                      rowsPerChunk        = 256,
                                                                                                std::span<const SceneId>    paused              = {},
                                                                                                std::span<const ViewportId> geometryOutputs     = {},
                                                                                                std::span<const ViewportId> conservativeOutputs = {});
    std::variant<RendererError, std::shared_ptr<const PreparedFrame>> CollectPreparedScene(const PreparedSceneProgram &, const PrepareResult &);
} // namespace sky::aurora
