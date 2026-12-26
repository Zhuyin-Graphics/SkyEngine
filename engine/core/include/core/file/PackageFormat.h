//
// Shared SKYPGK2 container format constants and path/ID validation helpers.
//

#pragma once

#include <core/hash/Fnv1a.h>
#include <core/util/String.h>
#include <cstdint>
#include <string>
#include <string_view>

namespace sky {

    inline constexpr char        PKG_MAGIC[8]        = {'S', 'K', 'Y', 'P', 'G', 'K', '2', '\0'};
    inline constexpr uint32_t    PKG_FORMAT_VERSION  = 2u;
    inline constexpr uint32_t    PKG_HEADER_SIZE     = 48u;
    inline constexpr uint32_t    PKG_ALIGNMENT       = 16u;
    inline constexpr uint32_t    PKG_MAX_VOLUMES     = 999u;
    inline constexpr uint32_t    PKG_MAX_ENTRIES     = 4000000u;
    inline constexpr uint32_t    PKG_MAX_TOC_BYTES   = 256u * 1024u * 1024u;
    inline constexpr uint32_t    PKG_TOC_RECORD_SIZE = 33u;
    inline constexpr const char *PKG_META_FILENAME   = "package.meta";

    inline uint64_t ComputePackageGroupId(std::string_view packageId, std::string_view groupName)
    {
        uint64_t hash = Fnv1a64(packageId);
        hash          = Fnv1a64(std::string_view(":"), hash);
        return Fnv1a64(groupName, hash);
    }

    inline std::string FormatPackageIdHex(uint64_t value)
    {
        static constexpr char HEX[] = "0123456789abcdef";
        std::string           out(16u, '0');
        for (size_t i = 0; i < 16u; ++i) {
            const uint32_t shift = static_cast<uint32_t>((15u - i) * 4u);
            out[i]               = HEX[(value >> shift) & 0xFu];
        }
        return out;
    }

    inline bool ParsePackageIdHex(std::string_view hex, uint64_t &out)
    {
        if (hex.size() != 16u) {
            return false;
        }
        uint64_t value = 0;
        for (const char ch : hex) {
            uint64_t digit = 0;
            if (ch >= '0' && ch <= '9') {
                digit = static_cast<uint64_t>(ch - '0');
            } else if (ch >= 'a' && ch <= 'f') {
                digit = static_cast<uint64_t>(ch - 'a' + 10);
            } else {
                return false;
            }
            value = (value << 4) | digit;
        }
        out = value;
        return true;
    }

    inline bool IsPlainPackageFileName(std::string_view name)
    {
        return !name.empty() && name != "." && name != ".." &&
               name.find_first_of("/\\:") == std::string_view::npos &&
               name.find('\0') == std::string_view::npos;
    }

    inline bool IsValidPackageGroupName(std::string_view name)
    {
        if (name.empty() || name.size() > 64u) {
            return false;
        }
        for (const char ch : name) {
            const bool lower = ch >= 'a' && ch <= 'z';
            const bool digit = ch >= '0' && ch <= '9';
            if (!lower && !digit && ch != '_' && ch != '-') {
                return false;
            }
        }
        return true;
    }

    // Canonicalizes relative paths: forward slashes, collapses '.', rejects '..', ':', and NUL.
    inline bool NormalizePackageLookupPath(std::string_view input, std::string &out)
    {
        out.clear();
        if (input.find('\0') != std::string_view::npos || input.find(':') != std::string_view::npos) {
            return false;
        }
        size_t start = 0;
        while (start < input.size()) {
            const size_t           end     = input.find_first_of("/\\", start);
            const std::string_view segment = input.substr(start, (end == std::string_view::npos ? input.size() : end) - start);
            if (segment == "..") {
                out.clear();
                return false;
            }
            if (!segment.empty() && segment != ".") {
                if (!out.empty()) {
                    out.push_back('/');
                }
                out.append(segment);
            }
            if (end == std::string_view::npos) {
                break;
            }
            start = end + 1;
        }
        return true;
    }

    inline bool IsCanonicalPackageTocPath(std::string_view path)
    {
        std::string normalized;
        return !path.empty() && NormalizePackageLookupPath(path, normalized) && normalized == path;
    }

    inline std::string FoldPackagePathAsciiLower(std::string_view path)
    {
        return ToLowerAscii(path);
    }

} // namespace sky
