//
// Created by blues on 2024/4/1.
//

#include <core/file/FileSystem.h>

#include <algorithm>
#include <core/archive/FileArchive.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileIO.h>
#include <core/util/String.h>
#include <cstring>
#include <filesystem>
#include <limits>

namespace sky {

    namespace {
        // Applies Windows \\?\ or \\?\UNC\ prefix unconditionally so recursive traversal can descend past MAX_PATH.
        std::filesystem::path ToRecursiveScanRootPath(const std::filesystem::path &path)
        {
#ifdef _WIN32
            if (path.empty()) {
                return path;
            }
            const auto &raw = path.native();
            if (raw.starts_with(L"\\\\?\\") || raw.starts_with(L"\\\\.\\")) {
                return path;
            }
            std::error_code ec;
            const auto      abs  = std::filesystem::absolute(path, ec);
            const auto      norm = (ec ? path : abs).lexically_normal();
            const auto     &w    = norm.native();
            if (w.starts_with(L"\\\\?\\") || w.starts_with(L"\\\\.\\")) {
                return norm;
            }
            if (w.starts_with(L"\\\\")) {
                return std::filesystem::path(L"\\\\?\\UNC\\" + w.substr(2));
            }
            if (w.size() >= 2 && w[1] == L':') {
                return std::filesystem::path(L"\\\\?\\" + w);
            }
            return norm;
#else
            return path;
#endif
        }
    } // namespace

    bool NormalizeLogicalPath(std::string_view raw, std::string &out, bool allowEmpty)
    {
        out.clear();
        if (raw.find('\0') != std::string_view::npos || raw.find(':') != std::string_view::npos) {
            return false;
        }
        if (!raw.empty() && (raw.front() == '/' || raw.front() == '\\')) {
            return false;
        }
        std::string normalized;
        normalized.reserve(raw.size());
        size_t offset = 0;
        while (offset < raw.size()) {
            const size_t           end     = raw.find_first_of("/\\", offset);
            const std::string_view segment = raw.substr(offset, (end == std::string_view::npos ? raw.size() : end) - offset);
            if (segment == "..") {
                return false;
            }
            if (!segment.empty() && segment != ".") {
                if (!normalized.empty()) {
                    normalized.push_back('/');
                }
                normalized.append(segment);
            }
            if (end == std::string_view::npos) {
                break;
            }
            offset = end + 1;
        }
        if (normalized.empty() && !allowEmpty) {
            return false;
        }
        out = std::move(normalized);
        return true;
    }

    std::filesystem::path ToNativeFsPath(const std::filesystem::path &path)
    {
#ifdef _WIN32
        if (path.empty()) {
            return path;
        }
        const auto &raw = path.native();
        if (raw.starts_with(L"\\\\?\\") || raw.starts_with(L"\\\\.\\")) {
            return path;
        }
        std::error_code ec;
        const auto      abs  = std::filesystem::absolute(path, ec);
        const auto      norm = (ec ? path : abs).lexically_normal();
        const auto     &w    = norm.native();
        if (w.size() >= 240 && !w.starts_with(L"\\\\?\\") && !w.starts_with(L"\\\\.\\")) {
            if (w.starts_with(L"\\\\")) {
                return std::filesystem::path(L"\\\\?\\UNC\\" + w.substr(2));
            }
            if (w.size() >= 2 && w[1] == L':') {
                return std::filesystem::path(L"\\\\?\\" + w);
            }
        }
        return norm;
#else
        return path;
#endif
    }

    FilePath::FilePath() : FilePath("")
    {
    }

    FilePath::FilePath(const char *filePath_) : FilePath(std::string(filePath_))
    {
    }

    FilePath::FilePath(const std::filesystem::path &filePath_) : filePath(filePath_) // NOLINT
    {
        filePath.make_preferred();
    }

    FilePath::FilePath(const std::string &filePath_) : filePath(filePath_) // NOLINT
    {
        filePath.make_preferred();
    }

