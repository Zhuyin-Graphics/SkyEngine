//
// Created by Zach Lee on 2023/2/19.
//

#pragma once

#include <core/archive/StreamArchive.h>
#include <core/math/Vector3.h>
#include <core/template/Flags.h>
#include <core/util/Uuid.h>
#include <iostream>
#include <limits>

namespace sky {
    inline constexpr uint32_t BINARY_ARCHIVE_FORMAT_VERSION = 2;

    struct ContainerInfo;
    struct TypeInfoRT;

    class BinaryInputArchive {
    public:
        explicit BinaryInputArchive(IStreamArchive &arc) : archive(arc)
        {
        }

        ~BinaryInputArchive() = default;

        void LoadValue(char *data, size_t size)
        {
            if (valid) {
                valid = archive.LoadRaw(data, size);
            }
        }
        bool IsValid() const
        {
            return valid;
        }
        void Invalidate()
        {
            valid = false;
        }

        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T> || is_binary_serializable_v<T> || std::is_enum_v<T>>>
        void LoadValue(T &v)
        {
            LoadValue(reinterpret_cast<char *>(std::addressof(v)), sizeof(T));
        }

        uint64_t GetRemainingBytes()
        {
            if (!valid) {
                return 0;
            }
            auto      &stream   = archive.GetStream();
            const auto position = stream.tellg();
            stream.seekg(0, std::ios::end);
            const auto end = stream.tellg();
            stream.seekg(position);
            if (!stream || position < 0 || end < position) {
                valid = false;
                return 0;
            }
            return static_cast<uint64_t>(end - position);
        }

        void LoadValue(std::string &v)
        {
            uint32_t length = 0;
            LoadValue(length);
            if (!valid) {
                return;
            }
            if (GetRemainingBytes() < length) {
                valid = false;
                return;
            }
            std::string candidate(length, '\0');
            LoadValue(candidate.data(), length);
            if (valid)
                v = std::move(candidate);
        }

        // Reads a bounded element count verified against maxCount and remaining stream bytes without clobbering out.
        bool LoadCheckedCount(uint32_t &out, uint32_t maxCount, uint64_t minBytesPerElement = 1, uint64_t trailingBytes = 0)
        {
            uint32_t candidate = 0;
            LoadValue(candidate);
            if (!valid) {
                return false;
            }
            if (candidate > maxCount) {
                Invalidate();
                return false;
            }
            const uint64_t remaining = GetRemainingBytes();
            if (!valid || trailingBytes > remaining) {
                Invalidate();
                return false;
            }
            const uint64_t available = remaining - trailingBytes;
            if (minBytesPerElement > 0u && static_cast<uint64_t>(candidate) > available / minBytesPerElement) {
                Invalidate();
                return false;
            }
            out = candidate;
            return true;
        }

        // Reads a length-prefixed string bounded by maxLength and remaining stream bytes without clobbering out.
        bool LoadStringBounded(std::string &out, uint32_t maxLength)
        {
            uint32_t length = 0;
            if (!LoadCheckedCount(length, maxLength, 1u, 0u)) {
                return false;
            }
            std::string candidate(length, '\0');
            if (length != 0u) {
                LoadValue(candidate.data(), length);
            }
            if (!valid) {
                return false;
            }
            out = std::move(candidate);
            return true;
        }

        void LoadObject(void *ptr, const Uuid &id);

        const IStreamArchive &GetStream() const
        {
            return archive;
        }

    protected:
        void LoadObjectByInfo(void *ptr, const TypeInfoRT *info, uint32_t depth);
        void LoadCompositeContainer(void *storage, const ContainerInfo *containerInfo, uint32_t depth);

        IStreamArchive &archive;
        bool            valid = true;
    };

    class BinaryOutputArchive {
    public:
        explicit BinaryOutputArchive(OStreamArchive &arc) : archive(arc)
        {
        }
        ~BinaryOutputArchive() = default;

        void SaveValue(const char *data, size_t size)
        {
            if (valid) {
                valid = archive.SaveRaw(data, size);
            }
        }
        bool IsValid() const
        {
            return valid;
        }
        void Invalidate()
        {
            valid = false;
        }

        template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T> || is_binary_serializable_v<T> || std::is_enum_v<T>>>
        void SaveValue(const T &v)
        {
            SaveValue(reinterpret_cast<const char *>(std::addressof(v)), sizeof(T));
        }

        void SaveValue(const std::string &v)
        {
            if (v.length() > std::numeric_limits<uint32_t>::max()) {
                Invalidate();
                return;
            }
            SaveValue(static_cast<uint32_t>(v.length()));
            SaveValue(v.data(), static_cast<uint32_t>(v.length()));
        }

        void SaveValue(const std::string_view &v)
        {
            if (v.length() > std::numeric_limits<uint32_t>::max()) {
                Invalidate();
                return;
            }
            SaveValue(static_cast<uint32_t>(v.length()));
            SaveValue(v.data(), static_cast<uint32_t>(v.length()));
        }

        void SaveObject(const void *data, const Uuid &id);

        const OStreamArchive &GetStream() const
        {
            return archive;
        }

    protected:
        void SaveObjectByInfo(const void *ptr, const TypeInfoRT *info, uint32_t depth);
        void SaveCompositeContainer(const void *storage, const ContainerInfo *containerInfo, uint32_t depth);

        OStreamArchive &archive;
        bool            valid = true;
    };

    inline void SaveVec3(BinaryOutputArchive &archive, const Vector3 &v)
    {
        archive.SaveValue(v.x);
        archive.SaveValue(v.y);
        archive.SaveValue(v.z);
    }

    inline void LoadVec3(BinaryInputArchive &archive, Vector3 &v)
    {
        Vector3 candidate;
        archive.LoadValue(candidate.x);
        archive.LoadValue(candidate.y);
        archive.LoadValue(candidate.z);
        if (archive.IsValid()) {
            v = candidate;
        }
    }
} // namespace sky
