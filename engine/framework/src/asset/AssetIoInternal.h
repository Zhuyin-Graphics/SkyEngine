//
// Shared private binary encoding, lock retry, and atomic write helpers for framework/src/asset.
//

#pragma once

#include <core/file/BinaryCodec.h>
#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace sky::asset_io {

    using sky::AppendU32LE;
    using sky::AppendU64LE;
    using sky::ReadU32LE;
    using sky::ReadU64LE;
    using sky::WriteU32LE;
    using sky::WriteU64LE;

    inline std::string ShortTempToken()
    {
        const std::string raw = Uuid::Create().ToString();
        std::string       hex;
        hex.reserve(12);
        for (const char ch : raw) {
            if (ch != '-') {
                hex.push_back(ch);
                if (hex.size() == 12) {
                    break;
                }
            }
        }
        return hex;
    }

    inline FileOperationStatus AcquireFileLockWithRetry(const FileSystemPtr         &fs,
                                                        const FilePath              &lockPath,
                                                        FileLockPtr                 &out,
                                                        std::chrono::milliseconds    timeout,
                                                        std::chrono::milliseconds    initialDelay,
                                                        std::chrono::milliseconds    maxDelay,
                                                        const std::function<bool()> &cancel = {})
    {
        if (!fs) {
            return {FileOperationError::InvalidPath, "Lock filesystem is unavailable"};
        }
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        auto       delay    = initialDelay;
        for (;;) {
            if (cancel && cancel()) {
                return {FileOperationError::Busy, "Operation cancelled"};
            }
            const auto status = fs->AcquireFileLock(lockPath, out);
            if (status || status.error != FileOperationError::Busy) {
                return status;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return status;
            }
            std::this_thread::sleep_for(delay);
            delay = std::min(delay * 2, maxDelay);
        }
    }

    inline bool SaveBytesAtomic(const FileSystemPtr             &fs,
                                const FilePath                  &path,
                                std::span<const uint8_t>         bytes,
                                FileOperationStatus             *outStatus        = nullptr,
                                std::vector<AssetRecoveryIssue> *outRecovery      = nullptr,
                                const char                      *stageOp          = "write-temporary",
                                const char                      *cleanupOp        = "remove-temporary",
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
        const FilePath temporary(path.GetStr() + "." + ShortTempToken() + ".tmp");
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

} // namespace sky::asset_io
