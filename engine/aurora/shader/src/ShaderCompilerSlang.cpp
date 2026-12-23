//
// Aurora shader compiler: Slang backend orchestrator (SPIRV / MSL / DXIL).
//

#include <aurora/shader/ShaderCompilerSlang.h>

#include "DxcToolchain.h"
#include "SlangReflectionExtractor.h"
#include "SlangSessionPool.h"
#include "SpirvArtifact.h"

#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderHash.h>
#include <aurora/shader/ShaderVariant.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sky::aurora {

    namespace {
        bool Fail(std::string &error, const std::string &message)
        {
            error = message;
            return false;
        }

        struct BaselineSeedCapture {
            SlangBaselineKey                 key;
            std::vector<ShaderSourceDepHash> depHashes;
            std::vector<std::string>         missingDeps;
            bool                             valid = false;
        };

        bool PrepareTargetEnvironment(const ShaderCompileDesc &desc, ShaderTargetEnvironment &environment, std::string &error)
        {
            environment = desc.environment == ShaderTargetEnvironment{} ? DefaultShaderEnvironment(desc.target) : desc.environment;
            if (environment.target != desc.target || !NormalizeShaderEnvironment(environment, error))
                return Fail(error, "Compile target and requested environment disagree");
            if (environment.minimumVersion != DefaultShaderEnvironment(desc.target, environment.platform).minimumVersion ||
                environment.requiredCapabilities || environment.codeFormat == ShaderCodeFormat::METALLIB)
                return Fail(error, "Unsupported target capability or precompiled code request");
            if (ToSlangTarget(desc.target) == SLANG_TARGET_UNKNOWN || ToSlangStage(desc.stage) == SLANG_STAGE_NONE || desc.entry.empty() ||
                desc.source.empty())
                return Fail(error, "Unsupported shader target, stage, or missing source entry");
            return true;
        }

        bool VerifyBoundVariantSymbols(slang::IModule                          *module,
                                       const std::vector<ShaderVariantBinding> *bindings,
                                       const ShaderVariant                     *variant,
                                       std::string                             &error)
        {
            if (bindings == nullptr) {
                return true;
            }
            for (const auto &binding : *bindings) {
                if (binding.symbol.empty())
                    continue;
                uint32_t expected = binding.defaultValue;
                if (binding.lowering == ShaderVariantLowering::COMPILE && variant != nullptr)
                    for (const auto &value : variant->entries)
                        if (value.key.GetStr() == binding.key)
                            expected = value.value;
                bool verified = false;
                for (auto *child : module->getModuleReflection()->getChildren()) {
                    auto *variable = child->asVariable();
                    if (!variable || !variable->getName() || binding.symbol != variable->getName())
                        continue;
                    Slang::ComPtr<slang::IBlob> value;
                    uint32_t                    bits = 0;
                    if (SLANG_FAILED(variable->getDefaultValueBlob(value.writeRef())) || !value || value->getBufferSize() != sizeof(bits))
                        return Fail(error, "Selected variant cannot be reflected: " + binding.key);
                    std::memcpy(&bits, value->getBufferPointer(), sizeof(bits));
                    verified = bits == expected;
                }
                if (!verified)
                    return Fail(error, "Selected variant is not represented by its source declaration: " + binding.key);
            }
            return true;
        }

        bool ReflectBaselineMaterialFingerprint(const ShaderCompilerSlang               &compiler,
                                                const ShaderCompileDesc                 &desc,
                                                const std::vector<ShaderVariantBinding> *bindings,
                                                uint64_t                                &outFingerprint,
                                                std::string                             &error)
        {
            error.clear();
            auto baselineDesc        = desc;
            baselineDesc.variant     = nullptr;
            baselineDesc.variantHash = 0;

            const auto producer = compiler.GetProducerIdentity(baselineDesc.target);
            if (producer.compiler.empty() || producer.version.empty())
                return Fail(error, "Shader target compiler identity is unavailable; DXIL requires the deployed DXC and DXIL libraries");

            ShaderTargetEnvironment environment;
            if (!PrepareTargetEnvironment(baselineDesc, environment, error))
                return false;
            std::vector<ShaderVariantValue> baselineVariants;
            if (baselineDesc.schema &&
                !CanonicalShaderVariants(nullptr, *baselineDesc.schema, baselineDesc.target, baselineVariants, &error, bindings))
                return false;
            const uint64_t variantHash = HashShaderVariants(baselineVariants);

            const auto sourceSnapshot = baselineDesc.fileSystem != nullptr && baselineDesc.fileSystem->IsBundlePath(baselineDesc.sourcePath)
                                            ? baselineDesc.fileSystem->Snapshot(baselineDesc.sourcePath)
                                            : nullptr;
            ShaderFileSystem        *activeFiles = baselineDesc.fileSystem != nullptr
                                                       ? (sourceSnapshot ? sourceSnapshot.get() : baselineDesc.fileSystem)
                                                       : nullptr;
            std::vector<std::string> includePaths;
            if (activeFiles != nullptr) {
                includePaths = activeFiles->IncludeRoots();
            }

            SlangBaselineKey key;
            key.target        = baselineDesc.target;
            key.environment   = environment;
            key.sourcePath    = baselineDesc.sourcePath.empty() ? std::string("spike.slang") : baselineDesc.sourcePath;
            key.entry         = baselineDesc.entry;
            key.stage         = baselineDesc.stage;
            key.sourceKey     = ComputeSlangSourceKey(baselineDesc.source);
            key.variantHash   = variantHash;
            key.variants      = baselineVariants;
            key.hasFileSystem = activeFiles != nullptr;
            key.includeRoots  = includePaths;

            if (LookupSlangBaselineFp(key, activeFiles, outFingerprint)) {
                return true;
            }

            ScopedSlangWorkerSession    worker;
            Slang::ComPtr<slang::IBlob> lastDiagnostics;
            AcquiredSlangModule         acquired;
            if (!worker.Get().AcquireModule(baselineDesc, environment, baselineVariants, variantHash, activeFiles, includePaths, acquired,
                                            lastDiagnostics, error)) {
                if (error.empty() && lastDiagnostics != nullptr)
                    error = static_cast<const char *>(lastDiagnostics->getBufferPointer());
                return false;
            }

            std::vector<std::string> postObservedDeps;
            std::vector<std::string> postMissingDeps;
            ScopedFileBinding        postGuard(acquired.fileBinding, activeFiles, &postObservedDeps, &postMissingDeps);

            if (!VerifyBoundVariantSymbols(acquired.module, bindings, nullptr, error))
                return false;

            Slang::ComPtr<slang::IEntryPoint> entryPoint;
            if (!SLANG_SUCCEEDED(acquired.module->findAndCheckEntryPoint(baselineDesc.entry.c_str(), ToSlangStage(baselineDesc.stage),
                                                                         entryPoint.writeRef(), lastDiagnostics.writeRef()))) {
                error = lastDiagnostics ? static_cast<const char *>(lastDiagnostics->getBufferPointer()) : "Baseline entry point check failed";
                return false;
            }

            std::array<slang::IComponentType *, 2> components = {acquired.module, entryPoint.get()};
            Slang::ComPtr<slang::IComponentType>   composed;
            if (!SLANG_SUCCEEDED(acquired.session->createCompositeComponentType(components.data(), components.size(), composed.writeRef(),
                                                                                lastDiagnostics.writeRef()))) {
                error = lastDiagnostics ? static_cast<const char *>(lastDiagnostics->getBufferPointer()) : "Baseline compose failed";
                return false;
            }

            Slang::ComPtr<slang::IComponentType> linked;
            if (!SLANG_SUCCEEDED(composed->link(linked.writeRef(), lastDiagnostics.writeRef()))) {
                error = lastDiagnostics ? static_cast<const char *>(lastDiagnostics->getBufferPointer()) : "Baseline link failed";
                return false;
            }

            auto *layout = linked->getLayout(0, lastDiagnostics.writeRef());
            if (!layout || layout->getEntryPointCount() != 1)
                return Fail(error, "Missing or ambiguous target entry reflection");

            ShaderReflection baselineReflection;
            if (!CollectSlangResources(layout, baselineReflection, baselineDesc.target, baselineDesc.stage, nullptr, error, true))
                return false;

            outFingerprint = ComputeMaterialGroup2Fingerprint(baselineReflection);
            CollectSlangObservedDeps(activeFiles, postObservedDeps, postMissingDeps, acquired.depHashes, acquired.missingDeps);
            StoreSlangBaselineFp(std::move(key), std::move(acquired.depHashes), std::move(acquired.missingDeps), outFingerprint);
            return true;
        }

        bool InspectModuleVariants(slang::IModule               *module,
                                   const ShaderCompileDesc      &desc,
                                   Slang::ComPtr<slang::IBlob>  &diagnostics,
                                   ShaderCompileResult          &candidate)
        {
            auto *declarations = module->getModuleReflection();
            auto *moduleLayout = module->getLayout(0, diagnostics.writeRef());
            if (!declarations || !moduleLayout)
                return Fail(candidate.errorInfo, "Variant declaration reflection is unavailable");
            std::set<uint32_t>    nativeIds;
            std::set<std::string> symbols;
            if (desc.schema)
                for (const auto &entry : desc.schema->entries) {
                    ShaderVariantBinding binding{std::string(entry.key.GetStr()),
                                                 std::string(entry.symbol.GetStr()),
                                                 entry.type,
                                                 ShaderVariantLowering::COMPILE,
                                                 0,
                                                 entry.defaultValue};
                    const auto           invalid = [&](const char *reason) {
                        return Fail(candidate.errorInfo, "Variant " + binding.key + " / " + desc.entry + " / " +
                                                             std::to_string(static_cast<uint32_t>(desc.target)) + ": " + reason);
                    };
                    if (binding.symbol.empty()) {
                        candidate.variantBindings.push_back(binding);
                        continue;
                    }
                    if (!symbols.insert(binding.symbol).second || binding.symbol == binding.key)
                        return invalid("source symbol must be unique and distinct from its preprocessor key");
                    slang::VariableReflection *variable = nullptr;
                    for (auto *child : declarations->getChildren()) {
                        auto *declared = child->asVariable();
                        if (declared && declared->getName() && binding.symbol == declared->getName()) {
                            if (variable)
                                return invalid("ambiguous source symbol");
                            variable = declared;
                        }
                    }
                    if (!variable)
                        return invalid("source symbol is not a stable top-level declaration");
                    const auto expectedType = entry.type == ShaderVariantType::BOOL    ? slang::TypeReflection::ScalarType::Bool
                                              : entry.type == ShaderVariantType::INT32 ? slang::TypeReflection::ScalarType::Int32
                                                                                       : slang::TypeReflection::ScalarType::UInt32;
                    if (!variable->getType() || variable->getType()->getKind() != slang::TypeReflection::Kind::Scalar ||
                        variable->getType()->getScalarType() != expectedType)
                        return invalid("source type differs from bool/int32/uint32 logical type");
                    Slang::ComPtr<slang::IBlob> defaultValue;
                    if (SLANG_FAILED(variable->getDefaultValueBlob(defaultValue.writeRef())) || !defaultValue ||
                        defaultValue->getBufferSize() != sizeof(uint32_t))
                        return invalid("source default is missing or cannot be represented");
                    uint32_t bits = 0;
                    std::memcpy(&bits, defaultValue->getBufferPointer(), sizeof(bits));
                    if (bits != entry.defaultValue)
                        return invalid("source default disagrees with logical default");
                    for (unsigned i = 0; i < moduleLayout->getParameterCount(); ++i) {
                        auto *parameter = moduleLayout->getParameterByIndex(i);
                        if (!parameter->getName() || binding.symbol != parameter->getName())
                            continue;
                        if (parameter->getCategory() != slang::ParameterCategory::SpecializationConstant || desc.target == ShaderTarget::DXIL)
                            return invalid("target declaration must be a native constant or an explicit static compile-time value");
                        const auto id = parameter->getOffset(slang::ParameterCategory::SpecializationConstant);
                        if (id > UINT32_MAX || !nativeIds.insert(static_cast<uint32_t>(id)).second)
                            return invalid("native ID is invalid or duplicated within the stage");
                        binding.lowering = ShaderVariantLowering::NATIVE;
                        binding.nativeId = static_cast<uint32_t>(id);
                    }
                    if (!variable->findModifier(slang::Modifier::Const) ||
                        (binding.lowering == ShaderVariantLowering::COMPILE && !variable->findModifier(slang::Modifier::Static)))
                        return invalid("compile-time fallback must be an explicit static const declaration");
                    candidate.variantBindings.push_back(std::move(binding));
                }
            std::sort(candidate.variantBindings.begin(), candidate.variantBindings.end(),
                      [](const auto &a, const auto &b) { return a.key < b.key; });
            return true;
        }
        bool CompileInternal(const ShaderCompilerSlang               &compiler,
                             const ShaderCompileDesc                 &desc,
                             ShaderCompileResult                     &result,
                             const std::vector<ShaderVariantBinding> *bindings,
                             bool                                     inspect,
                             BaselineSeedCapture                     *baselineSeedOut)
        {
            result = {};
            ShaderCompileResult         candidate;
            Slang::ComPtr<slang::IBlob> lastDiagnostics;
            const bool                  success = [&]() {
                if (!InitSlangGlobalSession()) {
                    return false;
                }
                const auto producer = compiler.GetProducerIdentity(desc.target);
                if (producer.compiler.empty() || producer.version.empty())
                    return Fail(candidate.errorInfo, "Shader target compiler identity is unavailable; DXIL requires the deployed DXC and DXIL libraries");

                ShaderTargetEnvironment environment;
                if (!PrepareTargetEnvironment(desc, environment, candidate.errorInfo))
                    return false;

                std::vector<ShaderVariantValue> variants;
                if (desc.schema) {
                    auto          effectiveSchema = *desc.schema;
                    ShaderVariant effectiveValues = desc.variant ? *desc.variant : ShaderVariant{};
                    for (auto &entry : effectiveSchema.entries) {
                        if (inspect && !entry.symbol.Empty()) {
                            std::erase_if(effectiveValues.entries, [&](const auto &v) { return v.key == entry.key; });
                            effectiveValues.entries.push_back({entry.key, entry.defaultValue, entry.type});
                        }
                    }
                    if (!CanonicalShaderVariants(&effectiveValues, effectiveSchema, desc.target, variants, &candidate.errorInfo,
                                                 inspect ? nullptr : bindings))
                        return false;
                } else if (desc.variant) {
                    std::set<std::string> names;
                    for (const auto &entry : desc.variant->entries) {
                        std::string name(entry.key.GetStr());
                        if (name.empty() || !names.insert(name).second)
                            return Fail(candidate.errorInfo, "Duplicate or empty shader macro name");
                        variants.push_back({std::move(name), entry.value, entry.type});
                    }
                    std::sort(variants.begin(), variants.end(), [](const auto &left, const auto &right) { return left.name < right.name; });
                }
                const auto variantHash = HashShaderVariants(variants);
                if (!inspect && desc.variantHash && desc.variantHash != variantHash)
                    return Fail(candidate.errorInfo, "Compile variant fingerprint does not match effective macros");

                const auto sourceSnapshot =
                    desc.fileSystem != nullptr && desc.fileSystem->IsBundlePath(desc.sourcePath) ? desc.fileSystem->Snapshot(desc.sourcePath) : nullptr;
                ShaderFileSystem        *activeFiles = desc.fileSystem != nullptr ? (sourceSnapshot ? sourceSnapshot.get() : desc.fileSystem) : nullptr;
                std::vector<std::string> includePaths;
                if (activeFiles != nullptr) {
                    includePaths = activeFiles->IncludeRoots();
                }

                ScopedSlangWorkerSession worker;
                AcquiredSlangModule      acquired;
                if (!worker.Get().AcquireModule(desc, environment, variants, variantHash, activeFiles, includePaths, acquired, lastDiagnostics,
                                                candidate.errorInfo)) {
                    return false;
                }
                auto                    &diagnostics = lastDiagnostics;
                auto                    &session     = acquired.session;
                slang::IModule          *module      = acquired.module;
                std::vector<std::string> postObservedDeps;
                std::vector<std::string> postMissingDeps;
                ScopedFileBinding        postGuard(acquired.fileBinding, activeFiles, &postObservedDeps, &postMissingDeps);

                if (inspect) {
                    return InspectModuleVariants(module, desc, diagnostics, candidate);
                }
                if (bindings) {
                    candidate.variantBindings = *bindings;
                    if (!VerifyBoundVariantSymbols(module, bindings, desc.variant, candidate.errorInfo))
                        return false;
                }

                Slang::ComPtr<slang::IEntryPoint> entryPoint;
                if (!SLANG_SUCCEEDED(
                        module->findAndCheckEntryPoint(desc.entry.c_str(), ToSlangStage(desc.stage), entryPoint.writeRef(), diagnostics.writeRef()))) {
                    if (diagnostics != nullptr) {
                        candidate.errorInfo = static_cast<const char *>(diagnostics->getBufferPointer());
                    }
                    return false;
                }

                std::array<slang::IComponentType *, 2> components = {module, entryPoint.get()};
                Slang::ComPtr<slang::IComponentType>   composed;
                if (!SLANG_SUCCEEDED(
                        session->createCompositeComponentType(components.data(), components.size(), composed.writeRef(), diagnostics.writeRef()))) {
                    if (diagnostics != nullptr) {
                        candidate.errorInfo = static_cast<const char *>(diagnostics->getBufferPointer());
                    }
                    return false;
                }

                Slang::ComPtr<slang::IComponentType> linked;
                if (!SLANG_SUCCEEDED(composed->link(linked.writeRef(), diagnostics.writeRef()))) {
                    if (diagnostics != nullptr) {
                        candidate.errorInfo = static_cast<const char *>(diagnostics->getBufferPointer());
                    }
                    return false;
                }

                Slang::ComPtr<slang::IBlob> code;
                if (!SLANG_SUCCEEDED(linked->getEntryPointCode(0, 0, code.writeRef(), diagnostics.writeRef()))) {
                    if (diagnostics != nullptr) {
                        candidate.errorInfo = static_cast<const char *>(diagnostics->getBufferPointer());
                    }
                    return false;
                }

                const auto  *bytes = static_cast<const uint8_t *>(code->getBufferPointer());
                const size_t size  = code->getBufferSize();
                if (!bytes || !size || size > 64u * 1024u * 1024u)
                    return Fail(candidate.errorInfo, "Missing or oversized shader payload");
                candidate.data.assign(bytes, bytes + size);

                auto *layout = linked->getLayout(0, diagnostics.writeRef());
                if (!layout || layout->getEntryPointCount() != 1)
                    return Fail(candidate.errorInfo, "Missing or ambiguous target entry reflection");
                auto *entryLayout = layout->getEntryPointByIndex(0);
                if (!entryLayout)
                    return Fail(candidate.errorInfo, "Missing or ambiguous target entry reflection");
                Slang::ComPtr<slang::IMetadata> metadata;
                if (SLANG_FAILED(linked->getEntryPointMetadata(0, 0, metadata.writeRef())) || !metadata)
                    return Fail(candidate.errorInfo, "Target usage metadata is unavailable");

                const std::string_view mslText =
                    desc.target == ShaderTarget::MSL ? std::string_view(reinterpret_cast<const char *>(candidate.data.data()), candidate.data.size())
                                                     : std::string_view{};
                const std::string_view mslEntry =
                    (desc.target == ShaderTarget::MSL && entryLayout->getNameOverride()) ? std::string_view(entryLayout->getNameOverride())
                                                                                         : std::string_view{};
                if (!CollectSlangResources(layout, candidate.reflection, desc.target, desc.stage, metadata.get(), candidate.errorInfo, false, mslText,
                                           mslEntry, true, candidate.data))
                    return false;

                if (desc.stage == ShaderStageFlagBit::VS) {
                    for (uint32_t i = 0; i < entryLayout->getParameterCount(); ++i)
                        if (!ReflectSlangVertexInput(entryLayout->getParameterByIndex(i), 0, candidate.reflection))
                            return Fail(candidate.errorInfo, "Vertex inputs require bounded scalar/vector semantics");
                }
                if (desc.stage == ShaderStageFlagBit::CS) {
                    SlangUInt sizes[3]{};
                    entryLayout->getComputeThreadGroupSize(3, sizes);
                    for (uint32_t i = 0; i < 3; ++i) {
                        if (!sizes[i] || sizes[i] > UINT32_MAX)
                            return Fail(candidate.errorInfo, "Unknown or overflowing compute thread group size");
                        candidate.reflection.threadGroupSize[i] = static_cast<uint32_t>(sizes[i]);
                    }
                }
                if (desc.schema && !CanonicalShaderVariants(desc.variant, *desc.schema, desc.target, candidate.selection, &candidate.errorInfo))
                    return false;

                candidate.identity.sourcePath  = desc.sourcePath.empty() ? "inline.slang" : desc.sourcePath;
                candidate.identity.sourceEntry = desc.entry;
                candidate.identity.stage       = desc.stage;
                if (desc.target == ShaderTarget::SPIRV) {
                    if (!FinalizeSpirvArtifact(candidate.data, desc.stage, candidate.identity.nativeEntry, candidate.errorInfo))
                        return false;
                } else {
                    const char *nativeEntry = entryLayout->getNameOverride();
                    if (!nativeEntry || !*nativeEntry)
                        return Fail(candidate.errorInfo, "Target reflection has no native entry symbol");
                    candidate.identity.nativeEntry = nativeEntry;
                }
                candidate.identity.sourceHash  = desc.sourceHash ? desc.sourceHash : HashString(desc.source);
                candidate.identity.variantHash = variantHash;
                candidate.identity.layoutFp    = desc.layoutFp;
                candidate.identity.schemaFp    = desc.schemaFp;
                candidate.identity.environment = environment;
                candidate.identity.producer    = producer;
                candidate.identity.variants    = variants;
                if (!SealShaderArtifact(candidate, candidate.errorInfo))
                    return false;

                CollectSlangObservedDeps(activeFiles, postObservedDeps, postMissingDeps, acquired.depHashes, acquired.missingDeps);

                if (baselineSeedOut != nullptr) {
                    baselineSeedOut->key.target        = desc.target;
                    baselineSeedOut->key.environment   = std::move(environment);
                    baselineSeedOut->key.sourcePath    = desc.sourcePath.empty() ? std::string("spike.slang") : desc.sourcePath;
                    baselineSeedOut->key.entry         = desc.entry;
                    baselineSeedOut->key.stage         = desc.stage;
                    baselineSeedOut->key.sourceKey     = ComputeSlangSourceKey(desc.source);
                    baselineSeedOut->key.variantHash   = variantHash;
                    baselineSeedOut->key.variants      = std::move(variants);
                    baselineSeedOut->key.hasFileSystem = activeFiles != nullptr;
                    baselineSeedOut->key.includeRoots  = std::move(includePaths);
                    baselineSeedOut->depHashes         = acquired.depHashes;
                    baselineSeedOut->missingDeps       = std::move(acquired.missingDeps);
                    baselineSeedOut->valid             = true;
                }

                candidate.depHashes = std::move(acquired.depHashes);
                return true;
            }();
            if (!success) {
                if (candidate.errorInfo.empty() && lastDiagnostics != nullptr)
                    candidate.errorInfo = static_cast<const char *>(lastDiagnostics->getBufferPointer());
                result.errorInfo = candidate.errorInfo.empty() ? "Slang compilation failed" : std::move(candidate.errorInfo);
                return false;
            }
            result = std::move(candidate);
            return true;
        }
    } // namespace

    bool ShaderCompilerSlang::InitGlobalSession()
    {
        return InitSlangGlobalSession();
    }

    bool ShaderCompilerSlang::InspectVariants(const ShaderCompileDesc &desc, std::vector<ShaderVariantBinding> &bindings, std::string &error)
    {
        if (desc.schema && std::ranges::all_of(desc.schema->entries, [](const auto &entry) { return entry.symbol.Empty(); })) {
            if (!InitGlobalSession()) {
                error = "createGlobalSession failed";
                return false;
            }
            const auto producer = GetProducerIdentity(desc.target);
            if (producer.compiler.empty() || producer.version.empty())
                return Fail(error, "Shader target compiler identity is unavailable; DXIL requires the deployed DXC and DXIL libraries");
            ShaderTargetEnvironment environment;
            if (!PrepareTargetEnvironment(desc, environment, error))
                return false;
            std::vector<ShaderVariantValue> variants;
            if (!CanonicalShaderVariants(desc.variant, *desc.schema, desc.target, variants, &error, nullptr))
                return false;
            std::vector<ShaderVariantBinding> resolved;
            resolved.reserve(desc.schema->entries.size());
            for (const auto &entry : desc.schema->entries) {
                resolved.push_back({std::string(entry.key.GetStr()), {}, entry.type, ShaderVariantLowering::COMPILE, 0, entry.defaultValue});
            }
            std::sort(resolved.begin(), resolved.end(), [](const auto &a, const auto &b) { return a.key < b.key; });
            bindings = std::move(resolved);
            return true;
        }
        ShaderCompileResult inspected;
        if (!CompileImpl(desc, inspected, nullptr, true)) {
            error = inspected.errorInfo;
            return false;
        }
        bindings = std::move(inspected.variantBindings);
        return true;
    }

    bool ShaderCompilerSlang::Compile(const ShaderCompileDesc &desc, ShaderCompileResult &result)
    {
        result = {};
        std::vector<ShaderVariantBinding> bindings;
        if (desc.preinspectedBindings != nullptr) {
            bindings = *desc.preinspectedBindings;
        } else if (desc.schema && !desc.schema->entries.empty() && !InspectVariants(desc, bindings, result.errorInfo)) {
            return false;
        }

        bool probe = false;
        if (desc.schema && desc.variant) {
            for (const auto &value : desc.variant->entries) {
                const auto *entry   = desc.schema->FindEntry(value.key);
                const auto  mapping = std::ranges::find(bindings, value.key.GetStr(), &ShaderVariantBinding::key);
                probe               = probe || (entry && value.value != entry->defaultValue &&
                                  (mapping == bindings.end() || mapping->lowering == ShaderVariantLowering::COMPILE));
            }
        }

        BaselineSeedCapture seed;
        BaselineSeedCapture *seedTarget = (desc.schema != nullptr && !probe) ? &seed : nullptr;

        ShaderCompileResult candidate;
        if (!CompileInternal(*this, desc, candidate, &bindings, false, seedTarget)) {
            result.errorInfo = std::move(candidate.errorInfo);
            return false;
        }

        const auto materialBufferCount = std::ranges::count_if(candidate.reflection.declarations, [](const auto &resource) {
            return resource.set == 2 &&
                   (resource.type == ShaderResourceType::UNIFORM_BUFFER || resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC);
        });
        if (materialBufferCount > 1) {
            result.errorInfo = "Material Group 2 permits at most one logical cbuffer";
            return false;
        }

        if (probe) {
            uint64_t    baselineFp = 0;
            std::string baselineError;
            if (!ReflectBaselineMaterialFingerprint(*this, desc, &bindings, baselineFp, baselineError)) {
                result.errorInfo = "Variant baseline declarations are invalid: " + baselineError;
                return false;
            }
            if (ComputeMaterialGroup2Fingerprint(candidate.reflection) != baselineFp) {
                result.errorInfo = "Material Group 2 declarations or ABI change with the selected variant; keep declarations stable";
                return false;
            }
        } else if (seed.valid) {
            // Seed baseline fingerprint from valid default-variant compiles to skip redundant re-reflection.
            StoreSlangBaselineFp(std::move(seed.key), std::move(seed.depHashes), std::move(seed.missingDeps),
                                 ComputeMaterialGroup2Fingerprint(candidate.reflection));
        }

        result = std::move(candidate);
        return true;
    }

    bool ShaderCompilerSlang::CompileImpl(const ShaderCompileDesc                 &desc,
                                          ShaderCompileResult                     &result,
                                          const std::vector<ShaderVariantBinding> *bindings,
                                          bool                                     inspect)
    {
        return CompileInternal(*this, desc, result, bindings, inspect, nullptr);
    }

    ShaderProducerIdentity ShaderCompilerSlang::GetProducerIdentity() const
    {
        return GetProducerIdentity(ShaderTarget::SPIRV);
    }

    ShaderProducerIdentity ShaderCompilerSlang::GetProducerIdentity(ShaderTarget target) const
    {
        if (!InitGlobalSession())
            return {};
        if (ToSlangTarget(target) == SLANG_TARGET_UNKNOWN)
            return {};
        uint64_t    dxcFingerprint = 0;
        const char *version        = nullptr;
        {
            std::lock_guard globalLock(GetSlangGlobalSessionMutex());
            auto           *globalSession = GetSlangGlobalSession();
            if (!globalSession)
                return {};
            if (target == ShaderTarget::DXIL && !EnsureDxcLibrariesPinned(globalSession, dxcFingerprint))
                return {};
            version = globalSession->getBuildTagString();
        }
        ShaderProducerIdentity identity;
        identity.compiler       = "Slang";
        identity.version        = version ? version : "";
        identity.adapterVersion = 3;
        identity.configuration  = HashString(
            "AuroraResource-v1;AuroraField-v1;single-target;direct-arguments;exact-metadata;native-mat4-stride;line-none;typed-variant-symbol-v1");
        if (target == ShaderTarget::SPIRV)
            identity.configuration = HashMixU64(identity.configuration, HashString("spirv-source-omitted-v1"));
        if (target == ShaderTarget::DXIL)
            identity.configuration = HashMixU64(identity.configuration, dxcFingerprint);
        return identity;
    }

    bool ShaderCompilerSlang::ReflectBlocks(const std::string &source, ShaderTarget target, ShaderReflection &reflection, std::string &error)
    {
        reflection = {};
        error.clear();
        if (!InitGlobalSession())
            return Fail(error, "createGlobalSession failed");
        const auto  slangTarget = ToSlangTarget(target);
        const char *profile     = SlangTargetProfile(target);
        if (slangTarget == SLANG_TARGET_UNKNOWN || !profile)
            return Fail(error, "Unsupported Slang target");
        if (target == ShaderTarget::DXIL) {
            uint64_t        dxcFingerprint = 0;
            std::lock_guard globalLock(GetSlangGlobalSessionMutex());
            auto           *globalSession = GetSlangGlobalSession();
            if (!globalSession || !EnsureDxcLibrariesPinned(globalSession, dxcFingerprint))
                return Fail(error, "DXIL reflection requires deployed DXC and DXIL libraries");
        }
        slang::TargetDesc targetDesc{};
        targetDesc.format = slangTarget;
        slang::SessionDesc sessionDesc{};
        sessionDesc.targets                 = &targetDesc;
        sessionDesc.targetCount             = 1;
        sessionDesc.defaultMatrixLayoutMode = SLANG_MATRIX_LAYOUT_COLUMN_MAJOR;
        const std::array<slang::PreprocessorMacroDesc, 3> macros{{
            {"AURORA_TARGET_SPIRV", target == ShaderTarget::SPIRV ? "1" : "0"},
            {"AURORA_TARGET_MSL", target == ShaderTarget::MSL ? "1" : "0"},
            {"AURORA_TARGET_DXIL", target == ShaderTarget::DXIL ? "1" : "0"},
        }};
        sessionDesc.preprocessorMacros     = macros.data();
        sessionDesc.preprocessorMacroCount = macros.size();
        ScopedSlangWorkerSession worker;
        slang::IGlobalSession   *localGlobal = worker.Get().EnsureGlobalSession(error);
        if (localGlobal == nullptr) {
            return false;
        }
        if (target == ShaderTarget::DXIL && !ConfigureWorkerDxcPath(localGlobal)) {
            return Fail(error, "Failed to configure pinned DXC path for worker session");
        }
        Slang::ComPtr<slang::ISession> session;
        targetDesc.profile = localGlobal->findProfile(profile);
        if (SLANG_FAILED(localGlobal->createSession(sessionDesc, session.writeRef())))
            return Fail(error, "createSession failed");
        Slang::ComPtr<slang::IBlob> diagnostics;
        // Borrowed from the session module cache; valid for the lifetime of session.
        slang::IModule *module = session->loadModuleFromSourceString("declarations", "declarations.slang", source.c_str(), diagnostics.writeRef());
        if (!module) {
            error = diagnostics ? static_cast<const char *>(diagnostics->getBufferPointer()) : "Declaration module load failed";
            return false;
        }
        Slang::ComPtr<slang::IComponentType> linked;
        if (SLANG_FAILED(module->link(linked.writeRef(), diagnostics.writeRef()))) {
            error = diagnostics ? static_cast<const char *>(diagnostics->getBufferPointer()) : "Declaration link failed";
            return false;
        }
        auto            *layout = linked->getLayout(0, diagnostics.writeRef());
        ShaderReflection candidate;
        if (!layout || !CollectSlangResources(layout, candidate, target, ShaderStageFlagBit::VS, nullptr, error))
            return error.empty() ? Fail(error, "Declaration layout is unavailable") : false;
        reflection = std::move(candidate);
        return true;
    }

} // namespace sky::aurora
