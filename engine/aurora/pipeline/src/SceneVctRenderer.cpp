//
// Created on 2026/11/29.
//

#include "SceneVctRenderer.h"

#include "SceneGiGeometry.h"
#include "SceneGiTracePass.h"
#include <algorithm>
#include <aurora/renderer/PassResourceBindings.h>
#include <bit>
#include <cmath>
#include <core/logger/Logger.h>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <optional>

namespace sky::aurora {
    namespace {
        using GiSlots    = shared::SceneGiPassBindings;
        using TraceSlots = shared::SceneGiTracePassBindings;

        bool SameVolume(const SceneGiSettings &a, const SceneGiSettings &b)
        {
            return a.origin == b.origin && a.spacing == b.spacing && a.countX == b.countX && a.countY == b.countY && a.countZ == b.countZ &&
                   a.vctResolution == b.vctResolution;
        }
        bool SameLights(const shared::SceneGiParams &a, const shared::SceneGiParams &b)
        {
            return a.lightCount.x == b.lightCount.x && a.countsDistance.w == b.countsDistance.w &&
                   std::memcmp(a.positions, b.positions, sizeof(a.positions)) == 0 &&
                   std::memcmp(a.directions, b.directions, sizeof(a.directions)) == 0 && std::memcmp(a.colors, b.colors, sizeof(a.colors)) == 0 &&
                   std::memcmp(a.cones, b.cones, sizeof(a.cones)) == 0;
        }
    } // namespace

    Extent2D SceneVctAtlasExtent(uint32_t resolution)
    {
        const uint32_t columns = 1u << ((std::bit_width(resolution) - 1u + 1u) / 2u);
        return {resolution * columns, resolution * ((resolution + columns - 1u) / columns)};
    }

    Offset2D SceneVctLevelOffset(uint32_t resolution, uint32_t level)
    {
        if (level == 0u) {
            return {0, 0};
        }
        const Extent2D base = SceneVctAtlasExtent(resolution);
        uint32_t       x    = 0u;
        for (uint32_t i = 1u; i < level; ++i) {
            x += SceneVctAtlasExtent(std::max(1u, resolution >> i)).width;
        }
        return {static_cast<int32_t>(x), static_cast<int32_t>(base.height)};
    }

    Extent2D SceneVctPackedAtlasExtent(uint32_t resolution)
    {
        const Extent2D base   = SceneVctAtlasExtent(resolution);
        uint32_t       stripW = 0u;
        uint32_t       stripH = 0u;
        for (uint32_t i = 1u; i < SceneVctRenderer::LEVEL_COUNT; ++i) {
            const Extent2D levelExt = SceneVctAtlasExtent(std::max(1u, resolution >> i));
            stripW += levelExt.width;
            stripH = std::max(stripH, levelExt.height);
        }
        return {std::max(base.width, stripW), base.height + stripH};
    }

