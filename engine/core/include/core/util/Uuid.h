//
// Created by Zach Lee on 2021/12/3.
//

#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>

namespace sky {

    static constexpr std::string_view DIGITS = "0123456789ABCDEFabcdef";
    constexpr size_t                  GetDigit(char ch)
    {
        auto it = DIGITS.find(ch);
        if (it == std::string::npos) {
            return it;
        }
        if (it >= 16) {
            it -= 6;
        }
        return it;
    }

    class Uuid {
    public:
        using BinarySerializable = void;

        constexpr Uuid() : data{0}
        {
        }

        ~Uuid() = default;

        static const Uuid &GetEmpty();

        static Uuid Create();

        static Uuid CreateWithSeed(uint32_t);

        // RFC 9562 v5: name bytes are verbatim (UTF-8 for text), including embedded NULs; no normalization.
        // Returns nil if namespace + name exceeds SHA-1's 64-bit bit-length field. Empty names/nil namespaces are valid.
        static Uuid CreateNameV5(const Uuid &nameSpace, std::string_view name);

        static constexpr bool IsCanonicalString(std::string_view str) noexcept
        {
            if (str.size() != 36 || str[8] != '-' || str[13] != '-' || str[18] != '-' || str[23] != '-') {
                return false;
            }
            for (size_t i = 0; i < 36; ++i) {
                if (i != 8 && i != 13 && i != 18 && i != 23 && GetDigit(str[i]) == std::string_view::npos) {
                    return false;
                }
            }
            return true;
        }

        static constexpr bool TryParseCanonical(std::string_view str, Uuid &out) noexcept
        {
            if (!IsCanonicalString(str)) {
                return false;
            }
            out = CreateFromString(str);
            return true;
        }

        /**
         * create uuid from string view
         * @param str "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" format
         * @return uuid
         */
        static constexpr Uuid CreateFromString(std::string_view str)
        {
            Uuid res;
            if (str.size() != 36) {
                return {};
            }

            uint32_t index = 0;
            for (uint32_t i = 0; i < 36; i++) {
                if (i == 8 || i == 13 || i == 18 || i == 23) {
                    continue;
                }
                auto c1 = GetDigit(str[i++]);
                auto c2 = GetDigit(str[i]);
                if (c1 == std::string_view::npos || c2 == std::string_view::npos) {
                    return {};
                }
                res.data[index] = (c1 << 4) & 0xF0;
                res.data[index++] |= (c2 & 0x0F);
            }
            return res;
        }

        std::string ToString() const;
        void        FromString(const std::string &string);

        explicit operator bool() const
        {
            return word[0] != 0 || word[1] != 0;
        }

        constexpr bool operator<(const Uuid &v) const noexcept
        {
            return (word[0] < v.word[0]) || (word[0] == v.word[0] && word[1] < v.word[1]);
        }

        union {
            uint64_t word[2];
            uint32_t u32[4];
            uint8_t  data[16];
        };
    };

    inline bool operator==(const Uuid &lhs, const Uuid &rhs)
    {
        return (lhs.word[0] == rhs.word[0]) && (lhs.word[1] == rhs.word[1]);
    }

    inline bool UuidBytesLess(const Uuid &a, const Uuid &b) noexcept
    {
        return std::memcmp(a.data, b.data, 16) < 0;
    }

    inline std::string MakeShortHexToken(size_t byteCount = 6)
    {
        static constexpr char HEX[] = "0123456789abcdef";
        const Uuid            id    = Uuid::Create();
        const size_t          n     = byteCount < 16 ? byteCount : 16;
        std::string           out;
        out.reserve(n * 2);
        for (size_t i = 0; i < n; ++i) {
            out.push_back(HEX[(id.data[i] >> 4) & 0x0F]);
            out.push_back(HEX[id.data[i] & 0x0F]);
        }
        return out;
    }
} // namespace sky

namespace std {

    template <>
    struct hash<sky::Uuid> {
        constexpr size_t operator()(const sky::Uuid &uuid) const noexcept
        {
            return uuid.word[0];
        }
    };

    template <>
    struct equal_to<sky::Uuid> {
        bool operator()(const sky::Uuid &x, const sky::Uuid &y) const noexcept
        {
            return (x.word[0] == y.word[0]) && (x.word[1] == y.word[1]);
        }
    };

    template <>
    struct less<sky::Uuid> {
        constexpr auto operator()(const sky::Uuid &x, const sky::Uuid &y) const
        {
            return x < y;
        }

        using is_transparent = int;
    };
} // namespace std
