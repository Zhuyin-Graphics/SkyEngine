#include <aurora/shader/ShaderTechnique.h>

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderResolver.h>

#include <algorithm>
#include <array>
#include <optional>
#include <variant>
#include <vector>

namespace sky::aurora {
    namespace {
        RendererError Invalid(std::string message)
        {
            return {.code = RendererErrorCode::INVALID_ARGUMENT, .message = std::move(message)};
        }
        bool Present(const ShaderRef &ref)
        {
            return !ref.relativePath.empty() || !ref.entry.empty();
        }
        std::optional<ShaderTarget> Target(API backend)
        {
            switch (backend) {
            case API::VULKAN: return ShaderTarget::SPIRV;
            case API::DX12: return ShaderTarget::DXIL;
            case API::METAL: return ShaderTarget::MSL;
            default: return {};
            }
        }
        struct Stage {
            ShaderStageFlagBit      kind;
            const ShaderRef        &source;
            ShaderStageArtifactPtr &artifact;
            ShaderVariantSchema     schema;
        };
    } // namespace

    namespace {
        std::variant<RendererError, RenderTechniqueData> CompileShaderTechniqueImpl(ShaderFileSystem                          &files,
                                                                                    API                                        backend,
                                                                                    const ShaderTechnique                     &technique,
                                                                                    ShaderResourceMode                         mode,
                                                                                    IFileSystem                               *products,
                                                                                    const std::shared_ptr<ShaderLocalCache>   &localCache,
                                                                                    const ShaderTechniqueVariant              *resolved,
                                                                                    std::shared_ptr<const ShaderCompilerLease> compiler)
        {
            const auto target = Target(backend);
            if (!target)
                return RendererError{.code = RendererErrorCode::UNSUPPORTED, .message = "Technique backend is unsupported"};
            const bool compute = Present(technique.compute);
            if (compute ? Present(technique.vertex) || Present(technique.fragment) : !Present(technique.vertex) || !Present(technique.fragment))
                return Invalid("Technique requires vertex + fragment or compute exclusively");
            if (mode >= ShaderResourceMode::END)
                return Invalid("Technique shader resource mode is invalid");
            RenderTechniqueData result;
            result.backend = backend;
            const auto resolveMode = mode == ShaderResourceMode::PRODUCTS ? ShaderResolveMode::PRODUCTS : ShaderResolveMode::DEVELOPMENT;
            ShaderResolver resolver(products, nullptr, files, 0, 0, resolveMode, std::move(compiler),
                                    resolveMode == ShaderResolveMode::DEVELOPMENT ? localCache : nullptr);
            Stage               stages[] = {{ShaderStageFlagBit::VS, technique.vertex, result.vertex},
                                            {ShaderStageFlagBit::FS, technique.fragment, result.fragment},
                                            {ShaderStageFlagBit::CS, technique.compute, result.compute}};
            ShaderVariantSchema programSchema;
            std::string         error;
            const auto          pipelineSchema = resolved ? SelectVariantDomain(resolved->schema, true) : ShaderVariantSchema{};
            for (auto &stage : stages) {
                if (!Present(stage.source))
                    continue;
                if (stage.source.relativePath.empty() || stage.source.entry.empty())
                    return Invalid("Technique requires explicit stage paths and entry names");
                uint64_t fingerprint = 0;
                if (!resolver.ResolveSchema(stage.source.relativePath, static_cast<uint32_t>(*target), stage.schema, fingerprint, &error))
                    return Invalid(error);
                if (resolved)
                    stage.schema = MergeVariantSchemas(stage.schema, &pipelineSchema);
                ShaderVariantSchema merged;
                if (!MergeStageVariantSchemas(programSchema, stage.schema, merged, error))
                    return Invalid(error);
                programSchema = std::move(merged);
            }
            ShaderVariantSelection selection;
            if (resolved) {
                ShaderVariant pipeline, local;
                for (const auto &value : resolved->macros.entries) {
                    const auto *entry = programSchema.FindEntry(value.key);
                    if (!entry)
                        return Invalid("Technique selection contains an undeclared key: " + std::string(value.key.GetStr()));
                    if (entry->domain == ShaderVariantDomain::PIPELINE)
                        pipeline.entries.push_back(value);
                    else if (entry->domain == ShaderVariantDomain::SHADER)
                        local.entries.push_back(value);
                }
                if (!ResolveShaderVariant(programSchema, resolved->vertexFeatures, &pipeline, &local, selection, error))
                    return Invalid(error);
                std::vector<ShaderVariantValue> supplied;
                if (!CanonicalShaderVariants(&resolved->macros, programSchema, *target, supplied, &error) || supplied != selection.identity)
                    return Invalid("Technique selection disagrees with its vertex features or normalized values: " + error);
            } else {
                ShaderVariant pipeline, local;
                for (const auto &value : technique.variant.entries) {
                    const auto *entry = programSchema.FindEntry(value.key);
                    if (!entry)
                        return Invalid("Technique variant contains an undeclared key: " + std::string(value.key.GetStr()));
                    if (entry->domain == ShaderVariantDomain::PIPELINE)
                        pipeline.entries.push_back(value);
                    else if (entry->domain == ShaderVariantDomain::SHADER)
                        local.entries.push_back(value);
                    else
                        return Invalid("Technique variant contains an unsupported domain key: " + std::string(value.key.GetStr()));
                }
                if (!ResolveShaderVariant(programSchema, {}, &pipeline, &local, selection, error))
                    return Invalid(error);
            }
            result.variantHash = selection.fingerprint;
            for (const auto &stage : stages)
                if (Present(stage.source)) {
                    result.variantHash = HashMixU64(result.variantHash, HashString(stage.source.relativePath));
                    result.variantHash = HashMixU64(result.variantHash, HashString(stage.source.entry));
                    result.variantHash = HashMixU64(result.variantHash, static_cast<uint32_t>(stage.kind));
                }
            result.selection     = selection.identity;
            result.variantSchema = programSchema;
            for (auto &stage : stages) {
                if (!Present(stage.source))
                    continue;
                ShaderVariant values;
                for (const auto &value : selection.values.entries)
                    if (stage.schema.FindEntry(value.key))
                        values.entries.push_back(value);
                ShaderResolver::Request request;
                request.relativePath = stage.source.relativePath;
                request.entry        = stage.source.entry;
                request.stage        = stage.kind;
                request.target       = static_cast<uint32_t>(*target);
                request.variant      = &values;
                request.schema       = &stage.schema;
                request.variantHash  = selection.fingerprint;
                request.variantDump  = values.ToString();
                ShaderCompileResult compiled;
                if (!resolver.ResolveShader(request, compiled, &error))
                    return Invalid("Technique compile failed: " + error);
                for (const auto &pc : compiled.reflection.pushConstants) {
                    if (!pc.size || (pc.offset % 4u) != 0u || (pc.size % 4u) != 0u || pc.offset > MAX_PUSH_CONSTANT_BYTES ||
                        pc.size > MAX_PUSH_CONSTANT_BYTES - pc.offset) {
                        return Invalid("Technique push constant range exceeds 128 bytes or 4-byte alignment");
                    }
                }
                if (!MergeShaderReflections(compiled.reflection, result.reflection, error) ||
                    !BuildShaderSpecialization(&values, compiled, result.specialization, error))
                    return Invalid(error);
                stage.artifact = std::make_shared<const ShaderStageArtifact>(std::move(compiled));
            }
            return result;
        }
    } // namespace