    void FilePath::MakeDirectory() const
    {
        std::error_code error;
        const auto      nativePath = ToNativeFsPath(filePath);
        if (!std::filesystem::exists(nativePath, error) && !error) {
            std::filesystem::create_directories(nativePath, error);
        }
    }

    bool FilePath::Exist() const
    {
        std::error_code error;
        return std::filesystem::exists(ToNativeFsPath(filePath), error) && !error;
    }

    FilePath FilePath::Parent() const
    {
        return FilePath{filePath.parent_path()};
    }

    FilePath FilePath::FullPath() const
    {
        std::error_code error;
        const auto      abs = std::filesystem::absolute(filePath, error);
        return error ? FilePath(filePath) : FilePath(abs);
    }

    std::string FilePath::FileName() const
    {
        return filePath.filename().string();
    }

    std::string FilePath::FileNameWithoutExt() const
    {
        return filePath.stem().string();
    }

    std::string FilePath::Extension() const
    {
        return filePath.extension().string();
    }

    void FilePath::ReplaceExtension(const std::string &name)
    {
        filePath.replace_extension(name);
    }

    std::fstream FilePath::OpenFStream(std::ios_base::openmode mode) const
    {
        return std::fstream(ToNativeFsPath(filePath), mode);
    }

    std::ifstream FilePath::OpenIFStream(std::ios_base::openmode mode) const
    {
        return std::ifstream(ToNativeFsPath(filePath), mode);
    }

    FilePath FilePath::Relative(const FilePath &base) const
    {
        std::error_code error;
        const auto      result = std::filesystem::relative(filePath, base.filePath, error);
        return error ? FilePath(filePath.lexically_relative(base.filePath)) : FilePath(result);
    }

    FilePath &FilePath::operator/=(const FilePath &sub)
    {
        filePath /= sub.filePath;
        return *this;
    }

    FilePath FilePath::operator/(const FilePath &sub) const
    {
        return FilePath(filePath) /= sub;
    }

    std::string FilePath::GetStr() const
    {
        return filePath.string();
    }

    IStreamArchivePtr NativeFile::ReadAsArchive()
    {
        return new IFileArchive(filePath);
    }

    OStreamArchivePtr NativeFile::WriteAsArchive()
    {
        CloseReadHandle();
        return new OFileArchive(filePath);
    }

    std::string NativeFile::GetPath() const
    {
        return filePath.GetStr();
    }

    bool NativeFile::ReadBin(std::vector<uint8_t> &out)
    {
        out.clear();
        if (hasImmutableSize.load(std::memory_order_acquire)) {
            const uint64_t size = immutableSize.load(std::memory_order_relaxed);
            if (size == 0) {
                return true;
            }
            if (size > out.max_size()) {
                return false;
            }
            out.resize(static_cast<size_t>(size));
            const FileReadResult res = ReadRange(0, size, out.data());
            if (!res || res.bytesRead != size) {
                out.clear();
                return false;
            }
            return true;
        }
        return ReadWholeFileScoped(out);
    }

    BinaryDataPtr NativeFile::ReadBin()
    {
        if (hasImmutableSize.load(std::memory_order_acquire)) {
            const uint64_t size = immutableSize.load(std::memory_order_relaxed);
            if (size > std::numeric_limits<uint32_t>::max()) {
                return nullptr;
            }
            BinaryDataPtr data = new BinaryData(static_cast<uint32_t>(size));
            if (size > 0) {
                const FileReadResult res = ReadRange(0, size, data->Data());
                if (!res || res.bytesRead != size) {
                    return nullptr;
                }
            }
            return data;
        }
        std::vector<uint8_t> bytes;
        if (!ReadWholeFileScoped(bytes) || bytes.size() > std::numeric_limits<uint32_t>::max()) {
            return nullptr;
        }
        BinaryDataPtr data = new BinaryData(static_cast<uint32_t>(bytes.size()));
        if (!bytes.empty()) {
            std::memcpy(data->Data(), bytes.data(), bytes.size());
        }
        return data;
    }

