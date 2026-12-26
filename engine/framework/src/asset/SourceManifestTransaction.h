#pragma once

#include "AssetIoInternal.h"
#include <algorithm>
#include <chrono>
#include <core/hash/Sha256.h>
#include <core/util/String.h>
#include <filesystem>
#include <framework/asset/AssetIndexFile.h>
#include <framework/asset/SourceGroup.h>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace sky {
    inline std::filesystem::path StripTrailingSeparators(const std::filesystem::path &path)
    {
        if (path.empty()) {
            return path;
        }
        std::filesystem::path norm = path.lexically_normal();
        const auto            root = norm.root_path();
        while (norm != root && norm.filename().empty() && norm.has_parent_path()) {
            const auto parent = norm.parent_path();
            if (parent == norm) {
                break;
            }
            norm = parent;
        }
        return norm;
    }

    inline std::string CanonicalLockIdentity(const std::filesystem::path &path)
    {
        std::error_code       ec;
        std::filesystem::path resolved = std::filesystem::weakly_canonical(path, ec);
        if (ec) {
            ec.clear();
            resolved = std::filesystem::absolute(path, ec);
            if (ec) {
                resolved = path;
            }
        }
        resolved         = StripTrailingSeparators(resolved);
        std::string text = resolved.generic_string();
        if (text.rfind("//?/UNC/", 0) == 0 || text.rfind("//?/unc/", 0) == 0) {
            text = "//" + text.substr(8);
        } else if (text.rfind("//?/", 0) == 0) {
            text.erase(0, 4);
        }
        std::replace(text.begin(), text.end(), '\\', '/');
        while (text.size() > 1 && text.back() == '/') {
            if (text.size() == 3 && text[1] == ':') {
                break;
            }
            text.pop_back();
        }
#if defined(_WIN32)
        text = ToLowerAscii(text);
#endif
        return text;
    }

    inline bool IsPathWithin(const std::filesystem::path &child, const std::filesystem::path &parent)
    {
        const std::string childKey  = CanonicalLockIdentity(child);
        const std::string parentKey = CanonicalLockIdentity(parent);
        if (childKey.empty() || parentKey.empty()) {
            return false;
        }
        if (childKey == parentKey) {
            return true;
        }
        if (childKey.size() <= parentKey.size() || childKey.compare(0, parentKey.size(), parentKey) != 0) {
            return false;
        }
        return parentKey.back() == '/' || childKey[parentKey.size()] == '/';
    }

    inline bool IsWorkspaceRootDir(const std::filesystem::path &dir)
    {
        std::error_code ec;
        if (std::filesystem::is_directory(ToNativeFsPath(dir / ".sky"), ec) && !ec) {
            return true;
        }
        ec.clear();
        for (std::filesystem::directory_iterator it(ToNativeFsPath(dir), ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code entryEc;
            if (it->is_regular_file(entryEc) && !entryEc && ToLowerAscii(it->path().extension().string()) == ".skyproj") {
                return true;
            }
        }
        return false;
    }

    inline FilePath ComputeExternalLockPath(std::string_view scope, std::string_view rootIdentity, const FilePath &logicalPath)
    {
        std::string canonical;
        if (!NormalizeLogicalPath(logicalPath.GetStr(), canonical, true)) {
            canonical = MakeCanonicalPath(logicalPath.GetStr());
        }
        std::string key;
        key.reserve(scope.size() + rootIdentity.size() + canonical.size() + 2);
        key.append(scope);
        key.push_back('\0');
        key.append(rootIdentity);
        key.push_back('\0');
        key.append(canonical);

        std::string fileName = Sha256Hex(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(key.data()), key.size()));
        fileName.append(".lock");
        return FilePath(fileName);
    }

    inline FileSystemPtr ResolveLockFileSystem(const FileSystemPtr         &filesystem,
                                               const FileSystemPtr         &overrideLockFs = {},
                                               const std::filesystem::path &workspaceRoot  = {})
    {
        if (overrideLockFs) {
            return overrideLockFs;
        }
        if (!filesystem) {
            return {};
        }

        std::error_code       ec;
        const auto            rawRoot = std::filesystem::path(filesystem->GetPath().FullPath().GetStr());
        std::filesystem::path root    = std::filesystem::weakly_canonical(rawRoot, ec);
        if (ec) {
            root = rawRoot.lexically_normal();
        }
        root = StripTrailingSeparators(root);

        if (!workspaceRoot.empty()) {
            std::error_code       wsEc;
            std::filesystem::path canonWorkspace = std::filesystem::weakly_canonical(workspaceRoot, wsEc);
            if (wsEc) {
                canonWorkspace = workspaceRoot.lexically_normal();
            }
            canonWorkspace = StripTrailingSeparators(canonWorkspace);
            if (!canonWorkspace.empty() && IsPathWithin(root, canonWorkspace)) {
                return NativeFileSystem::Create(FilePath(canonWorkspace / ".sky" / "locks"));
            }
        }

        std::filesystem::path tempDir;
        {
            std::error_code tempEc;
            const auto      rawTemp = std::filesystem::temp_directory_path(tempEc);
            if (!tempEc && !rawTemp.empty()) {
                std::error_code canonTempEc;
                tempDir = std::filesystem::weakly_canonical(rawTemp, canonTempEc);
                if (canonTempEc) {
                    tempDir = rawTemp.lexically_normal();
                }
                tempDir = StripTrailingSeparators(tempDir);
            }
        }

        const std::string fsRootKey  = CanonicalLockIdentity(StripTrailingSeparators(root.root_path()));
        const std::string tempDirKey = tempDir.empty() ? std::string{} : CanonicalLockIdentity(tempDir);

        std::filesystem::path outermostAssetsParent;
        std::filesystem::path foundWorkspaceRoot;
        std::filesystem::path cursor = root;
        for (int depth = 0; depth < 64 && !cursor.empty(); ++depth) {
            const std::string cursorKey = CanonicalLockIdentity(cursor);
            if (cursorKey == fsRootKey || (!tempDirKey.empty() && cursorKey == tempDirKey)) {
                break;
            }
            if (IsWorkspaceRootDir(cursor)) {
                foundWorkspaceRoot = cursor;
                break;
            }
            if (ToLowerAscii(cursor.filename().string()) == "assets" && cursor.has_parent_path()) {
                const auto        parent    = StripTrailingSeparators(cursor.parent_path());
                const std::string parentKey = CanonicalLockIdentity(parent);
                if (parent != cursor && parentKey != fsRootKey && (tempDirKey.empty() || parentKey != tempDirKey)) {
                    outermostAssetsParent = parent;
                }
            }
            if (!cursor.has_parent_path()) {
                break;
            }
            const auto next = StripTrailingSeparators(cursor.parent_path());
            if (next == cursor) {
                break;
            }
            cursor = next;
        }

        if (!foundWorkspaceRoot.empty()) {
            return NativeFileSystem::Create(FilePath(foundWorkspaceRoot / ".sky" / "locks"));
        }
        if (!outermostAssetsParent.empty()) {
            return NativeFileSystem::Create(FilePath(outermostAssetsParent / ".sky" / "locks"));
        }

        const std::filesystem::path parent    = root.has_parent_path() ? StripTrailingSeparators(root.parent_path()) : std::filesystem::path{};
        const std::string           parentKey = parent.empty() ? std::string{} : CanonicalLockIdentity(parent);
        if (!tempDir.empty() && (parentKey == tempDirKey || CanonicalLockIdentity(root) == tempDirKey)) {
            return NativeFileSystem::Create(FilePath(tempDir / ".sky_standalone_locks"));
        }
        if (!parent.empty() && parent != root && parentKey != fsRootKey && (tempDirKey.empty() || parentKey != tempDirKey)) {
            return NativeFileSystem::Create(FilePath(parent / ".sky" / "locks"));
        }
        return NativeFileSystem::Create(FilePath(root / ".sky" / "locks"));
    }

    inline FileOperationStatus AcquireManifestLock(const FileSystemPtr         &filesystem,
                                                   const FilePath              &directory,
                                                   FileLockPtr                 &out,
                                                   const std::function<bool()> &cancel        = {},
                                                   bool                         allowPending  = false,
                                                   const FileSystemPtr         &lockFs        = {},
                                                   const std::filesystem::path &workspaceRoot = {})
    {
        const FileSystemPtr resolvedLockFs = ResolveLockFileSystem(filesystem, lockFs, workspaceRoot);
        if (!resolvedLockFs) {
            return {FileOperationError::InvalidPath, "Lock filesystem is unavailable"};
        }
        // Hash the canonical directory identity so AssetDataBase and SourceGroup derive identical lock files.
        const std::filesystem::path baseDir = std::filesystem::path(filesystem->GetPath().FullPath().GetStr());
        const std::string           dirStr  = directory.GetStr();
        const std::filesystem::path fullDir = (dirStr.empty() || dirStr == ".") ? baseDir : (baseDir / dirStr);
        const FilePath              lockFile = ComputeExternalLockPath("manifest", CanonicalLockIdentity(fullDir), FilePath{});
        const auto     status        = asset_io::AcquireFileLockWithRetry(resolvedLockFs, lockFile, out, std::chrono::milliseconds(250),
                                                                          std::chrono::milliseconds(2), std::chrono::milliseconds(32), cancel);
        if (status && !allowPending && filesystem->FileExist(directory / FilePath(SOURCE_GROUP_PENDING))) {
            out.reset();
            return {FileOperationError::Busy, "Source group pending; run AssetTool --recover-source-group <directory> before cooking"};
        }
        if (!status && status.error == FileOperationError::Busy && (!cancel || !cancel())) {
            return {FileOperationError::Busy, "Source manifest remained busy until the retry deadline"};
        }
        return status;
    }

    // Callers hold directory locks in lexical order; candidates stay private until atomic persistence succeeds.
    class SourceManifestTransaction {
    public:
        SourceManifestTransaction(AssetIndexFileCache  &cache,
                                  FileSystemPtr         filesystem,
                                  FilePath              directory,
                                  std::function<bool()> cancel = {},
                                  FileSystemPtr         lockFs = {})
            : cache(cache), filesystem(std::move(filesystem)), directory(std::move(directory)), cancel(std::move(cancel)), lockFs(std::move(lockFs))
        {
        }
        FileOperationStatus Open(bool writable = true)
        {
            if (!writable && filesystem->FileExist(directory / FilePath(SOURCE_GROUP_PENDING)))
                return {FileOperationError::Busy, "Source group pending recovery"};
            if (writable) {
                if (const auto status = AcquireManifestLock(filesystem, directory, lock, cancel, false, lockFs); !status)
                    return status;
            }
            return cache.Reload(filesystem, directory, manifest);
        }
        AssetFileWriteResult Commit(const AssetIndexFile &candidate)
        {
            if (cancel && cancel())
                return {{FileOperationError::Busy, "Source operation cancelled before commit"}, {}};
            if (!lock)
                return {{FileOperationError::Unsupported, "Manifest commit requires its write lock"}, {}};
            return cache.Save(filesystem, directory, candidate);
        }
        void Unlock()
        {
            lock.reset();
        }
        AssetIndexFile manifest{"file", "cook"};

    private:
        AssetIndexFileCache  &cache;
        FileSystemPtr         filesystem;
        FilePath              directory;
        FileLockPtr           lock;
        std::function<bool()> cancel;
        FileSystemPtr         lockFs;
    };
} // namespace sky