    std::variant<RendererError, RenderTechniqueData> CompileShaderTechnique(const ShaderResources                     &resources,
                                                                            API                                        backend,
                                                                            const ShaderTechnique                     &technique,
                                                                            const ShaderTechniqueVariant              *resolved,
                                                                            std::shared_ptr<const ShaderCompilerLease> compiler)
    {
        ShaderFileSystem  empty;
        ShaderFileSystem &files      = resources.sources ? *resources.sources : empty;
        const auto        localCache = resources.mode == ShaderResourceMode::DEVELOPMENT
                                           ? (resources.localCache ? resources.localCache : ShaderCacheService::Get().GetDefaultLocalCache())
                                           : std::shared_ptr<ShaderLocalCache>{};
        return CompileShaderTechniqueImpl(files, backend, technique, resources.mode, resources.products.Get(), localCache, resolved,
                                          std::move(compiler));
    }

    std::variant<RendererError, RenderTechniqueData> CompileShaderTechnique(ShaderFileSystem                          &files,
                                                                            API                                        backend,
                                                                            const ShaderTechnique                     &technique,
                                                                            IFileSystem                               *products,
                                                                            const ShaderTechniqueVariant              *resolved,
                                                                            std::shared_ptr<const ShaderCompilerLease> compiler)
    {
        const auto mode       = products != nullptr ? ShaderResourceMode::PRODUCTS : ShaderResourceMode::DEVELOPMENT;
        const auto localCache = mode == ShaderResourceMode::DEVELOPMENT ? ShaderCacheService::Get().GetDefaultLocalCache() : nullptr;
        return CompileShaderTechniqueImpl(files, backend, technique, mode, products, localCache, resolved, std::move(compiler));
    }