    bool NativeFile::ReadString(std::string &out)
    {
        return sky::ReadString(filePath, out);
    }

    void NativeFile::MarkImmutable(uint64_t knownSize)
    {
        std::unique_lock<std::shared_mutex> lock(handleMutex);
        immutableSize.store(knownSize, std::memory_order_relaxed);
        hasImmutableSize.store(true, std::memory_order_release);
    }

    bool NativeFile::GetSize(uint64_t &outSize) const
    {
        if (hasImmutableSize.load(std::memory_order_acquire)) {
            outSize = immutableSize.load(std::memory_order_relaxed);
            return true;
        }
        if (handleReady.load(std::memory_order_acquire)) {
            std::shared_lock<std::shared_mutex> lock(handleMutex);
            if (platformHandle != nullptr) {
                return QueryHandleSize(outSize);
            }
        }
        std::error_code error;
        const auto      sz = std::filesystem::file_size(ToNativeFsPath(std::filesystem::path(filePath.GetStr())), error);
        if (error) {
            return false;
        }
        outSize = static_cast<uint64_t>(sz);
        return true;
    }

    FileReadResult NativeFile::ReadRange(uint64_t offset, uint64_t size, uint8_t *out) const
    {
        if (size == 0) {
            uint64_t fileSize = 0;
            if (!GetSize(fileSize)) {
                return {FileReadError::NotFound, 0};
            }
            return offset <= fileSize ? FileReadResult{FileReadError::None, 0} : FileReadResult{FileReadError::OutOfRange, 0};
        }
        if (out == nullptr) {
            return {FileReadError::IOError, 0};
        }
        if (hasImmutableSize.load(std::memory_order_acquire)) {
            if (!handleReady.load(std::memory_order_acquire) && !EnsureReadHandle()) {
                return {FileReadError::NotFound, 0};
            }
            const uint64_t fileSize = immutableSize.load(std::memory_order_relaxed);
            if (offset > fileSize || size > fileSize - offset) {
                return {FileReadError::OutOfRange, 0};
            }
            return ReadRangeFromHandle(offset, size, out);
        }

        // Mutable handles share handleMutex with CloseReadHandle() to prevent use-after-close.
        for (int attempt = 0; attempt < 4; ++attempt) {
            std::shared_lock<std::shared_mutex> lock(handleMutex);
            if (platformHandle != nullptr) {
                uint64_t fileSize = 0;
                if (!QueryHandleSize(fileSize)) {
                    return {FileReadError::IOError, 0};
                }
                if (offset > fileSize || size > fileSize - offset) {
                    return {FileReadError::OutOfRange, 0};
                }
                return ReadRangeFromHandle(offset, size, out);
            }
            lock.unlock();
            if (!EnsureReadHandle()) {
                return {FileReadError::NotFound, 0};
            }
        }
        return {FileReadError::IOError, 0};
    }

    void NativeFile::ReadData(uint64_t offset, uint64_t size, uint8_t *out)
    {
        (void)ReadRange(offset, size, out);
    }

    NativeFileSystem::NativeFileSystem(const FilePath &root, bool isReadOnly)
        : fsRoot(root.FullPath()), readOnly(isReadOnly)
    {
    }

    NativeFileSystemPtr NativeFileSystem::Create(const FilePath &root)
    {
        const FilePath fullRoot = root.FullPath();
        fullRoot.MakeDirectory();
        return new NativeFileSystem(fullRoot, false);
    }

    bool NativeFileSystem::FileExist(const FilePath &path) const
    {
        FilePath res = fsRoot;
        res /= path;
        return res.Exist();
    }

    void NativeFileSystem::MakeDir(const FilePath &path)
    {
        if (readOnly) {
            return;
        }
        FilePath res = fsRoot;
        res /= path;

        res.MakeDirectory();
    }

    bool NativeFileSystem::Rename(const FilePath &from, const FilePath &to) const
    {
        if (readOnly) {
            return false;
        }
        return static_cast<bool>(ReplaceFileAtomic(from, to));
    }

