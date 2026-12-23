#include "SceneAssetSourceImpl.h"

#include <aurora/pipeline/SceneMaterialContract.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderCompanion.h>
#include <aurora/shader/ShaderHash.h>
#include <aurora/shader/ShaderResolver.h>
#include <aurora/shader/ShaderVariantAssembler.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

namespace sky::aurora::detail {

    SceneMaterialResult SceneAssetSource::ResolveMaterialData(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal)
    {
        if (!id || !info.deviceEpoch)
            return InvalidSceneAsset("Scene material requires an explicit asset and live device epoch");
        const auto key = std::tuple{id, info.backend, info.deviceEpoch, vertexMask.mask, skeletal};
        if (const auto found = materialCache.find(key); found != materialCache.end()) {
            found->second.used = Touch();
            return found->second.value;
        }
        if (limits.maxResourceEntries != 0 && materialCache.size() >= limits.maxResourceEntries)
            EvictLeastUsed(materialCache);
        const MaterialAssetData *material = nullptr;
        AssetPtr                 loaded;
        MaterialAssetData        instanceMaterial;
        std::set<std::string>    instanceOverrides;
        loaded = Load(id);
        if (!loaded || loaded->GetStatus() == AssetBase::Status::FAILED)
            return LoadFailure(id, "Scene material asset is missing or failed");
        if (!loaded->IsLoaded())
            return {};
        if (loaded->GetUuid() != id)
            return InvalidSceneAsset("Scene material loader returned a different asset identity");
        if (loaded->GetType() == AssetTraits<Material>::ASSET_TYPE) {
            material = &std::static_pointer_cast<Asset<Material>>(loaded)->Data();
        } else if (loaded->GetType() == AssetTraits<MaterialInstance>::ASSET_TYPE) {
            const auto &instance = std::static_pointer_cast<Asset<MaterialInstance>>(loaded)->Data();
            if (instance.version != MaterialInstanceAssetData::CURRENT_VERSION || !instance.material)
                return InvalidSceneAsset("Scene material instance has an incompatible version or missing parent");
            const auto parent = Load(instance.material);
            if (!parent || !(parent->GetType() == AssetTraits<Material>::ASSET_TYPE) || parent->GetStatus() == AssetBase::Status::FAILED)
                return LoadFailure(instance.material, "Scene material instance parent is missing or invalid");
            if (!parent->IsLoaded())
                return {};
            if (parent->GetUuid() != instance.material)
                return InvalidSceneAsset("Scene material parent loader returned a different asset identity");
            materialParents[id] = instance.material;
            instanceMaterial    = std::static_pointer_cast<Asset<Material>>(parent)->Data();
            std::set<std::string> overrides;
            for (const auto &value : instance.valueOverrides) {
                const auto property = std::ranges::find(instanceMaterial.properties, value.name, &MaterialPropertyData::name);
                if (property == instanceMaterial.properties.end() || !overrides.insert(value.name).second || property->type != value.type ||
                    !MaterialPropertyValueMatches(value.type, value.value) || IsTextureProperty(value.type))
                    return InvalidSceneAsset("Material instance value override has an unknown name or incompatible semantic type");
                property->value = value.value;
            }
            for (const auto &texture : instance.textureOverrides) {
                const auto property = std::ranges::find(instanceMaterial.properties, texture.name, &MaterialPropertyData::name);
                if (property == instanceMaterial.properties.end() || !overrides.insert(texture.name).second || !IsTextureProperty(property->type))
                    return InvalidSceneAsset("Material instance texture override has an unknown name or incompatible semantic type");
                property->value = texture.texture;
            }
            instanceOverrides = std::move(overrides);
            material          = &instanceMaterial;
        } else {
            return InvalidSceneAsset("Scene material asset type mismatch");
        }
        auto result  = std::make_shared<SceneMaterialResources>();
        bool pending = false;
        auto ready   = MaterialPayload(id, material, info, skeletal, vertexMask, result->dependencies, pending);
        if (pending)
            return {};
        if (const auto *error = std::get_if<RendererError>(&ready)) {
            return *error;
        }
        auto payload = std::move(std::get<RenderResourcePayload>(ready));
        for (const auto &keyEntry : payload.material->schema.keys)
            if (keyEntry.kind == MaterialKeyKind::OPTION && instanceOverrides.contains(keyEntry.name))
                return InvalidSceneAsset("MaterialInstance cannot override a static Shader option: " + keyEntry.name);
        result->material = std::move(payload);
        result->surface  = capabilities && capabilities->resolve ? capabilities->resolve(id, *material, loadedRevision) : SceneSurfaceFacts{};
        const auto opaque = std::find_if(material->techniques.begin(), material->techniques.end(),
                                         [](const auto &technique) { return technique.tag == "opaque"; });
        if (opaque == material->techniques.end() || !opaque->renderState.depthStencil.depthTest || !opaque->renderState.depthStencil.depthWrite ||
            (opaque->renderState.depthStencil.compareOp != CompareOp::LESS &&
             opaque->renderState.depthStencil.compareOp != CompareOp::LESS_OR_EQUAL) ||
            std::any_of(opaque->renderState.blendStates.begin(), opaque->renderState.blendStates.end(),
                        [](const auto &blend) { return bool(blend.blendEn); }) ||
            result->surface.cull != SceneSurfaceCull::NONE)
            result->surface = {};
        uint64_t                                        bytes = 0;
        std::unordered_set<const ShaderStageArtifact *> artifacts;
        if (!ReservePayload(result->material, bytes, artifacts))
            return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Scene asset CPU byte budget exceeded"};
        if (Revision() != loadedRevision)
            return {};
        cachedBytes += bytes;
        chargedArtifacts = std::move(artifacts);
        materialCache.emplace(key, CacheEntry<SceneMaterialResources>{result, Touch()});
        return std::shared_ptr<const SceneMaterialResources>(std::move(result));
    }