    SceneVctRegions BuildSceneVctRegions(const SceneGiSettings &settings, const SceneGiGeometry *previous, const SceneGiGeometry &current)
    {
        SceneVctRegions result;
        const auto      n      = settings.vctResolution;
        const auto      extent = SceneVctAtlasExtent(n);
        if (!previous || settings.vctForceFullUpdate) {
            result.rectangles.push_back({{}, extent});
            result.voxels = n * n * n;
            result.full   = true;
            return result;
        }
        if (previous == &current)
            return result;
        std::vector<uint8_t> dirty(n * n * n, 0);
        const Vector3        size{float(settings.countX - 1) * settings.spacing, float(settings.countY - 1) * settings.spacing,
                           float(settings.countZ - 1) * settings.spacing};
        const auto           mark = [&](const AABB &bounds) {
            uint32_t low[3], high[3];
            for (uint32_t axis = 0; axis < 3; ++axis) {
                const double origin = settings.origin.v[axis], length = size.v[axis];
                const float  magnitude = float(std::max(
                    {std::abs(origin), std::abs(origin + length), std::abs(double(bounds.min.v[axis])), std::abs(double(bounds.max.v[axis]))}));
                // Cover FP32 rounding of world-space centers and box comparisons before mapping back to cells.
                const double rounding = double(std::nextafter(magnitude, std::numeric_limits<float>::infinity())) - magnitude +
                                        2 * std::numeric_limits<float>::epsilon() * length;
                const double a = (double(bounds.min.v[axis]) - origin - rounding) * n / length;
                const double b = (double(bounds.max.v[axis]) - origin + rounding) * n / length;
                if (b < 0 || a > double(n))
                    return;
                low[axis]  = uint32_t(std::clamp(std::floor(a) - 1, 0., double(n - 1)));
                high[axis] = uint32_t(std::clamp(std::floor(b) + 1, 0., double(n - 1)));
            }
            for (uint32_t z = low[2]; z <= high[2]; ++z)
                for (uint32_t y = low[1]; y <= high[1]; ++y)
                    for (uint32_t x = low[0]; x <= high[0]; ++x)
                        dirty[x + n * (y + n * z)] = 1;
        };
        std::map<SceneGiInstanceKey, const SceneGiInstance *> old;
        for (const auto &instance : previous->contributors)
            old.emplace(GetSceneGiInstanceKey(instance.source), &instance);
        for (const auto &instance : current.contributors) {
            const auto found = old.find(GetSceneGiInstanceKey(instance.source));
            if (found == old.end()) {
                mark(instance.bounds);
                continue;
            }
            const auto &before = *found->second;
            if (before.mesh != instance.mesh || before.albedo != instance.albedo ||
                !std::equal(std::begin(before.source.world.v), std::end(before.source.world.v), std::begin(instance.source.world.v))) {
                mark(before.bounds);
                mark(instance.bounds);
            }
            old.erase(found);
        }
        for (const auto &[id, instance] : old)
            mark(instance->bounds);
        const uint32_t columns = extent.width / n;
        // Merge identical horizontal runs vertically, never counting or writing overlapping cells twice.
        for (uint32_t z = 0; z < n; ++z) {
            std::map<std::pair<uint32_t, uint32_t>, size_t> last;
            for (uint32_t y = 0; y < n; ++y) {
                std::map<std::pair<uint32_t, uint32_t>, size_t> row;
                for (uint32_t x = 0; x < n;) {
                    if (!dirty[x + n * (y + n * z)]) {
                        ++x;
                        continue;
                    }
                    const uint32_t start = x;
                    while (x < n && dirty[x + n * (y + n * z)])
                        ++x;
                    result.voxels += x - start;
                    const auto run   = std::pair{start, x - start};
                    const auto found = last.find(run);
                    if (found != last.end()) {
                        ++result.rectangles[found->second].extent.height;
                        row[run] = found->second;
                    } else {
                        row[run] = result.rectangles.size();
                        result.rectangles.push_back({{int32_t((z % columns) * n + start), int32_t((z / columns) * n + y)}, {x - start, 1}});
                    }
                }
                last = std::move(row);
            }
        }
        if (result.rectangles.size() > 512 || result.voxels > n * n * n * 3 / 4) {
            result = {{{{}, extent}}, n * n * n, true};
        }
        return result;
    }

    bool SceneVctRenderer::HasContentChanges(const SceneGiSettings                        &settings,
                                             const std::shared_ptr<const SceneGiGeometry> &geometry,
                                             const shared::SceneGiParams                  &params) const
    {
        return !committed.geometry || committed.geometry != geometry || !SameVolume(settings, committed.settings) ||
               !SameLights(params, committed.lighting);
    }

    bool SceneVctRenderer::NeedsUpdate(const SceneGiSettings                        &settings,
                                       const std::shared_ptr<const SceneGiGeometry> &geometry,
                                       const shared::SceneGiParams                  &params) const
    {
        return settings.vctForceFullUpdate || HasContentChanges(settings, geometry, params);
    }

