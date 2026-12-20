#pragma once

#include <framework/asset/AssetRef.h>

namespace sky::softbody {
    struct SoftBodyComponentData {
        TaggedAssetRef<"SoftBody"> rig;
    };
} // namespace sky::softbody
