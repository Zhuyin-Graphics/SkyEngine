//
// Created on 2026/11/28.
//

#include "SceneGiRenderer.h"

#include "SceneGiTracePass.h"
#include <algorithm>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/renderer/ISceneGeometryResolver.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>
#include <chrono>
#include <cmath>
#include <core/logger/Logger.h>
#include <core/platform/Platform.h>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace sky::aurora {
    namespace {
        using Slots                = shared::SceneGiPassBindings;
        using TraceSlots           = shared::SceneGiTracePassBindings;
        constexpr size_t MAX_VIEWS = 8;

        uint64_t GrowCapacity(uint64_t currentCap, uint64_t needed) noexcept
        {
            const uint64_t minCap = std::max<uint64_t>(sizeof(Vector4), needed);
            const uint64_t base   = currentCap == 0u ? minCap : currentCap;
            const uint64_t half   = base / 2u;
            const uint64_t grown  = (base > UINT64_MAX - half) ? minCap : std::max(minCap, base + half);
            return (grown + 15u) & ~uint64_t(15u);
        }

        FrameOperationResult FillLights(const PreparedViewData &view, shared::SceneGiParams &params)
        {
            // Select up to 8 most influential lights (directional first, then highest intensity) so >8 city lights never fail GI.
            std::vector<size_t> order(view.sceneLights.size());
            for (size_t i = 0; i < order.size(); ++i)
                order[i] = i;
            if (order.size() > std::size(params.positions)) {
                std::partial_sort(order.begin(), order.begin() + std::size(params.positions), order.end(), [&](size_t a, size_t b) {
                    const auto &la = view.sceneLights[a].light;
                    const auto &lb = view.sceneLights[b].light;
                    const bool  da = la.kind == RenderLightKind::DIRECTIONAL;
                    const bool  db = lb.kind == RenderLightKind::DIRECTIONAL;
                    if (da != db)
                        return da;
                    return la.intensity > lb.intensity;
                });
                order.resize(std::size(params.positions));
            }
            params.lightCount.x = float(order.size());
            for (size_t i = 0; i < order.size(); ++i) {
                const auto      &source = view.sceneLights[order[i]];
                const auto      &light  = source.light;
                if (!IsValidRenderLight(light))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GI light is invalid"};
                auto direction = light.direction;
                if (light.kind != RenderLightKind::POINT) {
                    const float length = direction.Length();
                    if (!std::isfinite(length) || length < 1e-6f)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GI directional and spot lights require a direction"};
                    direction /= length;
                }
                const bool   physical  = light.unit == RenderLightUnit::PHOTOMETRIC;
                const double luminance = double(light.color.x) * .2126 + double(light.color.y) * .7152 + double(light.color.z) * .0722;
                const double scale     = physical && luminance > 0 ? 1 / luminance : 1;
                params.positions[i]    = {source.position.x, source.position.y, source.position.z, light.range};
                params.directions[i]   = {direction.x, direction.y, direction.z, float(light.kind)};
                params.colors[i]       = {float(light.color.x * scale), float(light.color.y * scale), float(light.color.z * scale), light.intensity};
                params.cones[i]        = {std::cos(light.innerConeAngle), std::cos(light.outerConeAngle), physical ? 1.f : 0.f,
                                   physical ? 1.f / PHYSICAL_LUMINANCE_SCALE : 1.f};
            }
            return FrameOperationComplete{};
        }
    } // namespace

    bool SceneGiRenderer::Programs::IsReady(SceneGiMethod method) const
    {
        const bool probesReady = integrate.IsValid();
        const bool vctReady    = vct.voxelize.IsValid() && vct.relight.IsValid() && vct.filter.IsValid() && vct.pack.IsValid();
        switch (method) {
        case SceneGiMethod::PROBES: return probesReady && trace.IsValid();
        case SceneGiMethod::VCT: return vctReady;
        case SceneGiMethod::VCT_PROBES: return probesReady && vctReady && cacheVisibility.IsValid() && cacheTrace.IsValid();
        default: return false;
        }
    }

    bool SceneGiRenderer::History::RequiresReset(SceneId newScene, const SceneGiSettings &newSettings) const
    {
        return scene != newScene || settings.origin != newSettings.origin || settings.spacing != newSettings.spacing ||
               settings.countX != newSettings.countX || settings.countY != newSettings.countY || settings.countZ != newSettings.countZ ||
               settings.maxDistance != newSettings.maxDistance || settings.method != newSettings.method ||
               (newSettings.method == SceneGiMethod::VCT_PROBES &&
                (settings.vctResolution != newSettings.vctResolution || settings.raysPerProbe != newSettings.raysPerProbe ||
                 settings.normalBias != newSettings.normalBias));
    }

    FrameOperationResult SceneGiRenderer::Prepare(FrameFeaturePrepareContext &context,
                                                  const ShaderResources      &shaders,
                                                  std::span<const ViewportId> outputs,
                                                  const Requirements         &requirements)
    {
        if (outputs.empty())
            return FrameOperationComplete{};
#if defined(SKY_PLATFORM_ANDROID) || defined(SKY_PLATFORM_OHOS) || defined(SKY_PLATFORM_IOS)
        return FrameError{FrameErrorCode::UNSUPPORTED, "Dynamic GI is currently unsupported on mobile platforms"};
#else
        const auto backend = context.GetRendererInfo().backend;
        if (backend != API::VULKAN && backend != API::DX12)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Dynamic GI currently supports PC Vulkan and DX12"};
        if (const auto result = PreparePrograms(context, shaders, requirements); std::holds_alternative<FrameError>(result))
            return result;
        return PrepareGeometry(context, outputs);
#endif
    }

    FrameOperationResult SceneGiRenderer::PreparePrograms(FrameFeaturePrepareContext &context,
                                                          const ShaderResources      &shaders,
                                                          const Requirements         &requirements)
    {
        struct Request {
            const char   *entry;
            ShaderHandle &shader;
        };
        const auto prepare = [&](const char *source, std::initializer_list<Request> requests) -> FrameOperationResult {
            for (const auto &request : requests) {
                if (request.shader.IsValid())
                    continue;
                const ShaderTechnique technique{.vertex   = {.relativePath = source, .entry = "VSMain"},
                                                .fragment = {.relativePath = source, .entry = request.entry}};
                const auto            compiled = CompileShaderTechnique(shaders, context.GetRendererInfo().backend, technique);
                if (const auto *error = std::get_if<RendererError>(&compiled))
                    return FrameError{FrameErrorCode::COMPILE_FAILED, error->message};
                auto created = context.CreateShader(std::get<RenderTechniqueData>(compiled));
                if (const auto *error = std::get_if<FrameError>(&created))
                    return *error;
                request.shader = std::get<ShaderHandle>(created);
            }
            return FrameOperationComplete{};
        };
        if (requirements.probes) {
            if (const auto result = prepare("aurora/pipeline/SceneGi.slang", {{"FSTrace", programs.trace}});
                std::holds_alternative<FrameError>(result))
                return result;
        }
        if (requirements.probes || requirements.cachedVct) {
            if (const auto result = prepare("aurora/pipeline/SceneGi.slang", {{"FSIntegrate", programs.integrate}});
                std::holds_alternative<FrameError>(result))
                return result;
        }
        if (requirements.cachedVct) {
            if (const auto result =
                    prepare("aurora/pipeline/SceneGi.slang", {{"FSVctVisibility", programs.cacheVisibility}, {"FSVctTrace", programs.cacheTrace}});
                std::holds_alternative<FrameError>(result))
                return result;
        }
        if (requirements.vct || requirements.cachedVct) {
            if (const auto result =
                    prepare("aurora/pipeline/SceneVct.slang", {{"FSVoxelize", programs.vct.voxelize},
                                                               {"FSRelight", programs.vct.relight},
                                                               {"FSFilter", programs.vct.filter},
                                                               {"FSPack", programs.vct.pack}});
                std::holds_alternative<FrameError>(result))
                return result;
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult SceneGiRenderer::PrepareGeometry(FrameFeaturePrepareContext &context, std::span<const ViewportId> outputs)
    {
        const auto sequence = context.GetInputs().prepared->packetSequence;
        BeginFrame(sequence);
        for (const auto &view : context.GetInputs().prepared->views) {
            if (std::ranges::find(outputs, view.view.output) == outputs.end())
                continue;
            const auto key = std::pair{view.id.index, view.id.generation};
            if (!pendingHistories.contains(key) && pendingHistories.size() >= MAX_VIEWS) {
                const auto oldest = std::ranges::min_element(pendingHistories, {}, [](const auto &entry) { return entry.second.lastUse; });
                if (oldest->second.lastUse == sequence)
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "GI supports at most eight views per frame"};
                pendingHistories.erase(oldest);
            }
            auto &history        = pendingHistories[key];
            history.lastUse      = sequence;
            const auto &resolver = context.GetInputs().sceneGeometry;
            if (!resolver)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GI requires a frozen scene geometry resolver"};
            const auto           started = std::chrono::steady_clock::now();
            SceneGiGeometryStats stats;
            auto                 built =
                geometryCache.Update(view.sceneGeometry, *resolver,
                                     history.geometry && history.geometry->scene == view.view.scene ? history.geometry->data : nullptr, stats);
            if (const auto *error = std::get_if<RendererError>(&built))
                return FrameError{error->code == RendererErrorCode::OUT_OF_MEMORY      ? FrameErrorCode::OUT_OF_MEMORY
                                  : error->code == RendererErrorCode::INVALID_ARGUMENT ? FrameErrorCode::INVALID_ARGUMENT
                                                                                       : FrameErrorCode::UNSUPPORTED,
                                  error->message};
            auto data = std::get<std::shared_ptr<const SceneGiGeometry>>(std::move(built));
            if (history.geometry && history.geometry->scene == view.view.scene && history.geometry->data == data)
                continue;
            auto geometry   = std::make_shared<PreparedGeometry>();
            geometry->scene = view.view.scene;
            geometry->data  = std::move(data);
            if (const char *diagnostics = std::getenv("SKY_GI_DIAGNOSTICS"); diagnostics && std::strcmp(diagnostics, "1") == 0) {
                const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
                LOG_I("SceneGi",
                      "GI_GEOMETRY contributors=%zu triangles=%u nodes=%u build_cpu_ms=%.3f built_meshes=%u "
                      "built_triangles=%u changed_instances=%u resolved_instances=%u mesh_cpu_ms=%.3f instance_cpu_ms=%.3f",
                      geometry->data->contributors.size(), geometry->data->triangleCount, geometry->data->nodeCount, elapsed,
                      stats.builtMeshes, stats.builtTriangles, stats.changedInstances, stats.resolvedInstances, stats.meshMilliseconds,
                      stats.instanceMilliseconds);
            }
            history.geometry = std::move(geometry);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult SceneGiRenderer::UploadGeometry(FrameGraphBuildContext &context,
                                                         History                &history,
                                                         PassResourceBindings   &resources,
                                                         bool                    transforms)
    {
        const auto    &data = *history.geometry->data;
        const uint64_t usedBytes[4]{
            std::max<uint64_t>(sizeof(Vector4), uint64_t(data.nodeCount) * 3u * sizeof(Vector4)),
            std::max<uint64_t>(sizeof(Vector4), uint64_t(data.triangleCount) * 3u * sizeof(Vector4)),
            std::max<uint64_t>(sizeof(Vector4), data.instances.size() * sizeof(Vector4)),
            std::max<uint64_t>(sizeof(Vector4), data.transforms.size() * sizeof(Vector4)),
        };

        const auto bufferAt = [](GpuGeometry &g, size_t idx) noexcept -> FramePersistentBuffer & {
            switch (idx) {
            case 0: return g.nodes;
            case 1: return g.triangles;
            case 2: return g.instances;
            default: return g.transforms;
            }
        };

        GpuGeometry *prevGpu = history.gpu.get();
        bool         needsAlloc[4]{};
        bool         anyAlloc = (prevGpu == nullptr);
        for (size_t i = 0; i < 4; ++i) {
            const FramePersistentBuffer *prevBuf = prevGpu ? &bufferAt(*prevGpu, i) : nullptr;
            needsAlloc[i]                        = !prevBuf || !prevBuf->IsValid() || prevBuf->GetSize() < usedBytes[i];
            anyAlloc |= needsAlloc[i];
        }

        std::shared_ptr<GpuGeometry> activeGpu = history.gpu;
        if (anyAlloc) {
            auto nextGpu = std::make_shared<GpuGeometry>();
            for (size_t i = 0; i < 4; ++i) {
                if (!needsAlloc[i] && prevGpu != nullptr) {
                    bufferAt(*nextGpu, i) = bufferAt(*prevGpu, i);
                    continue;
                }
                const uint64_t     oldCap  = prevGpu ? bufferAt(*prevGpu, i).GetSize() : 0u;
                const uint64_t     allocSz = GrowCapacity(oldCap, usedBytes[i]);
                Buffer::Descriptor desc;
                desc.size   = allocSz;
                desc.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
                desc.memory = MemoryType::GPU_ONLY;
                auto created = context.CreatePersistentBuffer(desc);
                if (const auto *error = std::get_if<FrameError>(&created))
                    return *error;
                bufferAt(*nextGpu, i) = std::get<FramePersistentBuffer>(std::move(created));
            }
            if (prevGpu != nullptr)
                nextGpu->committed = prevGpu->committed;
            activeGpu = std::move(nextGpu);
        }

        std::array<FrameImportedBuffer, 4> imported{};
        for (size_t i = 0; i < 4; ++i) {
            auto res = context.ImportPersistentBuffer(bufferAt(*activeGpu, i), CopyBufferState::SHADER_READ);
            if (const auto *error = std::get_if<FrameError>(&res))
                return *error;
            imported[i] = std::get<FrameImportedBuffer>(res);
        }

        uint64_t   uploaded = 0, copies = 0;
        const auto uploadSpan = [&](std::span<const Vector4> values, GraphBufferHandle dst, uint64_t dstOffset) -> FrameOperationResult {
            const auto bytes  = std::as_bytes(values);
            auto       staged = context.Upload(bytes, BufferUsageFlagBit::STORAGE, 16u);
            if (const auto *error = std::get_if<FrameError>(&staged))
                return *error;
            const auto range  = std::get<RasterBufferRange>(staged);
            const auto copied = context.Copy(BufferCopyPass{range.buffer, dst, range.offset, dstOffset, range.size, false, "scene.gi.upload"});
            if (std::holds_alternative<FrameError>(copied))
                return copied;
            uploaded += range.size;
            ++copies;
            return FrameOperationComplete{};
        };

        const Vector4 zero{};
        const auto    patchVector = [&](GraphBufferHandle dst, bool dstInitialized, const std::vector<Vector4> &current,
                                        const std::vector<Vector4> *before) -> FrameOperationResult {
            if (!dstInitialized || !before || before->size() != current.size()) {
                const auto span = current.empty() ? std::span<const Vector4>{&zero, 1} : std::span<const Vector4>{current};
                return uploadSpan(span, dst, 0);
            }
            if (before == &current)
                return FrameOperationComplete{};
            for (size_t i = 0; i < current.size();) {
                if (std::memcmp(&current[i], &(*before)[i], sizeof(Vector4)) == 0) {
                    ++i;
                    continue;
                }
                const auto first = i++;
                while (i < current.size() && std::memcmp(&current[i], &(*before)[i], sizeof(Vector4)))
                    ++i;
                const auto res = uploadSpan(std::span<const Vector4>{current.data() + first, i - first}, dst, first * sizeof(Vector4));
                if (std::holds_alternative<FrameError>(res))
                    return res;
            }
            return FrameOperationComplete{};
        };

        const SceneGiGeometry *prevCommitted = activeGpu->committed.get();
        const bool             changed       = prevCommitted != &data;

        if (!imported[0].initialized || changed) {
            if (data.nodeCount == 0u) {
                if (const auto res = uploadSpan(std::span<const Vector4>{&zero, 1}, imported[0].buffer, 0); std::holds_alternative<FrameError>(res))
                    return res;
            } else {
                const auto *prevNodes = (imported[0].initialized && prevCommitted) ? &prevCommitted->nodes : nullptr;
                if (const auto res = patchVector(imported[0].buffer, imported[0].initialized, data.nodes, prevNodes);
                    std::holds_alternative<FrameError>(res))
                    return res;
                const bool blasValid = imported[0].initialized && prevCommitted && prevCommitted->nodes.size() == data.nodes.size() &&
                                       prevCommitted->meshes == data.meshes;
                if (!blasValid) {
                    uint64_t offset = data.nodes.size() * sizeof(Vector4);
                    for (const auto &mesh : data.meshes) {
                        if (!mesh->nodes.empty()) {
                            if (const auto res = uploadSpan(mesh->nodes, imported[0].buffer, offset); std::holds_alternative<FrameError>(res))
                                return res;
                            offset += mesh->nodes.size() * sizeof(Vector4);
                        }
                    }
                }
            }
        }

        const bool trianglesValid = imported[1].initialized && prevCommitted && prevCommitted->meshes == data.meshes;
        if (!trianglesValid) {
            if (data.triangleCount == 0u) {
                if (const auto res = uploadSpan(std::span<const Vector4>{&zero, 1}, imported[1].buffer, 0); std::holds_alternative<FrameError>(res))
                    return res;
            } else {
                uint64_t offset = 0u;
                for (const auto &mesh : data.meshes) {
                    if (!mesh->triangles.empty()) {
                        if (const auto res = uploadSpan(mesh->triangles, imported[1].buffer, offset); std::holds_alternative<FrameError>(res))
                            return res;
                        offset += mesh->triangles.size() * sizeof(Vector4);
                    }
                }
            }
        }

        if (!imported[2].initialized || changed) {
            const auto *prevInstances = (imported[2].initialized && prevCommitted) ? &prevCommitted->instances : nullptr;
            if (const auto res = patchVector(imported[2].buffer, imported[2].initialized, data.instances, prevInstances);
                std::holds_alternative<FrameError>(res))
                return res;
        }
        if (!imported[3].initialized || changed) {
            const auto *prevTransforms = (imported[3].initialized && prevCommitted) ? &prevCommitted->transforms : nullptr;
            if (const auto res = patchVector(imported[3].buffer, imported[3].initialized, data.transforms, prevTransforms);
                std::holds_alternative<FrameError>(res))
                return res;
        }

        // Export and bind only active usedBytes so uninitialized growth headroom never triggers export validation.
        for (size_t i = 0; i < 4; ++i) {
            const auto res = context.Export(GraphBufferExport{imported[i].buffer, 0, usedBytes[i]});
            if (std::holds_alternative<FrameError>(res))
                return res;
        }
        if (const auto res = resources.Storage(TraceSlots::gGiNodes, {imported[0].buffer, 0, usedBytes[0]}); std::holds_alternative<FrameError>(res))
            return res;
        if (const auto res = resources.Storage(TraceSlots::gGiTriangles, {imported[1].buffer, 0, usedBytes[1]});
            std::holds_alternative<FrameError>(res))
            return res;
        if (const auto res = resources.Storage(TraceSlots::gGiInstances, {imported[2].buffer, 0, usedBytes[2]});
            std::holds_alternative<FrameError>(res))
            return res;
        if (transforms) {
            if (const auto res = resources.Storage(TraceSlots::gVctTransforms, {imported[3].buffer, 0, usedBytes[3]});
                std::holds_alternative<FrameError>(res))
                return res;
        }

        // Same-queue ordering protects earlier readers; only accepted submissions publish content/state.
        activeGpu->pending         = history.geometry->data;
        activeGpu->pendingSequence = context.GetInputs().prepared->packetSequence;
        history.gpu                = std::move(activeGpu);
        if (const char *diagnostics = std::getenv("SKY_GI_DIAGNOSTICS"); diagnostics && std::strcmp(diagnostics, "1") == 0)
            LOG_I("SceneGi", "GI_GPU_UPLOAD sequence=%llu upload_bytes=%llu copies=%llu changed=%u grown=%u",
                  static_cast<unsigned long long>(history.gpu->pendingSequence), static_cast<unsigned long long>(uploaded),
                  static_cast<unsigned long long>(copies), changed ? 1u : 0u, anyAlloc ? 1u : 0u);
        return FrameOperationComplete{};
    }

    FrameOperationResult SceneGiRenderer::BuildProbes(FrameGraphBuildContext &context,
                                                      History                &history,
                                                      shared::SceneGiParams  &params,
                                                      PassResourceBindings   &traceResources,
                                                      GraphImageHandle        vctImage,
                                                      GraphImageHandle        fallback,
                                                      bool                    cacheChanged,
                                                      ProbeImages            &images)
    {
        auto             &probes    = history.probes;
        const auto       &settings  = history.settings;
        const auto        sequence  = context.GetInputs().prepared->packetSequence;
        const bool        cachedVct = settings.method == SceneGiMethod::VCT_PROBES;
        const Extent2D    extent{settings.countX * 8, settings.countY * settings.countZ * 8};
        Image::Descriptor descriptor;
        descriptor.format = PixelFormat::RGBA32_SFLOAT;
        descriptor.extent = {extent.width, extent.height, 1};
        descriptor.usage  = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::RENDER_TARGET;
        if (!probes.allocated) {
            std::array<FramePersistentImage, 2> newIrradiance, newDistance;
            for (size_t i = 0; i < 2; ++i) {
                auto first = context.CreatePersistentImage(descriptor);
                if (const auto *error = std::get_if<FrameError>(&first))
                    return *error;
                auto second = context.CreatePersistentImage(descriptor);
                if (const auto *error = std::get_if<FrameError>(&second))
                    return *error;
                newIrradiance[i] = std::get<FramePersistentImage>(std::move(first));
                newDistance[i]   = std::get<FramePersistentImage>(std::move(second));
            }
            probes.irradiance = std::move(newIrradiance);
            probes.distance   = std::move(newDistance);
            probes.allocated  = true;
        }
        std::array<FrameImportedImage, 2> irr, dist;
        for (size_t i = 0; i < 2; ++i) {
            auto first = context.ImportPersistentImage(probes.irradiance[i]);
            if (const auto *error = std::get_if<FrameError>(&first))
                return *error;
            auto second = context.ImportPersistentImage(probes.distance[i]);
            if (const auto *error = std::get_if<FrameError>(&second))
                return *error;
            irr[i]  = std::get<FrameImportedImage>(first);
            dist[i] = std::get<FrameImportedImage>(second);
        }
        const uint32_t destination = probes.committed.next, previous = destination ^ 1;
        const bool     initialized = irr[previous].initialized && dist[previous].initialized;
        const uint32_t count       = settings.countX * settings.countY * settings.countZ;
        const uint32_t updates     = std::min(count, settings.probesPerFrame);
        // A changed occluder can affect distant probes; discard old samples over one budgeted global sweep.
        const uint32_t refresh = cachedVct ? (cacheChanged || !initialized ? count : probes.committed.refreshRemaining) : 0;
        params.update          = {initialized ? float(probes.committed.cursor) : 0, float(updates), initialized ? 1.f : 0.f, refresh ? 1.f : 0.f};
        params.trace = {float(settings.raysPerProbe), float(sequence % 1024) * 2.39996323f, float(history.geometry->data->nodes.size() / 3), 0};
        PassResourceBindings giSet0(shared::GetSceneGiPassReflection());
        if (const auto result = giSet0.UniformData(Slots::gSceneGi, params); std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = giSet0.Image(Slots::gGiIrradiance, initialized ? irr[previous].image : fallback);
            std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = giSet0.Image(Slots::gGiDistance, initialized ? dist[previous].image : fallback);
            std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = giSet0.Image(Slots::gGiVctVolume, vctImage); std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = giSet0.Sampler(Slots::gGiSampler, sampler); std::holds_alternative<FrameError>(result))
            return result;
        const Extent2D rayExtent{settings.raysPerProbe, updates};
        descriptor.extent = {rayExtent.width, rayExtent.height, 1};
        const auto rays   = context.CreateImage(descriptor);
        if (const auto *error = std::get_if<FrameError>(&rays))
            return *error;
        const auto raster = [&](ShaderHandle program, GraphImageHandle target, Extent2D size, const char *label,
                                const PassResourceBindings &passTrace) -> FrameOperationResult {
            RasterDraw draw;
            draw.shader              = program;
            draw.command.vertexCount = 3;
            draw.scissor.extent      = size;
            const PassResourceBindings *groups[]{&giSet0, &passTrace};
            if (const auto result = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(result))
                return result;
            FrameRasterPass pass;
            pass.color        = target;
            pass.profileLabel = label;
            pass.draws.push_back(std::move(draw));
            return context.Fullscreen(std::move(pass));
        };
        auto rayImage = std::get<GraphImageHandle>(rays);
        if (const auto result = raster(cachedVct ? programs.cacheVisibility : programs.trace, rayImage, rayExtent, "scene.gi.trace", traceResources);
            std::holds_alternative<FrameError>(result))
            return result;
        if (cachedVct) {
            auto tracePass = traceResources;
            if (const auto result = tracePass.Image(TraceSlots::gGiRays, rayImage); std::holds_alternative<FrameError>(result))
                return result;
            const auto traced = context.CreateImage(descriptor);
            if (const auto *error = std::get_if<FrameError>(&traced))
                return *error;
            rayImage = std::get<GraphImageHandle>(traced);
            if (const auto result = raster(programs.cacheTrace, rayImage, rayExtent, "scene.gi.cache", tracePass);
                std::holds_alternative<FrameError>(result))
                return result;
        }
        if (const auto result = traceResources.Image(TraceSlots::gGiRays, rayImage); std::holds_alternative<FrameError>(result))
            return result;
        images.irradiance = irr[destination].image;
        images.distance   = dist[destination].image;
        {
            RasterDraw draw;
            draw.shader              = programs.integrate;
            draw.command.vertexCount = 3;
            draw.scissor.extent      = extent;
            const PassResourceBindings *groups[]{&giSet0, &traceResources};
            if (const auto result = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(result))
                return result;
            FrameRasterPass pass;
            pass.colors       = {RasterColorAttachment{.image = images.irradiance}, RasterColorAttachment{.image = images.distance}};
            pass.profileLabel = "scene.gi.integrate";
            pass.draws.push_back(std::move(draw));
            if (const auto result = context.Fullscreen(std::move(pass)); std::holds_alternative<FrameError>(result))
                return result;
        }
        if (const auto result = context.Export(images.irradiance); std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = context.Export(images.distance); std::holds_alternative<FrameError>(result))
            return result;
        probes.pendingSequence          = sequence;
        probes.pending.next             = probes.committed.next ^ 1;
        probes.pending.cursor           = (uint32_t(params.update.x) + updates) % count;
        probes.pending.refreshRemaining = refresh > updates ? refresh - updates : 0;
        return FrameOperationComplete{};
    }

    FrameOperationResult SceneGiRenderer::Build(FrameGraphBuildContext &context,
                                                const PreparedViewData &view,
                                                const SceneGiSettings  &settings,
                                                GraphImageHandle        fallback,
                                                PassResourceBindings   &bindings,
                                                bool                    hasDraws)
    {
        BeginFrame(context.GetInputs().prepared->packetSequence);
        if (const auto error = ValidateSceneGi(settings))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
        if (!settings.enabled) {
            pendingHistories.erase({view.id.index, view.id.generation});
            if (!hasDraws)
                return FrameOperationComplete{};
        }
        if (!sampler.IsValid()) {
            Sampler::Descriptor descriptor;
            descriptor.addressModeU = descriptor.addressModeV = descriptor.addressModeW = WrapMode::CLAMP_TO_EDGE;
            auto created                                                                = context.CreateSampler(descriptor);
            if (const auto *error = std::get_if<FrameError>(&created))
                return *error;
            sampler = std::get<SamplerHandle>(created);
        }
        SceneGiSettings effectiveSettings = settings;
        if (effectiveSettings.enabled && effectiveSettings.followCamera != 0u) {
            const auto invView = view.view.view.Inverse();
            const Vector3 camPos{invView.v[12], invView.v[13], invView.v[14]};
            if (std::isfinite(camPos.x) && std::isfinite(camPos.y) && std::isfinite(camPos.z)) {
                effectiveSettings.origin = ComputeClipmapGiOrigin(camPos, effectiveSettings);
            }
        }
        shared::SceneGiParams params{};
        params.originSpacing  = {effectiveSettings.origin.x, effectiveSettings.origin.y, effectiveSettings.origin.z, effectiveSettings.spacing};
        params.countsDistance = {float(effectiveSettings.countX), float(effectiveSettings.countY), float(effectiveSettings.countZ),
                                 effectiveSettings.maxDistance};
        params.controls       = {effectiveSettings.enabled ? effectiveSettings.strength : 0, effectiveSettings.normalBias,
                                 effectiveSettings.historyWeight, effectiveSettings.enabled ? float(effectiveSettings.debug) : 0};
        params.vctAtlas       = {1.f, 1.f, 0.f, 0.f};
        ProbeImages      probeImages{fallback, fallback};
        GraphImageHandle vctImage = fallback;
        if (effectiveSettings.enabled) {
            const bool cachedVct  = effectiveSettings.method == SceneGiMethod::VCT_PROBES;
            const bool usesVct    = effectiveSettings.method != SceneGiMethod::PROBES;
            const bool usesProbes = effectiveSettings.method != SceneGiMethod::VCT;
            if (!programs.IsReady(effectiveSettings.method))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GI shaders were not prepared"};
            const auto key      = std::pair{view.id.index, view.id.generation};
            const auto sequence = context.GetInputs().prepared->packetSequence;
            const auto found    = pendingHistories.find(key);
            if (found == pendingHistories.end() || !found->second.geometry)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GI scene geometry was not prepared"};
            auto &history = found->second;
            if (history.RequiresReset(view.view.scene, effectiveSettings)) {
                auto geometry    = std::move(history.geometry);
                auto gpu         = std::move(history.gpu);
                history          = {};
                history.geometry = std::move(geometry);
                history.gpu      = std::move(gpu);
            }
            history.scene    = view.view.scene;
            history.settings = effectiveSettings;
            history.lastUse  = sequence;
            params.trace.z   = float(history.geometry->data->nodes.size() / 3);
            if (const auto result = FillLights(view, params); std::holds_alternative<FrameError>(result))
                return result;
            PassResourceBindings traceResources(shared::GetSceneGiTracePassReflection());
            if (usesProbes || history.vct.NeedsUpdate(effectiveSettings, history.geometry->data, params)) {
                if (const auto result = UploadGeometry(context, history, traceResources, usesVct);
                    std::holds_alternative<FrameError>(result))
                    return result;
            }
            bool             cacheChanged = false;
            GraphImageHandle probeVctImage = fallback;
            if (usesVct) {
                params.vct         = {cachedVct ? 0.f : 1.f, float(effectiveSettings.vctResolution), 0, 0};
                params.vctTracing  = {float(effectiveSettings.vctConeCount), std::log2(float(effectiveSettings.vctResolution)), 0, 0};
                params.vctExtent   = {float(effectiveSettings.countX - 1) * effectiveSettings.spacing,
                                      float(effectiveSettings.countY - 1) * effectiveSettings.spacing,
                                      float(effectiveSettings.countZ - 1) * effectiveSettings.spacing, 0};
                params.vctExtent.w = std::max({params.vctExtent.x, params.vctExtent.y, params.vctExtent.z}) / float(effectiveSettings.vctResolution);
                cacheChanged       = history.vct.HasContentChanges(effectiveSettings, history.geometry->data, params);
                if (const auto result =
                        history.vct.Build(context, effectiveSettings, history.geometry->data, params, traceResources, programs.vct, vctImage);
                    std::holds_alternative<FrameError>(result))
                    return result;
                if (cachedVct) {
                    probeVctImage = vctImage;
                    vctImage      = fallback;
                }
            }
            if (usesProbes) {
                if (const auto result = BuildProbes(context, history, params, traceResources, probeVctImage, fallback, cacheChanged, probeImages);
                    std::holds_alternative<FrameError>(result))
                    return result;
            }
        }
        if (const auto result = bindings.Image(Slots::gGiVctVolume, vctImage); std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = bindings.UniformData(Slots::gSceneGi, params); std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = bindings.Image(Slots::gGiIrradiance, probeImages.irradiance); std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = bindings.Image(Slots::gGiDistance, probeImages.distance); std::holds_alternative<FrameError>(result))
            return result;
        return bindings.Sampler(Slots::gGiSampler, sampler);
    }
    void SceneGiRenderer::ProbeHistory::OnFrameSubmitted(uint64_t sequence)
    {
        if (pendingSequence == sequence) {
            committed       = pending;
            pendingSequence = 0;
        }
    }

    void SceneGiRenderer::GpuGeometry::OnFrameSubmitted(uint64_t sequence)
    {
        if (pendingSequence == sequence) {
            committed       = std::move(pending);
            pendingSequence = 0;
        }
    }

    void SceneGiRenderer::BeginFrame(uint64_t sequence)
    {
        if (pendingSequence != sequence) {
            pendingHistories = histories;
            pendingSequence  = sequence;
        }
    }

    void SceneGiRenderer::OnFrameSubmitted(uint64_t sequence)
    {
        if (pendingSequence != sequence)
            return;
        for (auto &[key, history] : pendingHistories) {
            history.probes.OnFrameSubmitted(sequence);
            if (history.gpu)
                history.gpu->OnFrameSubmitted(sequence);
            history.vct.OnFrameSubmitted(sequence);
        }
        histories       = std::move(pendingHistories);
        pendingSequence = 0;
    }

    void SceneGiRenderer::OnFrameDiscarded(uint64_t sequence)
    {
        if (pendingSequence == sequence) {
            pendingHistories.clear();
            pendingSequence = 0;
        }
    }

    void SceneGiRenderer::OnViewDestroyed(ViewId view)
    {
        const auto key = std::pair{view.index, view.generation};
        histories.erase(key);
        pendingHistories.erase(key);
    }

    void SceneGiRenderer::OnSceneDestroyed(SceneId scene)
    {
        std::erase_if(histories, [scene](const auto &entry) { return entry.second.scene == scene; });
        std::erase_if(pendingHistories, [scene](const auto &entry) { return entry.second.scene == scene; });
    }

    void SceneGiRenderer::Reset()
    {
        histories.clear();
        pendingHistories.clear();
        pendingSequence = 0;
        geometryCache.Clear();
        programs = {};
        sampler  = {};
    }
} // namespace sky::aurora
