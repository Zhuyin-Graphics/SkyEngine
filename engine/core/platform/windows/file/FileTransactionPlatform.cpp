#include "file/NativeFileOps.h"

#include <core/file/FileSystem.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <system_error>
#include <vector>
#include <windows.h>

namespace sky {
    namespace {
        FileOperationStatus WinError(const char *operation, DWORD code = GetLastError())
        {
            const auto kind = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS         ? FileOperationError::AlreadyExists
                              : code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION ? FileOperationError::Busy
                                                                                                : FileOperationError::IOError;
            return {kind, std::string(operation) + ": " + std::system_category().message(static_cast<int>(code))};
        }

        // Attempts Windows 10+ POSIX-semantics atomic rename so open FILE_SHARE_DELETE readers do not block replacement.
        bool TryPosixReplace(const std::filesystem::path &source, const std::filesystem::path &destination, DWORD &outError)
        {
            outError = ERROR_NOT_SUPPORTED;
#if defined(FILE_RENAME_FLAG_REPLACE_IF_EXISTS) && defined(FILE_RENAME_FLAG_POSIX_SEMANTICS)
            const auto   longSource = ToNativeFsPath(source);
            const HANDLE handle     = CreateFileW(longSource.c_str(),
                                                  DELETE | SYNCHRONIZE,
                                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                  nullptr,
                                                  OPEN_EXISTING,
                                                  FILE_ATTRIBUTE_NORMAL,
                                                  nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                outError = GetLastError();
                return false;
            }
            struct HandleGuard {
                HANDLE h;
                ~HandleGuard()
                {
                    CloseHandle(h);
                }
            } guard{handle};

            const auto          longDestination = ToNativeFsPath(destination);
            const std::wstring &dstPath         = longDestination.native();
            const size_t        nameBytes       = dstPath.size() * sizeof(wchar_t);
            const size_t        infoBytes       = sizeof(FILE_RENAME_INFO) + nameBytes;
            std::vector<uint8_t> buffer(infoBytes, 0);
            auto                *info = reinterpret_cast<FILE_RENAME_INFO *>(buffer.data());
            info->Flags               = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
            info->RootDirectory       = nullptr;
            info->FileNameLength      = static_cast<DWORD>(nameBytes);
            if (nameBytes != 0) {
                std::memcpy(info->FileName, dstPath.data(), nameBytes);
            }
            if (SetFileInformationByHandle(handle, FileRenameInfoEx, info, static_cast<DWORD>(infoBytes))) {
                outError = ERROR_SUCCESS;
                return true;
            }
            outError = GetLastError();
#else
            (void)source;
            (void)destination;
#endif
            return false;
        }

        class NativeLock final : public IFileLock {
        public:
            explicit NativeLock(HANDLE value) : handle(value)
            {
            }
            ~NativeLock() override
            {
                CloseHandle(handle);
            }
            bool OverwriteText(std::string_view text) override
            {
                if (handle == INVALID_HANDLE_VALUE) {
                    return false;
                }
                const LARGE_INTEGER zero{};
                if (!SetFilePointerEx(handle, zero, nullptr, FILE_BEGIN) || !SetEndOfFile(handle)) {
                    return false;
                }
                size_t offset = 0;
                while (offset < text.size()) {
                    const DWORD chunk   = static_cast<DWORD>((std::min)(text.size() - offset, static_cast<size_t>(MAXDWORD)));
                    DWORD       written = 0;
                    if (!WriteFile(handle, text.data() + offset, chunk, &written, nullptr) || written != chunk) {
                        return false;
                    }
                    offset += written;
                }
                return true;
            }

        private:
            HANDLE handle;
        };
    } // namespace

    namespace impl {

    FileOperationStatus WriteFileExclusive(const std::filesystem::path &resolved, std::span<const uint8_t> bytes)
    {
        const auto   longPath = ToNativeFsPath(resolved);
        const HANDLE file     = CreateFileW(longPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return WinError("create exclusive file");
        }
        FileOperationStatus status;
        size_t              offset = 0;
        while (offset < bytes.size()) {
            const auto size    = static_cast<DWORD>((std::min)(bytes.size() - offset, static_cast<size_t>(MAXDWORD)));
            DWORD      written = 0;
            if (!WriteFile(file, bytes.data() + offset, size, &written, nullptr) || written != size) {
                status = WinError("write file");
                break;
            }
            offset += written;
        }
        if (status && !FlushFileBuffers(file)) {
            status = WinError("flush file");
        }
        if (!CloseHandle(file) && status) {
            status = WinError("close file");
        }
        return status;
    }

