//
// Created on 2026/12/23.
//

#include <navigation/NaviGeometryProvider.h>

namespace sky::ai {

    bool NaviCookGeometryRegistry::Register(const Uuid                        &componentTypeId,
                                            NaviCookComponentGeometryCollector collector,
                                            NaviCookComponentInputCollector    inputCollector)
    {
        if (!componentTypeId || !collector) {
            return false;
        }
        return collectors.emplace(componentTypeId, Entry{std::move(collector), std::move(inputCollector)}).second;
    }

    void NaviCookGeometryRegistry::Unregister(const Uuid &componentTypeId)
    {
        collectors.erase(componentTypeId);
    }

    bool NaviCookGeometryRegistry::Collect(const Uuid              &componentTypeId,
                                           const Any               &persistentData,
                                           const Transform         &worldTransform,
                                           const AABB              &bounds,
                                           const ProductBundleKey  &bundle,
                                           INaviGeometrySink       &sink,
                                           std::string             &error) const
    {
        const auto found = collectors.find(componentTypeId);
        if (found == collectors.end() || !found->second.geometry) {
            return true;
        }
        return found->second.geometry(persistentData, worldTransform, bounds, bundle, sink, error);
    }

    void NaviCookGeometryRegistry::CollectCookInputs(const Uuid        &componentTypeId,
                                                     const Any         &persistentData,
                                                     std::vector<Uuid> &outUpstreamProducts) const
    {
        const auto found = collectors.find(componentTypeId);
        if (found != collectors.end() && found->second.inputs) {
            found->second.inputs(persistentData, outUpstreamProducts);
        }
    }

} // namespace sky::ai
