//
// Thread-safe pool of per-worker Slang sessions and Group-2 baseline fingerprint cache.
//

#include "SlangSessionPool.h"

#include "DxcToolchain.h"
#include "SlangReflectionExtractor.h"

#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderHash.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>

static const char *TAG = "SlangSessionPool";

namespace sky::aurora {

    namespace {
        // Deliberately leaked: COM global session and pooled sessions must outlive slang.dll unload.
        slang::IGlobalSession *gGlobalSession = nullptr;
        std::mutex             gGlobalSessionMutex;

        bool GuidEquals(const SlangUUID &a, const SlangUUID &b)
        {
            return a.data1 == b.data1 && a.data2 == b.data2 && a.data3 == b.data3 && std::memcmp(a.data4, b.data4, sizeof(a.data4)) == 0;
        }

        class RebindableSlangFileSystem final : public ISlangFileSystem {
        public:
            explicit RebindableSlangFileSystem(std::shared_ptr<ActiveFileBinding> binding) : mBinding(std::move(binding))
            {
            }

            SLANG_NO_THROW SlangResult SLANG_MCALL queryInterface(const SlangUUID &uuid, void **outObject) override
            {
                ISlangUnknown *intf = getInterface(uuid);
                if (intf == nullptr) {
                    return SLANG_E_NO_INTERFACE;
                }
                addRef();
                *outObject = intf;
                return SLANG_OK;
            }

            SLANG_NO_THROW uint32_t SLANG_MCALL addRef() override
            {
                return ++mRefCount;
            }

            SLANG_NO_THROW uint32_t SLANG_MCALL release() override
            {
                const uint32_t remaining = --mRefCount;
                if (remaining == 0) {
                    delete this;
                    return 0;
                }
                return remaining;
            }

            SLANG_NO_THROW void *SLANG_MCALL castAs(const SlangUUID &uuid) override
            {
                return getInterface(uuid);
            }

            SLANG_NO_THROW SlangResult SLANG_MCALL loadFile(const char *path, ISlangBlob **outBlob) override
            {
                if (outBlob == nullptr) {
                    return SLANG_E_INVALID_ARG;
                }
                if (!mBinding || mBinding->files == nullptr) {
                    return SLANG_E_NOT_FOUND;
                }
                std::string content;
                const char *logicalPath = path != nullptr ? path : "";
                if (!mBinding->files->ReadFile(logicalPath, content)) {
                    if (mBinding->missingDeps != nullptr && logicalPath[0] != '\0') {
                        mBinding->missingDeps->emplace_back(logicalPath);
                    }
                    return SLANG_E_NOT_FOUND;
                }
                if (mBinding->recordedDeps != nullptr && logicalPath[0] != '\0') {
                    mBinding->recordedDeps->emplace_back(logicalPath);
                }
                *outBlob = slang_createBlob(content.data(), content.size());
                return *outBlob != nullptr ? SLANG_OK : SLANG_FAIL;
            }

        private:
            ISlangUnknown *getInterface(const SlangUUID &uuid)
            {
                if (GuidEquals(uuid, ISlangUnknown::getTypeGuid()) || GuidEquals(uuid, ISlangCastable::getTypeGuid()) ||
                    GuidEquals(uuid, ISlangFileSystem::getTypeGuid())) {
                    return static_cast<ISlangFileSystem *>(this);
                }
                return nullptr;
            }

            std::shared_ptr<ActiveFileBinding> mBinding;
            std::atomic<uint32_t>              mRefCount{1};
        };

        bool ValidateCachedDeps(ShaderFileSystem                       *activeFiles,
                                const std::vector<ShaderSourceDepHash> &depHashes,
                                const std::vector<std::string>         &missingDeps)
        {
            if (activeFiles == nullptr) {
                return depHashes.empty() && missingDeps.empty();
            }
            for (const auto &dep : depHashes) {
                uint64_t currentHash = 0;
                if (!activeFiles->FileHash(dep.path, currentHash) || currentHash != dep.hash) {
                    return false;
                }
            }
            for (const auto &missing : missingDeps) {
                uint64_t dummy = 0;
                if (activeFiles->FileHash(missing, dummy)) {
                    return false;
                }
            }
            return true;
        }