    FileOperationStatus ReplaceFileAtomic(const std::filesystem::path &source, const std::filesystem::path &destination,
                                          const NativeFileSystem & /*fs*/, const FilePath & /*to*/)
    {
        DWORD posixError = ERROR_SUCCESS;
        if (TryPosixReplace(source, destination, posixError)) {
            return {};
        }
        if (posixError != ERROR_INVALID_FUNCTION && posixError != ERROR_NOT_SUPPORTED && posixError != ERROR_INVALID_PARAMETER &&
            posixError != ERROR_BAD_PATHNAME && posixError != ERROR_INVALID_NAME && posixError != ERROR_FILENAME_EXCED_RANGE) {
            return WinError("atomic replace", posixError);
        }
        const auto longSrc = ToNativeFsPath(source);
        const auto longDst = ToNativeFsPath(destination);
        return MoveFileExW(longSrc.c_str(), longDst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                   ? FileOperationStatus{}
                   : WinError("atomic replace");
    }

    FileOperationStatus InstallFileNoReplace(const std::filesystem::path &source, const std::filesystem::path &destination)
    {
        const auto longSrc = ToNativeFsPath(source);
        const auto longDst = ToNativeFsPath(destination);
        return MoveFileExW(longSrc.c_str(), longDst.c_str(), 0) ? FileOperationStatus{} : WinError("exclusive file installation");
    }

    FileOperationStatus FlushFile(const std::filesystem::path &resolved)
    {
        const auto   longPath = ToNativeFsPath(resolved);
        const HANDLE file     = CreateFileW(longPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return WinError("open existing file for flush");
        }
        auto status = FlushFileBuffers(file) ? FileOperationStatus{} : WinError("flush existing file");
        if (!CloseHandle(file) && status) {
            status = WinError("close flushed file");
        }
        return status;
    }

    FileOperationStatus FlushDirectory(const std::filesystem::path & /*resolved*/)
    {
        return {FileOperationError::Unsupported, "directory flush has not been established for this platform"};
    }

    FileOperationStatus AcquireFileLock(const std::filesystem::path &resolved, FileLockPtr &out)
    {
        const auto   longPath = ToNativeFsPath(resolved);
        const HANDLE file     = CreateFileW(longPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return WinError("acquire file lock");
        }
        out = std::make_unique<NativeLock>(file);
        return {};
    }

    } // namespace impl

    FileOperationStatus CopyFileExclusive(const std::filesystem::path &src, const std::filesystem::path &dst)
    {
        const auto   longSrc   = ToNativeFsPath(src);
        const HANDLE srcHandle = CreateFileW(longSrc.c_str(),
                                             GENERIC_READ,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                             nullptr,
                                             OPEN_EXISTING,
                                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                                             nullptr);
        if (srcHandle == INVALID_HANDLE_VALUE) {
            return WinError("open copy source");
        }

        const auto   longDst   = ToNativeFsPath(dst);
        const HANDLE dstHandle = CreateFileW(longDst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (dstHandle == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            CloseHandle(srcHandle);
            return WinError("create exclusive copy destination", err);
        }

        FileOperationStatus  status;
        std::vector<uint8_t> buffer(64u * 1024u);
        for (;;) {
            DWORD bytesRead = 0;
            if (!ReadFile(srcHandle, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr)) {
                status = WinError("read copy source");
                break;
            }
            if (bytesRead == 0) {
                break;
            }
            DWORD writtenTotal = 0;
            while (writtenTotal < bytesRead) {
                DWORD written = 0;
                if (!WriteFile(dstHandle, buffer.data() + writtenTotal, bytesRead - writtenTotal, &written, nullptr) || written == 0) {
                    status = WinError("write exclusive copy");
                    break;
                }
                writtenTotal += written;
            }
            if (!status) {
                break;
            }
        }

        if (status && !FlushFileBuffers(dstHandle)) {
            status = WinError("flush exclusive copy");
        }
        if (!CloseHandle(dstHandle) && status) {
            status = WinError("close exclusive copy");
        }
        CloseHandle(srcHandle);
        if (!status) {
            DeleteFileW(longDst.c_str());
        }
        return status;
    }

} // namespace sky
