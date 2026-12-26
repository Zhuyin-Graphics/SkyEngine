#include <aurora/adaptor/renderer/SceneAssetSource.h>

#include "SceneAssetInternal.h"

#include <algorithm>
#include <atomic>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MaterialInstanceAsset.h>
#include <aurora/adaptor/assets/SkinResource.h>
#include <aurora/pipeline/GlobalVariantLayout.h>
#include <aurora/pipeline/SceneMaterialContract.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/ShaderVariantAssembler.h>
#include <aurora/renderer/ISkeletalRigSource.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderCompanion.h>
#include <aurora/shader/ShaderHash.h>
#include <aurora/shader/ShaderResolver.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <core/async/ThreadPool.h>
#include <cstring>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/BulkIoService.h>
#include <framework/interface/Interface.h>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace sky::aurora {
    namespace {
        RendererError Invalid(std::string message)
        {
            return {.code = RendererErrorCode::INVALID_ARGUMENT, .message = std::move(message)};
        }
        constexpr size_t   MAX_PROGRAM_ENTRIES = 4096;
        constexpr uint64_t MAX_MESH_BYTES      = 64ull * 1024 * 1024;

        bool ComputeSceneMeshBulkSpan(const Asset<Mesh> &asset,
                                      RendererInfo       info,
                                      bool              &outNeedsBulk,
                                      uint64_t          &outOffset,
                                      uint64_t          &outSize,
                                      RendererError     &outError)
        {
            outNeedsBulk = false;
            outOffset    = 0;
            outSize      = 0;
            const auto &data = asset.Data();
            if (data.HasSkinInputs()) {
                const auto status = data.Validate();
                if (!status) {
                    outError = Invalid(status.message);
                    return false;
                }
            }
            const auto     indexType = static_cast<IndexType>(data.indexType);
            const uint32_t indexSize = indexType == IndexType::U16 ? 2 : 4;
            if (!asset.GetUuid() || (info.deviceEpoch == 0u) || data.version != MeshAssetData::CURRENT_VERSION || (data.vertexCount == 0u) ||
                (data.vertexStride == 0u) || (data.indexCount == 0u) || data.vertexSize > MAX_MESH_BYTES || data.indexSize > MAX_MESH_BYTES ||
                data.vertexSize + data.indexSize > MAX_MESH_BYTES || data.vertexSize != uint64_t(data.vertexCount) * data.vertexStride ||
                (indexType != IndexType::U16 && indexType != IndexType::U32) || data.indexSize != uint64_t(data.indexCount) * indexSize ||
                data.attributes.empty() || data.attributes.size() > 16 || data.subMeshes.size() > 8192) {
                outError = Invalid("Static scene mesh has invalid ranges");
                return false;
            }
            if (data.extraLods.size() > MeshAssetData::MAX_EXTRA_LODS) {
                outError = Invalid("Scene mesh extra LOD count exceeds maximum");
                return false;
            }

            uint64_t minOffset = std::numeric_limits<uint64_t>::max();
            uint64_t maxEnd    = 0;
            const auto addRange = [&](uint64_t offset, uint64_t size) -> bool {
                if (size == 0) {
                    return true;
                }
                if (offset > std::numeric_limits<uint64_t>::max() - size) {
                    outError = Invalid("Scene mesh bulk slice overflows offset range");
                    return false;
                }
                minOffset = std::min(minOffset, offset);
                maxEnd    = std::max(maxEnd, offset + size);
                return true;
            };
            if (data.vertexData.empty() && !addRange(data.vertexOffset, data.vertexSize)) {
                return false;
            }
            if (data.indexData.empty() && !addRange(data.indexOffset, data.indexSize)) {
                return false;
            }
            float prevDistance = 0.f;
            for (size_t lodIdx = 0; lodIdx < data.extraLods.size(); ++lodIdx) {
                const auto &extra = data.extraLods[lodIdx];
                if (!std::isfinite(extra.distance) || extra.distance <= prevDistance || (extra.indexCount == 0u) ||
                    extra.indexSize != uint64_t(extra.indexCount) * indexSize || extra.subMeshes.size() != data.subMeshes.size()) {
                    outError = Invalid("Scene mesh extra LOD has invalid ranges");
                    return false;
                }
                prevDistance = extra.distance;
                const bool hasInline = lodIdx < data.extraLodIndexData.size() && !data.extraLodIndexData[lodIdx].empty();
                if (!hasInline && !addRange(extra.indexOffset, extra.indexSize)) {
                    return false;
                }
            }
            if (minOffset < maxEnd) {
                const uint64_t span = maxEnd - minOffset;
                if (span > MAX_MESH_BYTES * (2ull + data.extraLods.size())) {
                    outError = Invalid("Scene mesh bulk span exceeds budget");
                    return false;
                }
                outNeedsBulk = true;
                outOffset    = minOffset;
                outSize      = span;
            }
            return true;
        }

        std::variant<RendererError, RenderResourcePayload> ConvertSceneMeshWithBulk(const Asset<Mesh>       &asset,
                                                                                    RendererInfo             info,
                                                                                    std::span<const uint8_t> bulkBytes,
                                                                                    uint64_t                 bulkBaseOffset)
        {
            bool          needsBulk = false;
            uint64_t      spanOff   = 0;
            uint64_t      spanSize  = 0;
            RendererError error;
            if (!ComputeSceneMeshBulkSpan(asset, info, needsBulk, spanOff, spanSize, error)) {
                return error;
            }
            const auto    &data      = asset.Data();
            const auto     indexType = static_cast<IndexType>(data.indexType);
            const uint32_t indexSize = indexType == IndexType::U16 ? 2 : 4;
            const auto     sliceFromBulk = [&](uint64_t offset, uint64_t size, std::vector<uint8_t> &out) -> bool {
                if (offset < bulkBaseOffset) {
                    return false;
                }
                const uint64_t rel = offset - bulkBaseOffset;
                if (rel > bulkBytes.size() || size > bulkBytes.size() - rel) {
                    return false;
                }
                out.assign(bulkBytes.begin() + static_cast<ptrdiff_t>(rel), bulkBytes.begin() + static_cast<ptrdiff_t>(rel + size));
                return true;
            };

            std::vector<uint8_t> vertices;
            if (!data.vertexData.empty()) {
                vertices = data.vertexData;
            } else if (!sliceFromBulk(data.vertexOffset, data.vertexSize, vertices)) {
                return Invalid("Scene mesh bulk read is incomplete");
            }
            std::vector<uint8_t> indices;
            if (!data.indexData.empty()) {
                indices = data.indexData;
            } else if (!sliceFromBulk(data.indexOffset, data.indexSize, indices)) {
                return Invalid("Scene mesh bulk read is incomplete");
            }
            if (vertices.size() != data.vertexSize || indices.size() != data.indexSize) {
                return Invalid("Scene mesh bulk read is incomplete");
            }
            RenderResourcePayload result;
            result.resource        = {.product = asset.GetUuid(), .revision = 1, .usageVariant = 1, .deviceEpoch = info.deviceEpoch};
            result.format          = Name("runtime-mesh");
            result.metadata.bounds = data.bounds.ToAABB();
            if (!IsValidRenderResourceMetadata(result.metadata)) {
                return Invalid("Scene mesh bounds are invalid");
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
                    return Invalid("Scene mesh vertex attributes are invalid");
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
                        return Invalid("UV channel semantics require semantic index zero");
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
                return Invalid("Scene mesh requires float3 POSITION");
            }
            if (data.HasSkinInputs()) {
                const auto joints    = std::ranges::find(data.attributes, uint8_t(VertexSemantic::JOINTS), &MeshVertexAttributeData::semantic);
                const auto weights   = std::ranges::find(data.attributes, uint8_t(VertexSemantic::WEIGHTS), &MeshVertexAttributeData::semantic);
                const auto positions = std::ranges::find(data.attributes, uint8_t(VertexSemantic::POSITION), &MeshVertexAttributeData::semantic);
                if (joints->semanticIndex || weights->semanticIndex || positions->semanticIndex) {
                    return Invalid("Skin vertex inputs require semantic index zero");
                }
            }
            const auto appendLod = [&](const std::vector<uint8_t> &lodBytes, uint32_t lodIndexCount,
                                       const std::vector<MeshSubMeshData> &lodSubMeshes) -> std::optional<RendererError> {
                const auto alignedOffset = (result.bytes.size() + 3ull) & ~3ull;
                if (alignedOffset > MAX_MESH_BYTES || lodBytes.size() > MAX_MESH_BYTES - alignedOffset) {
                    return Invalid("Scene mesh LOD payload exceeds buffer limit");
                }
                result.bytes.resize(alignedOffset);
                result.bytes.insert(result.bytes.end(), lodBytes.begin(), lodBytes.end());
                // Buffer uploads require four-byte size alignment, including odd U16 index counts.
                result.bytes.resize((result.bytes.size() + 3ull) & ~3ull);
                RenderMeshLod lod{.offset = alignedOffset, .size = lodBytes.size(), .type = indexType, .command = {.indexCount = lodIndexCount}};
                for (const auto &section : lodSubMeshes) {
                    if ((section.indexCount == 0u) || section.indexOffset > lodIndexCount || section.indexCount > lodIndexCount - section.indexOffset) {
                        return Invalid("Scene mesh section exceeds its index range");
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
            float prevDistance = 0.f;
            for (size_t lodIdx = 0; lodIdx < data.extraLods.size(); ++lodIdx) {
                const auto &extra = data.extraLods[lodIdx];
                if (!std::isfinite(extra.distance) || extra.distance <= prevDistance || (extra.indexCount == 0u) ||
                    extra.indexSize != uint64_t(extra.indexCount) * indexSize || extra.subMeshes.size() != data.subMeshes.size()) {
                    return Invalid("Scene mesh extra LOD has invalid ranges");
                }
                prevDistance = extra.distance;
                std::vector<uint8_t> lodIndices;
                if (lodIdx < data.extraLodIndexData.size() && !data.extraLodIndexData[lodIdx].empty()) {
                    lodIndices = data.extraLodIndexData[lodIdx];
                } else if (!sliceFromBulk(extra.indexOffset, extra.indexSize, lodIndices)) {
                    return Invalid("Scene mesh extra LOD indices are missing or truncated");
                }
                if (lodIndices.size() != extra.indexSize) {
                    return Invalid("Scene mesh extra LOD indices are missing or truncated");
                }
                if (const auto err = appendLod(lodIndices, extra.indexCount, extra.subMeshes)) {
                    return *err;
                }
                result.metadata.lodDistances.push_back(extra.distance);
            }
            return result;
        }
    } // namespace
    std::variant<RendererError, RenderResourcePayload> ConvertSceneMesh(const Asset<Mesh> &asset, RendererInfo info)
    {
        bool          needsBulk = false;
        uint64_t      spanOff   = 0;
        uint64_t      spanSize  = 0;
        RendererError error;
        if (!ComputeSceneMeshBulkSpan(asset, info, needsBulk, spanOff, spanSize, error)) {
            return error;
        }
        std::vector<uint8_t> bulk;
        if (needsBulk) {
            bulk = asset.ReadBulk(spanOff, spanSize);
            if (bulk.size() != spanSize) {
                return Invalid("Scene mesh bulk read is incomplete");
            }
        }
        return ConvertSceneMeshWithBulk(asset, info, bulk, spanOff);
    }

    namespace {
        class SceneAssetSource final : public ISceneResourceSource {
            template <typename T>
            struct CacheEntry {
                std::shared_ptr<const T> value;
                uint64_t                 used = 0;
            };
            struct ResolveScope {
                explicit ResolveScope(SceneAssetSource &source, const Uuid &geometry = {}) : source(source), geometry(geometry)
                {
                    ++source.resolveDepth;
                    if (geometry)
                        source.resolvingGeometry.push_back(geometry);
                }
                ~ResolveScope()
                {
                    if (geometry)
                        source.resolvingGeometry.pop_back();
                    if (--source.resolveDepth == 0 && source.pruneAssets)
                        source.PruneAssets();
                }
                SceneAssetSource &source;
                Uuid              geometry;
            };
            struct AssetWatch final : IAssetEvent {
                AssetWatch(Uuid id, SceneAssetSource &source) : id(id), source(source)
                {
                    AssetEvent::Connect(id, this);
                }
                ~AssetWatch()
                {
                    AssetEvent::DisConnect(id, this);
                }
                void OnAssetReload() override
                {
                    source.MarkWatchedReload(id);
                }
                void OnAssetReset() override
                {
                    ++source.revision;
                }
                Uuid              id;
                SceneAssetSource &source;
            };

        public:
            uint64_t CachedCpuPayloadBytes() const override
            {
                return cachedBytes;
            }
            static uint64_t CurrentRigSerial()
            {
                const auto *rigSource = Interface<ISkeletalRigSource>::Get()->GetApi();
                return rigSource ? rigSource->GetChangeSerial() : 0u;
            }
            uint64_t Revision() const override
            {
                return revision.load() + watchedSerial.load() + AssetManager::Get()->GetProductChangeSerial() + CurrentRigSerial();
            }
            void MarkWatchedReload(const Uuid &id)
            {
                {
                    std::lock_guard<std::mutex> lock(watchMutex);
                    watchedDirty.insert(id);
                }
                ++watchedSerial;
            }
            bool Invalidate(const Uuid &) override
            {
                ++revision;
                return true;
            }
            std::optional<AABB> MeshBounds(const Uuid &id) const override
            {
                const auto found = bounds.find(id);
                return found == bounds.end() ? std::optional<AABB>{} : found->second;
            }
            void OnResourceResident(const RenderResourceKey &key) override
            {
                // Process-shared Asset<Texture> bulk stays intact for sibling views/resets; BulkIoService bounds FDs.
                (void)key;
            }
            void CancelAllPendingBulk()
            {
                for (auto &[key, job] : pendingMeshJobs) {
                    (void)key;
                    if (job && job->cancelToken) {
                        job->cancelToken->Cancel();
                    }
                }
                pendingMeshJobs.clear();
                for (auto &[key, job] : pendingImageJobs) {
                    (void)key;
                    if (job && job->cancelToken) {
                        job->cancelToken->Cancel();
                    }
                }
                pendingImageJobs.clear();
            }
            void Refresh()
            {
                const auto *rigSource     = Interface<ISkeletalRigSource>::Get()->GetApi();
                const auto  rigSerial     = rigSource ? rigSource->GetChangeSerial() : 0u;
                const auto  manual        = revision.load();
                const auto  watched       = watchedSerial.load();
                const auto  productSerial = AssetManager::Get()->GetProductChangeSerial();
                const bool  rigPtrChanged = rigSource != lastRigSource;
                if (rigPtrChanged) {
                    skeletalCache.clear();
                    cachedRigGenerations.clear();
                    skinBindings.PruneExpired();
                    lastRigSource = rigSource;
                    lastRigSerial = rigSerial;
                } else if (rigSerial != lastRigSerial) {
                    if (productSerial == lastProductSerial) {
                        // A custom ISkeletalRigSource changed independently of AssetManager product updates.
                        skeletalCache.clear();
                        cachedRigGenerations.clear();
                        skinBindings.PruneExpired();
                    }
                    lastRigSerial = rigSerial;
                }
                const auto current = manual + watched + productSerial + rigSerial;
                if (current == loadedRevision && !rigPtrChanged) {
                    return;
                }
                std::unordered_set<Uuid> watchedChanged;
                {
                    std::lock_guard<std::mutex> lock(watchMutex);
                    watchedChanged.swap(watchedDirty);
                }
                std::vector<Uuid> changed;
                std::vector<Uuid> directChanged;
                if (manual == lastManualRevision && AssetManager::Get()->ConsumeProductChanges(lastProductSerial, changed, &directChanged)) {
                    std::unordered_set<Uuid> dirtyAssets(directChanged.begin(), directChanged.end());
                    dirtyAssets.insert(watchedChanged.begin(), watchedChanged.end());
                    auto *mgr = AssetManager::Get();
                    for (const auto &[rigId, gen] : cachedRigGenerations) {
                        if (mgr && mgr->GetAssetGeneration(rigId) != gen) {
                            dirtyAssets.insert(rigId);
                        }
                    }
                    if (!dirtyAssets.empty() || !changed.empty()) {
                        // Expand dirtyMaterials strictly along tracked texture/parent -> material edges.
                        std::unordered_set<Uuid> dirtyMaterials;
                        std::queue<Uuid>         matQueue;
                        for (const auto &id : dirtyAssets) {
                            if (dirtyMaterials.insert(id).second) {
                                matQueue.push(id);
                            }
                        }
                        while (!matQueue.empty()) {
                            const Uuid cur = matQueue.front();
                            matQueue.pop();
                            if (const auto rev = assetToMaterials.find(cur); rev != assetToMaterials.end()) {
                                for (const auto &matId : rev->second) {
                                    if (dirtyMaterials.insert(matId).second) {
                                        matQueue.push(matId);
                                    }
                                }
                            }
                        }

                        std::unordered_set<Uuid> dirtyMeshBindings(dirtyAssets.begin(), dirtyAssets.end());
                        for (const auto &matId : dirtyMaterials) {
                            if (const auto rev = materialToMeshes.find(matId); rev != materialToMeshes.end()) {
                                dirtyMeshBindings.insert(rev->second.begin(), rev->second.end());
                            }
                        }

                        for (auto it = pendingImageJobs.begin(); it != pendingImageJobs.end();) {
                            if (dirtyAssets.contains(std::get<0>(it->first))) {
                                if (it->second && it->second->cancelToken) {
                                    it->second->cancelToken->Cancel();
                                }
                                it = pendingImageJobs.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        for (auto it = pendingMeshJobs.begin(); it != pendingMeshJobs.end();) {
                            if (dirtyAssets.contains(std::get<0>(it->first))) {
                                if (it->second && it->second->cancelToken) {
                                    it->second->cancelToken->Cancel();
                                }
                                it = pendingMeshJobs.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        for (auto it = imageCache.begin(); it != imageCache.end();) {
                            it = dirtyAssets.contains(std::get<0>(it->first)) ? imageCache.erase(it) : std::next(it);
                        }
                        for (auto it = materialCache.begin(); it != materialCache.end();) {
                            const Uuid matId = std::get<0>(it->first);
                            if (dirtyMaterials.contains(matId)) {
                                UnlinkMaterialDeps(matId);
                                it = materialCache.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        for (auto it = skeletalCache.begin(); it != skeletalCache.end();) {
                            const auto &meshId        = std::get<0>(it->first);
                            const auto &overrideMatId = std::get<1>(it->first);
                            const auto &skinId        = std::get<2>(it->first);
                            const auto &rigId         = std::get<3>(it->first);
                            const bool  geomOrRigDirty =
                                dirtyAssets.contains(meshId) || dirtyAssets.contains(skinId) || dirtyAssets.contains(rigId);
                            bool matDirty = dirtyMaterials.contains(overrideMatId);
                            if (!matDirty && it->second.value && it->second.value->geometry) {
                                for (const auto &part : it->second.value->geometry->parts) {
                                    if (dirtyMaterials.contains(part.material.resource.product)) {
                                        matDirty = true;
                                        break;
                                    }
                                }
                            }
                            if (geomOrRigDirty || matDirty) {
                                if (geomOrRigDirty) {
                                    dirtyAssets.insert(meshId);
                                    dirtyAssets.insert(skinId);
                                    dirtyAssets.insert(rigId);
                                    dirtyMeshBindings.insert(meshId);
                                }
                                it = skeletalCache.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        for (auto it = cache.begin(); it != cache.end();) {
                            const auto &meshId        = std::get<0>(it->first);
                            const auto &overrideMatId = std::get<1>(it->first);
                            bool        affected      = dirtyMeshBindings.contains(meshId) || dirtyMaterials.contains(overrideMatId);
                            if (!affected && it->second.value) {
                                for (const auto &part : it->second.value->parts) {
                                    if (dirtyMaterials.contains(part.material.resource.product)) {
                                        affected = true;
                                        break;
                                    }
                                }
                            }
                            if (affected) {
                                it = cache.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        // Preserve meshPayloads across texture/material edits; only invalidate when the mesh asset itself changed.
                        for (auto it = meshPayloads.begin(); it != meshPayloads.end();) {
                            it = dirtyAssets.contains(std::get<0>(it->first)) ? meshPayloads.erase(it) : std::next(it);
                        }
                        for (const auto &id : dirtyAssets) {
                            assets.erase(id);
                            watches.erase(id);
                            bounds.erase(id);
                            cachedRigGenerations.erase(id);
                        }
                        skinBindings.PruneExpired();
                        RecountPayloads();
                    }
                    loadedRevision = manual + watched + lastProductSerial + lastRigSerial;
                    return;
                }
                CancelAllPendingBulk();
                cache.clear();
                meshPayloads.clear();
                chargedArtifacts.clear();
                materialCache.clear();
                materialDeps.clear();
                assetToMaterials.clear();
                materialToMeshes.clear();
                cachedRigGenerations.clear();
                programs.clear();
                skeletalCache.clear();
                skinBindings.PruneExpired();
                imageCache.clear();
                assets.clear();
                watches.clear();
                bounds.clear();
                cachedBytes        = 0;
                pruneAssets        = false;
                lastManualRevision = manual;
                lastProductSerial  = AssetManager::Get()->GetProductChangeSerial();
                lastRigSource      = Interface<ISkeletalRigSource>::Get()->GetApi();
                lastRigSerial      = lastRigSource ? lastRigSource->GetChangeSerial() : 0u;
                loadedRevision     = manual + watched + lastProductSerial + lastRigSerial;
            }
            SceneAssetSource(ShaderResources                                      inShaders,
                             std::function<AssetPtr(const Uuid &)>                load,
                             std::shared_ptr<const SceneMaterialCapabilitySource> capabilities,
                             SceneMaterialCompilation                             compilation,
                             SceneAssetSourceLimits                               inLimits)
                : shaders(std::move(inShaders)), loader(std::move(load)), capabilities(std::move(capabilities)), limits(inLimits),
                  asyncMode(compilation == SceneMaterialCompilation::Asynchronous)
            {
                if (!shaders.sources) {
                    shaders.sources = std::make_shared<ShaderFileSystem>();
                }
                if (asyncMode)
                    compilerPool = std::make_unique<ThreadPool>(1);
            }
            ~SceneAssetSource() override
            {
                CancelAllPendingBulk();
                programs.clear();
                if (compilerPool)
                    compilerPool->WaitIdle();
            }
            SceneResourceResult ResolveMesh(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info) override
            {
                return ResolveGeometry(id, overrideMaterial, info, false, false);
            }
            SceneResourceResult ResolveInstancedMesh(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info) override
            {
                return ResolveGeometry(id, overrideMaterial, info, false, true);
            }
            SceneMaterialResult ResolveMaterial(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal) override
            {
                ResolveScope resolving(*this);
                Refresh();
                return ResolveMaterialData(id, info, vertexMask, skeletal);
            }
            SceneMaterialResult ResolveMaterialData(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal)
            {
                if (!id || !info.deviceEpoch)
                    return Invalid("Scene material requires an explicit asset and live device epoch");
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
                Uuid                     parentMaterialId;
                loaded = Load(id);
                if (!loaded || loaded->GetStatus() == AssetBase::Status::FAILED)
                    return LoadFailure(id, "Scene material asset is missing or failed");
                if (!loaded->IsLoaded())
                    return {};
                if (loaded->GetUuid() != id)
                    return Invalid("Scene material loader returned a different asset identity");
                if (loaded->GetType() == AssetTraits<Material>::ASSET_TYPE) {
                    material = &std::static_pointer_cast<Asset<Material>>(loaded)->Data();
                } else if (loaded->GetType() == AssetTraits<MaterialInstance>::ASSET_TYPE) {
                    const auto &instance = std::static_pointer_cast<Asset<MaterialInstance>>(loaded)->Data();
                    if (instance.version != MaterialInstanceAssetData::CURRENT_VERSION || !instance.material)
                        return Invalid("Scene material instance has an incompatible version or missing parent");
                    parentMaterialId  = instance.material;
                    const auto parent = Load(instance.material);
                    if (!parent || !(parent->GetType() == AssetTraits<Material>::ASSET_TYPE) || parent->GetStatus() == AssetBase::Status::FAILED)
                        return LoadFailure(instance.material, "Scene material instance parent is missing or invalid");
                    if (!parent->IsLoaded())
                        return {};
                    if (parent->GetUuid() != instance.material)
                        return Invalid("Scene material parent loader returned a different asset identity");
                    instanceMaterial = std::static_pointer_cast<Asset<Material>>(parent)->Data();
                    std::set<std::string> overrides;
                    for (const auto &value : instance.valueOverrides) {
                        const auto property = std::ranges::find(instanceMaterial.properties, value.name, &MaterialPropertyData::name);
                        if (property == instanceMaterial.properties.end() || !overrides.insert(value.name).second || property->type != value.type ||
                            !MaterialPropertyValueMatches(value.type, value.value) || IsTextureProperty(value.type))
                            return Invalid("Material instance value override has an unknown name or incompatible semantic type");
                        property->value = value.value;
                    }
                    for (const auto &texture : instance.textureOverrides) {
                        const auto property = std::ranges::find(instanceMaterial.properties, texture.name, &MaterialPropertyData::name);
                        if (property == instanceMaterial.properties.end() || !overrides.insert(texture.name).second ||
                            !IsTextureProperty(property->type))
                            return Invalid("Material instance texture override has an unknown name or incompatible semantic type");
                        property->value = texture.texture;
                    }
                    instanceOverrides = std::move(overrides);
                    material          = &instanceMaterial;
                } else {
                    return Invalid("Scene material asset type mismatch");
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
                for (const auto &key : payload.material->schema.keys)
                    if (key.kind == MaterialKeyKind::OPTION && instanceOverrides.contains(key.name))
                        return Invalid("MaterialInstance cannot override a static Shader option: " + key.name);
                result->material = std::move(payload);
                result->surface  = capabilities && capabilities->resolve ? capabilities->resolve(id, *material, loadedRevision) : SceneSurfaceFacts{};
                const auto opaque = std::find_if(material->techniques.begin(), material->techniques.end(),
                                                 [](const auto &technique) { return technique.tag == "opaque"; });
                if (opaque == material->techniques.end() || !opaque->renderState.depthStencil.depthTest ||
                    !opaque->renderState.depthStencil.depthWrite ||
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
                if (parentMaterialId) {
                    RecordMaterialDep(parentMaterialId, id);
                }
                for (const auto &dep : result->dependencies) {
                    if (dep && dep->resource.product) {
                        RecordMaterialDep(dep->resource.product, id);
                    }
                }
                return std::shared_ptr<const SceneMaterialResources>(std::move(result));
            }
            SceneSkeletalResult
            ResolveSkeletal(const Uuid &id, const Uuid &material, const Uuid &skinId, const Uuid &rigId, RendererInfo info) override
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
                    return Invalid("Skeletal mesh Skin failed to load");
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
                    return Invalid(rig.diagnostic.empty() ? "Skeletal mesh Skeleton failed to resolve" : rig.diagnostic);
                }
                const auto mesh = std::static_pointer_cast<Asset<Mesh>>(assets.at(id));
                SkinStatus skinStatus;
                const auto skin = FetchOrCreateSkinByAsset(std::static_pointer_cast<Asset<Skin>>(skinAsset), &skinStatus);
                if (!skin) {
                    return Invalid(skinStatus.message);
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
                    return Invalid(skinStatus.message);
                }
                result->geometry        = *ready;
                result->skeleton        = {rigId, rig.version.generation, rig.version.revision, rig.targetLayout.signature};
                result->referenceModels = std::move(rig.targetLayout.referenceModels);
                result->slotBounds      = data.slotBounds;
                if (Revision() != loadedRevision)
                    return {};
                skeletalCache.emplace(key, CacheEntry<SceneSkeletalResources>{result, Touch()});
                if (auto *mgr = AssetManager::Get(); mgr && rigId) {
                    cachedRigGenerations[rigId] = mgr->GetAssetGeneration(rigId);
                }
                return std::shared_ptr<const SceneSkeletalResources>(std::move(result));
            }
            SceneResourceResult ResolveGeometry(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info, bool skeletal, bool instanced)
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
                    return Invalid("Scene mesh asset type mismatch");
                }
                if (asset->GetStatus() == AssetBase::Status::FAILED) {
                    return Invalid("Scene mesh asset load failed");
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
                    std::variant<RendererError, RenderResourcePayload> converted;
                    if (asyncMode) {
                        bool          needsBulk = false;
                        uint64_t      spanOff   = 0;
                        uint64_t      spanSize  = 0;
                        RendererError spanErr;
                        if (!ComputeSceneMeshBulkSpan(*meshAsset, info, needsBulk, spanOff, spanSize, spanErr)) {
                            return spanErr;
                        }
                        if (!needsBulk) {
                            converted = ConvertSceneMeshWithBulk(*meshAsset, info, {}, 0);
                        } else {
                            if (!PollAsyncBulkJob(
                                    pendingMeshJobs, payloadKey, meshAsset, spanOff, spanSize,
                                    [meshAsset, info, spanOff](const std::vector<uint8_t> &bytes) {
                                        return ConvertSceneMeshWithBulk(*meshAsset, info, bytes, spanOff);
                                    },
                                    Invalid("Scene mesh bulk read is incomplete"), converted)) {
                                return {};
                            }
                        }
                    } else {
                        converted = ConvertSceneMesh(*meshAsset, info);
                    }
                    if (const auto *error = std::get_if<RendererError>(&converted))
                        return *error;
                    auto payload                                          = std::move(std::get<RenderResourcePayload>(converted));
                    payload.resource.revision                             = meshAsset->GetRevision();
                    uint64_t                                        bytes = 0;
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
                        return Invalid("Scene mesh material slot exceeds its table");
                    }
                    Uuid materialId;
                    if (slot == 0 && overrideMaterial) {
                        materialId = overrideMaterial;
                    } else if (!data.materials.empty() && data.materials[slot]) {
                        materialId = data.materials[slot];
                    }
                    if (!materialId)
                        return Invalid("Scene mesh requires cooked material slots or an explicit override; recook this asset");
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
                if (overrideMaterial) {
                    materialToMeshes[overrideMaterial].insert(id);
                }
                for (const auto &part : result->parts) {
                    if (part.material.resource.product) {
                        materialToMeshes[part.material.resource.product].insert(id);
                    }
                }
                cachedBytes      = retainedBytes;
                chargedArtifacts = std::move(retainedArtifacts);
                return std::shared_ptr<const SceneMeshResources>(std::move(result));
            }
            SceneImageResult ResolveImage(const Uuid &id, RendererInfo info, SceneImageUsage usage) override
            {
                ResolveScope resolving(*this);
                Refresh();
                const auto key = std::tuple{id, info.backend, info.deviceEpoch, usage};
                if (const auto found = imageCache.find(key); found != imageCache.end()) {
                    found->second.used = Touch();
                    return found->second.value;
                }
                if (limits.maxResourceEntries != 0 && imageCache.size() >= limits.maxResourceEntries) {
                    return RendererError{.code = RendererErrorCode::OUT_OF_MEMORY, .message = "Environment asset cache budget exceeded"};
                }
                const auto asset = Load(id);
                if (!asset || !(asset->GetType() == AssetTraits<Texture>::ASSET_TYPE)) {
                    return LoadFailure(id, "Environment image asset type mismatch or missing asset");
                }
                if (asset->GetStatus() == AssetBase::Status::FAILED) {
                    return Invalid("Environment image asset load failed");
                }
                if (!asset->IsLoaded()) {
                    return {};
                }
                const auto                                         texAsset = std::static_pointer_cast<Asset<Texture>>(asset);
                std::variant<RendererError, RenderResourcePayload> converted;
                if (asyncMode) {
                    bool          needsBulk = false;
                    uint64_t      spanOff   = 0;
                    uint64_t      spanSize  = 0;
                    RendererError spanErr;
                    if (!detail::ComputeSceneImageBulkSpan(*texAsset, info, usage, needsBulk, spanOff, spanSize, spanErr)) {
                        return spanErr;
                    }
                    if (!needsBulk) {
                        converted = detail::ConvertSceneImageWithBulk(*texAsset, info, usage, {}, 0);
                    } else {
                        if (!PollAsyncBulkJob(
                                pendingImageJobs, key, texAsset, spanOff, spanSize,
                                [texAsset, info, usage, spanOff](const std::vector<uint8_t> &bytes) {
                                    return detail::ConvertSceneImageWithBulk(*texAsset, info, usage, bytes, spanOff);
                                },
                                RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment mip bulk read is incomplete"},
                                converted)) {
                            return {};
                        }
                    }
                } else {
                    converted = ConvertSceneImage(*texAsset, info, usage);
                }
                if (const auto *error = std::get_if<RendererError>(&converted)) {
                    return *error;
                }
                std::get<RenderResourcePayload>(converted).resource.revision = loadedRevision;
                auto     result = std::make_shared<const RenderResourcePayload>(std::move(std::get<RenderResourcePayload>(converted)));
                uint64_t bytes  = 0;
                std::unordered_set<const ShaderStageArtifact *> artifacts;
                if (!ReservePayload(*result, bytes, artifacts)) {
                    return RendererError{.code = RendererErrorCode::OUT_OF_MEMORY, .message = "Scene asset CPU byte budget exceeded"};
                }
                if (Revision() != loadedRevision)
                    return {};
                cachedBytes += bytes;
                chargedArtifacts = std::move(artifacts);
                imageCache.emplace(key, CacheEntry<RenderResourcePayload>{result, Touch()});
                return result;
            }

        private:
            struct PendingBulkJob {
                Uuid                                               assetInstance;
                BulkReadTokenPtr                                   cancelToken;
                std::atomic<bool>                                  ready{false};
                std::variant<RendererError, RenderResourcePayload> result;
            };
            void RecordMaterialDep(const Uuid &depId, const Uuid &matId)
            {
                if (!depId || !matId) {
                    return;
                }
                assetToMaterials[depId].insert(matId);
                materialDeps[matId].insert(depId);
            }
            void UnlinkMaterialDeps(const Uuid &matId)
            {
                const auto it = materialDeps.find(matId);
                if (it == materialDeps.end()) {
                    return;
                }
                for (const auto &depId : it->second) {
                    if (const auto rev = assetToMaterials.find(depId); rev != assetToMaterials.end()) {
                        rev->second.erase(matId);
                        if (rev->second.empty()) {
                            assetToMaterials.erase(rev);
                        }
                    }
                }
                materialDeps.erase(it);
            }
            uint64_t Touch()
            {
                if (useClock == std::numeric_limits<uint64_t>::max()) {
                    std::vector<uint64_t *> uses;
                    for (auto &[key, entry] : cache)
                        uses.push_back(&entry.used);
                    for (auto &[key, entry] : materialCache)
                        uses.push_back(&entry.used);
                    for (auto &[key, entry] : imageCache)
                        uses.push_back(&entry.used);
                    for (auto &[key, entry] : skeletalCache)
                        uses.push_back(&entry.used);
                    std::sort(uses.begin(), uses.end(), [](const auto *a, const auto *b) { return *a < *b; });
                    useClock = 0;
                    for (auto *use : uses)
                        *use = ++useClock;
                }
                return ++useClock;
            }
            template <typename Map>
            void EvictLeastUsed(Map &entries)
            {
                const auto oldest =
                    std::min_element(entries.begin(), entries.end(), [](const auto &a, const auto &b) { return a.second.used < b.second.used; });
                entries.erase(oldest);
                pruneAssets = true;
                PruneUnusedMeshPayloads();
                RecountPayloads();
            }
            bool EvictOldest()
            {
                const auto older    = [](const auto &a, const auto &b) { return a.second.used < b.second.used; };
                const auto mesh     = std::min_element(cache.begin(), cache.end(), older);
                const auto material = std::min_element(materialCache.begin(), materialCache.end(), older);
                const auto image    = std::min_element(imageCache.begin(), imageCache.end(), older);
                const auto skeletal = std::min_element(skeletalCache.begin(), skeletalCache.end(), older);
                uint64_t   oldest   = std::numeric_limits<uint64_t>::max();
                int        winner   = -1;
                if (mesh != cache.end() && mesh->second.used <= oldest) {
                    oldest = mesh->second.used;
                    winner = 0;
                }
                if (material != materialCache.end() && material->second.used < oldest) {
                    oldest = material->second.used;
                    winner = 1;
                }
                if (image != imageCache.end() && image->second.used < oldest) {
                    oldest = image->second.used;
                    winner = 2;
                }
                if (skeletal != skeletalCache.end() && skeletal->second.used < oldest) {
                    oldest = skeletal->second.used;
                    winner = 3;
                }
                if (winner < 0)
                    return false;
                if (winner == 0)
                    cache.erase(mesh);
                else if (winner == 1)
                    materialCache.erase(material);
                else if (winner == 2)
                    imageCache.erase(image);
                else
                    skeletalCache.erase(skeletal);
                pruneAssets = true;
                PruneUnusedMeshPayloads();
                RecountPayloads();
                return true;
            }
            void PruneUnusedMeshPayloads()
            {
                std::unordered_set<const RenderResourcePayload *> retained;
                for (const auto &[key, entry] : cache)
                    for (const auto &payload : entry.value->payloads)
                        retained.insert(payload.get());
                for (const auto &[key, entry] : skeletalCache)
                    for (const auto &payload : entry.value->geometry->payloads)
                        retained.insert(payload.get());
                // Nested material resolution may evict tuples before the current mesh is installed.
                const auto removed = std::erase_if(meshPayloads, [&](const auto &entry) {
                    return !retained.contains(entry.second.get()) &&
                           std::find(resolvingGeometry.begin(), resolvingGeometry.end(), std::get<0>(entry.first)) == resolvingGeometry.end();
                });
                pruneAssets |= removed != 0;
            }
            template <typename F>
            void VisitPayloads(F &&visit) const
            {
                for (const auto &[key, payload] : meshPayloads)
                    visit(*payload);
                for (const auto &[key, entry] : imageCache)
                    visit(*entry.value);
                for (const auto &[key, entry] : materialCache) {
                    visit(entry.value->material);
                    for (const auto &payload : entry.value->dependencies)
                        visit(*payload);
                }
                for (const auto &[key, entry] : cache)
                    for (const auto &payload : entry.value->payloads)
                        visit(*payload);
                for (const auto &[key, entry] : skeletalCache)
                    for (const auto &payload : entry.value->geometry->payloads)
                        visit(*payload);
            }
            void
            MeasurePayloads(const SceneMeshResources *candidate, uint64_t &bytes, std::unordered_set<const ShaderStageArtifact *> &artifacts) const
            {
                bytes = 0;
                artifacts.clear();
                std::unordered_set<const RenderResourcePayload *> counted;
                const auto                                        add = [&](const auto &payload) {
                    if (!counted.insert(&payload).second)
                        return;
                    const auto size = RenderResourceCpuBytes(payload, &artifacts);
                    bytes           = size > UINT64_MAX - bytes ? UINT64_MAX : bytes + size;
                };
                VisitPayloads(add);
                if (candidate)
                    for (const auto &payload : candidate->payloads)
                        add(*payload);
            }
            void RecountPayloads()
            {
                MeasurePayloads(nullptr, cachedBytes, chargedArtifacts);
            }
            bool ReserveMesh(const SceneMeshResources &candidate, uint64_t &bytes, std::unordered_set<const ShaderStageArtifact *> &artifacts)
            {
                do {
                    MeasurePayloads(&candidate, bytes, artifacts);
                    if (limits.maxCachedPayloadBytes == 0 || bytes <= limits.maxCachedPayloadBytes)
                        return true;
                } while (EvictOldest());
                return false;
            }
            bool ReservePayload(const RenderResourcePayload &payload, uint64_t &bytes, std::unordered_set<const ShaderStageArtifact *> &artifacts)
            {
                do {
                    artifacts = chargedArtifacts;
                    bytes     = RenderResourceCpuBytes(payload, &artifacts);
                    if (limits.maxCachedPayloadBytes == 0 ||
                        (cachedBytes <= limits.maxCachedPayloadBytes && bytes <= limits.maxCachedPayloadBytes - cachedBytes))
                        return true;
                } while (EvictOldest());
                return false;
            }
            void PruneAssets()
            {
                // Cache eviction releases only its own references; snapshots, uploads and frames retain their payloads.
                std::set<Uuid>    retained;
                std::vector<Uuid> pending;
                const auto        keep = [&](const Uuid &id) {
                    if (assets.contains(id) && retained.insert(id).second)
                        pending.push_back(id);
                };
                VisitPayloads([&](const auto &payload) { keep(payload.resource.product); });
                for (const auto &[key, entry] : skeletalCache) {
                    keep(std::get<2>(key));
                }
                while (!pending.empty()) {
                    const auto id = pending.back();
                    pending.pop_back();
                    const auto &asset = assets.at(id);
                    for (const auto &dependency : asset->GetDependencies())
                        keep(dependency);
                    if (!asset->IsLoaded())
                        continue;
                    if (asset->GetType() == AssetTraits<MaterialInstance>::ASSET_TYPE)
                        keep(std::static_pointer_cast<Asset<MaterialInstance>>(asset)->Data().material);
                    else if (asset->GetType() == AssetTraits<Mesh>::ASSET_TYPE)
                        for (const auto &material : std::static_pointer_cast<Asset<Mesh>>(asset)->Data().materials)
                            keep(material);
                }
                std::erase_if(assets, [&](const auto &entry) {
                    if (retained.contains(entry.first) ||
                        (entry.second && !entry.second->IsLoaded() && entry.second->GetStatus() != AssetBase::Status::FAILED))
                        return false;
                    watches.erase(entry.first);
                    bounds.erase(entry.first);
                    return true;
                });
                pruneAssets = false;
            }
            RendererError LoadFailure(const Uuid &id, const char *message) const
            {
                if (limits.maxSceneAssets != 0 && !assets.contains(id) && assets.size() >= limits.maxSceneAssets)
                    return {RendererErrorCode::OUT_OF_MEMORY, "Scene asset cache budget exceeded"};
                return Invalid(message);
            }
            AssetPtr Load(const Uuid &id)
            {
                if (const auto found = assets.find(id); found != assets.end()) {
                    return found->second;
                }
                if (limits.maxSceneAssets != 0 && assets.size() >= limits.maxSceneAssets)
                    return {};
                auto result = loader(id);
                if (result) {
                    assets.emplace(id, result);
                    if (!watches.contains(id))
                        watches.emplace(id, std::make_unique<AssetWatch>(id, *this));
                }
                return result;
            }
            static std::variant<RendererError, ShaderDataValue> TypedProperty(const MaterialPropertyData &property)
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
                                return Invalid(std::move(error));
                            if constexpr (!std::is_integral_v<T>) {
                                for (size_t i = 0; i < data.bytes.size(); i += sizeof(float)) {
                                    float component;
                                    std::memcpy(&component, data.bytes.data() + i, sizeof(component));
                                    if (!std::isfinite(component))
                                        return Invalid("Material shader data must be finite");
                                }
                            }
                            return data;
                        }
                    },
                    property.value);
            }
            static std::optional<ShaderTarget> Target(API backend)
            {
                switch (backend) {
                case API::VULKAN: return ShaderTarget::SPIRV;
                case API::DX12: return ShaderTarget::DXIL;
                case API::METAL: return ShaderTarget::MSL;
                default: return {};
                }
            }
            const GlobalVariantLayout &PipelineLayout()
            {
                if (!pipelineLayoutReady) {
                    pipelineLayoutReady = (shaders.mode == ShaderResourceMode::PRODUCTS && shaders.products)
                                              ? pipelineLayout.LoadPublished(*shaders.products, &pipelineError)
                                              : pipelineLayout.Load(*shaders.sources, "aurora/config/pipeline_variants.slang", &pipelineError);
                }
                return pipelineLayout;
            }
            std::variant<RendererError, ShaderTechniqueVariant> ResolveTechniqueVariant(const ShaderTechnique                &technique,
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
                    return Invalid(error);
                }
                schema = SelectVariantDomain(schema, false);
                ShaderVariantSchema fragment;
                if (!resolver.ResolveSchema(technique.fragment.relativePath, static_cast<uint32_t>(*target), fragment, schemaFp, &error))
                    return Invalid(error);
                if (!MergeStageVariantSchemas(schema, SelectVariantDomain(fragment, false), schema, error))
                    return Invalid(error);
                ShaderVariant localValues = technique.variant;
                if (!AppendMaterialShaderOptions(schema, properties, localValues, error))
                    return Invalid(error);
                ShaderVariantInputs inputs;
                inputs.global         = &PipelineLayout();
                inputs.schema         = &schema;
                inputs.vertexMask     = mask;
                inputs.pipelineValues = &pipelineValues;
                inputs.shaderValues   = &localValues;
                ShaderVariantInfo info;
                if (!BuildShaderVariant(inputs, info, &error)) {
                    return Invalid(error);
                }
                ShaderTechniqueVariant result;
                result.macros         = std::move(info.values);
                result.vertexFeatures = inputs.vertexMask;
                result.variantHash    = info.variantHash;
                result.key            = info.key;
                result.dump           = result.macros.ToString();
                result.schema         = MergeVariantSchemas(schema, &PipelineLayout().schema);
                return result;
            }
            static uint64_t LayoutFingerprint(const ShaderReflection &reflection, uint64_t seed)
            {
                auto mix = [](uint64_t hash, uint64_t value) {
                    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
                    return hash;
                };
                for (const auto &input : reflection.vertexInputs) {
                    uint64_t value = static_cast<uint64_t>(input.location) << 32 | static_cast<uint64_t>(input.components) << 8 |
                                     static_cast<uint64_t>(input.scalarType);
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
            std::optional<RendererError> BindMaterialParameters(std::span<const MaterialPropertyData>                      properties,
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
                        return Invalid("Material key is ambiguous or stale: " + property->name);
                    const ShaderParameterEntry *entry = nullptr;
                    table.Resolve(handle, entry);
                    if (!entry)
                        return Invalid("Material parameter table entry is unavailable");
                    const auto declaration = std::ranges::find_if(program.reflection.declarations, [&](const auto &resource) {
                        return resource.set == entry->set && resource.binding == entry->binding;
                    });
                    if (declaration == program.reflection.declarations.end())
                        return Invalid("Material parameter has no logical declaration");
                    if (property->type == MaterialPropertyType::SAMPLER) {
                        const auto *sampler = std::get_if<Sampler::Descriptor>(&property->value);
                        if (!sampler || entry->kind != ShaderParameterKind::RESOURCE || entry->resourceType != ShaderResourceType::SAMPLER ||
                            declaration->count != 1 || declaration->descriptorArray || declaration->sampler != ShaderSamplerType::REGULAR)
                            return Invalid("Material sampler alias has an incompatible target");
                        technique.parameters.samplers.push_back({name, *sampler});
                    } else if (IsTextureProperty(property->type)) {
                        if (property->type != MaterialPropertyType::TEXTURE2D || entry->kind != ShaderParameterKind::RESOURCE ||
                            entry->resourceType != ShaderResourceType::SAMPLED_IMAGE || declaration->count != 1 || declaration->descriptorArray ||
                            declaration->texture.dimension != ShaderTextureDimension::D2 || declaration->texture.arrayed ||
                            declaration->texture.multisampled || declaration->texture.scalarType != ShaderScalarType::FLOAT ||
                            declaration->texture.components != 4)
                            return RendererError{.code    = RendererErrorCode::UNSUPPORTED,
                                                 .message = "Material images currently require ordinary 2D sampled textures"};
                        const bool  required = std::ranges::any_of(technique.variants, [&](const auto &variant) {
                            return std::ranges::any_of(variant.program.reflection.resources, [&](const auto &resource) {
                                return resource.set == entry->set && resource.binding == entry->binding;
                            });
                        });
                        const auto *id       = std::get_if<Uuid>(&property->value);
                        if (!id)
                            return Invalid("Material texture value has the wrong type");
                        if (!required)
                            continue;
                        if (!*id)
                            return Invalid("Active material texture asset is missing");
                        const auto resolved = ResolveImage(*id, info, SceneImageUsage::MATERIAL);
                        if (const auto *error = std::get_if<RendererError>(&resolved))
                            return *error;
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
                            return Invalid("Material data alias has an incompatible semantic type or array count");
                        technique.parameters.values.push_back({name, std::move(data)});
                    }
                }
                if (!ValidateRenderMaterialParameters(program, technique.parameters, info.deviceEpoch, error))
                    return Invalid(std::move(error));
                return {};
            }
            using CompiledProgram = std::variant<RendererError, RenderTechniqueData>;
            using ProgramKey      = std::tuple<API, std::string, std::string, std::string, std::string, uint64_t, std::string>;
            struct ProgramJob {
                CompiledProgram  result;
                std::atomic_bool ready{false};
            };
            struct ProgramInput {
                ShaderResources                            shaders;
                std::shared_ptr<const ShaderCompilerLease> compiler;
                API                                        backend;
                ShaderTechnique                            technique;
                ShaderTechniqueVariant                     variant;
                std::weak_ptr<ProgramJob>                  destination;
            };
            std::optional<CompiledProgram> PollProgram(API backend, const ShaderTechnique &technique, const ShaderTechniqueVariant &variant)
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
                if (programs.size() >= MAX_PROGRAM_ENTRIES)
                    return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Scene material program cache capacity exceeded"};
                const bool productsOnly = shaders.mode == ShaderResourceMode::PRODUCTS;
                const auto compiler     = productsOnly ? nullptr : ShaderCompilerFactory::Get().Acquire();
                if (!productsOnly && !compiler)
                    return Invalid("Asynchronous scene materials require an owned shader compiler");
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
            std::variant<RendererError, RenderResourcePayload> MaterialPayload(const Uuid                                                &id,
                                                                               const MaterialAssetData                                   *data,
                                                                               RendererInfo                                               info,
                                                                               bool                                                       skeletal,
                                                                               VertexSemanticMask                                         vertexMask,
                                                                               std::vector<std::shared_ptr<const RenderResourcePayload>> &images,
                                                                               bool                                                      &pending)
            {
                if (!data)
                    return Invalid("Material asset data is unavailable");
                std::string validation;
                if (!ValidateMaterialAssetData(*data, validation))
                    return Invalid(std::move(validation));
                RenderResourcePayload result;
                result.format     = Name("runtime-material");
                auto    &material = result.material.emplace();
                uint64_t layoutFp = HashMixU64(0xcbf29ce484222325ull, vertexMask.mask);
                PipelineLayout();
                if (!pipelineLayoutReady)
                    return Invalid(pipelineError);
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
                        return Invalid(validation);
                    for (auto &variant : technique.variants) {
                        if (RenderMaterialInterfaceFingerprint(variant.program, GetSceneMaterialResourceSet()) !=
                            RenderMaterialInterfaceFingerprint(technique.program, GetSceneMaterialResourceSet()))
                            return Invalid("Material declaration changes across Pipeline or Vertex variants");
                    }
                    layoutFp = LayoutFingerprint(technique.program.reflection, layoutFp);
                    material.techniques.push_back(std::move(technique));
                }
                std::map<std::string, std::string> migratedNames;
                std::vector<ShaderParameterTable>  tables(material.techniques.size());
                for (size_t i = 0; i < data->techniques.size(); ++i) {
                    const auto &authored = data->techniques[i];
                    if (!BuildShaderParameterTable(material.techniques[i].program.reflection, 1, {}, tables[i], validation))
                        return Invalid(validation);
                    for (const auto &alias : authored.aliases) {
                        ShaderParameterHandle handle;
                        const auto            status = tables[i].Resolve(Name(alias.target.c_str()), 2, handle);
                        if (status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE)
                            return Invalid("Legacy material alias requires an existing value and exact Group 2 key: " + alias.alias);
                        const auto [found, inserted] = migratedNames.emplace(alias.alias, alias.target);
                        if (!inserted && found->second != alias.target)
                            return Invalid("Material legacy aliases disagree: " + alias.alias);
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
                        return Invalid("Material value has an unknown or conflicting canonical key: " + value.name);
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
                            return Invalid(validation);
                }
                // usageVariant is the layout-compatible family, not a program alias.
                result.resource = {
                    .product = id, .revision = loadedRevision, .usageVariant = layoutFp == 0 ? 1ull : layoutFp, .deviceEpoch = info.deviceEpoch};
                return result;
            }
            ShaderResources                                                                                            shaders;
            template <typename JobMap, typename Key, typename AssetPtrT, typename ConvertFn>
            static bool PollAsyncBulkJob(JobMap                                             &jobs,
                                         const Key                                          &key,
                                         const AssetPtrT                                    &asset,
                                         uint64_t                                            spanOff,
                                         uint64_t                                            spanSize,
                                         ConvertFn                                         &&convert,
                                         RendererError                                       incompleteError,
                                         std::variant<RendererError, RenderResourcePayload> &outConverted)
            {
                auto jobIt = jobs.find(key);
                if (jobIt != jobs.end() && jobIt->second && jobIt->second->assetInstance != asset->GetInstanceId()) {
                    if (jobIt->second->cancelToken) {
                        jobIt->second->cancelToken->Cancel();
                    }
                    jobs.erase(jobIt);
                    jobIt = jobs.end();
                }
                if (jobIt == jobs.end()) {
                    auto job           = std::make_shared<PendingBulkJob>();
                    job->assetInstance = asset->GetInstanceId();
                    job->cancelToken   = std::make_shared<BulkReadToken>();
                    jobs.emplace(key, job);
                    asset->ReadBulkAsync(
                        spanOff, spanSize,
                        [job, spanSize, convert = std::forward<ConvertFn>(convert), incompleteError = std::move(incompleteError)](
                            std::vector<uint8_t> bytes) mutable {
                            if (job->cancelToken->IsCancelled()) {
                                job->ready.store(true, std::memory_order_release);
                                return;
                            }
                            if (bytes.size() != spanSize) {
                                job->result = std::move(incompleteError);
                            } else {
                                job->result = convert(bytes);
                            }
                            job->ready.store(true, std::memory_order_release);
                        },
                        job->cancelToken);
                    return false;
                }
                if (!jobIt->second->ready.load(std::memory_order_acquire)) {
                    return false;
                }
                outConverted = std::move(jobIt->second->result);
                jobs.erase(jobIt);
                return true;
            }

            std::function<AssetPtr(const Uuid &)>                                                                      loader;
            std::map<Uuid, AssetPtr>                                                                                   assets;
            std::map<std::tuple<Uuid, Uuid, API, uint64_t, bool, bool>, CacheEntry<SceneMeshResources>>                cache;
            std::map<std::tuple<Uuid, Uuid, Uuid, Uuid, API, uint64_t>, CacheEntry<SceneSkeletalResources>>             skeletalCache;
            std::map<std::tuple<Uuid, API, uint64_t, uint16_t, bool>, CacheEntry<SceneMaterialResources>>              materialCache;
            std::unordered_map<Uuid, std::unordered_set<Uuid>>                                                         assetToMaterials;
            std::unordered_map<Uuid, std::unordered_set<Uuid>>                                                         materialDeps;
            std::unordered_map<Uuid, std::unordered_set<Uuid>>                                                         materialToMeshes;
            std::unordered_map<Uuid, uint64_t>                                                                         cachedRigGenerations;
            std::vector<Uuid>                                                                                          resolvingGeometry;
            std::map<std::tuple<Uuid, API, uint64_t, bool>, std::shared_ptr<const RenderResourcePayload>>              meshPayloads;
            std::map<std::tuple<Uuid, API, uint64_t, bool>, std::shared_ptr<PendingBulkJob>>                           pendingMeshJobs;
            std::map<std::tuple<Uuid, API, uint64_t, SceneImageUsage>, std::shared_ptr<PendingBulkJob>>                pendingImageJobs;
            std::unordered_set<const ShaderStageArtifact *>                                                            chargedArtifacts;
            SkinBindingCache                                                                                           skinBindings;
            std::map<std::tuple<Uuid, API, uint64_t, SceneImageUsage>, CacheEntry<RenderResourcePayload>>              imageCache;
            bool                                                                                                       asyncMode = false;
            std::atomic<uint64_t>                                                                                      revision{1};
            std::atomic<uint64_t>                                                                                      watchedSerial{0};
            std::mutex                                                                                                 watchMutex;
            std::unordered_set<Uuid>                                                                                   watchedDirty;
            uint64_t                                                                                                   lastManualRevision = 1;
            uint64_t                                                                                                   lastProductSerial  = AssetManager::Get()->GetProductChangeSerial();
            const ISkeletalRigSource                                                                                  *lastRigSource      = Interface<ISkeletalRigSource>::Get()->GetApi();
            uint64_t                                                                                                   lastRigSerial      = lastRigSource ? lastRigSource->GetChangeSerial() : 0u;
            uint64_t                                                                                                   loadedRevision     = 1 + lastProductSerial + lastRigSerial;
            std::map<Uuid, std::optional<AABB>>                                                                        bounds;
            std::map<Uuid, std::unique_ptr<AssetWatch>>                                                                watches;
            uint64_t                                                                                                   cachedBytes  = 0;
            uint64_t                                                                                                   useClock     = 0;
            uint32_t                                                                                                   resolveDepth = 0;
            bool                                                                                                       pruneAssets  = false;
            std::shared_ptr<const SceneMaterialCapabilitySource>                                                       capabilities;
            SceneAssetSourceLimits                                                                                     limits;
            GlobalVariantLayout                                                                                        pipelineLayout;
            bool                                                                                                       pipelineLayoutReady = false;
            std::string                                                                                                pipelineError;
            std::map<ProgramKey, std::shared_ptr<ProgramJob>>                                                          programs;
            std::unique_ptr<ThreadPool>                                                                                compilerPool;
        };
    } // namespace
    std::shared_ptr<ISceneResourceSource> CreateSceneAssetSource(ShaderResources                                      shaders,
                                                                 std::function<AssetPtr(const Uuid &)>                loader,
                                                                 std::shared_ptr<const SceneMaterialCapabilitySource> capabilities,
                                                                 SceneMaterialCompilation                             compilation,
                                                                 SceneAssetSourceLimits                               limits)
    {
        if (!shaders.sources) {
            shaders.sources = std::make_shared<ShaderFileSystem>();
        }
        if (!loader) {
            loader = [](const Uuid &id) { return AssetManager::Get()->LoadAsset(id); };
        }
        return std::make_shared<SceneAssetSource>(std::move(shaders), std::move(loader), std::move(capabilities), compilation, limits);
    }
    std::shared_ptr<ISceneResourceSource> CreateSceneAssetSource(std::shared_ptr<ShaderFileSystem>                    files,
                                                                 std::function<AssetPtr(const Uuid &)>                loader,
                                                                 FileSystemPtr                                        products,
                                                                 std::shared_ptr<const SceneMaterialCapabilitySource> capabilities,
                                                                 SceneMaterialCompilation                             compilation,
                                                                 SceneAssetSourceLimits                               limits)
    {
        ShaderResources shaders;
        shaders.mode     = products ? ShaderResourceMode::PRODUCTS : ShaderResourceMode::DEVELOPMENT;
        shaders.sources  = std::move(files);
        shaders.products = std::move(products);
        return CreateSceneAssetSource(std::move(shaders), std::move(loader), std::move(capabilities), compilation, limits);
    }
} // namespace sky::aurora