        struct WorkerSessionPoolState {
            std::mutex                                       mutex;
            std::vector<std::unique_ptr<SlangWorkerSession>> idle;
        };

        struct CachedBaselineFp {
            SlangBaselineKey                 key;
            std::vector<ShaderSourceDepHash> depHashes;
            std::vector<std::string>         missingDeps;
            uint64_t                         materialGroup2Fp = 0;
            uint64_t                         lastUse          = 0;
        };

        struct BaselineFpCacheState {
            static constexpr size_t       kMaxEntries = 256;
            std::mutex                    mutex;
            std::vector<CachedBaselineFp> entries;
            uint64_t                      clock = 0;
        };

        // Deliberately leaked alongside gGlobalSession so COM sessions never tear down after slang.dll unloads.
        WorkerSessionPoolState &GetWorkerPool()
        {
            static auto *pool = new WorkerSessionPoolState();
            return *pool;
        }

        BaselineFpCacheState &GetBaselineCache()
        {
            static auto *cache = new BaselineFpCacheState();
            return *cache;
        }

        bool SameBaselineKey(const SlangBaselineKey &a, const SlangBaselineKey &b)
        {
            return a.target == b.target && a.environment == b.environment && a.sourcePath == b.sourcePath && a.entry == b.entry &&
                   a.stage == b.stage && a.sourceKey == b.sourceKey && a.variantHash == b.variantHash && a.hasFileSystem == b.hasFileSystem &&
                   a.includeRoots == b.includeRoots && a.variants == b.variants;
        }
    } // namespace

    SlangSourceContentKey ComputeSlangSourceKey(std::string_view source)
    {
        uint64_t secondary = HashMixU64(kFnv1aBasis ^ 0x9e3779b97f4a7c15ull, source.size());
        for (size_t i = source.size(); i > 0; --i) {
            secondary ^= static_cast<unsigned char>(source[i - 1]);
            secondary *= kFnv1aPrime;
        }
        return {HashString(source), secondary, source.size()};
    }

    ScopedFileBinding::ScopedFileBinding(std::shared_ptr<ActiveFileBinding> target,
                                         ShaderFileSystem                  *files,
                                         std::vector<std::string>          *recordedDeps,
                                         std::vector<std::string>          *missingDeps)
        : binding(std::move(target))
    {
        if (binding) {
            binding->files        = files;
            binding->recordedDeps = recordedDeps;
            binding->missingDeps  = missingDeps;
        }
    }

    ScopedFileBinding::~ScopedFileBinding()
    {
        if (binding) {
            binding->files        = nullptr;
            binding->recordedDeps = nullptr;
            binding->missingDeps  = nullptr;
        }
    }

    bool InitSlangGlobalSession()
    {
        std::lock_guard lock(gGlobalSessionMutex);
        if (gGlobalSession != nullptr) {
            return true;
        }
        slang::IGlobalSession *session = nullptr;
        if (!SLANG_SUCCEEDED(createGlobalSession(&session))) {
            LOG_E(TAG, "createGlobalSession failed");
            return false;
        }
        gGlobalSession = session;
        return true;
    }

    slang::IGlobalSession *GetSlangGlobalSession()
    {
        return gGlobalSession;
    }

    std::mutex &GetSlangGlobalSessionMutex()
    {
        return gGlobalSessionMutex;
    }

