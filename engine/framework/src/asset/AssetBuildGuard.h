#pragma once

#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sky {

    inline BinaryDataPtr CopyToBinaryData(std::span<const uint8_t> bytes)
    {
        if (bytes.size() > std::numeric_limits<uint32_t>::max()) {
            return {};
        }
        BinaryDataPtr data = new BinaryData(static_cast<uint32_t>(bytes.size()));
        if (!bytes.empty()) {
            std::memcpy(data->Data(), bytes.data(), bytes.size());
        }
        return data;
    }

    class BuildInputFile final : public IFile {
    public:
        BuildInputFile(std::string path, BinaryDataPtr bytes) : path(std::move(path)), bytes(std::move(bytes))
        {
        }
        static FilePtr FromBytes(std::string path, std::span<const uint8_t> data)
        {
            const BinaryDataPtr binary = CopyToBinaryData(data);
            return binary ? FilePtr(new BuildInputFile(std::move(path), binary)) : FilePtr{};
        }
        bool GetSize(uint64_t &outSize) const override
        {
            outSize = bytes ? bytes->Size() : 0;
            return bytes != nullptr;
        }
        FileReadResult ReadRange(uint64_t offset, uint64_t size, uint8_t *out) const override
        {
            if (!bytes) {
                return {FileReadError::NotFound, 0};
            }
            const uint64_t total = bytes->Size();
            if (offset > total || size > total - offset) {
                return {FileReadError::OutOfRange, 0};
            }
            if (size != 0) {
                if (out == nullptr) {
                    return {FileReadError::IOError, 0};
                }
                std::memcpy(out, bytes->Data() + offset, static_cast<size_t>(size));
            }
            return {FileReadError::None, size};
        }
        bool ReadBin(std::vector<uint8_t> &out) override
        {
            if (!bytes) {
                return false;
            }
            out.clear();
            if (bytes->Size() != 0) {
                out.assign(bytes->Data(), bytes->Data() + bytes->Size());
            }
            return true;
        }
        BinaryDataPtr ReadBin() override
        {
            if (!bytes) {
                return {};
            }
            BinaryDataPtr copy = new BinaryData(static_cast<uint32_t>(bytes->Size()));
            if (bytes->Size() != 0) {
                std::memcpy(copy->Data(), bytes->Data(), bytes->Size());
            }
            return copy;
        }
        bool ReadString(std::string &out) override
        {
            if (!bytes) {
                return false;
            }
            out.clear();
            if (bytes->Size() != 0) {
                out.assign(reinterpret_cast<const char *>(bytes->Data()), bytes->Size());
            }
            return true;
        }
        IStreamArchivePtr ReadAsArchive() override
        {
            return bytes ? IStreamArchivePtr(new IMemoryArchive(bytes)) : IStreamArchivePtr{};
        }
        OStreamArchivePtr WriteAsArchive() override
        {
            return {};
        }
        std::optional<uint64_t> AppendData(const char *, uint64_t) override
        {
            return std::nullopt;
        }
        std::string GetPath() const override
        {
            return path;
        }

    private:
        std::string   path;
        BinaryDataPtr bytes;
    };

} // namespace sky