    std::variant<RendererError, ShaderDataValue> SceneAssetSource::TypedProperty(const MaterialPropertyData &property)
    {
        return std::visit(
            [&](const auto &value) -> std::variant<RendererError, ShaderDataValue> {
                using T = std::decay_t<decltype(value)>;
                if constexpr (ShaderDataTypeOf<T>() == ShaderDataType::UNKNOWN) {
                    return RendererError{.code    = RendererErrorCode::UNSUPPORTED,
                                         .message = "Material property type is not supported for shader data"};
                } else {
                    auto        data = MakeShaderData(value);
                    std::string error;
                    if (!ValidateShaderData(data, error))
                        return InvalidSceneAsset(std::move(error));
                    if constexpr (!std::is_integral_v<T>) {
                        for (size_t i = 0; i < data.bytes.size(); i += sizeof(float)) {
                            float component;
                            std::memcpy(&component, data.bytes.data() + i, sizeof(component));
                            if (!std::isfinite(component))
                                return InvalidSceneAsset("Material shader data must be finite");
                        }
                    }
                    return data;
                }
            },
            property.value);
    }

    std::optional<ShaderTarget> SceneAssetSource::Target(API backend)
    {
        switch (backend) {
        case API::VULKAN: return ShaderTarget::SPIRV;
        case API::DX12: return ShaderTarget::DXIL;
        case API::METAL: return ShaderTarget::MSL;
        default: return {};
        }
    }

    const GlobalVariantLayout &SceneAssetSource::PipelineLayout()
    {
        if (!pipelineLayoutReady) {
            pipelineLayoutReady = (shaders.mode == ShaderResourceMode::PRODUCTS && shaders.products)
                                      ? pipelineLayout.LoadPublished(*shaders.products, &pipelineError)
                                      : pipelineLayout.Load(*shaders.sources, "aurora/config/pipeline_variants.json", &pipelineError);
        }
        return pipelineLayout;
    }

