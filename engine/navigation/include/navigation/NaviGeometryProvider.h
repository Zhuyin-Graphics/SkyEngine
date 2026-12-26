//
// Created on 2026/09/22.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/math/Transform.h>
#include <core/math/Vector3.h>
#include <core/shapes/AABB.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/serialization/Any.h>

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky::ai {

    // Receives world-space geometry for nav mesh generation from a provider.
    class INaviGeometrySink {
    public:
        virtual ~INaviGeometrySink() = default;

        virtual void AddTriangles(const Vector3 *vertices, uint32_t vertexCount, const uint32_t *indices, uint32_t indexCount) = 0;
    };

    // A source of nav mesh geometry (e.g. terrain). Implemented outside the navigation core so the
    // core stays free of terrain/render/physics types.
    class INaviGeometryProvider {
    public:
        virtual ~INaviGeometryProvider() = default;

        // Collects world-space triangles over bounds. Returns false if coverage was incomplete.
        virtual bool Collect(const AABB &bounds, INaviGeometrySink &sink) = 0;
    };

    // Offline cook-time geometry extractor keyed by persistent component type UUID.
    using NaviCookComponentGeometryCollector = std::function<bool(const Any              &persistentData,
                                                                  const Transform        &worldTransform,
                                                                  const AABB             &bounds,
                                                                  const ProductBundleKey &bundle,
                                                                  INaviGeometrySink      &sink,
                                                                  std::string            &error)>;

    // Extracts upstream cooked product UUIDs (e.g. PhysicsCollision, Terrain) needed before offline navmesh baking.
    using NaviCookComponentInputCollector = std::function<void(const Any &persistentData, std::vector<Uuid> &outUpstreamProducts)>;

    // Process-wide registry letting domain builders feed static geometry into offline navmesh cooking without runtime modules.
    class NaviCookGeometryRegistry : public Singleton<NaviCookGeometryRegistry> {
    public:
        static NaviCookGeometryRegistry &Get()
        {
            return *Singleton<NaviCookGeometryRegistry>::Get();
        }

        bool Register(const Uuid                        &componentTypeId,
                      NaviCookComponentGeometryCollector collector,
                      NaviCookComponentInputCollector    inputCollector = {});
        void Unregister(const Uuid &componentTypeId);
        bool Collect(const Uuid              &componentTypeId,
                     const Any               &persistentData,
                     const Transform         &worldTransform,
                     const AABB              &bounds,
                     const ProductBundleKey  &bundle,
                     INaviGeometrySink       &sink,
                     std::string             &error) const;
        void CollectCookInputs(const Uuid        &componentTypeId,
                               const Any         &persistentData,
                               std::vector<Uuid> &outUpstreamProducts) const;

    private:
        struct Entry {
            NaviCookComponentGeometryCollector geometry;
            NaviCookComponentInputCollector    inputs;
        };

        friend class Singleton<NaviCookGeometryRegistry>;
        NaviCookGeometryRegistry() = default;

        std::unordered_map<Uuid, Entry> collectors;
    };

} // namespace sky::ai
