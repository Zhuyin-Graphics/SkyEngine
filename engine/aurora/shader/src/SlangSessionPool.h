//
// Thread-safe pool of per-worker Slang sessions and Group-2 baseline fingerprint cache.
//

#pragma once

#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCompile.h>

#include <slang-com-ptr.h>
#include <slang.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sky::aurora {

    class ShaderFileSystem;

    // 128-bit content fingerprint avoids storing full source text inside session caches.
    struct SlangSourceContentKey {
        uint64_t primary   = 0;
        uint64_t secondary = 0;
        uint64_t size      = 0;
        bool     operator==(const SlangSourceContentKey &) const = default;
    };

    SlangSourceContentKey ComputeSlangSourceKey(std::string_view source);

    struct ActiveFileBinding {
        ShaderFileSystem         *files        = nullptr;
        std::vector<std::string> *recordedDeps = nullptr;
        std::vector<std::string> *missingDeps  = nullptr;
    };

    struct ScopedFileBinding {
        std::shared_ptr<ActiveFileBinding> binding;

        ScopedFileBinding(std::shared_ptr<ActiveFileBinding> target,
                          ShaderFileSystem                  *files,
                          std::vector<std::string>          *recordedDeps,
                          std::vector<std::string>          *missingDeps);
        ~ScopedFileBinding();
    };

    struct AcquiredSlangModule {
        Slang::ComPtr<slang::ISession>     session;
        slang::IModule                    *module = nullptr;
        std::shared_ptr<ActiveFileBinding> fileBinding;
        std::vector<ShaderSourceDepHash>   depHashes;
        std::vector<std::string>           missingDeps;
    };

    struct CachedSlangModule {
        ShaderTarget                       target = ShaderTarget::SPIRV;
        ShaderTargetEnvironment            environment;
        std::string                        sourcePath;
        SlangSourceContentKey              sourceKey;
        uint64_t                           variantHash = 0;
        std::vector<ShaderVariantValue>    variants;
        bool                               hasFileSystem = false;
        std::vector<std::string>           includeRoots;
        std::vector<ShaderSourceDepHash>   depHashes;
        std::vector<std::string>           missingDeps;
        std::shared_ptr<ActiveFileBinding> fileBinding;
        Slang::ComPtr<slang::ISession>     session;
        // Borrowed from session's module cache; valid for the lifetime of session.
        slang::IModule *module  = nullptr;
        uint64_t        lastUse = 0;
    };

    class SlangWorkerSession {
    public:
        static constexpr size_t kMaxCachedModules = 16;

        // Each worker owns an isolated IGlobalSession so distinct threads compile in parallel safely.
        slang::IGlobalSession *EnsureGlobalSession(std::string &error);

        bool AcquireModule(const ShaderCompileDesc               &desc,
                           const ShaderTargetEnvironment         &environment,
                           const std::vector<ShaderVariantValue> &variants,
                           uint64_t                               variantHash,
                           ShaderFileSystem                      *activeFiles,
                           const std::vector<std::string>        &includePaths,
                           AcquiredSlangModule                   &out,
                           Slang::ComPtr<slang::IBlob>           &lastDiagnostics,
                           std::string                           &error);

    private:
        // Deliberately raw (owned by the leaked worker pool) so COM never releases after slang.dll unloads.
        slang::IGlobalSession         *workerGlobalSession = nullptr;
        bool                           dxcConfigured       = false;
        std::vector<CachedSlangModule> entries;
        uint64_t                       clock = 0;
    };

    // Checks out an exclusive SlangWorkerSession for lock-free compilation/reflection.
    class ScopedSlangWorkerSession {
    public:
        ScopedSlangWorkerSession();
        ~ScopedSlangWorkerSession();

        ScopedSlangWorkerSession(const ScopedSlangWorkerSession &)            = delete;
        ScopedSlangWorkerSession &operator=(const ScopedSlangWorkerSession &) = delete;

        SlangWorkerSession &Get()
        {
            return *session;
        }

    private:
        std::unique_ptr<SlangWorkerSession> session;
    };

    struct SlangBaselineKey {
        ShaderTarget                    target = ShaderTarget::SPIRV;
        ShaderTargetEnvironment         environment;
        std::string                     sourcePath;
        std::string                     entry;
        ShaderStageFlagBit              stage = ShaderStageFlagBit::VS;
        SlangSourceContentKey           sourceKey;
        uint64_t                        variantHash   = 0;
        std::vector<ShaderVariantValue> variants;
        bool                            hasFileSystem = false;
        std::vector<std::string>        includeRoots;
    };

    bool                   InitSlangGlobalSession();
    slang::IGlobalSession *GetSlangGlobalSession();
    std::mutex            &GetSlangGlobalSessionMutex();

    void CollectSlangObservedDeps(ShaderFileSystem                 *activeFiles,
                                  std::vector<std::string>         &observedDeps,
                                  std::vector<std::string>         &missingDeps,
                                  std::vector<ShaderSourceDepHash> &outDepHashes,
                                  std::vector<std::string>         &outMissingDeps);

    bool LookupSlangBaselineFp(const SlangBaselineKey &key, ShaderFileSystem *activeFiles, uint64_t &outFingerprint);
    void StoreSlangBaselineFp(SlangBaselineKey                 key,
                              std::vector<ShaderSourceDepHash> depHashes,
                              std::vector<std::string>         missingDeps,
                              uint64_t                         materialGroup2Fp);

} // namespace sky::aurora
