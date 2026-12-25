#include "AssetResourceFeederImpl.h"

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

namespace sky::aurora {

    SceneSurfaceFacts
    AssetResourceFeeder::Impl::ResolveSurfaceFacts(const Uuid &id, const MaterialAssetData &material, uint64_t revision) const
    {
        SceneSurfaceFacts surface = capabilities && capabilities->resolve ? capabilities->resolve(id, material, revision) : SceneSurfaceFacts{};
        const auto        opaque  = std::find_if(material.techniques.begin(), material.techniques.end(),
                                                 [](const auto &technique) { return technique.tag == "opaque"; });
        if (opaque == material.techniques.end() || !opaque->renderState.depthStencil.depthTest || !opaque->renderState.depthStencil.depthWrite ||
            (opaque->renderState.depthStencil.compareOp != CompareOp::LESS &&
             opaque->renderState.depthStencil.compareOp != CompareOp::LESS_OR_EQUAL) ||
            std::any_of(opaque->renderState.blendStates.begin(), opaque->renderState.blendStates.end(),
                        [](const auto &blend) { return bool(blend.blendEn); }) ||
            surface.cull != SceneSurfaceCull::NONE) {
            surface = {};
        }
        return surface;
    }

    SceneMaterialResult
    AssetResourceFeeder::Impl::ResolveMaterialLocked(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal)
    {
        if (!id || !info.deviceEpoch) {
            return detail::InvalidSceneAsset("Scene material requires an explicit asset and live device epoch");
        }
        if (!host || host->IsClosed()) {
            return RendererError{RendererErrorCode::NOT_READY, "RenderResourceHost is unavailable or closed"};
        }

        const CompiledMaterialKey key{id, info.backend, info.deviceEpoch, vertexMask.mask, skeletal};
        auto                      existingIt = compiledMaterials.find(key);
        if (existingIt != compiledMaterials.end() && !existingIt->second.dirty && existingIt->second.value) {
            if (const auto assetIt = assets.find(id); assetIt != assets.end() && assetIt->second && assetIt->second->IsLoaded() &&
                                                      assetIt->second->GetRevision() != existingIt->second.assetRevision) {
                existingIt->second.dirty = true;
            } else {
                return existingIt->second.value;
            }
        }

        const MaterialAssetData *material = nullptr;
        MaterialAssetData        instanceMaterial;
        std::set<std::string>    instanceOverrides;
        bool                     isInstance = false;
        Uuid                     parentId;
        uint64_t                 assetRevision = 1u;

        AssetPtr loaded = LoadAssetLocked(id);
        if (!loaded || loaded->GetStatus() == AssetBase::Status::FAILED) {
            return detail::InvalidSceneAsset("Scene material asset is missing or failed");
        }
        if (!loaded->IsLoaded()) {
            return {};
        }
        if (loaded->GetUuid() != id) {
            return detail::InvalidSceneAsset("Scene material loader returned a different asset identity");
        }
        const uint64_t rawAssetRevision = loaded->GetRevision();
        assetRevision                   = rawAssetRevision ? rawAssetRevision : 1u;

        std::shared_ptr<const SceneMaterialResources> parentResolved;
        if (loaded->GetType() == AssetTraits<Material>::ASSET_TYPE) {
            material = &std::static_pointer_cast<Asset<Material>>(loaded)->Data();
        } else if (loaded->GetType() == AssetTraits<MaterialInstance>::ASSET_TYPE) {
            isInstance           = true;
            const auto &instance = std::static_pointer_cast<Asset<MaterialInstance>>(loaded)->Data();
            if (instance.version != MaterialInstanceAssetData::CURRENT_VERSION || !instance.material) {
                return detail::InvalidSceneAsset("Scene material instance has an incompatible version or missing parent");
            }
            const auto parent = LoadAssetLocked(instance.material);
            if (!parent || !(parent->GetType() == AssetTraits<Material>::ASSET_TYPE) || parent->GetStatus() == AssetBase::Status::FAILED) {
                return detail::InvalidSceneAsset("Scene material instance parent is missing or invalid");
            }
            if (!parent->IsLoaded()) {
                return {};
            }
            if (parent->GetUuid() != instance.material) {
                return detail::InvalidSceneAsset("Scene material parent loader returned a different asset identity");
            }
            parentId            = instance.material;
            materialParents[id] = parentId;
            instanceMaterial    = std::static_pointer_cast<Asset<Material>>(parent)->Data();
            std::set<std::string> overrides;
            for (const auto &value : instance.valueOverrides) {
                const auto property = std::ranges::find(instanceMaterial.properties, value.name, &MaterialPropertyData::name);
                if (property == instanceMaterial.properties.end() || !overrides.insert(value.name).second || property->type != value.type ||
                    !MaterialPropertyValueMatches(value.type, value.value) || IsTextureProperty(value.type)) {
                    return detail::InvalidSceneAsset("Material instance value override has an unknown name or incompatible semantic type");
                }
                property->value = value.value;
            }
            for (const auto &texture : instance.textureOverrides) {
                const auto property = std::ranges::find(instanceMaterial.properties, texture.name, &MaterialPropertyData::name);
                if (property == instanceMaterial.properties.end() || !overrides.insert(texture.name).second || !IsTextureProperty(property->type)) {
                    return detail::InvalidSceneAsset("Material instance texture override has an unknown name or incompatible semantic type");
                }
                property->value = texture.texture;
            }
            instanceOverrides = std::move(overrides);
            material          = &instanceMaterial;

            // Share compiled shaders from the parent Material template without recompiling per instance.
            auto parentRes = ResolveMaterialLocked(parentId, info, vertexMask, skeletal);
            if (std::holds_alternative<std::monostate>(parentRes)) {
                return {};
            }
            if (const auto *error = std::get_if<RendererError>(&parentRes)) {
                return *error;
            }
            parentResolved = std::get<std::shared_ptr<const SceneMaterialResources>>(std::move(parentRes));
            if (!parentResolved) {
                return {};
            }
        } else {
            return detail::InvalidSceneAsset("Scene material asset type mismatch");
        }

        std::vector<RenderTexture> depTextures;
        std::unordered_set<Uuid>   depTextureUuids;
        bool                       pending = false;
        RenderMaterialData         compiledData;
        uint64_t                   layoutFp = 0u;
        if (isInstance && parentResolved && parentResolved->materialData) {
            compiledData = *parentResolved->materialData;
            layoutFp     = parentResolved->resource.usageVariant;
            std::string                        validation;
            std::map<std::string, std::string> migratedNames;
            std::vector<ShaderParameterTable>  tables(compiledData.techniques.size());
            for (size_t i = 0; i < material->techniques.size() && i < compiledData.techniques.size(); ++i) {
                if (!BuildShaderParameterTable(compiledData.techniques[i].program.reflection, 1, {}, tables[i], validation)) {
                    return detail::InvalidSceneAsset(validation);
                }
                for (const auto &alias : material->techniques[i].aliases) {
                    migratedNames.emplace(alias.alias, alias.target);
                }
            }
            for (const auto &keyEntry : compiledData.schema.keys) {
                if (keyEntry.kind == MaterialKeyKind::OPTION && instanceOverrides.contains(keyEntry.name)) {
                    return detail::InvalidSceneAsset("MaterialInstance cannot override a static Shader option: " + keyEntry.name);
                }
            }
            std::vector<MaterialPropertyData> canonical;
            std::set<std::string>             canonicalNames;
            for (const auto &property : material->properties) {
                auto value = property;
                if (const auto found = migratedNames.find(value.name); found != migratedNames.end()) {
                    value.name = found->second;
                }
                const auto keyIt = std::ranges::find(compiledData.schema.keys, value.name, &MaterialKey::name);
                if (keyIt == compiledData.schema.keys.end() || !canonicalNames.insert(value.name).second) {
                    return detail::InvalidSceneAsset("Material value has an unknown or conflicting canonical key: " + value.name);
                }
                if (keyIt->kind != MaterialKeyKind::OPTION) {
                    canonical.push_back(std::move(value));
                }
            }
            for (size_t i = 0; i < compiledData.techniques.size(); ++i) {
                auto &technique = compiledData.techniques[i];
                technique.parameters = {};
                if (const auto error = BindMaterialParameters(canonical, tables[i], technique, info, depTextures, depTextureUuids, pending)) {
                    return *error;
                }
                if (pending) {
                    return {};
                }
                for (size_t v = 1; v < technique.variants.size(); ++v) {
                    if (!ValidateRenderMaterialParameters(technique.variants[v].program, technique.parameters, info.deviceEpoch, validation)) {
                        return detail::InvalidSceneAsset(validation);
                    }
                }
            }
        } else {
            auto ready = CompileMaterialData(id, material, info, skeletal, vertexMask, depTextures, depTextureUuids, pending);
            if (pending) {
                return {};
            }
            if (const auto *error = std::get_if<RendererError>(&ready)) {
                return *error;
            }
            auto [builtData, builtFp] = std::get<std::pair<RenderMaterialData, uint64_t>>(std::move(ready));
            compiledData              = std::move(builtData);
            layoutFp                  = builtFp;
            for (const auto &keyEntry : compiledData.schema.keys) {
                if (keyEntry.kind == MaterialKeyKind::OPTION && instanceOverrides.contains(keyEntry.name)) {
                    return detail::InvalidSceneAsset("MaterialInstance cannot override a static Shader option: " + keyEntry.name);
                }
            }
        }
        const uint64_t usageVariant = layoutFp == 0u ? 1ull : layoutFp;
        auto           matDataPtr   = std::make_shared<const RenderMaterialData>(std::move(compiledData));
        if (!depTextureUuids.empty()) {
            materialTextureDeps[id] = std::move(depTextureUuids);
        } else {
            materialTextureDeps.erase(id);
        }

        const bool isHotReload = existingIt != compiledMaterials.end() && existingIt->second.value != nullptr;
        uint64_t   effectiveRev = assetRevision;
        if (isHotReload) {
            effectiveRev = (assetRevision > existingIt->second.revision) ? assetRevision : (existingIt->second.revision + 1u);
        }

        auto result                = std::make_shared<SceneMaterialResources>();
        result->resource           = RenderResourceKey{id, effectiveRev, usageVariant, info.deviceEpoch};
        result->dependencyTextures = std::move(depTextures);
        result->materialData       = matDataPtr;
        result->surface            = ResolveSurfaceFacts(id, *material, effectiveRev);

        const auto clearPrimaryOwners = [&](const MaterialCacheKey &primaryKey) {
            for (auto &[ck, entry] : compiledMaterials) {
                if (std::get<0>(ck) == std::get<0>(primaryKey) && std::get<1>(ck) == std::get<1>(primaryKey) &&
                    std::get<2>(ck) == std::get<2>(primaryKey)) {
                    entry.ownsPrimaryProxy = false;
                }
            }
        };

        bool ownsPrimary = false;
        if (isHotReload && existingIt->second.usageVariant == usageVariant && existingIt->second.isInstance == isInstance) {
            ownsPrimary           = existingIt->second.ownsPrimaryProxy;
            result->materialProxy = existingIt->second.value->materialProxy;
            result->instanceProxy = existingIt->second.value->instanceProxy;
            if (!isInstance) {
                const auto hr = host->HotReloadMaterial(result->materialProxy, matDataPtr, effectiveRev);
                if (const auto *err = std::get_if<FrameError>(&hr)) {
                    return RendererError{RendererErrorCode::INTERNAL_ERROR, err->message};
                }
                if (ownsPrimary) {
                    if (auto mpIt = materialProxies.find(MaterialCacheKey{id, info.backend, info.deviceEpoch});
                        mpIt != materialProxies.end() && mpIt->second.proxy == result->materialProxy) {
                        mpIt->second.revision           = effectiveRev;
                        mpIt->second.assetRevision      = rawAssetRevision;
                        mpIt->second.usageVariant       = usageVariant;
                        mpIt->second.dependencyTextures = result->dependencyTextures;
                        mpIt->second.compiledData       = matDataPtr;
                        mpIt->second.surface            = result->surface;
                        mpIt->second.dirty              = false;
                    }
                }
            } else {
                const auto hr = host->HotReloadMaterialInstance(result->instanceProxy, matDataPtr, effectiveRev);
                if (const auto *err = std::get_if<FrameError>(&hr)) {
                    return RendererError{RendererErrorCode::INTERNAL_ERROR, err->message};
                }
                if (ownsPrimary) {
                    if (auto ipIt = materialInstanceProxies.find(MaterialCacheKey{id, info.backend, info.deviceEpoch});
                        ipIt != materialInstanceProxies.end() && ipIt->second.proxy == result->instanceProxy) {
                        ipIt->second.revision           = effectiveRev;
                        ipIt->second.assetRevision      = rawAssetRevision;
                        ipIt->second.usageVariant       = usageVariant;
                        ipIt->second.dependencyTextures = result->dependencyTextures;
                        ipIt->second.compiledData       = matDataPtr;
                        ipIt->second.surface            = result->surface;
                        ipIt->second.dirty              = false;
                    }
                }
            }
        } else if (!isInstance) {
            const MaterialCacheKey primaryKey{id, info.backend, info.deviceEpoch};
            if (isHotReload && existingIt->second.isInstance) {
                materialInstanceProxies.erase(primaryKey);
            }
            auto proxy = host->CreateMaterialWithData(matDataPtr, id, effectiveRev, usageVariant, info.deviceEpoch);
            if (!proxy.IsValid()) {
                return RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to allocate RenderMaterial proxy"};
            }
            result->materialProxy = proxy;
            result->instanceProxy = proxy.GetDefaultInstance();
            const auto mpIt       = materialProxies.find(primaryKey);
            const bool shouldUpdatePrimary =
                (mpIt == materialProxies.end()) || mpIt->second.dirty || mpIt->second.usageVariant != usageVariant ||
                !mpIt->second.compiledVariant.has_value() || (isHotReload && existingIt->second.ownsPrimaryProxy);
            if (shouldUpdatePrimary) {
                clearPrimaryOwners(primaryKey);
                ownsPrimary                 = true;
                materialProxies[primaryKey] = CachedMaterialEntry{
                    .proxy              = proxy,
                    .revision           = effectiveRev,
                    .assetRevision      = rawAssetRevision,
                    .usageVariant       = usageVariant,
                    .info               = info,
                    .dependencyTextures = result->dependencyTextures,
                    .compiledVariant    = std::pair{vertexMask.mask, skeletal},
                    .compiledData       = matDataPtr,
                    .surface            = result->surface,
                    .dirty              = false,
                };
            }
        } else {
            const RenderMaterial &parentProxy = parentResolved->materialProxy;
            auto                  instProxy =
                host->CreateMaterialInstanceWithData(parentProxy, matDataPtr, id, effectiveRev, usageVariant, info.deviceEpoch);
            if (!instProxy.IsValid()) {
                return RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to allocate RenderMaterialInstance proxy"};
            }
            result->materialProxy = parentProxy;
            result->instanceProxy = instProxy;
            const MaterialCacheKey primaryKey{id, info.backend, info.deviceEpoch};
            if (isHotReload && !existingIt->second.isInstance) {
                materialProxies.erase(primaryKey);
            }
            const auto ipIt = materialInstanceProxies.find(primaryKey);
            const bool shouldUpdatePrimary =
                (ipIt == materialInstanceProxies.end()) || ipIt->second.dirty || ipIt->second.usageVariant != usageVariant ||
                !ipIt->second.compiledVariant.has_value() || (isHotReload && existingIt->second.ownsPrimaryProxy);
            if (shouldUpdatePrimary) {
                clearPrimaryOwners(primaryKey);
                ownsPrimary                         = true;
                materialInstanceProxies[primaryKey] = CachedMaterialInstanceEntry{
                    .proxy              = instProxy,
                    .parentProxy        = parentProxy,
                    .parentId           = parentId,
                    .revision           = effectiveRev,
                    .assetRevision      = rawAssetRevision,
                    .usageVariant       = usageVariant,
                    .info               = info,
                    .dependencyTextures = result->dependencyTextures,
                    .compiledVariant    = std::pair{vertexMask.mask, skeletal},
                    .compiledData       = matDataPtr,
                    .surface            = result->surface,
                    .dirty              = false,
                };
            }
        }

        trackedRevisions[id] = rawAssetRevision;
        compiledMaterials[key] = CompiledMaterialEntry{
            .value            = result,
            .ownsPrimaryProxy = ownsPrimary,
            .isInstance       = isInstance,
            .parentId         = parentId,
            .revision         = effectiveRev,
            .assetRevision    = rawAssetRevision,
            .usageVariant     = usageVariant,
            .info             = info,
            .vertexMask       = vertexMask,
            .skeletal         = skeletal,
            .dirty            = false,
        };
        return std::shared_ptr<const SceneMaterialResources>(std::move(result));
    }

