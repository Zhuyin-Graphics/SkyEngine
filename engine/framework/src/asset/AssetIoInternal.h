//
// Shared private binary encoding and atomic write helpers for framework/src/asset.
//

#pragma once

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sky::asset_io {

    inline void WriteU32LE(uint8_t *dst, uint32_t value)
    {
        dst[0] = static_cast<uint8_t>(value & 0xFFu);
        dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
        dst[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
        dst[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
    }

    inline void WriteU64LE(uint8_t *dst, uint64_t value)
    {
        for (int i = 0; i < 8; ++i) {
            dst[i] = static_cast<uint8_t>((value >> (i * 8)) & 0xFFu);
        }
    }

    inline uint32_t ReadU32LE(const uint8_t *src)
    {
        return static_cast<uint32_t>(src[0]) | (static_cast<uint32_t>(src[1]) << 8) | (static_cast<uint32_t>(src[2]) << 16) |
               (static_cast<uint32_t>(src[3]) << 24);
    }

    inline uint64_t ReadU64LE(const uint8_t *src)
    {
        uint64_t value = 0;
        for (int i = 0; i < 8; ++i) {
            value |= static_cast<uint64_t>(src[i]) << (i * 8);
        }
        return value;
    }

    inline void AppendU32LE(std::vector<uint8_t> &buf, uint32_t value)
    {
        const size_t offset = buf.size();
        buf.resize(offset + 4);
        WriteU32LE(buf.data() + offset, value);
    }

    inline bool SaveBytesAtomic(const FileSystemPtr             &fs,
                                const FilePath                  &path,
                                std::span<const uint8_t>         bytes,
                                FileOperationStatus             *outStatus       = nullptr,
                                std::vector<AssetRecoveryIssue> *outRecovery     = nullptr,
                                const char                      *stageOp         = "write-temporary",
                                const char                      *cleanupOp       = "remove-temporary",
                                bool                             removeOnStageErr = true)
    {
        auto setStatus = [&](const FileOperationStatus &status) {
            if (outStatus != nullptr) {
                *outStatus = status;
            }
        };
        if (!fs) {
            setStatus({FileOperationError::InvalidPath, "Atomic write requires a filesystem"});
            return false;
        }
        if (fs->IsReadOnly()) {
            setStatus({FileOperationError::Unsupported, "Filesystem is read-only"});
            return false;
        }
        const FilePath temporary(path.GetStr() + "." + Uuid::Create().ToString() + ".tmp");
        const auto     written = fs->WriteFileExclusive(temporary, bytes);
        setStatus(written);
        if (!written) {
            if (written.error != FileOperationError::AlreadyExists && fs->FileExist(temporary)) {
                if (removeOnStageErr) {
                    if (const auto removed = fs->RemoveFile(temporary); !removed && outRecovery != nullptr) {
                        outRecovery->push_back({stageOp, fs->GetPath() / temporary, removed});
                    }
                } else if (outRecovery != nullptr) {
                    outRecovery->push_back({stageOp, fs->GetPath() / temporary, written});
                }
            }
            return false;
        }
        const auto replaced = fs->ReplaceFileAtomic(temporary, path);
        setStatus(replaced);
        if (!replaced) {
            if (const auto cleanup = fs->RemoveFile(temporary); !cleanup && outRecovery != nullptr) {
                outRecovery->push_back({cleanupOp, fs->GetPath() / temporary, cleanup});
            }
            return false;
        }
        return true;
    }

    inline bool SaveTextAtomic(const FileSystemPtr &fs, const FilePath &path, std::string_view text)
    {
        const auto bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(text.data()), text.size());
        return SaveBytesAtomic(fs, path, bytes);
    }

} // namespace sky::asset_io
