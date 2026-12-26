//
// Reflection-driven cook settings codec: strict JSON/override decoding, canonical
// CookKey byte serialization, human-readable formatting, and baseline diffing.
//

#pragma once

#include <framework/serialization/Any.h>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sky {

    struct TypeNode;
    struct TypeInfoRT;

    namespace cook_settings {

        // Apply a JSON object onto a reflected settings instance without mutating on error.
        // When `allowStringCoercion` is true, JSON strings may decode scalars/bools/enums.
        bool ApplyJsonObject(const TypeNode *type,
                             std::string_view jsonObjectText,
                             Any             &inOutInstance,
                             bool             allowStringCoercion,
                             std::string     &error);

        // Apply a sparse key -> canonical-token override map onto a reflected settings instance.
        bool ApplyOverrideMap(const TypeNode                          *type,
                              const std::map<std::string, std::string> &overrides,
                              Any                                      &inOutInstance,
                              std::string                              &error);

        // Deterministic byte encoding of all reflected fields (sorted by member name) for CookKey SHA-256.
        bool SerializeCanonicalBytes(const TypeNode *type, const Any &instance, std::vector<uint8_t> &outBytes);

        // Ordered canonical string representation matching exact reflected member names.
        std::vector<std::pair<std::string, std::string>> Describe(const TypeNode *type, const Any &instance);

        // Compute sparse key -> canonical-token overrides reproducing `edited` relative to `baseline`.
        std::map<std::string, std::string> Diff(const TypeNode *type, const Any &baseline, const Any &edited);

    } // namespace cook_settings

} // namespace sky
