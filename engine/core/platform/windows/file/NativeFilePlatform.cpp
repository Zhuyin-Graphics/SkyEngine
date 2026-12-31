#include <core/file/FileSystem.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <mutex>
#include <system_error>
#include <windows.h>

namespace sky {

    struct NativeFile::PlatformHandle {
        HANDLE handle = INVALID_HANDLE_VALUE;

        ~PlatformHandle()
        {
            if (handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
                handle = INVALID_HANDLE_VALUE;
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

    bool NativeFile::EnsureReadHandle() const
    {
        if (handleReady.load(std::memory_order_acquire)) {
            return true;
        }
        std::unique_lock<std::shared_mutex> lock(handleMutex);
        if (platformHandle != nullptr) {
            return true;
        }
        const std::filesystem::path nativePath = ToNativeFsPath(std::filesystem::path(filePath.GetStr()));
        HANDLE handle = CreateFileW(nativePath.c_str(),
                                    GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr,
                                    OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                    nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            CloseHandle(handle);
            return false;
        }
        auto owned     = std::make_unique<PlatformHandle>();
        owned->handle  = handle;
        platformHandle = std::move(owned);
        handleReady.store(true, std::memory_order_release);
        return true;
    }

    bool NativeFile::QueryHandleSize(uint64_t &outSize) const
    {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(platformHandle->handle, &size) || size.QuadPart < 0) {
            return false;
        }
        outSize = static_cast<uint64_t>(size.QuadPart);
        return true;
    }

    namespace {
        class ThreadLocalOverlappedEvent {
        public:
            ThreadLocalOverlappedEvent() = default;
            ~ThreadLocalOverlappedEvent()
            {
                if (handle != nullptr) {
                    CloseHandle(handle);
                    handle = nullptr;
                }
            }
            ThreadLocalOverlappedEvent(const ThreadLocalOverlappedEvent &)            = delete;
            ThreadLocalOverlappedEvent &operator=(const ThreadLocalOverlappedEvent &) = delete;

            HANDLE Acquire()
            {
                if (handle == nullptr) {
                    handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                }
                return handle;
            }

        private:
            HANDLE handle = nullptr;
        };

        HANDLE GetThreadOverlappedEvent()
        {
            thread_local ThreadLocalOverlappedEvent event;
            return event.Acquire();
        }
    } // namespace

    FileReadResult NativeFile::ReadRangeFromHandle(uint64_t offset, uint64_t size, uint8_t *out) const
    {
        // FILE_FLAG_OVERLAPPED + thread-local reusable event enables lock-free concurrent reads without per-call kernel allocations.
        const HANDLE eventHandle = GetThreadOverlappedEvent();
        if (eventHandle == nullptr) {
            return {FileReadError::IOError, 0};
        }

        uint64_t totalRead = 0;
        while (totalRead < size) {
            const uint64_t curOffset = offset + totalRead;
            const DWORD    chunk     = static_cast<DWORD>((std::min)(size - totalRead, uint64_t{64ULL * 1024ULL * 1024ULL}));
            ResetEvent(eventHandle);
            OVERLAPPED ov{};
            ov.Offset     = static_cast<DWORD>(curOffset & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>((curOffset >> 32) & 0xFFFFFFFFULL);
            ov.hEvent     = eventHandle;
            DWORD bytes   = 0;
            if (!ReadFile(platformHandle->handle, out + totalRead, chunk, &bytes, &ov)) {
                const DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    if (!GetOverlappedResult(platformHandle->handle, &ov, &bytes, TRUE)) {
                        const DWORD ovErr = GetLastError();
                        if (ovErr == ERROR_HANDLE_EOF) {
                            return {FileReadError::ShortRead, totalRead};
                        }
                        return {FileReadError::IOError, totalRead};
                    }
                } else if (err == ERROR_HANDLE_EOF) {
                    return {FileReadError::ShortRead, totalRead};
                } else {
                    return {FileReadError::IOError, totalRead};
                }
            }
            if (bytes == 0) {
                return {FileReadError::ShortRead, totalRead};
            }
            totalRead += bytes;
        }
        return {FileReadError::None, totalRead};
    }

    bool NativeFile::ReadWholeFileScoped(std::vector<uint8_t> &out) const
    {
        out.clear();
        const std::filesystem::path nativePath = ToNativeFsPath(std::filesystem::path(filePath.GetStr()));
        const HANDLE                handle     = CreateFileW(nativePath.c_str(),
                                                             GENERIC_READ,
                                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                             nullptr,
                                                             OPEN_EXISTING,
                                                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                                                             nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            CloseHandle(handle);
            return false;
        }
        struct HandleGuard {
            HANDLE h;
            ~HandleGuard()
            {
                if (h != INVALID_HANDLE_VALUE) {
                    CloseHandle(h);
                }
            }
        } guard{handle};

        LARGE_INTEGER fileSize{};
        if (!GetFileSizeEx(handle, &fileSize) || fileSize.QuadPart < 0) {
            return false;
        }
        const uint64_t size = static_cast<uint64_t>(fileSize.QuadPart);
        if (size == 0) {
            return true;
        }
        if (size > out.max_size()) {
            return false;
        }
        out.resize(static_cast<size_t>(size));
        uint64_t totalRead = 0;
        while (totalRead < size) {
            const DWORD chunk = static_cast<DWORD>((std::min)(size - totalRead, uint64_t{64ULL * 1024ULL * 1024ULL}));
            DWORD       bytes = 0;
            if (!ReadFile(handle, out.data() + totalRead, chunk, &bytes, nullptr) || bytes == 0) {
                out.clear();
                return false;
            }
            totalRead += bytes;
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

        const std::filesystem::path nativePath = ToNativeFsPath(std::filesystem::path(filePath.GetStr()));
        const HANDLE                handle     = CreateFileW(nativePath.c_str(),
                                                             FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                             nullptr,
                                                             OPEN_ALWAYS,
                                                             FILE_ATTRIBUTE_NORMAL,
                                                             nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return std::nullopt;
        }

        uint64_t writtenTotal = 0;
        while (writtenTotal < size) {
            const DWORD chunk   = static_cast<DWORD>((std::min)(size - writtenTotal, uint64_t{64ULL * 1024ULL * 1024ULL}));
            DWORD       written = 0;
            if (!WriteFile(handle, data + writtenTotal, chunk, &written, nullptr) || written != chunk) {
                CloseHandle(handle);
                return std::nullopt;
            }
            writtenTotal += written;
        }

        LARGE_INTEGER endPos{};
        bool          haveEnd = false;
        if (size > 0) {
            const LARGE_INTEGER zero{};
            haveEnd = SetFilePointerEx(handle, zero, &endPos, FILE_CURRENT) != 0;
        }
        if (!haveEnd) {
            haveEnd = GetFileSizeEx(handle, &endPos) != 0;
        }
        const bool closedOk = CloseHandle(handle) != 0;
        if (!haveEnd || !closedOk || endPos.QuadPart < 0 || static_cast<uint64_t>(endPos.QuadPart) < size) {
            return std::nullopt;
        }
        return static_cast<uint64_t>(endPos.QuadPart) - size;
    }

} // namespace sky
