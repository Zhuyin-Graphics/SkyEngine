//
// Created on 2026/10/05.
//

#include <framework/project/ProjectLock.h>

#include "asset/AssetIoInternal.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace sky {

    namespace {
        uint64_t CurrentPid() noexcept
        {
#if defined(_WIN32)
            return static_cast<uint64_t>(::GetCurrentProcessId());
#else
            return static_cast<uint64_t>(::getpid());
#endif
        }

        std::string ProjectRootIdentity(const std::string &projectDir)
        {
            if (projectDir.empty()) {
                return {};
            }
            const std::filesystem::path raw(projectDir);
            std::error_code             ec;
            std::filesystem::path       resolved = std::filesystem::weakly_canonical(ToNativeFsPath(raw), ec);
            if (ec) {
                ec.clear();
                resolved = std::filesystem::absolute(raw, ec);
                if (ec) {
                    resolved = raw;
                }
            }
            std::string key = resolved.lexically_normal().generic_string();
            while (key.size() > 1u && key.back() == '/') {
                if (key.size() == 3u && key[1] == ':') {
                    break;
                }
                key.pop_back();
            }
#if defined(_WIN32)
            key = ToLowerAscii(key);
#endif
            return key;
        }
    } // namespace

    ProjectLock::~ProjectLock()
    {
        Release();
    }

    bool ProjectLock::IsLockedByAnotherProcess(const std::string &projectDir)
    {
        if (projectDir.empty()) {
            return false;
        }
        const std::filesystem::path cacheDir = std::filesystem::path(projectDir) / "cache";
        const std::filesystem::path lockFile = cacheDir / "editor.lock";
        std::error_code             ec;
        if (!std::filesystem::is_regular_file(ToNativeFsPath(lockFile), ec) || ec) {
            return false;
        }
        const NativeFileSystem    cacheFs(FilePath(cacheDir), false);
        FileLockPtr               probeLock;
        const FileOperationStatus status = cacheFs.AcquireFileLock(FilePath("editor.lock"), probeLock);
        return status.error == FileOperationError::Busy;
    }

    bool ProjectLock::Acquire(const std::string &projectDir)
    {
        if (projectDir.empty()) {
            return false;
        }
        const std::string targetKey = ProjectRootIdentity(projectDir);
        if (fileLock != nullptr) {
            return !targetKey.empty() && lockedProjectKey == targetKey;
        }

        const std::filesystem::path rootPath(projectDir);
        const std::filesystem::path nativeRoot = ToNativeFsPath(rootPath);
        std::error_code             ec;
        if (std::filesystem::exists(nativeRoot, ec) && !std::filesystem::is_directory(nativeRoot, ec)) {
            return false;
        }

        const std::filesystem::path cacheDir       = rootPath / "cache";
        const std::filesystem::path nativeCacheDir = ToNativeFsPath(cacheDir);
        ec.clear();
        std::filesystem::create_directories(nativeCacheDir, ec);
        ec.clear();
        if (!std::filesystem::is_directory(nativeCacheDir, ec) || ec) {
            return false;
        }

        const NativeFileSystem cacheFs(FilePath(cacheDir), false);
        FileLockPtr            acquired;
        if (!cacheFs.AcquireFileLock(FilePath("editor.lock"), acquired) || !acquired) {
            return false;
        }
        (void)acquired->OverwriteText(std::to_string(CurrentPid()) + "\n");
        fileLock         = std::move(acquired);
        lockedProjectKey = targetKey;
        return true;
    }

    void ProjectLock::Release()
    {
        if (!fileLock) {
            return;
        }
        (void)fileLock->OverwriteText({});
        fileLock.reset();
        lockedProjectKey.clear();
    }

} // namespace sky