    std::variant<RendererError, ShaderTechniqueVariant>
    SceneAssetSource::ResolveTechniqueVariant(const ShaderTechnique                &technique,
                                              API                                   backend,
                                              VertexSemanticMask                    mask,
                                              const ShaderVariant                  &pipelineValues,
                                              std::span<const MaterialPropertyData> properties)
    {
        const auto target = Target(backend);
        if (!target) {
            return RendererError{.code = RendererErrorCode::UNSUPPORTED, .message = "Technique backend is unsupported"};
        }
        const auto          resolveMode = shaders.mode == ShaderResourceMode::PRODUCTS ? ShaderResolveMode::PRODUCTS : ShaderResolveMode::DEVELOPMENT;
        ShaderResolver      resolver(shaders.products.Get(), nullptr, *shaders.sources, 0, 0, resolveMode, {},
                                resolveMode == ShaderResolveMode::DEVELOPMENT ? shaders.localCache : nullptr);
        ShaderVariantSchema schema;
        uint64_t            schemaFp = 0;
        std::string         error;
        if (!resolver.ResolveSchema(technique.vertex.relativePath, static_cast<uint32_t>(*target), schema, schemaFp, &error)) {
            return InvalidSceneAsset(error);
        }
        schema = SelectVariantDomain(schema, false);
        ShaderVariantSchema fragment;
        if (!resolver.ResolveSchema(technique.fragment.relativePath, static_cast<uint32_t>(*target), fragment, schemaFp, &error))
            return InvalidSceneAsset(error);
        if (!MergeStageVariantSchemas(schema, SelectVariantDomain(fragment, false), schema, error))
            return InvalidSceneAsset(error);
        ShaderVariant localValues = technique.variant;
        if (!AppendMaterialShaderOptions(schema, properties, localValues, error))
            return InvalidSceneAsset(error);
        ShaderVariantInputs inputs;
        inputs.global         = &PipelineLayout();
        inputs.schema         = &schema;
        inputs.vertexMask     = mask;
        inputs.pipelineValues = &pipelineValues;
        inputs.shaderValues   = &localValues;
        ShaderVariantInfo info;
        if (!BuildShaderVariant(inputs, info, &error)) {
            return InvalidSceneAsset(error);
        }
        ShaderTechniqueVariant result;
        result.macros         = std::move(info.values);
        result.vertexFeatures = inputs.vertexMask;
        result.variantHash    = info.variantHash;
        result.dump           = result.macros.ToString();
        result.schema         = MergeVariantSchemas(schema, &PipelineLayout().schema);
        return result;
    }

    uint64_t SceneAssetSource::LayoutFingerprint(const ShaderReflection &reflection, uint64_t seed)
    {
        auto mix = [](uint64_t hash, uint64_t value) {
            hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
            return hash;
        };
        for (const auto &input : reflection.vertexInputs) {
            uint64_t value =
                static_cast<uint64_t>(input.location) << 32 | static_cast<uint64_t>(input.components) << 8 | static_cast<uint64_t>(input.scalarType);
            for (const unsigned char c : input.semantic) {
                value = mix(value, c);
            }
            seed = mix(seed, value);
        }
        for (const auto &resource : reflection.resources) {
            seed = mix(seed, static_cast<uint64_t>(resource.type) << 48 | static_cast<uint64_t>(resource.set) << 32 |
                                 static_cast<uint64_t>(resource.binding));
        }
        return seed;
    }