    std::variant<RendererError, ShaderDataValue> AssetResourceFeeder::Impl::TypedProperty(const MaterialPropertyData &property)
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
                    if (!ValidateShaderData(data, error)) {
                        return detail::InvalidSceneAsset(std::move(error));
                    }
                    if constexpr (!std::is_integral_v<T>) {
                        for (size_t i = 0; i < data.bytes.size(); i += sizeof(float)) {
                            float component = 0.f;
                            std::memcpy(&component, data.bytes.data() + i, sizeof(component));
                            if (!std::isfinite(component)) {
                                return detail::InvalidSceneAsset("Material shader data must be finite");
                            }
                        }
                    }
                    return data;
                }
            },
            property.value);
    }

    std::optional<ShaderTarget> AssetResourceFeeder::Impl::Target(API backend)
    {
        switch (backend) {
        case API::VULKAN: return ShaderTarget::SPIRV;
        case API::DX12: return ShaderTarget::DXIL;
        case API::METAL: return ShaderTarget::MSL;
        default: return {};
        }
    }

    const GlobalVariantLayout &AssetResourceFeeder::Impl::PipelineLayout()
    {
        if (!pipelineLayoutReady) {
            pipelineLayoutReady = (shaders.mode == ShaderResourceMode::PRODUCTS && shaders.products)
                                      ? pipelineLayout.LoadPublished(*shaders.products, &pipelineError)
                                      : pipelineLayout.Load(*shaders.sources, "aurora/config/pipeline_variants.json", &pipelineError);
        }
        return pipelineLayout;
    }

    std::variant<RendererError, ShaderTechniqueVariant>
    AssetResourceFeeder::Impl::ResolveTechniqueVariant(const ShaderTechnique                &technique,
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
            return detail::InvalidSceneAsset(error);
        }
        schema = SelectVariantDomain(schema, false);
        ShaderVariantSchema fragment;
        if (!resolver.ResolveSchema(technique.fragment.relativePath, static_cast<uint32_t>(*target), fragment, schemaFp, &error)) {
            return detail::InvalidSceneAsset(error);
        }
        if (!MergeStageVariantSchemas(schema, SelectVariantDomain(fragment, false), schema, error)) {
            return detail::InvalidSceneAsset(error);
        }
        ShaderVariant localValues = technique.variant;
        if (!AppendMaterialShaderOptions(schema, properties, localValues, error)) {
            return detail::InvalidSceneAsset(error);
        }
        ShaderVariantInputs inputs;
        inputs.global         = &PipelineLayout();
        inputs.schema         = &schema;
        inputs.vertexMask     = mask;
        inputs.pipelineValues = &pipelineValues;
        inputs.shaderValues   = &localValues;
        ShaderVariantInfo info;
        if (!BuildShaderVariant(inputs, info, &error)) {
            return detail::InvalidSceneAsset(error);
        }
        ShaderTechniqueVariant result;
        result.macros         = std::move(info.values);
        result.vertexFeatures = inputs.vertexMask;
        result.variantHash    = info.variantHash;
        result.dump           = result.macros.ToString();
        result.schema         = MergeVariantSchemas(schema, &PipelineLayout().schema);
        return result;
    }

    uint64_t AssetResourceFeeder::Impl::LayoutFingerprint(const ShaderReflection &reflection, uint64_t seed)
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

    std::optional<RendererError> AssetResourceFeeder::Impl::BindMaterialParameters(std::span<const MaterialPropertyData> properties,
                                                                                   const ShaderParameterTable           &table,
                                                                                   RenderMaterialTechnique              &technique,
                                                                                   RendererInfo                          info,
                                                                                   std::vector<RenderTexture>           &texturesOut,
                                                                                   std::unordered_set<Uuid>             &textureUuidsOut,
                                                                                   bool                                 &pending)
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
            if (status == ShaderParameterLookup::UNKNOWN) {
                continue;
            }
            if (status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE) {
                return detail::InvalidSceneAsset("Material key is ambiguous or stale: " + property->name);
            }
            const ShaderParameterEntry *entry = nullptr;
            table.Resolve(handle, entry);
            if (!entry) {
                return detail::InvalidSceneAsset("Material parameter table entry is unavailable");
            }
            const auto declaration = std::ranges::find_if(program.reflection.declarations, [&](const auto &resource) {
                return resource.set == entry->set && resource.binding == entry->binding;
            });
            if (declaration == program.reflection.declarations.end()) {
                return detail::InvalidSceneAsset("Material parameter has no logical declaration");
            }
            if (property->type == MaterialPropertyType::SAMPLER) {
                const auto *sampler = std::get_if<Sampler::Descriptor>(&property->value);
                if (!sampler || entry->kind != ShaderParameterKind::RESOURCE || entry->resourceType != ShaderResourceType::SAMPLER ||
                    declaration->count != 1 || declaration->descriptorArray || declaration->sampler != ShaderSamplerType::REGULAR) {
                    return detail::InvalidSceneAsset("Material sampler alias has an incompatible target");
                }
                technique.parameters.samplers.push_back({name, *sampler});
            } else if (IsTextureProperty(property->type)) {
                if (property->type != MaterialPropertyType::TEXTURE2D || entry->kind != ShaderParameterKind::RESOURCE ||
                    entry->resourceType != ShaderResourceType::SAMPLED_IMAGE || declaration->count != 1 || declaration->descriptorArray ||
                    declaration->texture.dimension != ShaderTextureDimension::D2 || declaration->texture.arrayed ||
                    declaration->texture.multisampled || declaration->texture.scalarType != ShaderScalarType::FLOAT ||
                    declaration->texture.components != 4) {
                    return RendererError{.code    = RendererErrorCode::UNSUPPORTED,
                                         .message = "Material images currently require ordinary 2D sampled textures"};
                }
                const bool required = std::ranges::any_of(technique.variants, [&](const auto &variant) {
                    return std::ranges::any_of(variant.program.reflection.resources, [&](const auto &resource) {
                        return resource.set == entry->set && resource.binding == entry->binding;
                    });
                });
                const auto *texId = std::get_if<Uuid>(&property->value);
                if (!texId) {
                    return detail::InvalidSceneAsset("Material texture value has the wrong type");
                }
                if (!required) {
                    continue;
                }
                if (!*texId) {
                    return detail::InvalidSceneAsset("Active material texture asset is missing");
                }
                auto texRes = AcquireTextureLocked(*texId, info, SceneImageUsage::MATERIAL);
                if (std::holds_alternative<std::monostate>(texRes)) {
                    pending = true;
                    return {};
                }
                if (const auto *resolveError = std::get_if<RendererError>(&texRes)) {
                    return *resolveError;
                }
                const CachedTextureEntry &texEntry = *std::get<CachedTextureEntry *>(texRes);
                const RenderResourceKey   texKey{*texId, texEntry.revision, 3u, info.deviceEpoch};
                technique.parameters.images.push_back({name, texKey});
                textureUuidsOut.insert(*texId);
                if (std::none_of(texturesOut.begin(), texturesOut.end(), [&](const auto &existing) { return existing == texEntry.proxy; })) {
                    texturesOut.push_back(texEntry.proxy);
                }
            } else {
                auto value = TypedProperty(*property);
                if (const auto *failure = std::get_if<RendererError>(&value)) {
                    return *failure;
                }
                auto &data = std::get<ShaderDataValue>(value);
                if (entry->kind != ShaderParameterKind::FIELD || entry->dataType != data.type || entry->arrayCount != data.count) {
                    return detail::InvalidSceneAsset("Material data alias has an incompatible semantic type or array count");
                }
                technique.parameters.values.push_back({name, std::move(data)});
            }
        }
        if (!ValidateRenderMaterialParameters(program, technique.parameters, info.deviceEpoch, error)) {
            return detail::InvalidSceneAsset(std::move(error));
        }
        return {};
    }

    std::optional<AssetResourceFeeder::Impl::CompiledProgram>
    AssetResourceFeeder::Impl::PollProgram(API backend, const ShaderTechnique &technique, const ShaderTechniqueVariant &variant)
    {
        if (!compilerPool) {
            return CompileShaderTechnique(shaders, backend, technique, &variant);
        }

        const ProgramKey key{backend,
                             technique.vertex.relativePath,
                             technique.vertex.entry,
                             technique.fragment.relativePath,
                             technique.fragment.entry,
                             variant.vertexFeatures.mask,
                             variant.dump};
        if (const auto it = programs.find(key); it != programs.end()) {
            if (it->second->ready.load(std::memory_order_acquire)) {
                return it->second->result;
            }
            return {};
        }
        if (programs.size() >= detail::MAX_SCENE_PROGRAM_ENTRIES) {
            return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Scene material program cache capacity exceeded"};
        }
        const bool productsOnly = shaders.mode == ShaderResourceMode::PRODUCTS;
        const auto compiler     = productsOnly ? nullptr : ShaderCompilerFactory::Get().Acquire();
        if (!productsOnly && !compiler) {
            return detail::InvalidSceneAsset("Asynchronous scene materials require an owned shader compiler");
        }
        const std::array roots{technique.vertex.relativePath, technique.fragment.relativePath};
        ShaderResources  workerShaders = shaders;
        workerShaders.sources          = shaders.sources->SnapshotProgram(roots);
        auto job                       = std::make_shared<ProgramJob>();
        auto input = std::make_shared<ProgramInput>(ProgramInput{std::move(workerShaders), compiler, backend, technique, variant, job});
        programs.emplace(key, job);
        compilerPool->Schedule([input = std::move(input)](ThreadContext &) {
            if (const auto destination = input->destination.lock()) {
                destination->result =
                    CompileShaderTechnique(input->shaders, input->backend, input->technique, &input->variant, input->compiler);
                destination->ready.store(true, std::memory_order_release);
            }
        });
        return {};
    }

    std::variant<RendererError, std::pair<RenderMaterialData, uint64_t>>
    AssetResourceFeeder::Impl::CompileMaterialData(const Uuid                 &id,
                                                   const MaterialAssetData    *data,
                                                   RendererInfo                info,
                                                   bool                        skeletal,
                                                   VertexSemanticMask          vertexMask,
                                                   std::vector<RenderTexture> &texturesOut,
                                                   std::unordered_set<Uuid>   &textureUuidsOut,
                                                   bool                       &pending)
    {
        (void)id;
        if (!data) {
            return detail::InvalidSceneAsset("Material asset data is unavailable");
        }
        std::string validation;
        if (!ValidateMaterialAssetData(*data, validation)) {
            return detail::InvalidSceneAsset(std::move(validation));
        }
        RenderMaterialData material;
        uint64_t           layoutFp = HashMixU64(0xcbf29ce484222325ull, vertexMask.mask);
        PipelineLayout();
        if (!pipelineLayoutReady) {
            return detail::InvalidSceneAsset(pipelineError);
        }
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
                    return std::pair<RenderMaterialData, uint64_t>{};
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
                for (const auto &entry : resolved.macros.entries) {
                    if (const auto *definition = PipelineLayout().schema.FindEntry(entry.key);
                        definition && entry.value != definition->defaultValue) {
                        pipeline.entries.push_back(entry);
                    }
                }
                technique.variants.push_back(
                    {.program = std::move(program), .pipeline = std::move(pipeline), .skinned = skeletal, .vertexMask = vertexMask.mask});
            }
            technique.program = technique.variants.front().program;
            MaterialSchema generated;
            if (!BuildMaterialSchema(technique.program.reflection, technique.program.variantSchema, generated, validation) ||
                !MergeMaterialSchemas(generated, material.schema, validation)) {
                return detail::InvalidSceneAsset(validation);
            }
            for (auto &variant : technique.variants) {
                if (RenderMaterialInterfaceFingerprint(variant.program, GetSceneMaterialResourceSet()) !=
                    RenderMaterialInterfaceFingerprint(technique.program, GetSceneMaterialResourceSet())) {
                    return detail::InvalidSceneAsset("Material declaration changes across Pipeline or Vertex variants");
                }
            }
            layoutFp = LayoutFingerprint(technique.program.reflection, layoutFp);
            material.techniques.push_back(std::move(technique));
        }

        std::map<std::string, std::string> migratedNames;
        std::vector<ShaderParameterTable>  tables(material.techniques.size());
        for (size_t i = 0; i < data->techniques.size(); ++i) {
            const auto &authored = data->techniques[i];
            if (!BuildShaderParameterTable(material.techniques[i].program.reflection, 1, {}, tables[i], validation)) {
                return detail::InvalidSceneAsset(validation);
            }
            for (const auto &alias : authored.aliases) {
                ShaderParameterHandle handle;
                const auto            status = tables[i].Resolve(Name(alias.target.c_str()), 2, handle);
                if (status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE) {
                    return detail::InvalidSceneAsset("Legacy material alias requires an existing value and exact Group 2 key: " + alias.alias);
                }
                const auto [found, inserted] = migratedNames.emplace(alias.alias, alias.target);
                if (!inserted && found->second != alias.target) {
                    return detail::InvalidSceneAsset("Material legacy aliases disagree: " + alias.alias);
                }
            }
        }
        std::vector<MaterialPropertyData> canonical;
        std::set<std::string>             canonicalNames;
        for (const auto &property : data->properties) {
            auto value = property;
            if (const auto found = migratedNames.find(value.name); found != migratedNames.end()) {
                value.name = found->second;
            }
            const auto key = std::ranges::find(material.schema.keys, value.name, &MaterialKey::name);
            if (key == material.schema.keys.end() || !canonicalNames.insert(value.name).second) {
                return detail::InvalidSceneAsset("Material value has an unknown or conflicting canonical key: " + value.name);
            }
            if (key->kind != MaterialKeyKind::OPTION) {
                canonical.push_back(std::move(value));
            }
        }
        for (size_t i = 0; i < material.techniques.size(); ++i) {
            auto &technique = material.techniques[i];
            if (const auto error = BindMaterialParameters(canonical, tables[i], technique, info, texturesOut, textureUuidsOut, pending)) {
                return *error;
            }
            if (pending) {
                return std::pair<RenderMaterialData, uint64_t>{};
            }
            for (size_t v = 1; v < technique.variants.size(); ++v) {
                if (!ValidateRenderMaterialParameters(technique.variants[v].program, technique.parameters, info.deviceEpoch, validation)) {
                    return detail::InvalidSceneAsset(validation);
                }
            }
        }
        return std::pair<RenderMaterialData, uint64_t>{std::move(material), layoutFp};
    }

} // namespace sky::aurora
