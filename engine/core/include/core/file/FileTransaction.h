#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace sky {

    enum class FileOperationError { None, Unsupported, InvalidPath, IOError, Busy, AlreadyExists };

    struct FileOperationStatus {
        FileOperationError error = FileOperationError::None;
        std::string        message;
        explicit           operator bool() const
        {
            return error == FileOperationError::None;
        }
    };

    // Copies src to dst exclusively without overwriting an existing destination.
    FileOperationStatus CopyFileExclusive(const std::filesystem::path &src, const std::filesystem::path &dst);

    // The OS releases this lock on destruction or process exit; the lock file is persistent.
    class IFileLock {
    public:
        virtual ~IFileLock() = default;
        virtual bool OverwriteText(std::string_view /*text*/)
        {
            return false;
        }
    };
    using FileLockPtr = std::unique_ptr<IFileLock>;

} // namespace sky