    std::optional<RendererError> SceneAssetSource::BindMaterialParameters(std::span<const MaterialPropertyData>                      properties,
                                                                          const ShaderParameterTable                                &table,
                                                                          RenderMaterialTechnique                                   &technique,
                                                                          RendererInfo                                               info,
                                                                          std::vector<std::shared_ptr<const RenderResourcePayload>> &images,
                                                                          bool                                                      &pending)
    {
        auto &program = technique.program;
        program.parameterAliases.clear();
        technique.parameters.set = GetSceneMaterialResourceSet();
        std::string error;
        for (const auto &propertyValue : properties) {
            const auto           *property = &propertyValue;
            const Name            name(property->name.c_str());
            ShaderParameterHandle handle;
            const auto            status = table.Resolve(name, GetSceneMaterialResourceSet(), handle);
            if (status == ShaderParameterLookup::UNKNOWN)
                continue;
            if (status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE)
                return InvalidSceneAsset("Material key is ambiguous or stale: " + property->name);
            const ShaderParameterEntry *entry = nullptr;
            table.Resolve(handle, entry);
            if (!entry)
                return InvalidSceneAsset("Material parameter table entry is unavailable");
            const auto declaration = std::ranges::find_if(program.reflection.declarations, [&](const auto &resource) {
                return resource.set == entry->set && resource.binding == entry->binding;
            });
            if (declaration == program.reflection.declarations.end())
                return InvalidSceneAsset("Material parameter has no logical declaration");
            if (property->type == MaterialPropertyType::SAMPLER) {
                const auto *sampler = std::get_if<Sampler::Descriptor>(&property->value);
                if (!sampler || entry->kind != ShaderParameterKind::RESOURCE || entry->resourceType != ShaderResourceType::SAMPLER ||
                    declaration->count != 1 || declaration->descriptorArray || declaration->sampler != ShaderSamplerType::REGULAR)
                    return InvalidSceneAsset("Material sampler alias has an incompatible target");
                technique.parameters.samplers.push_back({name, *sampler});
            } else if (IsTextureProperty(property->type)) {
                if (property->type != MaterialPropertyType::TEXTURE2D || entry->kind != ShaderParameterKind::RESOURCE ||
                    entry->resourceType != ShaderResourceType::SAMPLED_IMAGE || declaration->count != 1 || declaration->descriptorArray ||
                    declaration->texture.dimension != ShaderTextureDimension::D2 || declaration->texture.arrayed ||
                    declaration->texture.multisampled || declaration->texture.scalarType != ShaderScalarType::FLOAT ||
                    declaration->texture.components != 4)
                    return RendererError{.code    = RendererErrorCode::UNSUPPORTED,
                                         .message = "Material images currently require ordinary 2D sampled textures"};
                const bool required = std::ranges::any_of(technique.variants, [&](const auto &variant) {
                    return std::ranges::any_of(variant.program.reflection.resources, [&](const auto &resource) {
                        return resource.set == entry->set && resource.binding == entry->binding;
                    });
                });
                const auto *id = std::get_if<Uuid>(&property->value);
                if (!id)
                    return InvalidSceneAsset("Material texture value has the wrong type");
                if (!required)
                    continue;
                if (!*id)
                    return InvalidSceneAsset("Active material texture asset is missing");
                const auto resolved = ResolveImage(*id, info, SceneImageUsage::MATERIAL);
                if (const auto *resolveError = std::get_if<RendererError>(&resolved))
                    return *resolveError;
                const auto *ready = std::get_if<std::shared_ptr<const RenderResourcePayload>>(&resolved);
                if (!ready || !*ready) {
                    pending = true;
                    return {};
                }
                technique.parameters.images.push_back({name, (*ready)->resource});
                if (std::none_of(images.begin(), images.end(), [&](const auto &existing) { return existing == *ready; }))
                    images.push_back(*ready);
            } else {
                auto value = TypedProperty(*property);
                if (const auto *failure = std::get_if<RendererError>(&value))
                    return *failure;
                auto &data = std::get<ShaderDataValue>(value);
                if (entry->kind != ShaderParameterKind::FIELD || entry->dataType != data.type || entry->arrayCount != data.count)
                    return InvalidSceneAsset("Material data alias has an incompatible semantic type or array count");
                technique.parameters.values.push_back({name, std::move(data)});
            }
        }
        if (!ValidateRenderMaterialParameters(program, technique.parameters, info.deviceEpoch, error))
            return InvalidSceneAsset(std::move(error));
        return {};
    }

    std::optional<SceneAssetSource::CompiledProgram>
    SceneAssetSource::PollProgram(API backend, const ShaderTechnique &technique, const ShaderTechniqueVariant &variant)
    {
        if (!compilerPool)
            return CompileShaderTechnique(shaders, backend, technique, &variant);

        const ProgramKey key{backend,
                             technique.vertex.relativePath,
                             technique.vertex.entry,
                             technique.fragment.relativePath,
                             technique.fragment.entry,
                             variant.vertexFeatures.mask,
                             variant.dump};
        if (const auto it = programs.find(key); it != programs.end()) {
            if (it->second->ready.load(std::memory_order_acquire))
                return it->second->result;
            return {};
        }
        if (programs.size() >= MAX_SCENE_PROGRAM_ENTRIES)
            return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Scene material program cache capacity exceeded"};
        const bool productsOnly = shaders.mode == ShaderResourceMode::PRODUCTS;
        const auto compiler     = productsOnly ? nullptr : ShaderCompilerFactory::Get().Acquire();
        if (!productsOnly && !compiler)
            return InvalidSceneAsset("Asynchronous scene materials require an owned shader compiler");
        const std::array roots{technique.vertex.relativePath, technique.fragment.relativePath};
        ShaderResources  workerShaders = shaders;
        workerShaders.sources          = shaders.sources->SnapshotProgram(roots);
        auto job                       = std::make_shared<ProgramJob>();
        auto input = std::make_shared<ProgramInput>(ProgramInput{std::move(workerShaders), compiler, backend, technique, variant, job});
        programs.emplace(key, job);
        compilerPool->Schedule([input = std::move(input)](ThreadContext &) {
            // Invalidation drops queued results; a running worker owns all its compile inputs.
            if (const auto destination = input->destination.lock()) {
                destination->result =
                    CompileShaderTechnique(input->shaders, input->backend, input->technique, &input->variant, input->compiler);
                destination->ready.store(true, std::memory_order_release);
            }
        });
        return {};
    }

