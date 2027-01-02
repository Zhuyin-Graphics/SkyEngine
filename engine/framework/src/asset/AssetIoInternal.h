//
// Shared private binary encoding, lock retry, bundle traversal, and atomic write helpers for framework/src/asset.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/file/BinaryCodec.h>
#include <core/file/FileSystem.h>
#include <core/file/FileTransaction.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace sky {

    struct CapturedCookProduct {
        Uuid                 uuid;
        std::string          type;
        uint32_t             flags          = 0;
        uint64_t             headerSize     = 0;
        uint64_t             bulkSize       = 0;
        uint64_t             headerChecksum = 0;
        uint64_t             bulkChecksum   = 0;
        std::vector<Uuid>    dependencies;
        std::vector<uint8_t> dependencyFlags;
        std::vector<uint8_t> bytes;
    };

    struct CookBatchProductSink {
        std::mutex                                    mutex;
        std::unordered_map<Uuid, CapturedCookProduct> products;

        void Record(CapturedCookProduct item)
        {
            std::lock_guard<std::mutex> lock(mutex);
            products[item.uuid] = std::move(item);
        }
    };

    struct CookWavePublicationBinding {
        const IFileSystem                           *targetFs = nullptr;
        std::shared_ptr<const AssetPublicationGuard> guard;
    };

    // Cross-DLL per-thread publication binding so builders omitting SaveAsset's guard still join CookEngine's batch.
    class CookWavePublicationRegistry : public Singleton<CookWavePublicationRegistry> {
    public:
        void Push(std::thread::id tid, CookWavePublicationBinding binding)
        {
            std::lock_guard<std::mutex> lock(mutex);
            stacks[tid].push_back(std::move(binding));
        }

        void Pop(std::thread::id tid)
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto                  it = stacks.find(tid);
            if (it != stacks.end() && !it->second.empty()) {
                it->second.pop_back();
                if (it->second.empty()) {
                    stacks.erase(it);
                }
            }
        }

        CookWavePublicationBinding Current(std::thread::id tid) const
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto                  it = stacks.find(tid);
            return (it != stacks.end() && !it->second.empty()) ? it->second.back() : CookWavePublicationBinding{};
        }

    private:
        mutable std::mutex                                                           mutex;
        std::unordered_map<std::thread::id, std::vector<CookWavePublicationBinding>> stacks;
    };

    class ScopedCookWavePublication {
    public:
        ScopedCookWavePublication(const IFileSystem *targetFs, std::shared_ptr<const AssetPublicationGuard> guard)
            : tid(std::this_thread::get_id())
        {
            if (auto *reg = CookWavePublicationRegistry::Get()) {
                reg->Push(tid, {targetFs, std::move(guard)});
                pushed = true;
            }
        }
        ~ScopedCookWavePublication()
        {
            if (pushed) {
                if (auto *reg = CookWavePublicationRegistry::TryGet()) {
                    reg->Pop(tid);
                }
            }
        }

        ScopedCookWavePublication(const ScopedCookWavePublication &)            = delete;
        ScopedCookWavePublication &operator=(const ScopedCookWavePublication &) = delete;

        static CookWavePublicationBinding Active()
        {
            const auto *reg = CookWavePublicationRegistry::TryGet();
            return reg != nullptr ? reg->Current(std::this_thread::get_id()) : CookWavePublicationBinding{};
        }

    private:
        std::thread::id tid;
        bool            pushed = false;
    };

} // namespace sky

namespace sky::asset_io {

    inline std::string ShortTempToken()
    {
        return MakeShortHexToken(6);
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

    template <typename Visitor>
    inline void ForEachBundleRegularFile(const FileSystemPtr                &fs,
                                         Visitor                           &&visitor,
                                         std::vector<std::filesystem::path> *outVisitedDirs = nullptr)
    {
        if (!fs) {
            return;
        }
        const auto invoke = [&](const FilePath &relPath) -> bool {
            if constexpr (std::is_same_v<std::invoke_result_t<Visitor, const FilePath &>, bool>) {
                return visitor(relPath);
            } else {
                visitor(relPath);
                return true;
            }
        };
        const std::string rootStr = fs->GetPath().GetStr();
        if (!rootStr.empty()) {
            const std::filesystem::path root = ToNativeFsPath(std::filesystem::path(rootStr));
            std::error_code             ec;
            if (std::filesystem::is_directory(root, ec) && !ec) {
                for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                    std::error_code entryEc;
                    if (it->is_directory(entryEc) && !entryEc) {
                        if (it->path().filename() == ".bulk_gen") {
                            it.disable_recursion_pending();
                            continue;
                        }
                        if (outVisitedDirs != nullptr) {
                            outVisitedDirs->push_back(it->path());
                        }
                        continue;
                    }
                    if (!it->is_regular_file(entryEc) || entryEc) {
                        continue;
                    }
                    std::error_code relEc;
                    const auto      rel = std::filesystem::relative(it->path(), root, relEc);
                    if (!relEc && !rel.empty() && !invoke(FilePath(rel.generic_string()))) {
                        return;
                    }
                }
                return;
            }
        }
        std::vector<std::string> files;
        if (fs->ListFiles(files)) {
            for (const auto &raw : files) {
                std::string norm = raw;
                std::replace(norm.begin(), norm.end(), '\\', '/');
                while (!norm.empty() && norm.front() == '/') {
                    norm.erase(norm.begin());
                }
                if (norm.empty() || norm == ".bulk_gen" || norm.starts_with(".bulk_gen/") || norm.ends_with("/.bulk_gen") ||
                    norm.find("/.bulk_gen/") != std::string::npos) {
                    continue;
                }
                if (!invoke(FilePath(norm))) {
                    return;
                }
            }
        }
    }

} // namespace sky::asset_io
