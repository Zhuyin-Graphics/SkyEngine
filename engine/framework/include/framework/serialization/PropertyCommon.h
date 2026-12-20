//
// Created by Zach Lee on 2021/12/16.
//

#pragma once

#include <cstdint>

namespace sky {

    enum class CommonPropertyKey : uint32_t {
        VISIBLE       = 0,
        LABEL_VISIBLE = 1,
        LABEL_COLOR   = 2,
        // Value 3 was legacy ASSET_TYPE (replaced by typed AssetRef<T> / GetAssetRefInfo).
        REPLICATED = 4,
        // UI attributes (appended so existing values stay stable).
        LABEL,
        TOOLTIP,
        ORDER,
        CATEGORY,
        READONLY,
        MULTILINE,
        RANGE_MIN,
        RANGE_MAX,
        RANGE_STEP,
        EDITOR_HINT,
        EDITOR_KIND,
        ENUM_FLAGS,
        COLOR_SPACE,
        PERSISTENCE_DEFAULT,
        REPLICATION_CONDITION
    };

}
