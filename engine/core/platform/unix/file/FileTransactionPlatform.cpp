#include "file/NativeFileOps.h"

#include <algorithm>
#include <cerrno>
#include <core/file/FileSystem.h>
#include <cstdio>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace sky {
    namespace {
        FileOperationStatus PosixError(const char *operation, int code = errno)
        {
            const auto kind = code == EEXIST                          ? FileOperationError::AlreadyExists
                              : code == EWOULDBLOCK || code == EAGAIN ? FileOperationError::Busy
                                                                      : FileOperationError::IOError;
            return {kind, std::string(operation) + ": " + std::generic_category().message(code)};
        }

        FileOperationStatus SyncFd(int fd, const char *operation)
        {
            int flushed = 0;
            do {
                flushed = fsync(fd);
            } while (flushed != 0 && errno == EINTR);
            return flushed == 0 ? FileOperationStatus{} : PosixError(operation);
        }

        FileOperationStatus FlushFd(const std::filesystem::path &resolved, int openFlags, const char *openOp, const char *flushOp,
                                    const char *closeOp)
        {
            const int fd = open(resolved.c_str(), openFlags);
            if (fd < 0) {
                return PosixError(openOp);
            }
            auto status = SyncFd(fd, flushOp);
            if (close(fd) != 0 && status) {
                status = PosixError(closeOp);
            }
            return status;
        }

        class NativeLock final : public IFileLock {
        public:
            explicit NativeLock(int value) : descriptor(value)
            {
            }
            ~NativeLock() override
            {
                close(descriptor);
            }
            bool OverwriteText(std::string_view text) override
            {
                if (descriptor < 0) {
                    return false;
                }
                while (ftruncate(descriptor, 0) != 0) {
                    if (errno != EINTR) {
                        return false;
                    }
                }
                if (lseek(descriptor, 0, SEEK_SET) < 0) {
                    return false;
                }
                size_t offset = 0;
                while (offset < text.size()) {
                    const ssize_t n = write(descriptor, text.data() + offset, text.size() - offset);
                    if (n < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        return false;
                    }
                    if (n == 0) {
                        return false;
                    }
                    offset += static_cast<size_t>(n);
                }
                return true;
            }

        private:
            int descriptor;
        };
    } // namespace

    namespace impl {

        FileOperationStatus WriteFileExclusive(const std::filesystem::path &resolved, std::span<const uint8_t> bytes)
        {
            const int file = open(resolved.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
            if (file < 0) {
                return PosixError("create exclusive file");
            }
            FileOperationStatus status;
            size_t              offset = 0;
            while (offset < bytes.size()) {
                const auto written = write(file, bytes.data() + offset, std::min<size_t>(bytes.size() - offset, std::numeric_limits<ssize_t>::max()));
                if (written < 0 && errno == EINTR) {
                    continue;
                }
                if (written <= 0) {
                    status = PosixError("write file");
                    break;
                }
                offset += static_cast<size_t>(written);
            }
            if (status) {
                status = SyncFd(file, "flush file");
            }
            if (close(file) != 0 && status) {
                status = PosixError("close file");
            }
            return status;
        }

        FileOperationStatus ReplaceFileAtomic(const std::filesystem::path &source, const std::filesystem::path &destination,
                                              const NativeFileSystem &fs, const FilePath &to)
        {
            // Rename is the commit point; flush destination directory so the entry survives power loss.
            if (rename(source.c_str(), destination.c_str()) != 0) {
                return PosixError("atomic replace");
            }
            const auto parent = to.Parent();
            return fs.FlushDirectory(parent.GetStr().empty() ? FilePath(".") : parent);
        }

        FileOperationStatus InstallFileNoReplace(const std::filesystem::path &source, const std::filesystem::path &destination)
        {
            if (link(source.c_str(), destination.c_str()) != 0) {
                return PosixError("exclusive file installation");
            }
            // Publication precedes staging cleanup; never remove the final name when cleanup fails.
            return unlink(source.c_str()) == 0 ? FileOperationStatus{} : PosixError("remove installed staging file");
        }

        FileOperationStatus FlushFile(const std::filesystem::path &resolved)
        {
            return FlushFd(resolved, O_RDONLY | O_CLOEXEC | O_NOFOLLOW, "open existing file for flush", "flush existing file",
                           "close flushed file");
        }

        FileOperationStatus FlushDirectory(const std::filesystem::path &resolved)
        {
            return FlushFd(resolved, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, "open directory for flush", "flush directory",
                           "close flushed directory");
        }

        FileOperationStatus AcquireFileLock(const std::filesystem::path &resolved, FileLockPtr &out)
        {
            const int file = open(resolved.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0666);
            if (file < 0) {
                return PosixError("open lock file");
            }
            if (flock(file, LOCK_EX | LOCK_NB) != 0) {
                const auto status = PosixError("acquire file lock");
                close(file);
                return status;
            }
            out = std::make_unique<NativeLock>(file);
            return {};
        }

    } // namespace impl

    FileOperationStatus CopyFileExclusive(const std::filesystem::path &src, const std::filesystem::path &dst)
    {
        const int srcFd = open(src.c_str(), O_RDONLY | O_CLOEXEC);
        if (srcFd < 0) {
            return PosixError("open copy source");
        }
#if defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)
        struct stat64 st {};
        if (fstat64(srcFd, &st) != 0) {
#else
        struct stat st {};
        if (fstat(srcFd, &st) != 0) {
#endif
            const int err = errno;
            close(srcFd);
            return PosixError("stat copy source", err);
        }
        if (!S_ISREG(st.st_mode)) {
            close(srcFd);
            return {FileOperationError::InvalidPath, "copy source must be a regular file"};
        }

        const int dstFd = open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (dstFd < 0) {
            const int err = errno;
            close(srcFd);
            return PosixError("create exclusive copy destination", err);
        }

        FileOperationStatus  status;
        std::vector<uint8_t> buffer(64u * 1024u);
        for (;;) {
            const ssize_t readBytes = read(srcFd, buffer.data(), buffer.size());
            if (readBytes < 0) {
                if (errno == EINTR) {
                    continue;
                }
                status = PosixError("read copy source");
                break;
            }
            if (readBytes == 0) {
                break;
            }
            size_t writtenTotal = 0;
            while (writtenTotal < static_cast<size_t>(readBytes)) {
                const ssize_t written = write(dstFd, buffer.data() + writtenTotal, static_cast<size_t>(readBytes) - writtenTotal);
                if (written < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    status = PosixError("write exclusive copy");
                    break;
                }
                if (written == 0) {
                    status = {FileOperationError::IOError, "write exclusive copy returned zero bytes"};
                    break;
                }
                writtenTotal += static_cast<size_t>(written);
            }
            if (!status) {
                break;
            }
        }

        if (status) {
            status = SyncFd(dstFd, "flush exclusive copy");
        }

        if (close(dstFd) != 0 && status) {
            status = PosixError("close exclusive copy");
        }
        close(srcFd);
        if (!status) {
            unlink(dst.c_str());
        }
        return status;
    }

} // namespace sky
