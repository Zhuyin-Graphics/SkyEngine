//
// Created by Zach Lee on 2021/11/7.
//

#include <core/logger/Logger.h>

#include "logger/PlatformLog.h"

#include <core/environment/Singleton.h>

#include <atomic>
#include <mutex>
#include <stdarg.h>
#include <string>
#include <utility>
#include <wchar.h>

namespace sky {

    // Process-wide singleton so host stream/callback settings apply across all module DLLs.
    class LoggerState : public Singleton<LoggerState> {
    public:
        friend class Singleton<LoggerState>;

        void SetOutputCallback(LogOutputCallback cb)
        {
            std::lock_guard<std::mutex> lock(callbackMutex);
            outputCallback = std::move(cb);
        }

        LogOutputCallback CopyOutputCallback()
        {
            std::lock_guard<std::mutex> lock(callbackMutex);
            return outputCallback;
        }

        void SetOutputStream(FILE *stream)
        {
            outputStream.store(stream, std::memory_order_release);
        }

        FILE *GetOutputStream() const
        {
            return outputStream.load(std::memory_order_acquire);
        }

    private:
        LoggerState() = default;

        std::mutex          callbackMutex;
        LogOutputCallback   outputCallback;
        std::atomic<FILE *> outputStream{nullptr};
    };

    void Logger::SetOutputCallback(LogOutputCallback callback)
    {
        if (auto *state = LoggerState::Get()) {
            state->SetOutputCallback(std::move(callback));
        }
    }

    void Logger::SetOutputStream(FILE *stream)
    {
        if (auto *state = LoggerState::Get()) {
            state->SetOutputStream(stream);
        }
    }

    void Logger::Print(const char *tag, const char *type, const char *fmt, ...)
    {
        const uint32_t MAX_SIZE = 1024;
        char           buffer[MAX_SIZE];
        va_list        params;
        va_start(params, fmt);
        vsnprintf(buffer, MAX_SIZE - 1, fmt, params);
        va_end(params);
        buffer[MAX_SIZE - 1] = '\0';

        // Use TryGet so logging before Environment init or after Destroy/Detach never allocates.
        auto *state  = LoggerState::TryGet();
        FILE *stream = state != nullptr ? state->GetOutputStream() : nullptr;
        WritePlatformLog(stream, tag, type, buffer);

        if (state != nullptr) {
            if (const auto callback = state->CopyOutputCallback()) {
                callback(tag, type, buffer);
            }
        }
    }

    void Logger::PrintW(const wchar_t *tag, const wchar_t *type, const wchar_t *fmt, ...)
    {
        const uint32_t MAX_SIZE = 1024;
        wchar_t        buffer[MAX_SIZE];
        va_list        params;
        va_start(params, fmt);
        vswprintf(buffer, MAX_SIZE - 1, fmt, params);
        va_end(params);
        buffer[MAX_SIZE - 1] = '\0';

        auto *state  = LoggerState::TryGet();
        FILE *stream = state != nullptr ? state->GetOutputStream() : nullptr;
        fwprintf(stream != nullptr ? stream : stdout, L"[%ls] [%ls] : %ls\n", tag, type, buffer);
    }
} // namespace sky
