//
// Created on 2026/12/17.
//

#include <water/adaptor/WaterRenderSource.h>

#include <algorithm>
#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/renderer/SceneAssetSource.h>
#include <aurora/adaptor/renderer/SceneExtensionRetirementQueue.h>
#include <aurora/rhi/VertexSemantic.h>
#include <cmath>
#include <core/hash/Fnv1a.h>
#include <core/logger/Logger.h>
#include <cstring>
#include <framework/asset/AssetManager.h>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <water/adaptor/WaterFrameEvaluator.h>
#include <water/render/WaterRenderFeature.h>

static const char *TAG = "Water.Render";

namespace sky::water {
    namespace {
        constexpr size_t   MAX_WATER_MESH_CACHE_ENTRIES  = 128;
        constexpr size_t   MAX_WATER_IMAGE_CACHE_ENTRIES = 128;
        constexpr uint64_t MAX_WATER_MESH_BYTES          = 64ull * 1024ull * 1024ull;

        std::tuple<Uuid, uint64_t, uint64_t, uint64_t> MakeResourceTuple(const aurora::RenderResourceKey &key)
        {
            return {key.product, key.revision, key.usageVariant, key.deviceEpoch};
        }

        uint32_t KnownFormatSize(uint32_t format)
        {
            switch (static_cast<aurora::Format>(format)) {
            case aurora::Format::F_R32: return 4u;
            case aurora::Format::F_RG32: return 8u;
            case aurora::Format::F_RGB32: return 12u;
            case aurora::Format::F_RGBA32: return 16u;
            case aurora::Format::U_RGBA8: return 4u;
            default: return 0u;
            }
        }

        std::variant<aurora::RendererError, std::shared_ptr<const WaterMeshPatch>>
        ConvertWaterMesh(const Asset<aurora::Mesh> &asset)
        {
            const auto &data      = asset.Data();
            const auto  indexType = static_cast<aurora::IndexType>(data.indexType);
            if (data.version != aurora::MeshAssetData::CURRENT_VERSION || data.vertexCount == 0u ||
                data.vertexCount > 16u * 1024u * 1024u || data.vertexStride < 12u || data.vertexStride > 256u ||
                data.vertexSize > MAX_WATER_MESH_BYTES ||
                data.vertexSize != uint64_t(data.vertexCount) * data.vertexStride || data.indexCount == 0u ||
                (data.indexCount % 3u) != 0u ||
                (indexType != aurora::IndexType::U16 && indexType != aurora::IndexType::U32)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water custom mesh header ranges are invalid"};
            }

            const uint32_t indexElemSize = indexType == aurora::IndexType::U16 ? 2u : 4u;
            if (data.indexSize > MAX_WATER_MESH_BYTES || data.indexSize != uint64_t(data.indexCount) * indexElemSize ||
                data.attributes.empty() || data.attributes.size() > 16u) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water custom mesh index or attribute layout is invalid"};
            }