    FrameOperationResult PrepareShaderBatch(FrameFeaturePrepareContext       &context,
                                            const ShaderResources            &resources,
                                            std::span<const ShaderBatchEntry> entries)
    {
        bool anyPending         = false;
        bool anyRequiredPending = false;
        for (const auto &entry : entries) {
            if (entry.target == nullptr) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "ShaderBatchEntry target must not be null"};
            }
            if (!entry.target->IsValid()) {
                anyPending = true;
                if (entry.required) {
                    anyRequiredPending = true;
                }
            }
        }
        if (!anyPending) {
            return FrameOperationComplete{};
        }
        if (resources.mode >= ShaderResourceMode::END) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader resource mode is invalid"};
        }
        const bool resourcesReady = (resources.mode == ShaderResourceMode::DEVELOPMENT) ? (resources.sources != nullptr)
                                                                                        : (resources.products.Get() != nullptr);
        if (!resourcesReady) {
            if (anyRequiredPending) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Shader resources are unavailable"};
            }
            return FrameOperationComplete{};
        }

        const API                   backend = context.GetRendererInfo().backend;
        std::vector<ShaderHandle *> newlyCreated;
        newlyCreated.reserve(entries.size());
        const auto rollback = [&]() {
            for (ShaderHandle *slot : newlyCreated) {
                if (slot != nullptr && slot->IsValid()) {
                    (void)context.DestroyShader(*slot);
                    *slot = ShaderHandle{};
                }
            }
        };

        for (const auto &entry : entries) {
            if (entry.target->IsValid()) {
                continue;
            }
            auto compiled = CompileShaderTechnique(resources, backend, entry.technique);
            if (const auto *err = std::get_if<RendererError>(&compiled)) {
                if (entry.required) {
                    rollback();
                    return FrameError{FrameErrorCode::COMPILE_FAILED, err->message};
                }
                *entry.target = ShaderHandle{};
                continue;
            }
            auto created = context.CreateShader(std::get<RenderTechniqueData>(compiled));
            if (const auto *err = std::get_if<FrameError>(&created)) {
                if (entry.required) {
                    rollback();
                    return *err;
                }
                *entry.target = ShaderHandle{};
                continue;
            }
            const auto handle = std::get<ShaderHandle>(created);
            if (!handle.IsValid()) {
                if (entry.required) {
                    rollback();
                    return FrameError{FrameErrorCode::INVALID_STATE, "Renderer returned invalid shader handle"};
                }
                *entry.target = ShaderHandle{};
                continue;
            }
            *entry.target = handle;
            newlyCreated.push_back(entry.target);
        }
        return FrameOperationComplete{};
    }
} // namespace sky::aurora
