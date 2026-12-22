//
// Created on 2026/12/23.
//

#pragma once

#include <core/math/Vector3.h>

namespace sky::water {
    // Thread-safe bed-height query retained on immutable WaterSnapshot instances.
    class IWaterBedHeightProvider {
    public:
        virtual ~IWaterBedHeightProvider()                                          = default;
        virtual bool QueryBedHeight(const Vector3 &worldPos, float &outBedHeight) const = 0;
    };
} // namespace sky::water
