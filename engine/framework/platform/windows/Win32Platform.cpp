//
// Created by Zach Lee on 2022/9/25.
//
// Native Win32 platform implementation.
//

#include "Win32Platform.h"
#include "Win32Window.h"

#include <windows.h>

#include <commdlg.h>
#include <core/logger/Logger.h>
#include <core/util/String.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <shellapi.h>
#include <shlobj_core.h>

static const char *TAG = "Win32Platform";

namespace sky {

    namespace {

        // Builds a double-null-terminated Win32 filter string.
        std::wstring BuildDialogFilter(const std::string &filter)
        {
            std::wstring result = L"All Files\0*.*\0";
            if (!filter.empty()) {
                std::wstring pattern = Utf8ToUtf16(filter);
                result += pattern;
                result += L'\0';
                result += pattern;
                result += L'\0';
            }
            result += L'\0';
            return result;
        }

    } // namespace

    bool Platform::Init(const PlatformInfo &info)
    {
        platform = std::make_unique<Win32Platform>();
        return platform->Init(info);
    }

    bool Win32Platform::Init(const PlatformInfo & /*info*/)
    {
        // Pre-create the window class so window creation cannot fail on it later.
        return Win32Window::EnsureWindowClass();
    }

    PlatformType Win32Platform::GetType() const
    {
        return PlatformType::Windows;
    }

    uint64_t Win32Platform::GetPerformanceFrequency() const
    {
        LARGE_INTEGER frequency = {};
        ::QueryPerformanceFrequency(&frequency);
        return static_cast<uint64_t>(frequency.QuadPart);
    }

    uint64_t Win32Platform::GetPerformanceCounter() const
    {
        LARGE_INTEGER counter = {};
        ::QueryPerformanceCounter(&counter);
        return static_cast<uint64_t>(counter.QuadPart);
    }

    std::string Win32Platform::GetInternalPath() const
    {
        std::wstring buffer(512u, L'\0');
        while (buffer.size() <= 32768u) {
            const DWORD copied = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (copied == 0) {
                return {};
            }
            if (copied < buffer.size() - 1u) {
                buffer.resize(copied);
                return Utf16ToUtf8(std::filesystem::path(buffer).parent_path().wstring());
            }
            buffer.resize(buffer.size() * 2u);
        }
        return {};
    }

    std::string Win32Platform::GetBundlePath() const
    {
        return GetInternalPath();
    }

    std::string Win32Platform::GetUserConfigPath() const
    {
        PWSTR path = nullptr;
        if (::SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &path) != S_OK || path == nullptr) {
            return {};
        }
        const std::filesystem::path configDir = std::filesystem::path(path) / L"SkyEngine" / L"SkyEditor";
        ::CoTaskMemFree(path);

        std::error_code ec;
        std::filesystem::create_directories(configDir, ec);
        if (ec) {
            return {};
        }