    void CollectSlangObservedDeps(ShaderFileSystem                 *activeFiles,
                                  std::vector<std::string>         &observedDeps,
                                  std::vector<std::string>         &missingDeps,
                                  std::vector<ShaderSourceDepHash> &outDepHashes,
                                  std::vector<std::string>         &outMissingDeps)
    {
        if (activeFiles == nullptr) {
            return;
        }
        std::ranges::sort(observedDeps);
        observedDeps.erase(std::unique(observedDeps.begin(), observedDeps.end()), observedDeps.end());
        for (const auto &dep : observedDeps) {
            uint64_t depHash = 0;
            if (activeFiles->FileHash(dep, depHash)) {
                const auto existing = std::ranges::find(outDepHashes, dep, &ShaderSourceDepHash::path);
                if (existing == outDepHashes.end()) {
                    outDepHashes.push_back({dep, depHash});
                } else {
                    existing->hash = depHash;
                }
            }
        }
        std::ranges::sort(outDepHashes, {}, &ShaderSourceDepHash::path);
        std::ranges::sort(missingDeps);
        missingDeps.erase(std::unique(missingDeps.begin(), missingDeps.end()), missingDeps.end());
        for (const auto &missing : missingDeps) {
            if (std::ranges::find(outDepHashes, missing, &ShaderSourceDepHash::path) != outDepHashes.end()) {
                continue;
            }
            if (std::ranges::find(outMissingDeps, missing) == outMissingDeps.end()) {
                outMissingDeps.push_back(missing);
            }
        }
        std::ranges::sort(outMissingDeps);
    }

    slang::IGlobalSession *SlangWorkerSession::EnsureGlobalSession(std::string &error)
    {
        if (workerGlobalSession != nullptr) {
            return workerGlobalSession;
        }
        std::lock_guard        globalLock(gGlobalSessionMutex);
        slang::IGlobalSession *created = nullptr;
        if (!SLANG_SUCCEEDED(createGlobalSession(&created)) || created == nullptr) {
            LOG_E(TAG, "createGlobalSession failed for worker session");
            error = "createGlobalSession failed";
            return nullptr;
        }
        workerGlobalSession = created;
        return workerGlobalSession;
    }

