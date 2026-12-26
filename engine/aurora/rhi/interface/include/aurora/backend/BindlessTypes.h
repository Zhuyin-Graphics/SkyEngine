#pragma once

#include <compare>
#include <cstdint>

namespace sky::aurora {

    enum class BindlessCapability : uint8_t {
        NONE = 0,
        INDEX_HEAP,
        DESCRIPTOR_INDEXING,
        HANDLE_TABLE,
        END,
    };

    constexpr bool IsValidBindlessCapability(BindlessCapability cap) noexcept
    {
        return cap < BindlessCapability::END;
    }

    enum class BindlessResourceKind : uint8_t {
        SAMPLED_IMAGE = 0,
        STORAGE_IMAGE,
        STORAGE_BUFFER,
        UNIFORM_BUFFER,
        SAMPLER,
        END,
    };

    constexpr bool IsValidBindlessResourceKind(BindlessResourceKind kind) noexcept
    {
        return kind < BindlessResourceKind::END;
    }

    struct BindlessHandle {
        uint32_t             index      = UINT32_MAX;
        uint32_t             generation = 0;
        BindlessResourceKind kind       = BindlessResourceKind::END;

        constexpr bool IsValid() const noexcept
        {
            return index != UINT32_MAX && generation != 0 && IsValidBindlessResourceKind(kind);
        }

        bool operator==(const BindlessHandle &) const  = default;
        auto operator<=>(const BindlessHandle &) const = default;
    };

} // namespace sky::aurora
