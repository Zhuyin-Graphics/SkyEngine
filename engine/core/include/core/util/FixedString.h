//
// Created on 2026/12/20.
//

#pragma once

#include <cstddef>
#include <string_view>

namespace sky {

    template <size_t N>
    struct FixedString {
        static_assert(N > 0, "FixedString requires at least a null terminator");
        char value[N]{};

        constexpr FixedString(const char (&str)[N]) noexcept
        {
            for (size_t i = 0; i < N; ++i) {
                value[i] = str[i];
            }
        }

        constexpr std::string_view View() const noexcept
        {
            return {value, N > 0 ? N - 1 : 0};
        }

        constexpr size_t Size() const noexcept
        {
            return N > 0 ? N - 1 : 0;
        }

        constexpr const char *CStr() const noexcept
        {
            return value;
        }

        constexpr bool operator==(const FixedString &) const noexcept = default;
    };

} // namespace sky