    std::variant<RendererError, RenderResourcePayload>
    SceneAssetSource::MaterialPayload(const Uuid                                                &id,
                                      const MaterialAssetData                                   *data,
                                      RendererInfo                                               info,
                                      bool                                                       skeletal,
                                      VertexSemanticMask                                         vertexMask,
                                      std::vector<std::shared_ptr<const RenderResourcePayload>> &images,
                                      bool                                                      &pending)
    {
        if (!data)
            return InvalidSceneAsset("Material asset data is unavailable");
        std::string validation;
        if (!ValidateMaterialAssetData(*data, validation))
            return InvalidSceneAsset(std::move(validation));
        RenderResourcePayload result;
        result.format     = Name("runtime-material");
        auto    &material = result.material.emplace();
        uint64_t layoutFp = HashMixU64(0xcbf29ce484222325ull, vertexMask.mask);
        PipelineLayout();
        if (!pipelineLayoutReady)
            return InvalidSceneAsset(pipelineError);
        const auto pipelineVariants = ScenePipelineRequests(PipelineLayout().schema);
        if (pipelineVariants.empty()) {
            return RendererError{.code = RendererErrorCode::UNSUPPORTED, .message = "Pipeline variant space exceeds the supported budget"};
        }
        for (const auto &authored : data->techniques) {
            RenderMaterialTechnique technique;
            technique.tag = Name(authored.tag.c_str());
            for (const auto &pipelineValues : pipelineVariants) {
                const auto variant = ResolveTechniqueVariant(authored.program, info.backend, vertexMask, pipelineValues, data->properties);
                if (const auto *error = std::get_if<RendererError>(&variant)) {
                    return *error;
                }
                const auto &resolved = std::get<ShaderTechniqueVariant>(variant);
                auto        compiled = PollProgram(info.backend, authored.program, resolved);
                if (!compiled) {
                    pending = true;
                    return RenderResourcePayload{};
                }
                if (const auto *error = std::get_if<RendererError>(&*compiled)) {
                    return *error;
                }
                auto program = std::get<RenderTechniqueData>(std::move(*compiled));
                if (!MatchesSceneSkinningPalette(program.reflection, skeletal)) {
                    return RendererError{RendererErrorCode::UNSUPPORTED,
                                         "Material technique does not match the component SkinningBatch palette contract: " + authored.tag};
                }
                if (!MatchesSceneInstanceBuffer(program.reflection, vertexMask.Test(VertexSemantic::INSTANCE))) {
                    return RendererError{RendererErrorCode::UNSUPPORTED,
                                         "Material technique does not match the component InstanceBatch buffer contract: " + authored.tag};
                }
                const auto &state     = authored.renderState;
                const auto &raster    = state.rasterState;
                const bool  validCull = raster.cullMode == CullModeFlagBits::NONE || raster.cullMode == CullModeFlagBits::BACK ||
                                        raster.cullMode == CullModeFlagBits::FRONT;
                if (state.alphaToCoverage || state.depthStencil.stencilTest || state.depthStencil.minDepth != 0 ||
                    state.depthStencil.maxDepth != 1 || raster.depthClampEnable || raster.rasterizerDiscardEnable || raster.depthBiasEnable ||
                    raster.depthClipEnable || raster.lineWidth != 1 || !validCull || raster.polygonMode != PolygonMode::FILL) {
                    return RendererError{.code    = RendererErrorCode::UNSUPPORTED,
                                         .message = "Scene material raster/stencil state is unsupported"};
                }
                program.cullMode = raster.cullMode;
                program.depth    = {.test    = bool(state.depthStencil.depthTest),
                                    .write   = bool(state.depthStencil.depthWrite),
                                    .compare = state.depthStencil.compareOp};
                if (state.blendStates.size() > 1) {
                    return RendererError{.code = RendererErrorCode::UNSUPPORTED, .message = "Scene material has multiple blend targets"};
                }
                if (!state.blendStates.empty()) {
                    program.blend = state.blendStates.front();
                }
                ShaderVariant pipeline;
                for (const auto &entry : resolved.macros.entries)
                    if (const auto *definition = PipelineLayout().schema.FindEntry(entry.key);
                        definition && entry.value != definition->defaultValue)
                        pipeline.entries.push_back(entry);
                technique.variants.push_back(
                    {.program = std::move(program), .pipeline = std::move(pipeline), .skinned = skeletal, .vertexMask = vertexMask.mask});
            }
            technique.program = technique.variants.front().program;
            MaterialSchema generated;
            if (!BuildMaterialSchema(technique.program.reflection, technique.program.variantSchema, generated, validation) ||
                !MergeMaterialSchemas(generated, material.schema, validation))
                return InvalidSceneAsset(validation);
            for (auto &variant : technique.variants) {
                if (RenderMaterialInterfaceFingerprint(variant.program, GetSceneMaterialResourceSet()) !=
                    RenderMaterialInterfaceFingerprint(technique.program, GetSceneMaterialResourceSet()))
                    return InvalidSceneAsset("Material declaration changes across Pipeline or Vertex variants");
            }
            layoutFp = LayoutFingerprint(technique.program.reflection, layoutFp);
            material.techniques.push_back(std::move(technique));
        }
        std::map<std::string, std::string> migratedNames;
        std::vector<ShaderParameterTable>  tables(material.techniques.size());
        for (size_t i = 0; i < data->techniques.size(); ++i) {
            const auto &authored = data->techniques[i];
            if (!BuildShaderParameterTable(material.techniques[i].program.reflection, 1, {}, tables[i], validation))
                return InvalidSceneAsset(validation);
            for (const auto &alias : authored.aliases) {
                ShaderParameterHandle handle;
                const auto            status = tables[i].Resolve(Name(alias.target.c_str()), 2, handle);
                if (status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE)
                    return InvalidSceneAsset("Legacy material alias requires an existing value and exact Group 2 key: " + alias.alias);
                const auto [found, inserted] = migratedNames.emplace(alias.alias, alias.target);
                if (!inserted && found->second != alias.target)
                    return InvalidSceneAsset("Material legacy aliases disagree: " + alias.alias);
            }
        }
        std::vector<MaterialPropertyData> canonical;
        std::set<std::string>             canonicalNames;
        for (const auto &property : data->properties) {
            auto value = property;
            if (const auto found = migratedNames.find(value.name); found != migratedNames.end())
                value.name = found->second;
            const auto key = std::ranges::find(material.schema.keys, value.name, &MaterialKey::name);
            if (key == material.schema.keys.end() || !canonicalNames.insert(value.name).second)
                return InvalidSceneAsset("Material value has an unknown or conflicting canonical key: " + value.name);
            if (key->kind != MaterialKeyKind::OPTION)
                canonical.push_back(std::move(value));
        }
        for (size_t i = 0; i < material.techniques.size(); ++i) {
            auto &technique = material.techniques[i];
            if (const auto error = BindMaterialParameters(canonical, tables[i], technique, info, images, pending))
                return *error;
            if (pending)
                return RenderResourcePayload{};
            // Variant 0 shares technique.program, already validated in BindMaterialParameters.
            for (size_t v = 1; v < technique.variants.size(); ++v)
                if (!ValidateRenderMaterialParameters(technique.variants[v].program, technique.parameters, info.deviceEpoch, validation))
                    return InvalidSceneAsset(validation);
        }
        // usageVariant is the layout-compatible family, not a program alias.
        result.resource = {.product = id, .revision = loadedRevision, .usageVariant = layoutFp == 0 ? 1ull : layoutFp, .deviceEpoch = info.deviceEpoch};
        return result;
    }

} // namespace sky::aurora::detail
