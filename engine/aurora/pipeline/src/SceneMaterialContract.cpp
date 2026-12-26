//
// Created on 2026/11/26.
//

#include <aurora/pipeline/SceneMaterialContract.h>

#include "InstanceBatch.h"
#include "MaterialBlock.h"
#include "PbrMaterialBlock.h"
#include "SkinningBatch.h"
#include <algorithm>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/rhi/ShaderReflection.h>
#include <cmath>
#include <cstring>

namespace sky::aurora {

    bool IsSceneGiTransparentOnly(const RenderMaterialData &material)
    {
        if (material.techniques.empty())
            return false;
        for (const auto &technique : material.techniques)
            if (technique.tag == Name("opaque"))
                return false;
        return true;
    }

    std::variant<RendererError, SceneGiSurface> ResolveSceneGiSurface(const RenderMaterialData &material)
    {
        const auto unsupported = [] {
            return RendererError{RendererErrorCode::UNSUPPORTED, "GI contributors require the uniform opaque Lit surface contract"};
        };
        const RenderMaterialTechnique *opaque = nullptr;
        for (const auto &technique : material.techniques)
            if (technique.tag == Name("opaque")) {
                if (opaque)
                    return unsupported();
                opaque = &technique;
            }
        if (!opaque || opaque->parameters.set != GetSceneMaterialResourceSet())
            return unsupported();
        const auto matchesShader = [](const RenderTechniqueData &program, const char *path) {
            const auto stage = [&](const ShaderStageArtifactPtr &artifact, const char *entry) {
                return artifact && artifact->identity.sourcePath == path && artifact->identity.sourceEntry == entry;
            };
            return stage(program.vertex, "VSMain") && stage(program.fragment, "FSMain") && !program.compute && !program.blend.blendEn &&
                   program.depth.test && program.depth.write && MatchesSceneSkinningPalette(program.reflection, false);
        };
        const auto checkAllVariants = [&](const char *path) {
            if (!matchesShader(opaque->program, path))
                return false;
            for (const auto &variant : opaque->variants)
                if (variant.skinned || !matchesShader(variant.program, path))
                    return false;
            return true;
        };
        const bool isLit    = checkAllVariants("aurora/materials/Lit.slang");
        const bool isLitPbr = !isLit && checkAllVariants("aurora/materials/LitPbr.slang");
        if (!isLit && !isLitPbr)
            return unsupported();
        if (isLit && !opaque->parameters.images.empty())
            return unsupported();
        ShaderParameterTable table;
        std::string          error;
        if (!BuildShaderParameterTable(opaque->program.reflection, 1, opaque->program.parameterAliases, table, error))
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, std::move(error)};
        if (isLit) {
            Vector4 tint{}, surface{};
            bool    foundTint = false, foundSurface = false;
            for (const auto &value : opaque->parameters.values) {
                ShaderParameterHandle       handle;
                const auto                  status = table.Resolve(value.name, GetSceneMaterialResourceSet(), handle);
                const ShaderParameterEntry *entry  = nullptr;
                if ((status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE) ||
                    table.Resolve(handle, entry) == ShaderParameterLookup::STALE || !entry ||
                    entry->binding != shared::MaterialBlockBindings::gMaterial.binding || (entry->field != "tint" && entry->field != "surface"))
                    return unsupported();
                if (value.value.type != ShaderDataType::FLOAT4 || value.value.bytes.size() != sizeof(Vector4))
                    return unsupported();
                if (entry->field == "tint") {
                    if (foundTint)
                        return unsupported();
                    std::memcpy(&tint, value.value.bytes.data(), sizeof(tint));
                    foundTint = true;
                } else {
                    if (foundSurface)
                        return unsupported();
                    std::memcpy(&surface, value.value.bytes.data(), sizeof(surface));
                    foundSurface = true;
                }
            }
            if (!foundTint || !foundSurface)
                return unsupported();
            for (float value : tint.v)
                if (!std::isfinite(value))
                    return RendererError{RendererErrorCode::INVALID_ARGUMENT, "GI albedo must be finite"};
            if (!std::isfinite(surface.y))
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "GI metalness must be finite"};
            const float diffuse = 1 - std::clamp(surface.y, 0.f, 1.f);
            return SceneGiSurface{
                .albedo = {std::clamp(tint.x, 0.f, 1.f) * diffuse, std::clamp(tint.y, 0.f, 1.f) * diffuse, std::clamp(tint.z, 0.f, 1.f) * diffuse}};
        }

        Vector4 baseColorFactor{1.f, 1.f, 1.f, 1.f};
        Vector4 surfaceFactors{0.5f, 0.f, 1.f, 1.f};
        Vector4 emissiveFactor{0.f, 0.f, 0.f, 0.f};
        Vector4 uvAndDetail{1.f, 1.f, 0.f, 0.f};
        Vector4 mapFlags{0.f, 0.f, 0.f, 0.f};
        bool    foundBase = false, foundSurface = false, foundEmissive = false, foundUv = false, foundFlags = false;
        for (const auto &value : opaque->parameters.values) {
            ShaderParameterHandle       handle;
            const auto                  status = table.Resolve(value.name, GetSceneMaterialResourceSet(), handle);
            const ShaderParameterEntry *entry  = nullptr;
            if ((status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE) ||
                table.Resolve(handle, entry) == ShaderParameterLookup::STALE || !entry ||
                entry->binding != shared::PbrMaterialBlockBindings::gPbrMaterial.binding)
                return unsupported();
            if (value.value.type != ShaderDataType::FLOAT4 || value.value.bytes.size() != sizeof(Vector4))
                return unsupported();
            const auto readField = [&](bool &seen, Vector4 &dest) {
                if (seen)
                    return false;
                std::memcpy(&dest, value.value.bytes.data(), sizeof(dest));
                seen = true;
                return true;
            };
            if (entry->field == "baseColorFactor") {
                if (!readField(foundBase, baseColorFactor))
                    return unsupported();
            } else if (entry->field == "surfaceFactors") {
                if (!readField(foundSurface, surfaceFactors))
                    return unsupported();
            } else if (entry->field == "emissiveFactor") {
                if (!readField(foundEmissive, emissiveFactor))
                    return unsupported();
            } else if (entry->field == "uvAndDetail") {
                if (!readField(foundUv, uvAndDetail))
                    return unsupported();
            } else if (entry->field == "mapFlags") {
                if (!readField(foundFlags, mapFlags))
                    return unsupported();
            } else {
                return unsupported();
            }
        }
        if (!foundBase || !foundSurface)
            return unsupported();
        for (const auto &vec : {baseColorFactor, surfaceFactors, emissiveFactor, uvAndDetail, mapFlags})
            for (float v : vec.v)
                if (!std::isfinite(v))
                    return RendererError{RendererErrorCode::INVALID_ARGUMENT, "GI PBR material parameters must be finite"};

        std::optional<Vector4> baseColorAvg, ormAvg, emissiveAvg;
        for (const auto &image : opaque->parameters.images) {
            ShaderParameterHandle       handle;
            const auto                  status = table.Resolve(image.name, GetSceneMaterialResourceSet(), handle);
            const ShaderParameterEntry *entry  = nullptr;
            if ((status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE) ||
                table.Resolve(handle, entry) == ShaderParameterLookup::STALE || !entry)
                continue;
            if (entry->binding == shared::PbrMaterialBlockBindings::gBaseColorMap.binding)
                baseColorAvg = image.averageColor;
            else if (entry->binding == shared::PbrMaterialBlockBindings::gOrmMap.binding)
                ormAvg = image.averageColor;
            else if (entry->binding == shared::PbrMaterialBlockBindings::gEmissiveMap.binding)
                emissiveAvg = image.averageColor;
        }

        Vector3 baseColor{std::clamp(baseColorFactor.x, 0.f, 1.f), std::clamp(baseColorFactor.y, 0.f, 1.f), std::clamp(baseColorFactor.z, 0.f, 1.f)};
        float   avgAlpha     = std::clamp(baseColorFactor.w, 0.f, 1.f);
        const bool isFoliage = uvAndDetail.z > 0.001f;
        if (mapFlags.x > 0.5f && baseColorAvg) {
            Vector3     texRgb{std::clamp(baseColorAvg->x, 0.f, 1.f), std::clamp(baseColorAvg->y, 0.f, 1.f), std::clamp(baseColorAvg->z, 0.f, 1.f)};
            const float texAlpha = std::clamp(baseColorAvg->w, 0.f, 1.f);
            avgAlpha *= texAlpha;
            if (isFoliage && texAlpha > 0.05f && texAlpha < 0.95f) {
                const float invCov = 1.f / std::max(texAlpha, 0.35f);
                texRgb = {std::clamp(texRgb.x * invCov, 0.f, 1.f), std::clamp(texRgb.y * invCov, 0.f, 1.f), std::clamp(texRgb.z * invCov, 0.f, 1.f)};
            }
            baseColor = {std::clamp(baseColor.x * texRgb.x, 0.f, 1.f), std::clamp(baseColor.y * texRgb.y, 0.f, 1.f),
                         std::clamp(baseColor.z * texRgb.z, 0.f, 1.f)};
        }
        float metallic = std::clamp(surfaceFactors.y, 0.f, 1.f);
        if (mapFlags.z > 0.5f && ormAvg)
            metallic = std::clamp(metallic * std::clamp(ormAvg->z, 0.f, 1.f), 0.f, 1.f);
        const float diffuse       = 1.f - metallic;
        const float emissiveScale = std::clamp(emissiveFactor.w, 0.f, 64.f);
        Vector3     emissive{std::clamp(emissiveFactor.x * emissiveScale, 0.f, 64.f), std::clamp(emissiveFactor.y * emissiveScale, 0.f, 64.f),
                         std::clamp(emissiveFactor.z * emissiveScale, 0.f, 64.f)};
        if (mapFlags.w > 0.5f && emissiveAvg) {
            emissive = {emissive.x * std::clamp(emissiveAvg->x, 0.f, 64.f), emissive.y * std::clamp(emissiveAvg->y, 0.f, 64.f),
                        emissive.z * std::clamp(emissiveAvg->z, 0.f, 64.f)};
        }
        SceneGiSurface result;
        result.albedo       = {baseColor.x * diffuse, baseColor.y * diffuse, baseColor.z * diffuse};
        result.opacity      = isFoliage ? std::clamp(avgAlpha, 0.25f, 0.72f) : 1.f;
        result.translucency = isFoliage ? 0.55f : 0.f;
        result.emissive     = emissive;
        return result;
    }

    std::variant<RendererError, Vector3> ResolveSceneGiDiffuse(const RenderMaterialData &material)
    {
        const auto surface = ResolveSceneGiSurface(material);
        if (const auto *error = std::get_if<RendererError>(&surface))
            return *error;
        return std::get<SceneGiSurface>(surface).albedo;
    }

    uint32_t GetSceneMaterialResourceSet()
    {
        return shared::MaterialBlockBindings::gMaterial.set;
    }

    bool MatchesSceneSkinningPalette(const ShaderReflection &reflection, bool skeletal)
    {
        const auto &palette = shared::GetSkinningBatchReflection().resources.front();
        const auto  slot    = std::ranges::find_if(
            reflection.resources, [&](const auto &resource) { return resource.set == palette.set && resource.binding == palette.binding; });
        if (!skeletal) {
            return slot == reflection.resources.end();
        }
        return slot != reflection.resources.end() && slot->type == palette.type && slot->bufferKind == palette.bufferKind &&
               slot->elementStride == palette.elementStride && slot->access == ShaderResourceAccess::READ_ONLY && slot->count == 1 &&
               !slot->descriptorArray;
    }

    bool MatchesSceneInstanceBuffer(const ShaderReflection &reflection, bool instanced)
    {
        const auto &buffer = shared::GetInstanceBatchReflection().resources.front();
        const auto  slot   = std::ranges::find_if(
            reflection.resources, [&](const auto &resource) { return resource.set == buffer.set && resource.binding == buffer.binding; });
        if (!instanced) {
            return slot == reflection.resources.end();
        }
        return slot != reflection.resources.end() && slot->type == buffer.type && slot->bufferKind == buffer.bufferKind &&
               slot->elementStride == buffer.elementStride && slot->access == ShaderResourceAccess::READ_ONLY && slot->count == 1 &&
               !slot->descriptorArray;
    }

} // namespace sky::aurora
