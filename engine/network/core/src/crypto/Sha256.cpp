//
// Created on 2026/09/25.
//

#include "Sha256.h"

#include <core/hash/Sha256.h>

#include <cstring>
#include <vector>

namespace sky::net {

    Sha256Digest Sha256(std::span<const uint8_t> data)
    {
        return sky::Sha256(data);
    }

    Sha256Digest HmacSha256(std::span<const uint8_t> key, std::span<const uint8_t> data)
    {
        uint8_t normalized[64] = {};
        if (key.size() > 64u) {
            const Sha256Digest hashed = sky::Sha256(key);
            std::memcpy(normalized, hashed.data(), hashed.size());
        } else if (!key.empty()) {
            std::memcpy(normalized, key.data(), key.size());
        }

        uint8_t inner[64];
        uint8_t outer[64];
        for (uint32_t i = 0; i < 64u; ++i) {
            inner[i] = static_cast<uint8_t>(normalized[i] ^ 0x36u);
            outer[i] = static_cast<uint8_t>(normalized[i] ^ 0x5cu);
        }

        Sha256Digest     innerHash{};
        constexpr size_t STACK_DATA_LIMIT = 256u;
        if (data.size() <= STACK_DATA_LIMIT) {
            uint8_t innerInput[64u + STACK_DATA_LIMIT];
            std::memcpy(innerInput, inner, 64u);
            if (!data.empty()) {
                std::memcpy(innerInput + 64u, data.data(), data.size());
            }
            innerHash = sky::Sha256(std::span<const uint8_t>(innerInput, 64u + data.size()));
        } else {
            std::vector<uint8_t> innerInput;
            innerInput.reserve(64u + data.size());
            innerInput.insert(innerInput.end(), inner, inner + 64u);
            innerInput.insert(innerInput.end(), data.begin(), data.end());
            innerHash = sky::Sha256(innerInput);
        }

        uint8_t outerInput[64u + 32u];
        std::memcpy(outerInput, outer, 64u);
        std::memcpy(outerInput + 64u, innerHash.data(), innerHash.size());
        return sky::Sha256(outerInput);
    }

} // namespace sky::net