            std::optional<uint32_t> posOffset;
            std::optional<uint32_t> normalOffset;
            std::optional<uint32_t> uvOffset;
            std::set<std::pair<uint8_t, uint8_t>> seenSemantics;
            for (const auto &attr : data.attributes) {
                if (attr.offset > data.vertexStride || !seenSemantics.emplace(attr.semantic, attr.semanticIndex).second) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                "Water custom mesh vertex attributes are invalid"};
                }
                if (const uint32_t fmtSize = KnownFormatSize(attr.format);
                    fmtSize != 0u && fmtSize > data.vertexStride - attr.offset) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                "Water custom mesh vertex attribute exceeds vertex stride"};
                }

                const auto semantic = static_cast<aurora::VertexSemantic>(attr.semantic);
                if (semantic == aurora::VertexSemantic::POSITION && attr.semanticIndex == 0u) {
                    if (attr.format != static_cast<uint32_t>(aurora::Format::F_RGB32) ||
                        12u > data.vertexStride - attr.offset) {
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                    "Water custom mesh POSITION requires float3 F_RGB32 within stride"};
                    }
                    posOffset = attr.offset;
                } else if (semantic == aurora::VertexSemantic::NORMAL && attr.semanticIndex == 0u) {
                    if (attr.format != static_cast<uint32_t>(aurora::Format::F_RGB32) ||
                        12u > data.vertexStride - attr.offset) {
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                    "Water custom mesh NORMAL requires float3 F_RGB32 within stride"};
                    }
                    normalOffset = attr.offset;
                } else if (semantic == aurora::VertexSemantic::UV1 && attr.semanticIndex == 0u) {
                    if (attr.format != static_cast<uint32_t>(aurora::Format::F_RG32) ||
                        8u > data.vertexStride - attr.offset) {
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                    "Water custom mesh UV1 requires float2 F_RG32 within stride"};
                    }
                    uvOffset = attr.offset;
                }
            }
            if (!posOffset) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water custom mesh requires float3 POSITION"};
            }

            if ((data.vertexData.empty() && data.vertexOffset > std::numeric_limits<uint64_t>::max() - data.vertexSize) ||
                (data.indexData.empty() && data.indexOffset > std::numeric_limits<uint64_t>::max() - data.indexSize)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water custom mesh bulk offsets overflow"};
            }

            std::vector<uint8_t> bulkVertices;
            std::vector<uint8_t> bulkIndices;
            const auto          &vertexBytes = data.vertexData.empty()
                                                   ? (bulkVertices = asset.ReadBulk(data.vertexOffset, data.vertexSize))
                                                   : data.vertexData;
            const auto          &indexBytes  = data.indexData.empty()
                                                   ? (bulkIndices = asset.ReadBulk(data.indexOffset, data.indexSize))
                                                   : data.indexData;
            if (vertexBytes.size() != data.vertexSize || indexBytes.size() != data.indexSize) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water custom mesh vertex or index data is incomplete"};
            }

            WaterMeshPatch patch;
            patch.vertices.resize(data.vertexCount);
            for (uint32_t v = 0; v < data.vertexCount; ++v) {
                const uint8_t *src = vertexBytes.data() + static_cast<size_t>(v) * data.vertexStride;
                float          pos[3]{};
                float          norm[3]{0.f, 1.f, 0.f};
                float          uv[2]{0.f, 0.f};
                std::memcpy(pos, src + *posOffset, sizeof(pos));
                if (normalOffset)
                    std::memcpy(norm, src + *normalOffset, sizeof(norm));
                if (uvOffset)
                    std::memcpy(uv, src + *uvOffset, sizeof(uv));
                for (float f : pos) {
                    if (!std::isfinite(f))
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                    "Water custom mesh vertex position is non-finite"};
                }
                for (float f : norm) {
                    if (!std::isfinite(f))
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                    "Water custom mesh vertex normal is non-finite"};
                }
                for (float f : uv) {
                    if (!std::isfinite(f))
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                    "Water custom mesh vertex UV is non-finite"};
                }
                patch.vertices[v].positionAndU = {pos[0], pos[1], pos[2], uv[0]};
                patch.vertices[v].normalAndV   = {norm[0], norm[1], norm[2], uv[1]};
            }

            patch.indices.resize(data.indexCount);
            if (indexType == aurora::IndexType::U16) {
                for (uint32_t i = 0; i < data.indexCount; ++i) {
                    uint16_t raw = 0;
                    std::memcpy(&raw, indexBytes.data() + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(uint16_t));
                    if (raw >= data.vertexCount) {
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                    "Water custom mesh U16 index exceeds vertex range"};
                    }
                    patch.indices[i] = static_cast<uint32_t>(raw);
                }
            } else {
                for (uint32_t i = 0; i < data.indexCount; ++i) {
                    uint32_t raw = 0;
                    std::memcpy(&raw, indexBytes.data() + static_cast<size_t>(i) * sizeof(uint32_t), sizeof(uint32_t));
                    if (raw >= data.vertexCount) {
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                    "Water custom mesh U32 index exceeds vertex range"};
                    }
                    patch.indices[i] = raw;
                }
            }
            return std::make_shared<const WaterMeshPatch>(std::move(patch));
        }

        bool IsValidFlowImagePayload(const aurora::RenderResourcePayload &payload, uint64_t expectedDeviceEpoch)
        {
            return payload.resource.product && payload.resource.revision != 0u &&
                   payload.resource.deviceEpoch == expectedDeviceEpoch && payload.metadata.image &&
                   payload.metadata.image->arrayLayers == 1u &&
                   aurora::RenderImageByteSize(*payload.metadata.image) == payload.bytes.size();
        }
    } // namespace

    WaterRenderSource::WaterRenderSource(aurora::RenderFeatureId featureId, std::shared_ptr<WaterFrameEvaluator> evaluation)
        : evaluator(evaluation ? std::move(evaluation) : std::make_shared<WaterFrameEvaluator>()), id(featureId)
    {
    }

    void WaterRenderSource::ReportIssues(std::vector<WaterBindingIssue> next)
    {
        for (const auto &issue : next) {
            const bool known = std::any_of(issues.begin(), issues.end(), [&](const auto &old) {
                return old.world == issue.world && old.error.code == issue.error.code && old.error.message == issue.error.message &&
                       old.authoredFallback == issue.authoredFallback;
            });
            if (!known) {
                LOG_W(TAG, "World %s: %s%s", std::string(issue.world.ToString()).c_str(), issue.error.message.c_str(),
                      issue.authoredFallback ? "; using authored water" : "");
            }
        }
        issues = std::move(next);
    }

    std::optional<aurora::RendererError> WaterRenderSource::Append(aurora::FramePacket                       &packet,
                                                                   const aurora::SceneExtensionSourceContext &context)
    {
        if (!id.IsValid() || !context.scene.IsValid() || !context.hostEpoch || !context.renderer.deviceEpoch)
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Water source requires an active renderer"};
        if (!context.shaders.sources)
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Water host shader resources are unavailable"};

        const bool newSession = registeredScene != context.scene || hostEpoch != context.hostEpoch || deviceEpoch != context.renderer.deviceEpoch;
        if (!newSession && (shaders.sources != context.shaders.sources || shaders.products.Get() != context.shaders.products.Get()))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Water shader context changed within the host session"};

        struct ResolvedWorld {
            WaterRenderFrame                               frame;
            std::vector<WaterEncodedDrawExtras>            extras;
            std::vector<std::shared_ptr<const WaterMeshPatch>> retainedMeshes;
            std::vector<aurora::RenderResourceKey>         resources;
        };

        const auto                                 candidate = newSession ? std::make_shared<WaterRenderFeature>(context.shaders) : feature;
        std::vector<aurora::FrameExtensionPayload> additions;
        std::vector<aurora::ResourceCpuReady>      cpuReadyAdditions;
        std::vector<aurora::RenderResourceKey>     releasedAdditions;
        std::vector<WaterBindingIssue>             nextIssues;
        std::unordered_map<Uuid, ResolvedWorld>    nextFrames;
        // Start clean on newSession so prior-epoch keys are never emitted in releasedResources.
        auto                                       nextPublished =
            newSession ? std::map<ResourceKeyTuple, aurora::RenderResourceKey>{} : publishedResources;
        std::map<ResourceKeyTuple, aurora::RenderResourceKey> used;
        std::unordered_set<Uuid>                              usedMeshes;
        std::unordered_set<Uuid>                              usedFallbackImages;

        const auto fail = [&](const Uuid &world, const WaterError &error) -> std::optional<aurora::RendererError> {
            nextIssues.push_back({world, error, false});
            ReportIssues(std::move(nextIssues));
            const auto code = error.code == WaterErrorCode::NOT_READY || error.code == WaterErrorCode::STOPPED
                                  ? aurora::RendererErrorCode::NOT_READY
                                  : aurora::RendererErrorCode::INVALID_ARGUMENT;
            return aurora::RendererError{code, error.message};
        };

        const auto failRenderer = [&](const Uuid &world, const aurora::RendererError &error) -> std::optional<aurora::RendererError> {
            const WaterErrorCode waterCode = error.code == aurora::RendererErrorCode::NOT_READY
                                                 ? WaterErrorCode::NOT_READY
                                                 : WaterErrorCode::INVALID_ARGUMENT;
            nextIssues.push_back({world, {waterCode, error.message}, false});
            ReportIssues(std::move(nextIssues));
            return error;
        };

        const auto resolveFlowMap =
            [&](const Uuid &flowId) -> aurora::SceneImageResult {
            if (context.resources) {
                auto result = context.resources->ResolveImage(flowId, context.renderer, aurora::SceneImageUsage::MATERIAL);
                if (const auto *ready = std::get_if<std::shared_ptr<const aurora::RenderResourcePayload>>(&result);
                    ready && *ready && !IsValidFlowImagePayload(**ready, context.renderer.deviceEpoch)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                "Water flow map source returned an invalid image version"};
                }
                return result;
            }
            usedFallbackImages.insert(flowId);
            if (const auto cached = fallbackImageCache.find(flowId);
                cached != fallbackImageCache.end() && cached->second.asset && cached->second.payload) {
                const auto &base = cached->second.asset;
                if (base->GetStatus() == AssetBase::Status::FAILED) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                "Water flow map asset load failed"};
                }
                if (base->IsLoaded()) {
                    const auto texAsset = std::static_pointer_cast<Asset<aurora::Texture>>(base);
                    if (cached->second.revision == texAsset->GetRevision() &&
                        cached->second.instanceId == texAsset->GetInstanceId() &&
                        cached->second.payload->resource.deviceEpoch == context.renderer.deviceEpoch) {
                        return cached->second.payload;
                    }
                }
            }

            const auto asset = AssetManager::Get()->LoadAsset(flowId);
            if (!asset) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water flow map asset could not be loaded"};
            }
            if (asset->GetType() != Name(std::string(AssetTraits<aurora::Texture>::ASSET_TYPE).c_str())) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water flow map asset type mismatch"};
            }
            if (asset->GetStatus() == AssetBase::Status::FAILED) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water flow map asset load failed"};
            }
            if (!asset->IsLoaded()) {
                return {};
            }

            const auto texAsset = std::static_pointer_cast<Asset<aurora::Texture>>(asset);
            const auto cached   = fallbackImageCache.find(flowId);
            if (cached != fallbackImageCache.end() && cached->second.revision == texAsset->GetRevision() &&
                cached->second.instanceId == texAsset->GetInstanceId() && cached->second.payload &&
                cached->second.payload->resource.deviceEpoch == context.renderer.deviceEpoch) {
                cached->second.asset = asset;
                return cached->second.payload;
            }

            auto converted = aurora::ConvertSceneImage(*texAsset, context.renderer, aurora::SceneImageUsage::MATERIAL);
            if (const auto *err = std::get_if<aurora::RendererError>(&converted)) {
                return *err;
            }
            auto payload               = std::move(std::get<aurora::RenderResourcePayload>(converted));
            payload.resource.revision  = std::max<uint64_t>(1u, texAsset->GetRevision());
            if (!IsValidFlowImagePayload(payload, context.renderer.deviceEpoch)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water flow map conversion produced an invalid image version"};
            }
            auto shared = std::make_shared<const aurora::RenderResourcePayload>(std::move(payload));
            if (fallbackImageCache.size() >= MAX_WATER_IMAGE_CACHE_ENTRIES)
                fallbackImageCache.clear();
            fallbackImageCache[flowId] = {texAsset->GetRevision(), texAsset->GetInstanceId(), asset, shared};
            return shared;
        };

        const auto resolveCustomMesh = [&](const Uuid &meshId)
            -> std::variant<std::monostate, aurora::RendererError, std::pair<uint64_t, std::shared_ptr<const WaterMeshPatch>>> {
            usedMeshes.insert(meshId);
            if (const auto cached = meshCache.find(meshId);
                cached != meshCache.end() && cached->second.asset && cached->second.patch) {
                const auto &base = cached->second.asset;
                if (base->GetStatus() == AssetBase::Status::FAILED) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                "Water custom mesh asset load failed"};
                }
                if (base->IsLoaded()) {
                    const auto meshAsset = std::static_pointer_cast<Asset<aurora::Mesh>>(base);
                    if (cached->second.revision == meshAsset->GetRevision() &&
                        cached->second.instanceId == meshAsset->GetInstanceId()) {
                        return std::pair{cached->second.meshKey, cached->second.patch};
                    }
                }
            }

            const auto asset = AssetManager::Get()->LoadAsset(meshId);
            if (!asset) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water custom mesh asset could not be loaded"};
            }
            if (asset->GetType() != Name(std::string(AssetTraits<aurora::Mesh>::ASSET_TYPE).c_str())) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water custom mesh asset type mismatch"};
            }
            if (asset->GetStatus() == AssetBase::Status::FAILED) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                            "Water custom mesh asset load failed"};
            }
            if (!asset->IsLoaded()) {
                return {};
            }

            const auto meshAsset = std::static_pointer_cast<Asset<aurora::Mesh>>(asset);
            const auto cached    = meshCache.find(meshId);
            if (cached != meshCache.end() && cached->second.revision == meshAsset->GetRevision() &&
                cached->second.instanceId == meshAsset->GetInstanceId() && cached->second.patch) {
                cached->second.asset = asset;
                return std::pair{cached->second.meshKey, cached->second.patch};
            }

            auto converted = ConvertWaterMesh(*meshAsset);
            if (const auto *err = std::get_if<aurora::RendererError>(&converted)) {
                return *err;
            }
            auto           patch      = std::get<std::shared_ptr<const WaterMeshPatch>>(std::move(converted));
            const uint64_t rev        = meshAsset->GetRevision();
            const Uuid     instId     = meshAsset->GetInstanceId();
            uint64_t       meshKey    = Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&meshId), sizeof(meshId)));
            meshKey = Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&rev), sizeof(rev)), meshKey);
            meshKey = Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&instId), sizeof(instId)), meshKey);
            if (meshKey == 0u)
                meshKey = 1u;
            if (meshCache.size() >= MAX_WATER_MESH_CACHE_ENTRIES)
                meshCache.clear();
            meshCache[meshId] = {rev, instId, meshKey, asset, patch};
            return std::pair{meshKey, patch};
        };

        for (const auto &view : context.views) {
            if (!view.world || !view.output.IsValid())
                return fail(view.world, {WaterErrorCode::INVALID_ARGUMENT, "Invalid water source view"});

            auto found = nextFrames.find(view.world);
            if (found == nextFrames.end()) {
                auto evaluated = evaluator->Evaluate(view.world, packet.timeSeconds);
                if (evaluated.authoredFallback)
                    nextIssues.push_back({view.world, *evaluated.authoredFallback, true});
                if (evaluated.error)
                    return fail(view.world, *evaluated.error);
                if (!evaluated.frame)
                    continue;

                ResolvedWorld resolved;
                resolved.frame = std::move(*evaluated.frame);
                resolved.extras.resize(resolved.frame.drawCount);

                for (uint32_t i = 0; i < resolved.frame.drawCount; ++i) {
                    const auto &draw = resolved.frame.draws[i];
                    if (draw.flowMapAsset) {
                        const auto flowRes = resolveFlowMap(draw.flowMapAsset);
                        if (const auto *err = std::get_if<aurora::RendererError>(&flowRes))
                            return failRenderer(view.world, *err);
                        if (const auto *ready = std::get_if<std::shared_ptr<const aurora::RenderResourcePayload>>(&flowRes);
                            ready && *ready) {
                            const auto &payload = **ready;
                            const auto  resIt   = std::find(resolved.resources.begin(), resolved.resources.end(), payload.resource);
                            uint32_t    resIdx  = 0u;
                            if (resIt != resolved.resources.end()) {
                                resIdx = static_cast<uint32_t>(std::distance(resolved.resources.begin(), resIt));
                            } else {
                                resIdx = static_cast<uint32_t>(resolved.resources.size());
                                resolved.resources.push_back(payload.resource);
                            }
                            resolved.extras[i].flowResourceIndex = resIdx;
                            const auto keyTuple                  = MakeResourceTuple(payload.resource);
                            used.emplace(keyTuple, payload.resource);
                            if (nextPublished.emplace(keyTuple, payload.resource).second)
                                cpuReadyAdditions.push_back(aurora::ResourceCpuReady{payload});
                        }
                    }

                    if (draw.customMeshAsset) {
                        auto meshRes = resolveCustomMesh(draw.customMeshAsset);
                        if (const auto *err = std::get_if<aurora::RendererError>(&meshRes))
                            return failRenderer(view.world, *err);
                        if (const auto *entry = std::get_if<std::pair<uint64_t, std::shared_ptr<const WaterMeshPatch>>>(&meshRes);
                            entry && entry->second) {
                            if (!candidate->HasCustomMesh(entry->first))
                                candidate->RegisterCustomMesh(entry->first, entry->second);
                            resolved.extras[i].customMeshKey = entry->first;
                        }
                    }
                }

                found = nextFrames.emplace(view.world, std::move(resolved)).first;
            }

            const auto duplicate = [&](const auto &payload) {
                return payload.feature == candidate->GetName() &&
                       std::find(payload.outputs.begin(), payload.outputs.end(), view.output) != payload.outputs.end();
            };
            if (std::any_of(packet.extensions.begin(), packet.extensions.end(), duplicate) ||
                std::any_of(additions.begin(), additions.end(), duplicate)) {
                return fail(view.world, {WaterErrorCode::INVALID_ARGUMENT, "Duplicate water output"});
            }

            auto encoded = EncodeWaterFrame(found->second.frame, view.output, found->second.extras);
            if (const auto *error = std::get_if<aurora::RendererError>(&encoded))
                return failRenderer(view.world, *error);
            auto payload      = std::move(std::get<aurora::FrameExtensionPayload>(encoded));
            payload.resources = found->second.resources;
            additions.push_back(std::move(payload));
        }

        if (!newSession) {
            for (auto it = nextPublished.begin(); it != nextPublished.end();) {
                if (used.contains(it->first)) {
                    ++it;
                    continue;
                }
                if (it->second.deviceEpoch == context.renderer.deviceEpoch)
                    releasedAdditions.push_back(it->second);
                it = nextPublished.erase(it);
            }
        }

        if (newSession)
            packet.featureCommands.push_back(aurora::RegisterSceneExtension{id, context.scene, candidate});
        packet.commands.insert(packet.commands.end(), std::make_move_iterator(cpuReadyAdditions.begin()),
                               std::make_move_iterator(cpuReadyAdditions.end()));
        packet.releasedResources.insert(packet.releasedResources.end(), releasedAdditions.begin(), releasedAdditions.end());
        packet.extensions.insert(packet.extensions.end(), std::make_move_iterator(additions.begin()), std::make_move_iterator(additions.end()));
        ReportIssues(std::move(nextIssues));

        std::erase_if(meshCache, [&](const auto &entry) { return !usedMeshes.contains(entry.first); });
        std::erase_if(fallbackImageCache, [&](const auto &entry) { return !usedFallbackImages.contains(entry.first); });
        publishedResources = std::move(nextPublished);
        if (newSession) {
            feature = candidate;
            shaders = context.shaders;
        }
        registeredScene = context.scene;
        hostEpoch       = context.hostEpoch;
        deviceEpoch     = context.renderer.deviceEpoch;
        return {};
    }

    void WaterRenderSource::RequestRetire()
    {
        if (registeredScene.IsValid())
            aurora::SceneExtensionRetirementQueue::Get()->Request(id, registeredScene);
        registeredScene = {};
        hostEpoch       = 0;
        deviceEpoch     = 0;
        publishedResources.clear();
        meshCache.clear();
        fallbackImageCache.clear();
    }
} // namespace sky::water