    FilePtr NativeFileSystem::OpenFile(const FilePath &path)
    {
        FilePath res = fsRoot;
        res /= path;

        return res.Exist() ? new NativeFile(res) : nullptr;
    }

    FilePtr NativeFileSystem::CreateOrOpenFile(const FilePath &path)
    {
        if (readOnly) {
            return nullptr;
        }
        FilePath res = fsRoot;
        res /= path;

        return new NativeFile(res);
    }

    void NativeFileSystem::Copy(const FilePath &from, const FilePath &to) const
    {
        if (readOnly) {
            return;
        }
        auto            fromPath = from.filePath.is_absolute() ? from.filePath : (fsRoot / from).filePath;
        auto            toPath   = to.filePath.is_absolute() ? to.filePath : (fsRoot / to).filePath;
        std::error_code error;
        std::filesystem::copy(ToNativeFsPath(fromPath), ToNativeFsPath(toPath), std::filesystem::copy_options::overwrite_existing, error);
    }

    FileSystemPtr NativeFileSystem::CreateSubSystem(const std::string &path, bool createDir)
    {
        if (readOnly && createDir) {
            return {};
        }
        std::string canonical;
        if (!NormalizeLogicalPath(path, canonical, true)) {
            return {};
        }
        const FilePath subDir = canonical.empty() ? fsRoot : (fsRoot / FilePath(canonical));
        return createDir ? FileSystemPtr(NativeFileSystem::Create(subDir)) : FileSystemPtr(new NativeFileSystem(subDir, readOnly));
    }

    bool NativeFileSystem::ListFiles(std::vector<std::string> &out) const
    {
        out.clear();
        const auto      nativeRoot = ToRecursiveScanRootPath(std::filesystem::path(fsRoot.GetStr()));
        std::error_code ec;
        if (!std::filesystem::is_directory(nativeRoot, ec) || ec) {
            return false;
        }
        std::filesystem::recursive_directory_iterator       it(nativeRoot, ec);
        const std::filesystem::recursive_directory_iterator end;
        if (ec) {
            return false;
        }
        while (it != end) {
            const auto entryPath = it->path();
            const bool isRegular = it->is_regular_file(ec);
            if (ec) {
                out.clear();
                return false;
            }
            if (isRegular) {
                const auto relPath = entryPath.lexically_relative(nativeRoot).generic_string();
                if (relPath.empty() || relPath == ".") {
                    out.clear();
                    return false;
                }
                out.push_back(relPath);
            }
            it.increment(ec);
            if (ec) {
                out.clear();
                return false;
            }
        }
        std::sort(out.begin(), out.end());
        return true;
    }

    FileScanResult NativeFileSystem::FilterFiles(const FilePath &path, const std::string &ext)
    {
        return FilterFiles(path, std::vector<std::string>{ext});
    }

    FileScanResult NativeFileSystem::FilterFiles(const FilePath &path, const std::vector<std::string> &extensions)
    {
        std::vector<FilePath> result;
        if (extensions.empty()) {
            return result;
        }

        const auto                                          nativeRoot = ToRecursiveScanRootPath(path.filePath);
        std::error_code                                     error;
        std::filesystem::recursive_directory_iterator       iter(nativeRoot, error);
        const std::filesystem::recursive_directory_iterator end;
        if (error) {
            return FileScanError{path, error};
        }
        while (iter != end) {
            const auto entryPath = iter->path();
            const bool regular   = iter->is_regular_file(error);
            if (error) {
                return FileScanError{FilePath(entryPath), error};
            }
            if (regular) {
                const auto ext = entryPath.extension().string();
                if (std::find(extensions.begin(), extensions.end(), ext) != extensions.end()) {
                    // Source identity follows the scanned name, including file symlink aliases.
                    const auto relative = entryPath.lexically_relative(nativeRoot);
                    result.emplace_back(relative);
                }
            }
            iter.increment(error);
            if (error) {
                return FileScanError{FilePath(entryPath), error};
            }
        }
        return result;
    }
} // namespace sky
