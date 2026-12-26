//
// Created on 2026/11/29.
//
#pragma once

#include <aurora/renderer/ISceneGeometryResolver.h>
#include <core/async/ThreadPool.h>
#include <core/shapes/AABB.h>
#include <map>
#include <tuple>

namespace sky::aurora {
    using SceneGiInstanceKey = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>;
    SceneGiInstanceKey GetSceneGiInstanceKey(const PreparedDrawPacket &);

    struct SceneGiGeometryOptions {
        uint32_t maxSourceTriangles     = 524288;
        uint32_t maxBuiltTriangles      = 524288;
        uint32_t maxInstances           = 8192;
        uint32_t proxyDecimateThreshold = 0;
        uint32_t proxyGridResolution    = 32;
        bool     skipNonOpaque          = false;
    };

    struct SceneGiMesh {
        AABB                 bounds;
        std::vector<Vector4> nodes, triangles;
        uint32_t             sourceTriangles = 0;
    };
    struct SceneGiInstance {
        PreparedDrawPacket                 source;
        std::shared_ptr<const SceneGiMesh> mesh;
        Vector3                            albedo;
        float                              opacity      = 1.f;
        float                              translucency = 0.f;
        Vector3                            emissive;
        bool                               skipped = false;
        Matrix4                            inverse;
        AABB                               bounds;
    };
    struct SceneGiGeometry {
        std::vector<SceneGiInstance>                    contributors;
        std::vector<std::shared_ptr<const SceneGiMesh>> meshes;
        std::vector<Vector4>                            nodes, instances, transforms;
        uint32_t                                        nodeCount = 0, triangleCount = 0;
    };
    struct SceneGiGeometryStats {
        uint32_t resolvedInstances = 0, builtMeshes = 0, builtTriangles = 0, changedInstances = 0;
        double   meshMilliseconds = 0, instanceMilliseconds = 0;
    };
    using SceneGiGeometryResult = std::variant<RendererError, std::shared_ptr<const SceneGiGeometry>>;

    // Immutable snapshots own exact versions; the bounded recent cache also survives temporary contributor removal.
    class SceneGiGeometryCache {
    public:
        explicit SceneGiGeometryCache(SceneGiGeometryOptions options = {}) : options(options)
        {
        }
        const SceneGiGeometryOptions &GetOptions() const noexcept
        {
            return options;
        }
        SceneGiGeometryResult Update(std::span<const PreparedDrawPacket>,
                                     const ISceneGeometryResolver &,
                                     std::shared_ptr<const SceneGiGeometry> previous,
                                     SceneGiGeometryStats &);
        void                  Clear();

    private:
        using MeshKey = std::tuple<Uuid, uint64_t, uint64_t, uint64_t, uint32_t, uint32_t>;
        struct Entry {
            std::shared_ptr<const SceneGiMesh> mesh;
            uint64_t                           lastUse = 0;
        };
        SceneGiGeometryOptions      options;
        std::map<MeshKey, Entry>    meshes;
        std::unique_ptr<ThreadPool> workers;
        uint64_t                    sequence = 0, cachedTriangles = 0;
    };
} // namespace sky::aurora
