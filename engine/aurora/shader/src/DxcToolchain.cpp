//
// Windows DXC/DXIL downstream compiler library pinning and fingerprinting.
//

#include "DxcToolchain.h"

#include <aurora/shader/ShaderHash.h>
#include <core/platform/Platform.h>
#include <slang.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if defined(SKY_PLATFORM_WINDOWS)
    #include <windows.h>
#endif

namespace sky::aurora {

#if defined(SKY_PLATFORM_WINDOWS)
    namespace {
        struct PinnedCompilerLibrary {
            HANDLE   file   = INVALID_HANDLE_VALUE;
            HMODULE  module = nullptr;
            uint64_t hash   = 0;

            ~PinnedCompilerLibrary()
            {
                if (module)
                    ::FreeLibrary(module);
                if (file != INVALID_HANDLE_VALUE)
                    ::CloseHandle(file);
            }

            bool Open(const std::filesystem::path &path)
            {
                file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                LARGE_INTEGER size{};
                if (file == INVALID_HANDLE_VALUE || !::GetFileSizeEx(file, &size) || size.QuadPart <= 0)
                    return false;
                uint64_t                read = 0;
                std::array<char, 16384> bytes{};
                hash = HashMixU64(kFnv1aBasis, static_cast<uint64_t>(size.QuadPart));
                for (;;) {
                    DWORD count = 0;
                    if (!::ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr))
                        return false;
                    if (!count)
                        break;
                    read += count;
                    hash = HashMixBytes(hash, {bytes.data(), count});
                }
                if (read != static_cast<uint64_t>(size.QuadPart))
                    return false;
                module = ::LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
                if (!module)
                    return false;
                std::vector<wchar_t> actual(32768);
                const DWORD          length = ::GetModuleFileNameW(module, actual.data(), static_cast<DWORD>(actual.size()));
                std::error_code      error;
                return length && length < actual.size() &&
                       std::filesystem::equivalent(path, std::filesystem::path(std::wstring_view(actual.data(), length)), error) && !error;
            }
        };

        struct PinnedDxcLibraries {
            PinnedCompilerLibrary validator;
            PinnedCompilerLibrary compiler;
            std::string           directory;
            uint64_t              fingerprint = 0;
        };

        std::atomic<PinnedDxcLibraries *> gDxcLibraries{nullptr};
    } // namespace
#endif

    bool EnsureDxcLibrariesPinned(slang::IGlobalSession *globalSession, uint64_t &outFingerprint)
    {
        outFingerprint = 0;
#if defined(SKY_PLATFORM_WINDOWS)
        if (!globalSession)
            return false;
        if (const auto *existing = gDxcLibraries.load(std::memory_order_acquire)) {
            outFingerprint = existing->fingerprint;
            return true;
        }
        HMODULE owner = nullptr;
        if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                  reinterpret_cast<LPCWSTR>(&gDxcLibraries), &owner))
            return false;
        std::vector<wchar_t> path(32768);
        const DWORD          length = ::GetModuleFileNameW(owner, path.data(), static_cast<DWORD>(path.size()));
        if (!length || length >= path.size())
            return false;
        const auto directory    = std::filesystem::path(std::wstring_view(path.data(), length)).parent_path();
        const auto compilerPath = directory / L"dxcompiler.dll";
        auto       libraries    = std::make_unique<PinnedDxcLibraries>();
        if (!libraries->validator.Open(directory / L"dxil.dll") || !libraries->compiler.Open(compilerPath) ||
            !::GetProcAddress(libraries->compiler.module, "DxcCreateInstance"))
            return false;
        if (globalSession->getSharedLibraryLoader() != nullptr)
            return false;
        const auto        encoded = directory.u8string();
        const std::string absoluteDirectory(encoded.begin(), encoded.end());
        // Slang's default loader appends the platform suffix to its unadorned library names.
        globalSession->setDownstreamCompilerPath(SLANG_PASS_THROUGH_DXC, absoluteDirectory.c_str());
        if (SLANG_FAILED(globalSession->checkCompileTargetSupport(SLANG_DXIL))) {
            globalSession->setDownstreamCompilerPath(SLANG_PASS_THROUGH_DXC, "");
            return false;
        }
        libraries->directory   = absoluteDirectory;
        libraries->fingerprint = HashMixU64(HashMixU64(HashString("DXC+DXIL"), libraries->compiler.hash), libraries->validator.hash);
        // The global Slang session retains these modules; read handles pin the exact hashed files for the same lifetime.
        PinnedDxcLibraries *pinned = libraries.release();
        gDxcLibraries.store(pinned, std::memory_order_release);
        outFingerprint = pinned->fingerprint;
        return true;
#else
        (void)globalSession;
        return false;
#endif
    }

    bool ConfigureWorkerDxcPath(slang::IGlobalSession *workerGlobalSession)
    {
#if defined(SKY_PLATFORM_WINDOWS)
        const auto *libs = gDxcLibraries.load(std::memory_order_acquire);
        if (!workerGlobalSession || !libs || libs->directory.empty()) {
            return false;
        }
        workerGlobalSession->setDownstreamCompilerPath(SLANG_PASS_THROUGH_DXC, libs->directory.c_str());
        return true;
#else
        (void)workerGlobalSession;
        return false;
#endif
    }

} // namespace sky::aurora
