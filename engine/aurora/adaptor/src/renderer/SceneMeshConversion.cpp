#include <aurora/adaptor/renderer/SceneAssetSource.h>

#include "SceneAssetSourceImpl.h"

#include <aurora/rhi/VertexSemantic.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace sky::aurora {

    std::variant<RendererError, RenderResourcePayload> ConvertSceneMesh(const Asset<Mesh> &asset, RendererInfo info)
    {
        const auto &data = asset.Data();
        if (data.HasSkinInputs()) {
            const auto status = data.Validate();
            if (!status) {
                return detail::InvalidSceneAsset(status.message);
            }
        }
        const auto     indexType = static_cast<IndexType>(data.indexType);
        const uint32_t indexSize = indexType == IndexType::U16 ? 2 : 4;
        if (!asset.GetUuid() || (info.deviceEpoch == 0u) || data.version != MeshAssetData::CURRENT_VERSION || (data.vertexCount == 0u) ||
            (data.vertexStride == 0u) || (data.indexCount == 0u) || data.vertexSize > detail::MAX_SCENE_MESH_BYTES ||
            data.indexSize > detail::MAX_SCENE_MESH_BYTES || data.vertexSize + data.indexSize > detail::MAX_SCENE_MESH_BYTES ||
            data.vertexSize != uint64_t(data.vertexCount) * data.vertexStride || (indexType != IndexType::U16 && indexType != IndexType::U32) ||
            data.indexSize != uint64_t(data.indexCount) * indexSize || data.attributes.empty() || data.attributes.size() > 16 ||
            data.subMeshes.size() > 8192) {
            return detail::InvalidSceneAsset("Static scene mesh has invalid ranges");
        }
        auto vertices = data.vertexData.empty() ? asset.ReadBulk(data.vertexOffset, data.vertexSize) : data.vertexData;
        auto indices  = data.indexData.empty() ? asset.ReadBulk(data.indexOffset, data.indexSize) : data.indexData;
        if (vertices.size() != data.vertexSize || indices.size() != data.indexSize) {
            return detail::InvalidSceneAsset("Scene mesh bulk read is incomplete");
        }
        RenderResourcePayload result;
        result.resource        = {.product = asset.GetUuid(), .revision = 1, .usageVariant = 1, .deviceEpoch = info.deviceEpoch};
        result.format          = Name("runtime-mesh");
        result.metadata.bounds = data.bounds.ToAABB();
        if (!IsValidRenderResourceMetadata(result.metadata)) {
            return detail::InvalidSceneAsset("Scene mesh bounds are invalid");
        }
        auto &mesh = result.mesh.emplace();
        mesh.streams.push_back({.offset = 0, .size = data.vertexSize, .stride = data.vertexStride});
        std::set<std::pair<uint8_t, uint8_t>> semantics;
        bool                                  position = false;
        for (const auto &attribute : data.attributes) {
            const auto format = static_cast<Format>(attribute.format);
            uint32_t   size   = 0;
            switch (format) {
            case Format::F_R32: size = 4; break;
            case Format::F_RG32: size = 8; break;
            case Format::F_RGB32: size = 12; break;
            case Format::F_RGBA32: size = 16; break;
            case Format::U_RGBA8: size = 4; break;
            default: return RendererError{.code = RendererErrorCode::UNSUPPORTED, .message = "Scene mesh vertex format is unsupported"};
            }
            if (attribute.semantic >= kVertexSemanticCount || attribute.offset > data.vertexStride || size > data.vertexStride - attribute.offset ||
                !semantics.emplace(attribute.semantic, attribute.semanticIndex).second) {
                return detail::InvalidSceneAsset("Scene mesh vertex attributes are invalid");
            }
            const auto  semantic            = static_cast<VertexSemantic>(attribute.semantic);
            const char *shaderSemantic      = VertexSemanticName(semantic);
            uint32_t    shaderSemanticIndex = attribute.semanticIndex;
            bool        isUvChannel         = true;
            switch (semantic) {
            case VertexSemantic::UV1: shaderSemanticIndex = 0; break;
            case VertexSemantic::UV2: shaderSemanticIndex = 1; break;
            case VertexSemantic::UV3: shaderSemanticIndex = 2; break;
            case VertexSemantic::UV4: shaderSemanticIndex = 3; break;
            default: isUvChannel = false; break;
            }
            if (isUvChannel) {
                // The asset enum owns the UV channel; a second index would be ambiguous.
                if (attribute.semanticIndex != 0)
                    return detail::InvalidSceneAsset("UV channel semantics require semantic index zero");
                shaderSemantic = "TEXCOORD";
            }
            position |= semantic == VertexSemantic::POSITION && attribute.semanticIndex == 0 && format == Format::F_RGB32;
            mesh.attributes.push_back({.location      = static_cast<uint32_t>(mesh.attributes.size()),
                                       .binding       = 0,
                                       .offset        = attribute.offset,
                                       .format        = format,
                                       .semantic      = shaderSemantic,
                                       .semanticIndex = shaderSemanticIndex});
        }
        if (!position) {
            return detail::InvalidSceneAsset("Scene mesh requires float3 POSITION");
        }
        if (data.HasSkinInputs()) {
            const auto joints    = std::ranges::find(data.attributes, uint8_t(VertexSemantic::JOINTS), &MeshVertexAttributeData::semantic);
            const auto weights   = std::ranges::find(data.attributes, uint8_t(VertexSemantic::WEIGHTS), &MeshVertexAttributeData::semantic);
            const auto positions = std::ranges::find(data.attributes, uint8_t(VertexSemantic::POSITION), &MeshVertexAttributeData::semantic);
            if (joints->semanticIndex || weights->semanticIndex || positions->semanticIndex) {
                return detail::InvalidSceneAsset("Skin vertex inputs require semantic index zero");
            }
        }
        const auto appendLod = [&](const std::vector<uint8_t> &lodBytes, uint32_t lodIndexCount,
                                   const std::vector<MeshSubMeshData> &lodSubMeshes) -> std::optional<RendererError> {
            const auto alignedOffset = (result.bytes.size() + 3ull) & ~3ull;
            if (alignedOffset > detail::MAX_SCENE_MESH_BYTES || lodBytes.size() > detail::MAX_SCENE_MESH_BYTES - alignedOffset) {
                return detail::InvalidSceneAsset("Scene mesh LOD payload exceeds buffer limit");
            }
            result.bytes.resize(alignedOffset);
            result.bytes.insert(result.bytes.end(), lodBytes.begin(), lodBytes.end());
            // Buffer uploads require four-byte size alignment, including odd U16 index counts.
            result.bytes.resize((result.bytes.size() + 3ull) & ~3ull);
            RenderMeshLod lod{.offset = alignedOffset, .size = lodBytes.size(), .type = indexType, .command = {.indexCount = lodIndexCount}};
            for (const auto &section : lodSubMeshes) {
                if ((section.indexCount == 0u) || section.indexOffset > lodIndexCount || section.indexCount > lodIndexCount - section.indexOffset) {
                    return detail::InvalidSceneAsset("Scene mesh section exceeds its index range");
                }
                lod.sections.push_back({.indexCount = section.indexCount, .instanceCount = 1, .firstIndex = section.indexOffset});
            }
            mesh.lods.push_back(std::move(lod));
            return {};
        };
        result.bytes = std::move(vertices);
        if (const auto err = appendLod(indices, data.indexCount, data.subMeshes)) {
            return *err;
        }
        if (data.extraLods.size() > MeshAssetData::MAX_EXTRA_LODS) {
            return detail::InvalidSceneAsset("Scene mesh extra LOD count exceeds maximum");
        }
        float prevDistance = 0.f;
        for (size_t lodIdx = 0; lodIdx < data.extraLods.size(); ++lodIdx) {
            const auto &extra = data.extraLods[lodIdx];
            if (!std::isfinite(extra.distance) || extra.distance <= prevDistance || (extra.indexCount == 0u) ||
                extra.indexSize != uint64_t(extra.indexCount) * indexSize || extra.subMeshes.size() != data.subMeshes.size()) {
                return detail::InvalidSceneAsset("Scene mesh extra LOD has invalid ranges");
            }
            prevDistance = extra.distance;
            auto lodIndices = (lodIdx < data.extraLodIndexData.size() && !data.extraLodIndexData[lodIdx].empty())
                                  ? data.extraLodIndexData[lodIdx]
                                  : asset.ReadBulk(extra.indexOffset, extra.indexSize);
            if (lodIndices.size() != extra.indexSize) {
                return detail::InvalidSceneAsset("Scene mesh extra LOD indices are missing or truncated");
            }
            if (const auto err = appendLod(lodIndices, extra.indexCount, extra.subMeshes)) {
                return *err;
            }
            result.metadata.lodDistances.push_back(extra.distance);
        }
        return result;
    }

    namespace detail {

        SceneSkeletalResult
        SceneAssetSource::ResolveSkeletal(const Uuid &id, const Uuid &material, const Uuid &skinId, const Uuid &rigId, RendererInfo info)
        {
            ResolveScope resolving(*this);
            Refresh();
            const auto key = std::tuple{id, material, skinId, rigId, info.backend, info.deviceEpoch};
            if (const auto found = skeletalCache.find(key); found != skeletalCache.end()) {
                found->second.used = Touch();
                return found->second.value;
            }
            if (limits.maxResourceEntries != 0 && skeletalCache.size() >= limits.maxResourceEntries) {
                return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Scene skeletal binding budget exceeded"};
            }
            const auto geometry = ResolveGeometry(id, material, info, true, false);
            if (const auto *error = std::get_if<RendererError>(&geometry)) {
                return *error;
            }
            const auto *ready = std::get_if<std::shared_ptr<const SceneMeshResources>>(&geometry);
            if (!ready || !*ready) {
                return {};
            }
            const auto skinAsset = Load(skinId);
            if (!skinAsset || skinAsset->GetType() != Name("AuroraSkin")) {
                return LoadFailure(skinId, "Skeletal mesh requires an explicit AuroraSkin asset");
            }
            if (skinAsset->GetStatus() == AssetBase::Status::FAILED) {
                return InvalidSceneAsset("Skeletal mesh Skin failed to load");
            }
            if (!skinAsset->IsLoaded()) {
                return {};
            }
            const auto *rigSource = Interface<ISkeletalRigSource>::Get()->GetApi();
            if (!rigSource) {
                return RendererError{RendererErrorCode::UNSUPPORTED, "Skeletal mesh requires an ISkeletalRigSource provider"};
            }
            auto rig = rigSource->ResolveRig(rigId);
            if (rig.state == SkeletalPoseState::Pending) {
                return {};
            }
            if (rig.state != SkeletalPoseState::Ready) {
                return InvalidSceneAsset(rig.diagnostic.empty() ? "Skeletal mesh Skeleton failed to resolve" : rig.diagnostic);
            }
            const auto meshAsset = Load(id);
            if (!meshAsset || !meshAsset->IsLoaded() || meshAsset->GetType() != AssetTraits<Mesh>::ASSET_TYPE) {
                return InvalidSceneAsset("Skeletal mesh Mesh asset failed to resolve");
            }
            const auto mesh = std::static_pointer_cast<Asset<Mesh>>(meshAsset);
            SkinStatus skinStatus;
            const auto skin = FetchOrCreateSkinByAsset(std::static_pointer_cast<Asset<Skin>>(skinAsset), &skinStatus);
            if (!skin) {
                return InvalidSceneAsset(skinStatus.message);
            }
            const auto    &data   = mesh->Data();
            auto           result = std::make_shared<SceneSkeletalResources>();
            SkinBindingKey bindingKey{id,
                                      skinId,
                                      rigId,
                                      mesh->GetRevision(),
                                      skinAsset->GetRevision(),
                                      rig.version.revision,
                                      rig.targetLayout.signature,
                                      mesh->GetInstanceId(),
                                      skinAsset->GetInstanceId(),
                                      rig.version.generation};
            skinStatus = skinBindings.Resolve(data.skinInput, *skin, rig.targetLayout, bindingKey, result->binding);
            if (!skinStatus) {
                return InvalidSceneAsset(skinStatus.message);
            }
            result->geometry        = *ready;
            result->skeleton        = {rigId, rig.version.generation, rig.version.revision, rig.targetLayout.signature};
            result->referenceModels = std::move(rig.targetLayout.referenceModels);
            result->slotBounds      = data.slotBounds;
            if (Revision() != loadedRevision)
                return {};
            skeletalCache.emplace(key, CacheEntry<SceneSkeletalResources>{result, Touch()});
            return std::shared_ptr<const SceneSkeletalResources>(std::move(result));
        }

        SceneResourceResult
        SceneAssetSource::ResolveGeometry(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info, bool skeletal, bool instanced)
        {
            ResolveScope resolving(*this, id);
            Refresh();
            const auto key = std::tuple{id, overrideMaterial, info.backend, info.deviceEpoch, skeletal, instanced};
            if (const auto found = cache.find(key); found != cache.end()) {
                found->second.used = Touch();
                const auto &mesh   = *found->second.value->payloads.front()->mesh;
                auto        mask   = RenderVertexMask(mesh.streams, mesh.attributes);
                if (instanced) {
                    mask.Set(VertexSemantic::INSTANCE);
                }
                for (const auto &part : found->second.value->parts) {
                    const auto material =
                        materialCache.find(std::tuple{part.material.resource.product, info.backend, info.deviceEpoch, mask.mask, skeletal});
                    if (material != materialCache.end())
                        material->second.used = Touch();
                }
                return found->second.value;
            }
            if (limits.maxResourceEntries != 0 && cache.size() >= limits.maxResourceEntries)
                EvictLeastUsed(cache);
            auto asset = Load(id);
            if (!asset) {
                return LoadFailure(id, "Scene mesh asset could not be loaded");
            }
            if (!(asset->GetType() == AssetTraits<Mesh>::ASSET_TYPE)) {
                return InvalidSceneAsset("Scene mesh asset type mismatch");
            }
            if (asset->GetStatus() == AssetBase::Status::FAILED) {
                return InvalidSceneAsset("Scene mesh asset load failed");
            }
            if (!asset->IsLoaded()) {
                return {};
            }
            const auto meshAsset = std::static_pointer_cast<Asset<Mesh>>(asset);
            if (meshAsset->Data().HasSkinInputs() != skeletal) {
                return RendererError{RendererErrorCode::UNSUPPORTED, "Mesh influence layout does not match the component pose mode"};
            }
            bounds[id]                                              = meshAsset->Data().bounds.ToAABB();
            const auto                                   payloadKey = std::tuple{id, info.backend, info.deviceEpoch, skeletal};
            std::shared_ptr<const RenderResourcePayload> meshPayload;
            const auto                                   foundPayload = meshPayloads.find(payloadKey);
            // Guard against a concurrent cook reloading meshAsset between Refresh() and Load(id).
            const bool payloadMatches = foundPayload != meshPayloads.end() && foundPayload->second &&
                                        foundPayload->second->resource.revision == meshAsset->GetRevision() && foundPayload->second->mesh &&
                                        !foundPayload->second->mesh->lods.empty() &&
                                        foundPayload->second->mesh->lods.front().sections.size() == meshAsset->Data().subMeshes.size();
            if (payloadMatches) {
                meshPayload = foundPayload->second;
            } else {
                if (foundPayload != meshPayloads.end()) {
                    meshPayloads.erase(foundPayload);
                    RecountPayloads();
                }
                if (limits.maxResourceEntries != 0 && meshPayloads.size() >= limits.maxResourceEntries) {
                    PruneUnusedMeshPayloads();
                    RecountPayloads();
                    if (meshPayloads.size() >= limits.maxResourceEntries)
                        return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Scene geometry cache capacity exceeded"};
                }
                auto converted = ConvertSceneMesh(*meshAsset, info);
                if (const auto *error = std::get_if<RendererError>(&converted))
                    return *error;
                auto                                            payload = std::move(std::get<RenderResourcePayload>(converted));
                payload.resource.revision                               = meshAsset->GetRevision();
                uint64_t                                        bytes   = 0;
                std::unordered_set<const ShaderStageArtifact *> artifacts;
                if (!ReservePayload(payload, bytes, artifacts))
                    return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Scene asset CPU payload byte budget exceeded"};
                if (Revision() != loadedRevision)
                    return {};
                meshPayload = std::make_shared<const RenderResourcePayload>(std::move(payload));
                cachedBytes += bytes;
                chargedArtifacts = std::move(artifacts);
                meshPayloads.emplace(payloadKey, meshPayload);
            }
            auto result = std::make_shared<SceneMeshResources>();
            result->payloads.push_back(meshPayload);
            const auto                        meshKey = meshPayload->resource;
            const auto                       &data    = meshAsset->Data();
            const size_t                      count   = std::max(size_t{1}, data.subMeshes.size());
            std::map<Uuid, RenderResourceKey> materials;
            std::map<Uuid, SceneSurfaceFacts> surfaces;
            for (uint32_t part = 0; part < count; ++part) {
                const auto slot = data.subMeshes.empty() ? 0 : data.subMeshes[part].materialIndex;
                if (!data.materials.empty() && slot >= data.materials.size()) {
                    return InvalidSceneAsset("Scene mesh material slot exceeds its table");
                }
                Uuid materialId;
                if (slot == 0 && overrideMaterial) {
                    materialId = overrideMaterial;
                } else if (!data.materials.empty() && data.materials[slot]) {
                    materialId = data.materials[slot];
                }
                if (!materialId)
                    return InvalidSceneAsset("Scene mesh requires cooked material slots or an explicit override; recook this asset");
                if (!materials.contains(materialId)) {
                    auto mask = RenderVertexMask(result->payloads.front()->mesh->streams, result->payloads.front()->mesh->attributes);
                    if (instanced) {
                        mask.Set(VertexSemantic::INSTANCE);
                    }
                    const auto resolved = ResolveMaterialData(materialId, info, mask, skeletal);
                    if (const auto *error = std::get_if<RendererError>(&resolved))
                        return *error;
                    const auto *ready = std::get_if<std::shared_ptr<const SceneMaterialResources>>(&resolved);
                    if (!ready || !*ready)
                        return {};
                    materials.emplace(materialId, (*ready)->material.resource);
                    surfaces[materialId] = (*ready)->surface;
                    for (const auto &dependency : (*ready)->dependencies)
                        if (std::none_of(result->payloads.begin(), result->payloads.end(),
                                         [&](const auto &existing) { return existing->resource == dependency->resource; }))
                            result->payloads.push_back(dependency);
                    result->payloads.emplace_back(*ready, &(*ready)->material);
                }
                result->parts.push_back({.part     = part,
                                         .mesh     = {.resource = meshKey, .bindingRevision = 1},
                                         .material = {.resource = materials.at(materialId), .bindingRevision = 1},
                                         .surface  = surfaces.at(materialId)});
            }
            uint64_t                                        retainedBytes = 0;
            std::unordered_set<const ShaderStageArtifact *> retainedArtifacts;
            if (!ReserveMesh(*result, retainedBytes, retainedArtifacts))
                return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Scene asset CPU payload byte budget exceeded"};
            if (Revision() != loadedRevision)
                return {};
            cache.emplace(key, CacheEntry<SceneMeshResources>{result, Touch()});
            cachedBytes      = retainedBytes;
            chargedArtifacts = std::move(retainedArtifacts);
            return std::shared_ptr<const SceneMeshResources>(std::move(result));
        }

    } // namespace detail
} // namespace sky::aurora
