//
// Created on 2026/12/17.
//

#include <water/adaptor/WaterRenderSource.h>

#include <algorithm>
#include <cmath>
#include <core/hash/Fnv1a.h>
#include <core/logger/Logger.h>
#include <iterator>
#include <limits>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <water/adaptor/WaterFrameEvaluator.h>

static const char *TAG = "Water.Render";

namespace sky::water {
    namespace {
        constexpr size_t   MAX_WATER_MESH_CACHE_ENTRIES = 128u;
        constexpr uint32_t MAX_WATER_MESH_VERTICES      = 16u * 1024u * 1024u;

        bool IsValidFlowImageResource(const aurora::SceneImageResources &image)
        {
            return image.resource.product && image.resource.revision != 0u && image.layout.arrayLayers == 1u &&
                   aurora::RenderImageByteSize(image.layout).has_value();
        }

        uint64_t ComputeWaterMeshKey(const Uuid &meshId, uint64_t revision) noexcept
        {
            uint64_t key = Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&meshId), sizeof(meshId)));
            key          = Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&revision), sizeof(revision)), key);
            return key == 0u ? 1u : key;
        }

        std::variant<aurora::RendererError, std::shared_ptr<const WaterMeshPatch>>
        ConvertCpuGeometryToWaterMesh(const aurora::CpuPickableGeometry &cpu)
        {
            if (cpu.positions.empty() || cpu.indices.empty() || (cpu.indices.size() % 3u) != 0u ||
                cpu.positions.size() > MAX_WATER_MESH_VERTICES ||
                cpu.positions.size() > std::numeric_limits<uint32_t>::max() ||
                cpu.indices.size() > std::numeric_limits<uint32_t>::max()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                             "Water custom mesh geometry topology or counts are invalid"};
            }

            const bool     hasNormals  = cpu.normals.size() == cpu.positions.size();
            const bool     hasUvs      = cpu.uvs.size() == cpu.positions.size();
            const uint32_t vertexCount = static_cast<uint32_t>(cpu.positions.size());

            WaterMeshPatch patch;
            patch.vertices.resize(vertexCount);
            for (uint32_t v = 0u; v < vertexCount; ++v) {
                const Vector3 &pos  = cpu.positions[v];
                const Vector3  norm = hasNormals ? cpu.normals[v] : Vector3{0.f, 1.f, 0.f};
                const Vector2  uv   = hasUvs ? cpu.uvs[v] : Vector2{0.f, 0.f};
                if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                 "Water custom mesh vertex position is non-finite"};
                }
                if (!std::isfinite(norm.x) || !std::isfinite(norm.y) || !std::isfinite(norm.z)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                 "Water custom mesh vertex normal is non-finite"};
                }
                if (!std::isfinite(uv.x) || !std::isfinite(uv.y)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                 "Water custom mesh vertex UV is non-finite"};
                }
                patch.vertices[v].positionAndU = {pos.x, pos.y, pos.z, uv.x};
                patch.vertices[v].normalAndV   = {norm.x, norm.y, norm.z, uv.y};
            }

            patch.indices.resize(cpu.indices.size());
            for (size_t i = 0u; i < cpu.indices.size(); ++i) {
                const uint32_t idx = cpu.indices[i];
                if (idx >= vertexCount) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                 "Water custom mesh index exceeds vertex range"};
                }
                patch.indices[i] = idx;
            }
            return std::make_shared<const WaterMeshPatch>(std::move(patch));
        }

        aurora::RendererError MapFrameError(const aurora::FrameError &err)
        {
            const auto code = (err.code == aurora::FrameErrorCode::INVALID_STATE || err.code == aurora::FrameErrorCode::STALE_LEASE)
                                  ? aurora::RendererErrorCode::NOT_READY
                                  : aurora::RendererErrorCode::INVALID_ARGUMENT;
            return aurora::RendererError{code, err.message};
        }
    } // namespace

    WaterRenderSource::WaterRenderSource(aurora::RenderFeatureId featureId, std::shared_ptr<WaterFrameEvaluator> evaluation)
        : evaluator(evaluation ? std::move(evaluation) : std::make_shared<WaterFrameEvaluator>()), session(featureId)
    {
    }

    WaterRenderSource::~WaterRenderSource()
    {
        ClearMeshCache();
    }

    void WaterRenderSource::ClearMeshCache()
    {
        for (auto &[meshId, entry] : meshCache) {
            (void)meshId;
            if (entry.mesh.IsValid())
                (void)entry.mesh.UnsubscribeCpuGeometry();
        }
        meshCache.clear();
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
        auto beginRes = session.BeginAppend(context, [](const aurora::ShaderResources &res) {
            return std::make_shared<WaterRenderFeature>(res);
        });
        if (const auto *error = std::get_if<aurora::RendererError>(&beginRes))
            return *error;
        const auto &activeSession = std::get<aurora::SceneExtensionSessionHelper<WaterRenderFeature>::Session>(beginRes);

        struct ResolvedWorld {
            WaterRenderFrame                       frame;
            std::vector<WaterEncodedDrawExtras>    extras;
            std::vector<aurora::RenderResourceKey> resources;
        };

        std::vector<aurora::FrameExtensionPayload>                      additions;
        std::vector<std::shared_ptr<const aurora::SceneImageResources>> nextRetainedFlowImages;
        std::vector<WaterBindingIssue>                                  nextIssues;
        std::unordered_map<Uuid, ResolvedWorld>                         nextFrames;
        std::unordered_set<Uuid>                                        usedMeshes;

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

        const auto resolveFlowMap = [&](const Uuid &flowId) -> aurora::SceneImageResult {
            if (!context.resources) {
                return aurora::RendererError{aurora::RendererErrorCode::NOT_READY,
                                             "Water flow map requires a scene resource source"};
            }
            auto result = context.resources->ResolveImage(flowId, context.renderer, aurora::SceneImageUsage::MATERIAL);
            if (const auto *ready = std::get_if<std::shared_ptr<const aurora::SceneImageResources>>(&result);
                ready && *ready && !IsValidFlowImageResource(**ready)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                             "Water flow map source returned an invalid image version"};
            }
            return result;
        };

        const auto resolveCustomMesh = [&](const Uuid &meshId)
            -> std::variant<std::monostate, aurora::RendererError, std::pair<uint64_t, std::shared_ptr<const WaterMeshPatch>>> {
            if (!context.resources) {
                return aurora::RendererError{aurora::RendererErrorCode::NOT_READY,
                                             "Water custom mesh requires a scene resource source"};
            }
            usedMeshes.insert(meshId);

            auto resolved = context.resources->ResolveMeshGeometry(meshId, context.renderer);
            if (std::holds_alternative<std::monostate>(resolved))
                return std::monostate{};
            if (const auto *err = std::get_if<aurora::RendererError>(&resolved))
                return *err;

            const auto &handle = std::get<aurora::SceneMeshGeometryHandle>(resolved);
            if (!handle.mesh.IsValid()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                             "Water custom mesh source returned an invalid mesh handle"};
            }

            if (const auto cached = meshCache.find(meshId); cached != meshCache.end()) {
                if (cached->second.mesh == handle.mesh) {
                    if (cached->second.revision == handle.revision && cached->second.patch) {
                        return std::pair{cached->second.meshKey, cached->second.patch};
                    }
                    const auto cpu = cached->second.mesh.GetCpuGeometry();
                    if (!cpu) {
                        cached->second.revision = handle.revision;
                        cached->second.patch.reset();
                        return std::monostate{};
                    }
                    auto converted = ConvertCpuGeometryToWaterMesh(*cpu);
                    if (const auto *err = std::get_if<aurora::RendererError>(&converted))
                        return *err;
                    cached->second.revision = handle.revision;
                    cached->second.meshKey  = ComputeWaterMeshKey(meshId, handle.revision);
                    cached->second.patch    = std::get<std::shared_ptr<const WaterMeshPatch>>(std::move(converted));
                    return std::pair{cached->second.meshKey, cached->second.patch};
                }

                // Underlying RenderMesh proxy changed: subscribe new handle before releasing old subscription.
                aurora::RenderMesh nextMesh = handle.mesh;
                if (const auto sub = nextMesh.SubscribeCpuGeometry(); std::holds_alternative<aurora::FrameError>(sub))
                    return MapFrameError(std::get<aurora::FrameError>(sub));
                if (cached->second.mesh.IsValid())
                    (void)cached->second.mesh.UnsubscribeCpuGeometry();
                cached->second.mesh     = std::move(nextMesh);
                cached->second.revision = handle.revision;
                cached->second.meshKey  = ComputeWaterMeshKey(meshId, handle.revision);
                cached->second.patch.reset();

                const auto cpu = cached->second.mesh.GetCpuGeometry();
                if (!cpu)
                    return std::monostate{};
                auto converted = ConvertCpuGeometryToWaterMesh(*cpu);
                if (const auto *err = std::get_if<aurora::RendererError>(&converted))
                    return *err;
                cached->second.patch = std::get<std::shared_ptr<const WaterMeshPatch>>(std::move(converted));
                return std::pair{cached->second.meshKey, cached->second.patch};
            }

            aurora::RenderMesh nextMesh = handle.mesh;
            if (const auto sub = nextMesh.SubscribeCpuGeometry(); std::holds_alternative<aurora::FrameError>(sub))
                return MapFrameError(std::get<aurora::FrameError>(sub));

            std::shared_ptr<const WaterMeshPatch> patch;
            if (const auto cpu = nextMesh.GetCpuGeometry()) {
                auto converted = ConvertCpuGeometryToWaterMesh(*cpu);
                if (const auto *err = std::get_if<aurora::RendererError>(&converted)) {
                    (void)nextMesh.UnsubscribeCpuGeometry();
                    return *err;
                }
                patch = std::get<std::shared_ptr<const WaterMeshPatch>>(std::move(converted));
            }

            if (meshCache.size() >= MAX_WATER_MESH_CACHE_ENTRIES) {
                for (auto it = meshCache.begin(); it != meshCache.end();) {
                    if (!usedMeshes.contains(it->first)) {
                        if (it->second.mesh.IsValid())
                            (void)it->second.mesh.UnsubscribeCpuGeometry();
                        it = meshCache.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (meshCache.size() >= MAX_WATER_MESH_CACHE_ENTRIES && !meshCache.empty()) {
                    auto victim = meshCache.begin();
                    if (victim->second.mesh.IsValid())
                        (void)victim->second.mesh.UnsubscribeCpuGeometry();
                    meshCache.erase(victim);
                }
            }

            const uint64_t meshKey = ComputeWaterMeshKey(meshId, handle.revision);
            meshCache.emplace(meshId, CachedWaterMesh{handle.revision, meshKey, std::move(nextMesh), patch});
            if (!patch)
                return std::monostate{};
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

                for (uint32_t i = 0u; i < resolved.frame.drawCount; ++i) {
                    const auto &draw = resolved.frame.draws[i];
                    if (draw.flowMapAsset) {
                        const auto flowRes = resolveFlowMap(draw.flowMapAsset);
                        if (const auto *err = std::get_if<aurora::RendererError>(&flowRes))
                            return failRenderer(view.world, *err);
                        if (const auto *ready = std::get_if<std::shared_ptr<const aurora::SceneImageResources>>(&flowRes);
                            ready && *ready) {
                            const auto &imageRes = **ready;
                            const auto  resIt    = std::find(resolved.resources.begin(), resolved.resources.end(), imageRes.resource);
                            uint32_t    resIdx   = 0u;
                            if (resIt != resolved.resources.end()) {
                                resIdx = static_cast<uint32_t>(std::distance(resolved.resources.begin(), resIt));
                            } else {
                                resIdx = static_cast<uint32_t>(resolved.resources.size());
                                resolved.resources.push_back(imageRes.resource);
                            }
                            resolved.extras[i].flowResourceIndex = resIdx;
                            nextRetainedFlowImages.push_back(*ready);
                        }
                    }

                    if (draw.customMeshAsset) {
                        auto meshRes = resolveCustomMesh(draw.customMeshAsset);
                        if (const auto *err = std::get_if<aurora::RendererError>(&meshRes))
                            return failRenderer(view.world, *err);
                        if (const auto *entry = std::get_if<std::pair<uint64_t, std::shared_ptr<const WaterMeshPatch>>>(&meshRes);
                            entry && entry->second) {
                            resolved.extras[i].customMeshKey = entry->first;
                            resolved.extras[i].customMesh    = entry->second;
                        }
                    }
                }

                found = nextFrames.emplace(view.world, std::move(resolved)).first;
            }

            const auto duplicate = [&](const auto &payload) {
                return payload.feature == activeSession.feature->GetName() &&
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

        session.Commit(packet, context, activeSession);
        packet.extensions.insert(packet.extensions.end(), std::make_move_iterator(additions.begin()),
                                 std::make_move_iterator(additions.end()));
        ReportIssues(std::move(nextIssues));

        for (auto it = meshCache.begin(); it != meshCache.end();) {
            if (!usedMeshes.contains(it->first)) {
                if (it->second.mesh.IsValid())
                    (void)it->second.mesh.UnsubscribeCpuGeometry();
                it = meshCache.erase(it);
            } else {
                ++it;
            }
        }
        retainedFlowImages = std::move(nextRetainedFlowImages);
        return {};
    }

    void WaterRenderSource::RequestRetire()
    {
        session.RequestRetire();
        retainedFlowImages.clear();
        ClearMeshCache();
        issues.clear();
    }
} // namespace sky::water
