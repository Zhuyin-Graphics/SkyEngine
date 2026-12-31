//
// Shared little-endian binary encoding/decoding and bounds-checked byte-span cursor.
//

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace sky {

    inline constexpr uint16_t ReadU16LE(const uint8_t *data) noexcept
    {
        return static_cast<uint16_t>(static_cast<uint16_t>(data[0]) | (static_cast<uint16_t>(data[1]) << 8u));
    }

    inline constexpr uint32_t ReadU32LE(const uint8_t *data) noexcept
    {
        return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8u) | (static_cast<uint32_t>(data[2]) << 16u) |
               (static_cast<uint32_t>(data[3]) << 24u);
    }

    inline constexpr uint64_t ReadU64LE(const uint8_t *data) noexcept
    {
        return static_cast<uint64_t>(ReadU32LE(data)) | (static_cast<uint64_t>(ReadU32LE(data + 4)) << 32u);
    }

    inline constexpr void WriteU16LE(uint8_t *dst, uint16_t value) noexcept
    {
        dst[0] = static_cast<uint8_t>(value & 0xFFu);
        dst[1] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
    }

    inline constexpr void WriteU32LE(uint8_t *dst, uint32_t value) noexcept
    {
        dst[0] = static_cast<uint8_t>(value & 0xFFu);
        dst[1] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
        dst[2] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
        dst[3] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
    }

    inline constexpr void WriteU64LE(uint8_t *dst, uint64_t value) noexcept
    {
        WriteU32LE(dst, static_cast<uint32_t>(value & 0xFFFFFFFFu));
        WriteU32LE(dst + 4, static_cast<uint32_t>((value >> 32u) & 0xFFFFFFFFu));
    }

    inline void AppendU16LE(std::vector<uint8_t> &out, uint16_t value)
    {
        const size_t pos = out.size();
        out.resize(pos + 2u);
        WriteU16LE(out.data() + pos, value);
    }

    inline void AppendU32LE(std::vector<uint8_t> &out, uint32_t value)
    {
        const size_t pos = out.size();
        out.resize(pos + 4u);
        WriteU32LE(out.data() + pos, value);
    }

    inline void AppendU64LE(std::vector<uint8_t> &out, uint64_t value)
    {
        const size_t pos = out.size();
        out.resize(pos + 8u);
        WriteU64LE(out.data() + pos, value);
    }

    class ByteSpanReader {
    public:
        explicit ByteSpanReader(std::span<const uint8_t> bytes) noexcept
            : data(bytes.data()), size(bytes.data() != nullptr ? bytes.size() : 0u)
        {
        }

        ByteSpanReader(const uint8_t *ptr, size_t len) noexcept
            : data(ptr), size(ptr != nullptr ? len : 0u)
        {
        }

        size_t Offset() const noexcept
        {
            return offset;
        }

        size_t Size() const noexcept
        {
            return size;
        }

        size_t Remaining() const noexcept
        {
            return size - offset;
        }

        bool ReadU8(uint8_t &out) noexcept
        {
            if (Remaining() < 1u) {
                return false;
            }
            out = data[offset];
            offset += 1u;
            return true;
        }

        bool ReadU16LE(uint16_t &out) noexcept
        {
            if (Remaining() < 2u) {
                return false;
            }
            out = sky::ReadU16LE(data + offset);
            offset += 2u;
            return true;
        }

        bool ReadU32LE(uint32_t &out) noexcept
        {
            if (Remaining() < 4u) {
                return false;
            }
            out = sky::ReadU32LE(data + offset);
            offset += 4u;
            return true;
        }

        bool ReadU64LE(uint64_t &out) noexcept
        {
            if (Remaining() < 8u) {
                return false;
            }
            out = sky::ReadU64LE(data + offset);
            offset += 8u;
            return true;
        }

        bool ReadBytes(void *dst, size_t count) noexcept
        {
            if (count > Remaining()) {
                return false;
            }
            if (count == 0u) {
                return true;
            }
            if (dst == nullptr) {
                return false;
            }
            std::memcpy(dst, data + offset, count);
            offset += count;
            return true;
        }

        bool ReadSpan(size_t count, std::span<const uint8_t> &out) noexcept
        {
            if (count > Remaining()) {
                return false;
            }
            out = (count == 0u) ? std::span<const uint8_t>{} : std::span<const uint8_t>(data + offset, count);
            offset += count;
            return true;
        }

        bool ReadString(size_t len, std::string &out)
        {
            std::span<const uint8_t> slice;
            if (!ReadSpan(len, slice)) {
                return false;
            }
            if (len == 0u) {
                out.clear();
            } else {
                out.assign(reinterpret_cast<const char *>(slice.data()), slice.size());
            }
            return true;
        }

        bool Skip(size_t count) noexcept
        {
            if (count > Remaining()) {
                return false;
            }
            offset += count;
            return true;
        }

    private:
        const uint8_t *data   = nullptr;
        size_t         size   = 0;
        size_t         offset = 0;
    };

} // namespace sky