    bool SlangWorkerSession::AcquireModule(const ShaderCompileDesc               &desc,
                                           const ShaderTargetEnvironment         &environment,
                                           const std::vector<ShaderVariantValue> &variants,
                                           uint64_t                               variantHash,
                                           ShaderFileSystem                      *activeFiles,
                                           const std::vector<std::string>        &includePaths,
                                           AcquiredSlangModule                   &out,
                                           Slang::ComPtr<slang::IBlob>           &lastDiagnostics,
                                           std::string                           &error)
    {
        const std::string           sourcePath = desc.sourcePath.empty() ? std::string("spike.slang") : desc.sourcePath;
        const SlangSourceContentKey sourceKey  = ComputeSlangSourceKey(desc.source);
        const bool                  hasFs      = activeFiles != nullptr;

        for (auto &entry : entries) {
            if (entry.target != desc.target || entry.environment != environment || entry.sourcePath != sourcePath || entry.sourceKey != sourceKey ||
                entry.variantHash != variantHash || entry.hasFileSystem != hasFs || entry.includeRoots != includePaths ||
                entry.variants != variants) {
                continue;
            }
            if (!ValidateCachedDeps(activeFiles, entry.depHashes, entry.missingDeps)) {
                continue;
            }
            entry.lastUse   = ++clock;
            out.session     = entry.session;
            out.module      = entry.module;
            out.fileBinding = entry.fileBinding;
            out.depHashes   = entry.depHashes;
            out.missingDeps = entry.missingDeps;
            return true;
        }

        std::vector<slang::CompilerOptionEntry> options;
        slang::CompilerOptionEntry              lineOption{};
        lineOption.name            = slang::CompilerOptionName::LineDirectiveMode;
        lineOption.value.kind      = slang::CompilerOptionValueKind::Int;
        lineOption.value.intValue0 = SLANG_LINE_DIRECTIVE_MODE_NONE;
        options.push_back(lineOption);
        bool optimizationSet = false;
        for (const auto &option : environment.options) {
            if (option.size() != 14 || option.compare(0, 13, "optimization=") || option[13] < '0' || option[13] > '3' || optimizationSet) {
                error = "Unsupported or conflicting target compiler option";
                return false;
            }
            slang::CompilerOptionEntry optimization{};
            optimization.name            = slang::CompilerOptionName::Optimization;
            optimization.value.kind      = slang::CompilerOptionValueKind::Int;
            optimization.value.intValue0 = option[13] - '0';
            options.push_back(optimization);
            optimizationSet = true;
        }

        std::vector<std::string>                  macroValues;
        std::vector<slang::PreprocessorMacroDesc> macros;
        macros.push_back({"AURORA_TARGET_SPIRV", desc.target == ShaderTarget::SPIRV ? "1" : "0"});
        macros.push_back({"AURORA_TARGET_MSL", desc.target == ShaderTarget::MSL ? "1" : "0"});
        macros.push_back({"AURORA_TARGET_DXIL", desc.target == ShaderTarget::DXIL ? "1" : "0"});
        macroValues.reserve(variants.size());
        for (const auto &entry : variants) {
            macroValues.push_back(entry.type == ShaderVariantType::INT32 ? std::to_string(std::bit_cast<int32_t>(entry.value))
                                                                         : std::to_string(entry.value));
            macros.push_back({entry.name.c_str(), macroValues.back().c_str()});
        }

        slang::SessionDesc sessionDesc{};
        slang::TargetDesc  targetDesc{};
        targetDesc.format                   = ToSlangTarget(desc.target);
        targetDesc.compilerOptionEntries    = options.data();
        targetDesc.compilerOptionEntryCount = static_cast<uint32_t>(options.size());
        sessionDesc.defaultMatrixLayoutMode =
            environment.matrixLayout == ShaderMatrixLayout::ROW_MAJOR ? SLANG_MATRIX_LAYOUT_ROW_MAJOR : SLANG_MATRIX_LAYOUT_COLUMN_MAJOR;
        sessionDesc.preprocessorMacros     = macros.empty() ? nullptr : macros.data();
        sessionDesc.preprocessorMacroCount = static_cast<SlangInt>(macros.size());
        sessionDesc.targets                = &targetDesc;
        sessionDesc.targetCount            = 1;

        std::vector<const char *>          includeRoots;
        std::shared_ptr<ActiveFileBinding> fileBinding;
        Slang::ComPtr<ISlangFileSystem>    slangFileSystem;
        if (hasFs) {
            includeRoots.reserve(includePaths.size());
            for (const auto &path : includePaths) {
                includeRoots.push_back(path.c_str());
            }
            fileBinding = std::make_shared<ActiveFileBinding>();
            slangFileSystem.attach(new RebindableSlangFileSystem(fileBinding));
            sessionDesc.searchPaths     = includeRoots.data();
            sessionDesc.searchPathCount = static_cast<SlangInt>(includeRoots.size());
        }
        sessionDesc.fileSystem = slangFileSystem.get();

        slang::IGlobalSession *localGlobal = EnsureGlobalSession(error);
        if (localGlobal == nullptr) {
            return false;
        }
        if (desc.target == ShaderTarget::DXIL && !dxcConfigured) {
            std::lock_guard globalLock(gGlobalSessionMutex);
            if (!ConfigureWorkerDxcPath(localGlobal)) {
                error = "DXIL downstream compiler path is unavailable";
                return false;
            }
            dxcConfigured = true;
        }

        // Completely lock-free: each worker operates on its own isolated IGlobalSession.
        Slang::ComPtr<slang::ISession> session;
        targetDesc.profile = localGlobal->findProfile(environment.profile.c_str());
        if (targetDesc.profile == SLANG_PROFILE_UNKNOWN) {
            error = "Unknown target profile";
            return false;
        }
        if (!SLANG_SUCCEEDED(localGlobal->createSession(sessionDesc, session.writeRef()))) {
            error = "createSession failed";
            return false;
        }

        std::vector<std::string> observedDeps;
        std::vector<std::string> missingDeps;
        slang::IModule          *module = nullptr;
        {
            ScopedFileBinding fileGuard(fileBinding, activeFiles, &observedDeps, &missingDeps);
            // The session's module cache owns the returned module; a ComPtr would release a cache reference.
            module = session->loadModuleFromSourceString("shader", sourcePath.c_str(), desc.source.c_str(), lastDiagnostics.writeRef());
        }
        if (lastDiagnostics != nullptr) {
            error = static_cast<const char *>(lastDiagnostics->getBufferPointer());
        }
        if (module == nullptr) {
            return false;
        }

        std::vector<ShaderSourceDepHash> depHashes;
        std::vector<std::string>         cleanMissingDeps;
        CollectSlangObservedDeps(activeFiles, observedDeps, missingDeps, depHashes, cleanMissingDeps);

        CachedSlangModule cached;
        cached.target        = desc.target;
        cached.environment   = environment;
        cached.sourcePath    = sourcePath;
        cached.sourceKey     = sourceKey;
        cached.variantHash   = variantHash;
        cached.variants      = variants;
        cached.hasFileSystem = hasFs;
        cached.includeRoots  = includePaths;
        cached.depHashes     = depHashes;
        cached.missingDeps   = cleanMissingDeps;
        cached.fileBinding   = fileBinding;
        cached.session       = session;
        cached.module        = module;
        cached.lastUse       = ++clock;
        if (entries.size() < kMaxCachedModules) {
            entries.push_back(std::move(cached));
        } else {
            const auto victim = std::ranges::min_element(entries, {}, &CachedSlangModule::lastUse);
            *victim           = std::move(cached);
        }

        out.session     = std::move(session);
        out.module      = module;
        out.fileBinding = std::move(fileBinding);
        out.depHashes   = std::move(depHashes);
        out.missingDeps = std::move(cleanMissingDeps);
        return true;
    }