        std::string result = Utf16ToUtf8(configDir.wstring());
        if (!result.empty() && result.back() != '\\' && result.back() != '/') {
            result += '\\';
        }
        return result;
    }

    std::string Win32Platform::GetUserDataPath() const
    {
        PWSTR path = nullptr;
        if (::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path) != S_OK || path == nullptr) {
            return {};
        }
        std::wstring exeName = L"SkyGame";
        std::wstring moduleBuf(512u, L'\0');
        const DWORD  copied = ::GetModuleFileNameW(nullptr, moduleBuf.data(), static_cast<DWORD>(moduleBuf.size()));
        if (copied > 0 && copied < moduleBuf.size() - 1u) {
            moduleBuf.resize(copied);
            const auto stem = std::filesystem::path(moduleBuf).stem().wstring();
            if (!stem.empty()) {
                exeName = stem;
            }
        }
        const std::filesystem::path dataDir = std::filesystem::path(path) / L"SkyEngine" / exeName;
        ::CoTaskMemFree(path);

        std::error_code ec;
        std::filesystem::create_directories(dataDir, ec);
        if (ec) {
            return {};
        }

        std::string result = Utf16ToUtf8(dataDir.wstring());
        if (!result.empty() && result.back() != '\\' && result.back() != '/') {
            result += '\\';
        }
        return result;
    }

    std::string Win32Platform::GetCachePath() const
    {
        PWSTR path = nullptr;
        if (::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path) != S_OK || path == nullptr) {
            return PlatformBase::GetCachePath();
        }
        const std::filesystem::path cacheDir = std::filesystem::path(path) / L"SkyEngine" / L"Cache";
        ::CoTaskMemFree(path);

        std::error_code ec;
        std::filesystem::create_directories(cacheDir, ec);
        if (ec) {
            return {};
        }

        std::string result = Utf16ToUtf8(cacheDir.wstring());
        if (!result.empty() && result.back() != '\\' && result.back() != '/') {
            result += '\\';
        }
        return result;
    }

    std::string Win32Platform::GetEnvVariable(const std::string &name) const
    {
        const std::wstring envKey = Utf8ToUtf16(name);
        const DWORD        size   = ::GetEnvironmentVariableW(envKey.c_str(), nullptr, 0);
        if (size == 0 || size == 1) {
            return {};
        }
        std::wstring envValue(size, 0);
        const DWORD  length = ::GetEnvironmentVariableW(envKey.data(), envValue.data(), size);
        if (length == 0 || length >= size) {
            return {};
        }
        envValue.resize(length);
        return Utf16ToUtf8(envValue);
    }

    bool Win32Platform::RunCmd(const std::string &cmd, std::string &out) const
    {
        FILE *pipe = _popen(cmd.c_str(), "r");
        if (pipe == nullptr) {
            return false;
        }
        char buffer[256];
        while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            out += buffer;
        }
        _pclose(pipe);
        return true;
    }

    char *Win32Platform::GetClipBoardText()
    {
        if (::OpenClipboard(nullptr) == FALSE) {
            return nullptr;
        }
        char *result = nullptr;
        if (HANDLE handle = ::GetClipboardData(CF_UNICODETEXT)) {
            auto *wide = static_cast<const wchar_t *>(::GlobalLock(handle));
            if (wide != nullptr) {
                const std::string utf8 = Utf16ToUtf8(wide);
                result                 = static_cast<char *>(std::malloc(utf8.size() + 1));
                if (result != nullptr) {
                    std::memcpy(result, utf8.c_str(), utf8.size() + 1);
                }
                ::GlobalUnlock(handle);
            }
        }
        ::CloseClipboard();
        return result;
    }

    void Win32Platform::FreeClipBoardText(char *text)
    {
        std::free(text);
    }

    void Win32Platform::SetClipBoardText(const std::string &text)
    {
        const std::wstring wide  = Utf8ToUtf16(text);
        const size_t       bytes = (wide.size() + 1) * sizeof(wchar_t);

        if (::OpenClipboard(nullptr) == FALSE) {
            return;
        }
        ::EmptyClipboard();
        if (HGLOBAL handle = ::GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            if (void *dest = ::GlobalLock(handle)) {
                std::memcpy(dest, wide.c_str(), bytes);
                ::GlobalUnlock(handle);
                ::SetClipboardData(CF_UNICODETEXT, handle);
            }
        }
        ::CloseClipboard();
    }

    void Win32Platform::PollEvent(bool &exit, EventPollMode)
    {
        MSG msg;
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                exit = true;
                continue;
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }

    bool Win32Platform::ShowOpenFileDialog(void *owner, std::string &outPath, const std::string &title, const std::string &filter)
    {
        wchar_t            fileName[MAX_PATH] = {0};
        const std::wstring wideTitle          = Utf8ToUtf16(title);
        const std::wstring wideFilter         = BuildDialogFilter(filter);

        OPENFILENAMEW ofn = {};
        ofn.lStructSize   = sizeof(ofn);
        ofn.hwndOwner     = static_cast<HWND>(owner);
        ofn.lpstrFile     = fileName;
        ofn.nMaxFile      = MAX_PATH;
        ofn.lpstrTitle    = wideTitle.empty() ? nullptr : wideTitle.c_str();
        ofn.lpstrFilter   = wideFilter.c_str();
        ofn.Flags         = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;

        if (::GetOpenFileNameW(&ofn) == TRUE) {
            outPath = Utf16ToUtf8(fileName);
            return true;
        }
        return false;
    }

    bool Win32Platform::ShowSaveFileDialog(void *owner, std::string &outPath, const std::string &title, const std::string &filter)
    {
        wchar_t            fileName[MAX_PATH] = {0};
        const std::wstring wideTitle          = Utf8ToUtf16(title);
        const std::wstring wideFilter         = BuildDialogFilter(filter);

        OPENFILENAMEW ofn = {};
        ofn.lStructSize   = sizeof(ofn);
        ofn.hwndOwner     = static_cast<HWND>(owner);
        ofn.lpstrFile     = fileName;
        ofn.nMaxFile      = MAX_PATH;
        ofn.lpstrTitle    = wideTitle.empty() ? nullptr : wideTitle.c_str();
        ofn.lpstrFilter   = wideFilter.c_str();
        ofn.Flags         = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_EXPLORER;

        if (::GetSaveFileNameW(&ofn) == TRUE) {
            outPath = Utf16ToUtf8(fileName);
            return true;
        }
        return false;
    }

    void Win32Platform::RevealInFileExplorer(const std::string &path)
    {
        std::string native = path;
        for (char &c : native) {
            if (c == '/') {
                c = '\\';
            }
        }
        const std::string command = "explorer /select,\"" + native + "\"";
        ::WinExec(command.c_str(), SW_SHOWNORMAL);
    }

    NativeWindow *Win32Platform::CreateNativeWindow(const NativeWindowDescriptor &desc)
    {
        NativeWindow *window = new Win32Window();
        if (!window->Init(desc)) {
            delete window;
            window = nullptr;
        }
        return window;
    }

    bool Win32Platform::OpenFileWithDefaultApp(const std::string &path)
    {
        if (path.empty()) {
            return false;
        }
        const std::wstring wide = Utf8ToUtf16(path);
        if (wide.empty()) {
            return false;
        }
        const auto result = reinterpret_cast<intptr_t>(::ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        return result > 32;
    }

} // namespace sky