    FrameOperationResult SceneVctRenderer::Build(FrameGraphBuildContext                &context,
                                                 const SceneGiSettings                 &settings,
                                                 std::shared_ptr<const SceneGiGeometry> geometry,
                                                 shared::SceneGiParams                 &params,
                                                 const PassResourceBindings            &traceResources,
                                                 const Programs                        &programs,
                                                 GraphImageHandle                      &outRadiance)
    {
        const auto     n           = settings.vctResolution;
        const Extent2D baseExtent  = SceneVctAtlasExtent(n);
        const Extent2D atlasExtent = SceneVctPackedAtlasExtent(n);
        params.vctAtlas            = {static_cast<float>(atlasExtent.width), static_cast<float>(atlasExtent.height), 0.f, 0.f};

        if (allocatedResolution != n) {
            Image::Descriptor surfaceDesc;
            surfaceDesc.format  = PixelFormat::RGBA32_SFLOAT;
            surfaceDesc.extent  = {baseExtent.width, baseExtent.height, 1};
            surfaceDesc.usage   = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
            auto createdSurface = context.CreatePersistentImage(surfaceDesc);
            if (const auto *error = std::get_if<FrameError>(&createdSurface))
                return *error;

            Image::Descriptor atlasDesc = surfaceDesc;
            atlasDesc.format            = PixelFormat::RGBA16_SFLOAT;
            atlasDesc.extent            = {atlasExtent.width, atlasExtent.height, 1};
            auto createdAtlas           = context.CreatePersistentImage(atlasDesc);
            if (const auto *error = std::get_if<FrameError>(&createdAtlas))
                return *error;

            surface             = std::get<FramePersistentImage>(std::move(createdSurface));
            radiance            = std::get<FramePersistentImage>(std::move(createdAtlas));
            allocatedResolution = n;
            committed           = {};
        }

        auto importedSurface = context.ImportPersistentImage(surface);
        if (const auto *error = std::get_if<FrameError>(&importedSurface))
            return *error;
        const auto voxel = std::get<FrameImportedImage>(importedSurface);

        auto importedAtlas = context.ImportPersistentImage(radiance);
        if (const auto *error = std::get_if<FrameError>(&importedAtlas))
            return *error;
        const auto atlas = std::get<FrameImportedImage>(importedAtlas);

        const bool initialized = voxel.initialized && atlas.initialized;
        if (NeedsUpdate(settings, geometry, params) || !initialized) {
            const bool compatible = initialized && committed.geometry && SameVolume(settings, committed.settings);
            const auto regions    = BuildSceneVctRegions(settings, compatible ? committed.geometry.get() : nullptr, *geometry);
            const auto raster     = [&](ShaderHandle program, std::optional<GraphImageHandle> source, GraphImageHandle target, uint32_t resolution,
                                    std::span<const Rect2D> rectangles, LoadOp load, const char *label,
                                    bool fullscreen = false) -> FrameOperationResult {
                PassResourceBindings giSet0(shared::GetSceneGiPassReflection());
                params.vct.z = float(resolution);
                if (const auto result = giSet0.UniformData(GiSlots::gSceneGi, params); std::holds_alternative<FrameError>(result))
                    return result;
                PassResourceBindings traceSet1 = traceResources;
                if (source) {
                    if (const auto result = traceSet1.Image(TraceSlots::gVctSource, *source); std::holds_alternative<FrameError>(result))
                        return result;
                }
                RasterDraw draw;
                draw.shader              = program;
                draw.command.vertexCount = 3;
                const PassResourceBindings *groups[]{&giSet0, &traceSet1};
                if (const auto result = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(result))
                    return result;
                FrameRasterPass pass;
                pass.color        = target;
                pass.load         = load;
                pass.clear        = {0.f, 0.f, 0.f, 0.f};
                pass.profileLabel = label;
                for (const auto &rectangle : rectangles) {
                    draw.scissor = rectangle;
                    pass.draws.push_back(draw);
                }
                return fullscreen ? context.Fullscreen(std::move(pass)) : context.Raster(std::move(pass));
            };

            if (!regions.rectangles.empty()) {
                if (const auto result = raster(programs.voxelize, {}, voxel.image, n, regions.rectangles, compatible ? LoadOp::LOAD : LoadOp::CLEAR,
                                               "scene.vct.voxelize");
                    std::holds_alternative<FrameError>(result))
                    return result;
            }

            std::array<GraphImageHandle, LEVEL_COUNT> transientLevels{};
            for (size_t i = 0; i < LEVEL_COUNT; ++i) {
                const Extent2D    ext = SceneVctAtlasExtent(std::max(1u, n >> i));
                Image::Descriptor desc;
                desc.format  = PixelFormat::RGBA16_SFLOAT;
                desc.extent  = {ext.width, ext.height, 1};
                desc.usage   = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
                auto created = context.CreateImage(desc);
                if (const auto *error = std::get_if<FrameError>(&created))
                    return *error;
                transientLevels[i] = std::get<GraphImageHandle>(created);
            }

            const Rect2D baseRect{{}, baseExtent};
            if (const auto result =
                    raster(programs.relight, voxel.image, transientLevels[0], n, {&baseRect, 1}, LoadOp::DONT_CARE, "scene.vct.relight", true);
                std::holds_alternative<FrameError>(result))
                return result;

            for (size_t i = 1; i < LEVEL_COUNT; ++i) {
                const uint32_t resolution = std::max(1u, n >> i);
                const Rect2D   mipRect{{}, SceneVctAtlasExtent(resolution)};
                params.vct.w = float(std::max(1u, n >> (i - 1)));
                if (const auto result = raster(programs.filter, transientLevels[i - 1], transientLevels[i], resolution, {&mipRect, 1},
                                               LoadOp::DONT_CARE, "scene.vct.filter", true);
                    std::holds_alternative<FrameError>(result))
                    return result;
            }

            // Pack all 7 VCT hierarchy levels into the single persistent atlas in one hazard-free raster pass.
            FrameRasterPass packPass;
            packPass.color        = atlas.image;
            packPass.load         = LoadOp::CLEAR;
            packPass.clear        = {0.f, 0.f, 0.f, 0.f};
            packPass.profileLabel = "scene.vct.pack";
            packPass.draws.reserve(LEVEL_COUNT);
            for (uint32_t i = 0; i < static_cast<uint32_t>(LEVEL_COUNT); ++i) {
                const Offset2D origin = SceneVctLevelOffset(n, i);
                const Extent2D ext    = SceneVctAtlasExtent(std::max(1u, n >> i));
                params.vctAtlas.z     = static_cast<float>(origin.x);
                params.vctAtlas.w     = static_cast<float>(origin.y);
                PassResourceBindings giSet0(shared::GetSceneGiPassReflection());
                if (const auto result = giSet0.UniformData(GiSlots::gSceneGi, params); std::holds_alternative<FrameError>(result))
                    return result;
                PassResourceBindings traceSet1(shared::GetSceneGiTracePassReflection());
                if (const auto result = traceSet1.Image(TraceSlots::gVctSource, transientLevels[i]); std::holds_alternative<FrameError>(result))
                    return result;
                RasterDraw draw;
                draw.shader              = programs.pack;
                draw.command.vertexCount = 3;
                draw.scissor             = {origin, ext};
                const PassResourceBindings *groups[]{&giSet0, &traceSet1};
                if (const auto result = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(result))
                    return result;
                packPass.draws.push_back(std::move(draw));
            }
            params.vctAtlas.z = 0.f;
            params.vctAtlas.w = 0.f;
            if (const auto result = context.Raster(std::move(packPass)); std::holds_alternative<FrameError>(result))
                return result;

            pending = {context.GetInputs().prepared->packetSequence, settings, params, std::move(geometry)};
            if (const char *diagnostics = std::getenv("SKY_GI_DIAGNOSTICS"); diagnostics && std::strcmp(diagnostics, "1") == 0)
                LOG_I("SceneGi", "VCT_UPDATE sequence=%llu resolution=%u voxel_cells=%u total_cells=%u rectangles=%zu full=%u relight_cells=%u",
                      static_cast<unsigned long long>(pending.sequence), n, regions.voxels, n * n * n, regions.rectangles.size(),
                      regions.full ? 1u : 0u, n * n * n);
        }

        if (const auto result = context.Export(voxel.image); std::holds_alternative<FrameError>(result))
            return result;
        if (const auto result = context.Export(atlas.image); std::holds_alternative<FrameError>(result))
            return result;
        outRadiance = atlas.image;
        return FrameOperationComplete{};
    }

    void SceneVctRenderer::OnFrameSubmitted(uint64_t sequence)
    {
        if (pending.geometry && pending.sequence == sequence) {
            committed = std::move(pending);
            pending   = {};
        }
    }
} // namespace sky::aurora
