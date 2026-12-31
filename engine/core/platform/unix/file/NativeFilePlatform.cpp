#include <core/file/FileSystem.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

namespace sky {

    struct NativeFile::PlatformHandle {
        int fd = -1;

        ~PlatformHandle()
        {
            if (fd >= 0) {
                close(fd);
                fd = -1;
            }
        }
    };

    NativeFile::NativeFile(const FilePath &path) : filePath(path)
    {
    }

    NativeFile::~NativeFile() = default;

    void NativeFile::CloseReadHandle()
    {
        if (hasImmutableSize.load(std::memory_order_acquire)) {
            return;
        }
        std::unique_lock<std::shared_mutex> lock(handleMutex);
        if (hasImmutableSize.load(std::memory_order_relaxed)) {
            return;
        }
        handleReady.store(false, std::memory_order_release);
        platformHandle.reset();
    }

    namespace {

#if defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)
        using PosixOffset = off64_t;
#else
        using PosixOffset = off_t;
#endif

        int OpenRegularReadFd(const char *path, uint64_t *outSize = nullptr)
        {
            const int opened = open(path, O_RDONLY | O_CLOEXEC);
            if (opened < 0) {
                return -1;
            }
#if defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)
            struct stat64 st {};
            const int     statRes = fstat64(opened, &st);
#else
            struct stat st {};
            const int   statRes = fstat(opened, &st);
#endif
            if (statRes != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
                const int err = statRes != 0 ? errno : (S_ISDIR(st.st_mode) ? EISDIR : EINVAL);
                close(opened);
                errno = err;
                return -1;
            }
            if (outSize != nullptr) {
                *outSize = static_cast<uint64_t>(st.st_size);
            }
            return opened;
        }

        FileReadResult PreadExact(int fd, uint64_t offset, uint64_t size, uint8_t *out)
        {
            constexpr uint64_t maxOffset = static_cast<uint64_t>(std::numeric_limits<PosixOffset>::max());
            if (offset > maxOffset || size > maxOffset - offset) {
                return {FileReadError::OutOfRange, 0};
            }

            uint64_t totalRead = 0;
            while (totalRead < size) {
                const size_t      chunk = static_cast<size_t>(std::min<uint64_t>(size - totalRead, static_cast<uint64_t>(std::numeric_limits<ssize_t>::max())));
                const PosixOffset readOffset = static_cast<PosixOffset>(offset + totalRead);
#if defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)
                const ssize_t n = pread64(fd, out + totalRead, chunk, readOffset);
#else
                const ssize_t n = pread(fd, out + totalRead, chunk, readOffset);
#endif
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    return {FileReadError::IOError, totalRead};
                }
                if (n == 0) {
                    return {FileReadError::ShortRead, totalRead};
                }
                totalRead += static_cast<uint64_t>(n);
            }
            return {FileReadError::None, totalRead};
        }

    } // namespace

    bool NativeFile::EnsureReadHandle() const
    {
        if (handleReady.load(std::memory_order_acquire)) {
            return true;
        }
        std::unique_lock<std::shared_mutex> lock(handleMutex);
        if (platformHandle != nullptr) {
            return true;
        }
        const int fd = OpenRegularReadFd(filePath.GetStr().c_str());
        if (fd < 0) {
            return false;
        }
        auto handle    = std::make_unique<PlatformHandle>();
        handle->fd     = fd;
        platformHandle = std::move(handle);
        handleReady.store(true, std::memory_order_release);
        return true;
    }

    bool NativeFile::QueryHandleSize(uint64_t &outSize) const
    {
#if defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)
        struct stat64 st {};
        if (fstat64(platformHandle->fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            return false;
        }
#else
        struct stat st {};
        if (fstat(platformHandle->fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            return false;
        }
#endif
        outSize = static_cast<uint64_t>(st.st_size);
        return true;
    }

    FileReadResult NativeFile::ReadRangeFromHandle(uint64_t offset, uint64_t size, uint8_t *out) const
    {
        return PreadExact(platformHandle->fd, offset, size, out);
    }

    bool NativeFile::ReadWholeFileScoped(std::vector<uint8_t> &out) const
    {
        out.clear();
        uint64_t  size = 0;
        const int fd   = OpenRegularReadFd(filePath.GetStr().c_str(), &size);
        if (fd < 0) {
            return false;
        }
        struct FdGuard {
            int descriptor;
            ~FdGuard()
            {
                if (descriptor >= 0) {
                    close(descriptor);
                }
            }
        } guard{fd};

        if (size == 0) {
            return true;
        }
        constexpr uint64_t maxOffset = static_cast<uint64_t>(std::numeric_limits<PosixOffset>::max());
        if (size > out.max_size() || size > maxOffset) {
            return false;
        }
        out.resize(static_cast<size_t>(size));
        const FileReadResult res = PreadExact(fd, 0, size, out.data());
        if (!res || res.bytesRead != size) {
            out.clear();
            return false;
        }
        return true;
    }

    std::optional<uint64_t> NativeFile::AppendData(const char *data, uint64_t size)
    {
        if (size > 0 && data == nullptr) {
            return std::nullopt;
        }
        if (hasImmutableSize.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        CloseReadHandle();

        const int fd = open(filePath.GetStr().c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (fd < 0) {
            return std::nullopt;
        }

        uint64_t writtenTotal = 0;
        while (writtenTotal < size) {
            const size_t  chunk = static_cast<size_t>(std::min<uint64_t>(size - writtenTotal, static_cast<uint64_t>(std::numeric_limits<ssize_t>::max())));
            const ssize_t n     = write(fd, data + writtenTotal, chunk);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                close(fd);
                return std::nullopt;
            }
            if (n == 0) {
                close(fd);
                return std::nullopt;
            }
            writtenTotal += static_cast<uint64_t>(n);
        }

#if defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)
        const off64_t endPos = size > 0 ? lseek64(fd, 0, SEEK_CUR) : lseek64(fd, 0, SEEK_END);
#else
        const off_t endPos = size > 0 ? lseek(fd, 0, SEEK_CUR) : lseek(fd, 0, SEEK_END);
#endif
        const bool closedOk = close(fd) == 0;
        if (!closedOk || endPos < 0 || static_cast<uint64_t>(endPos) < size) {
            return std::nullopt;
        }
        return static_cast<uint64_t>(endPos) - size;
    }

} // namespace sky