    ScopedSlangWorkerSession::ScopedSlangWorkerSession()
    {
        auto           &pool = GetWorkerPool();
        std::lock_guard lock(pool.mutex);
        if (!pool.idle.empty()) {
            session = std::move(pool.idle.back());
            pool.idle.pop_back();
        } else {
            session = std::make_unique<SlangWorkerSession>();
        }
    }

    ScopedSlangWorkerSession::~ScopedSlangWorkerSession()
    {
        if (!session)
            return;
        auto           &pool = GetWorkerPool();
        std::lock_guard lock(pool.mutex);
        pool.idle.push_back(std::move(session));
    }

    bool LookupSlangBaselineFp(const SlangBaselineKey &key, ShaderFileSystem *activeFiles, uint64_t &outFingerprint)
    {
        auto &cache = GetBaselineCache();
        struct Candidate {
            std::vector<ShaderSourceDepHash> depHashes;
            std::vector<std::string>         missingDeps;
            uint64_t                         fp = 0;
        };
        std::vector<Candidate> matches;
        {
            std::lock_guard lock(cache.mutex);
            for (auto &entry : cache.entries) {
                if (SameBaselineKey(entry.key, key)) {
                    entry.lastUse = ++cache.clock;
                    matches.push_back({entry.depHashes, entry.missingDeps, entry.materialGroup2Fp});
                }
            }
        }
        for (const auto &match : matches) {
            if (ValidateCachedDeps(activeFiles, match.depHashes, match.missingDeps)) {
                outFingerprint = match.fp;
                return true;
            }
        }
        return false;
    }

    void StoreSlangBaselineFp(SlangBaselineKey                 key,
                              std::vector<ShaderSourceDepHash> depHashes,
                              std::vector<std::string>         missingDeps,
                              uint64_t                         materialGroup2Fp)
    {
        auto           &cache = GetBaselineCache();
        std::lock_guard lock(cache.mutex);
        for (auto &entry : cache.entries) {
            if (SameBaselineKey(entry.key, key)) {
                entry.depHashes        = std::move(depHashes);
                entry.missingDeps      = std::move(missingDeps);
                entry.materialGroup2Fp = materialGroup2Fp;
                entry.lastUse          = ++cache.clock;
                return;
            }
        }
        CachedBaselineFp cached;
        cached.key              = std::move(key);
        cached.depHashes        = std::move(depHashes);
        cached.missingDeps      = std::move(missingDeps);
        cached.materialGroup2Fp = materialGroup2Fp;
        cached.lastUse          = ++cache.clock;
        if (cache.entries.size() < BaselineFpCacheState::kMaxEntries) {
            cache.entries.push_back(std::move(cached));
        } else {
            const auto victim = std::ranges::min_element(cache.entries, {}, &CachedBaselineFp::lastUse);
            *victim           = std::move(cached);
        }
    }

} // namespace sky::aurora
