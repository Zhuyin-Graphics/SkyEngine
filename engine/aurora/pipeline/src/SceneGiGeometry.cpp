//
// Created on 2026/11/29.
//
#include "SceneGiGeometry.h"

#include <algorithm>
#include <aurora/pipeline/SceneMaterialContract.h>
#include <chrono>
#include <cmath>
#include <core/shapes/RayQuery.h>
#include <core/shapes/TriangleMesh.h>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>

namespace sky::aurora {
    struct SceneGiBounds {
        AABB     bounds;
        uint32_t instance;
    };
} // namespace sky::aurora
namespace sky {
    template <>
    struct BvhTraits<aurora::SceneGiBounds> {
        static AABB GetBounds(const aurora::SceneGiBounds &value)
        {
            return value.bounds;
        }
    };
} // namespace sky
namespace sky::aurora {
    namespace {
        using Clock = std::chrono::steady_clock;
        double Milliseconds(Clock::time_point start)
        {
            return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        }
        bool Same(const PreparedDrawPacket &a, const PreparedDrawPacket &b)
        {
            return a.entity == b.entity && a.mesh.resource == b.mesh.resource && a.material.resource == b.material.resource &&
                   a.subMesh == b.subMesh && a.lod == b.lod && a.skinning == b.skinning && a.instances == b.instances &&
                   !std::memcmp(a.world.v, b.world.v, sizeof(Matrix4));
        }
        // Packs HDR RGB emissive into 24 exact IEEE-754 float integer bits: 6-bit R/G/B + 6-bit integer scale.
        float PackEmissiveRgb666(const Vector3 &emissive)
        {
            const float maxC = std::max({emissive.x, emissive.y, emissive.z});
            if (!std::isfinite(maxC) || maxC <= 1e-4f)
                return 0.f;
            const uint32_t scale = static_cast<uint32_t>(std::clamp(std::ceil(maxC), 1.f, 63.f));
            const float    inv   = 63.f / static_cast<float>(scale);
            const uint32_t r     = static_cast<uint32_t>(std::clamp(std::round(emissive.x * inv), 0.f, 63.f));
            const uint32_t g     = static_cast<uint32_t>(std::clamp(std::round(emissive.y * inv), 0.f, 63.f));
            const uint32_t b     = static_cast<uint32_t>(std::clamp(std::round(emissive.z * inv), 0.f, 63.f));
            return static_cast<float>(r | (g << 6) | (b << 12) | (scale << 18));
        }
        template <typename T>
        std::vector<Vector4> PackNodes(const Bvh<T> &bvh)
        {
            std::vector<Vector4> result;
            result.reserve(bvh.GetNodeCount() * 3);
            for (const auto &node : bvh.GetNodes()) {
                result.push_back({node.bounds.min.x, node.bounds.min.y, node.bounds.min.z, float(node.left)});
                result.push_back({node.bounds.max.x, node.bounds.max.y, node.bounds.max.z, node.IsLeaf() ? 0.f : float(node.right)});
                result.push_back({float(node.count), 0, 0, 0});
            }
            return result;
        }
        bool NonCollinear(const Vector3 &v0, const Vector3 &v1, const Vector3 &v2)
        {
            const double ax = double(v1.x) - v0.x, ay = double(v1.y) - v0.y, az = double(v1.z) - v0.z;
            const double bx = double(v2.x) - v0.x, by = double(v2.y) - v0.y, bz = double(v2.z) - v0.z;
            return ay * bz != az * by || az * bx != ax * bz || ax * by != ay * bx;
        }
        // Deterministic spatial vertex-grid clustering builds a lightweight GI silhouette proxy for high-poly scans.
        std::vector<TrianglePrimitive> DecimateSpatialGrid(const std::vector<TrianglePrimitive> &source, uint32_t gridResolution)
        {
            if (source.size() <= 64 || gridResolution < 4)
                return source;
            Vector3 low  = source.front().triangle.v[0];
            Vector3 high = low;
            for (const auto &prim : source)
                for (const auto &p : prim.triangle.v)
                    for (uint32_t axis = 0; axis < 3; ++axis) {
                        low.v[axis]  = std::min(low.v[axis], p.v[axis]);
                        high.v[axis] = std::max(high.v[axis], p.v[axis]);
                    }
            const float longest = std::max({high.x - low.x, high.y - low.y, high.z - low.z});
            if (!std::isfinite(longest) || longest <= 1e-6f)
                return source;
            const double invCell = double(gridResolution) / double(longest);
            struct CellAccum {
                double   sx = 0, sy = 0, sz = 0;
                uint32_t count = 0;
            };
            std::unordered_map<uint64_t, uint32_t> cellToId;
            std::vector<CellAccum>                 cells;
            cells.reserve(std::min<size_t>(source.size(), size_t(gridResolution) * gridResolution * 6));
            const auto quantize = [&](const Vector3 &p) -> uint32_t {
                const uint64_t ix   = static_cast<uint64_t>(std::clamp(std::floor((double(p.x) - low.x) * invCell), 0.0, 1048575.0));
                const uint64_t iy   = static_cast<uint64_t>(std::clamp(std::floor((double(p.y) - low.y) * invCell), 0.0, 1048575.0));
                const uint64_t iz   = static_cast<uint64_t>(std::clamp(std::floor((double(p.z) - low.z) * invCell), 0.0, 1048575.0));
                const uint64_t key  = (ix << 40) | (iy << 20) | iz;
                auto [it, inserted] = cellToId.emplace(key, static_cast<uint32_t>(cells.size()));
                if (inserted)
                    cells.push_back({});
                auto &acc = cells[it->second];
                acc.sx += p.x;
                acc.sy += p.y;
                acc.sz += p.z;
                ++acc.count;
                return it->second;
            };
            struct IndexedTri {
                uint32_t a, b, c;
            };
            std::vector<IndexedTri> remapped;
            remapped.reserve(source.size());
            std::set<std::tuple<uint32_t, uint32_t, uint32_t>> seen;
            for (const auto &prim : source) {
                uint32_t a = quantize(prim.triangle.v[0]);
                uint32_t b = quantize(prim.triangle.v[1]);
                uint32_t c = quantize(prim.triangle.v[2]);
                if (a == b || b == c || c == a)
                    continue;
                // Canonical cyclic rotation preserves winding while deduplicating identical collapsed faces.
                if (b < a && b < c) {
                    const uint32_t t = a;
                    a                = b;
                    b                = c;
                    c                = t;
                } else if (c < a && c < b) {
                    const uint32_t t = c;
                    c                = b;
                    b                = a;
                    a                = t;
                }
                if (seen.emplace(a, b, c).second)
                    remapped.push_back({a, b, c});
            }
            if (remapped.empty())
                return source;
            std::vector<Vector3> reps(cells.size());
            for (size_t i = 0; i < cells.size(); ++i) {
                const double inv = 1.0 / double(cells[i].count);
                reps[i]          = {float(cells[i].sx * inv), float(cells[i].sy * inv), float(cells[i].sz * inv)};
            }
            std::vector<TrianglePrimitive> out;
            out.reserve(remapped.size());
            for (const auto &tri : remapped) {
                if (!NonCollinear(reps[tri.a], reps[tri.b], reps[tri.c]))
                    continue;
                TrianglePrimitive prim{};
                prim.triangle.v[0] = reps[tri.a];
                prim.triangle.v[1] = reps[tri.b];
                prim.triangle.v[2] = reps[tri.c];
                out.push_back(prim);
            }
            return out.empty() ? source : out;
        }
        using MeshResult = std::variant<RendererError, std::shared_ptr<const SceneGiMesh>>;
        MeshResult BuildMesh(const TriangleMesh &source, uint32_t section, uint32_t proxyGrid)
        {
            auto mesh             = std::make_shared<SceneGiMesh>();
            mesh->sourceTriangles = source.views[section].numTris;
            std::vector<TrianglePrimitive> primitives;
            primitives.reserve(mesh->sourceTriangles);
            for (uint32_t i = 0; i < mesh->sourceTriangles; ++i) {
                TrianglePrimitive primitive{};
                if (!source.TryGetTriangle(section, i, primitive.triangle))
                    return RendererError{RendererErrorCode::INVALID_ARGUMENT, "GI triangle data is invalid"};
                for (const auto &point : primitive.triangle.v)
                    for (float value : point.v)
                        if (!std::isfinite(value) || std::abs(value) > 1000000)
                            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "GI mesh exceeds its finite coordinate range"};
                const auto &v = primitive.triangle.v;
                // Local area is dimensional: reject collinearity, not small asset units.
                if (NonCollinear(v[0], v[1], v[2]))
                    primitives.push_back(primitive);
            }
            if (proxyGrid > 0)
                primitives = DecimateSpatialGrid(primitives, proxyGrid);
            Bvh<TrianglePrimitive> bvh;
            bvh.Build(primitives);
            mesh->nodes = PackNodes(bvh);
            if (!bvh.Empty())
                mesh->bounds = bvh.GetNodes().front().bounds;
            mesh->triangles.reserve(bvh.GetElementCount() * 3);
            for (const auto &primitive : bvh.GetElements())
                for (const auto &point : primitive.triangle.v)
                    mesh->triangles.push_back({point.x, point.y, point.z, 0});
            return mesh;
        }
        bool SetTransform(SceneGiInstance &instance)
        {
            const auto &world = instance.source.world;
            for (float value : world.v)
                if (!std::isfinite(value))
                    return false;
            const float determinant   = world.Determinant();
            double      columnProduct = 1;
            for (uint32_t column = 0; column < 3; ++column)
                columnProduct *= std::max({std::abs(world.v[column * 4]), std::abs(world.v[column * 4 + 1]), std::abs(world.v[column * 4 + 2])});
            if (world.v[3] != 0 || world.v[7] != 0 || world.v[11] != 0 || world.v[15] != 1 || !std::isfinite(determinant) ||
                std::abs(double(determinant)) <= 1e-8 * columnProduct)
                return false;
            instance.inverse = world.Inverse();
            for (float value : instance.inverse.v)
                if (!std::isfinite(value))
                    return false;
            instance.bounds = AABB::Transform(instance.mesh->bounds, world);
            for (const auto &point : {instance.bounds.min, instance.bounds.max})
                for (float value : point.v)
                    if (!std::isfinite(value) || std::abs(value) > 1000000)
                        return false;
            return true;
        }
    } // namespace
    SceneGiInstanceKey GetSceneGiInstanceKey(const PreparedDrawPacket &draw)
    {
        return {draw.entity.scene.index, draw.entity.scene.generation, draw.entity.entity.index, draw.entity.entity.generation, draw.subMesh,
                draw.instances};
    }

    SceneGiGeometryResult SceneGiGeometryCache::Update(std::span<const PreparedDrawPacket>    draws,
                                                       const ISceneGeometryResolver          &resolver,
                                                       std::shared_ptr<const SceneGiGeometry> previous,
                                                       SceneGiGeometryStats                  &stats)
    {
        stats = {};
        if (draws.size() > options.maxInstances)
            return RendererError{RendererErrorCode::OUT_OF_MEMORY, "GI scene exceeds " + std::to_string(options.maxInstances) + " instances"};
        if (previous && previous->contributors.size() == draws.size()) {
            bool same = true;
            for (size_t i = 0; same && i < draws.size(); ++i)
                same = Same(draws[i], previous->contributors[i].source);
            if (same)
                return previous;
        }
        auto result = std::make_shared<SceneGiGeometry>();
        result->contributors.resize(draws.size());
        using BaseMeshKey      = std::tuple<Uuid, uint64_t, uint64_t, uint64_t, uint32_t>;
        const auto baseMeshKey = [](const PreparedDrawPacket &draw) {
            const auto &key = draw.mesh.resource;
            return BaseMeshKey{key.product, key.revision, key.usageVariant, key.deviceEpoch, draw.subMesh};
        };
        const auto makeMeshKey = [](const BaseMeshKey &base, uint32_t proxyGrid) {
            return MeshKey{std::get<0>(base), std::get<1>(base), std::get<2>(base), std::get<3>(base), std::get<4>(base), proxyGrid};
        };
        std::map<SceneGiInstanceKey, const SceneGiInstance *> old;
        if (previous)
            for (const auto &instance : previous->contributors)
                old.emplace(GetSceneGiInstanceKey(instance.source), &instance);
        std::set<SceneGiInstanceKey>    identities;
        std::vector<PreparedDrawPacket> pending;
        std::vector<size_t>             destinations;
        for (size_t i = 0; i < draws.size(); ++i) {
            const auto &draw = draws[i];
            if (draw.skinning != UINT32_MAX)
                return RendererError{RendererErrorCode::UNSUPPORTED, "GI requires rigid triangle geometry; deformed meshes need a GI proxy"};
            if (draw.lod != 0)
                return RendererError{RendererErrorCode::UNSUPPORTED, "GI requires LOD zero geometry"};
            const auto key = GetSceneGiInstanceKey(draw);
            if (!identities.insert(key).second)
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Duplicate GI geometry instance"};
            const auto found    = old.find(key);
            auto      &instance = result->contributors[i];
            if (found != old.end())
                instance = *found->second;
            if (found == old.end() || !Same(draw, instance.source))
                ++stats.changedInstances;
            if (found == old.end() || draw.mesh.resource != instance.source.mesh.resource ||
                draw.material.resource != instance.source.material.resource) {
                pending.push_back(draw);
                destinations.push_back(i);
            }
            instance.source = draw;
        }
        stats.resolvedInstances = static_cast<uint32_t>(pending.size());
        std::vector<ResolvedSceneGeometry> resolved;
        if (!pending.empty()) {
            auto values = resolver.Resolve(pending);
            if (const auto *error = std::get_if<RendererError>(&values))
                return *error;
            resolved = std::get<std::vector<ResolvedSceneGeometry>>(std::move(values));
            if (resolved.size() != pending.size())
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Incomplete GI geometry resolution"};
        }
        struct MeshSourceInfo {
            uint32_t                            sourceTriangles = 0;
            uint32_t                            section         = 0;
            std::shared_ptr<const TriangleMesh> geometry;
            std::shared_ptr<const SceneGiMesh>  existingExact;
            std::shared_ptr<const SceneGiMesh>  existingProxy;
            size_t                              sampleInstance = 0;
        };
        std::map<BaseMeshKey, MeshSourceInfo> uniqueMeshes;
        for (size_t i = 0; i < resolved.size(); ++i) {
            const auto &draw = resolved[i];
            if (!Same(draw.instance, pending[i]) || !draw.geometry || !draw.material || draw.instance.subMesh >= draw.geometry->views.size())
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid resolved GI geometry"};
            auto &dest = result->contributors[destinations[i]];
            if (options.skipNonOpaque && IsSceneGiTransparentOnly(*draw.material)) {
                dest.skipped = true;
                dest.mesh.reset();
                dest.albedo       = {};
                dest.opacity      = 0.f;
                dest.translucency = 0.f;
                dest.emissive     = {};
                continue;
            }
            const auto surface = ResolveSceneGiSurface(*draw.material);
            if (const auto *error = std::get_if<RendererError>(&surface))
                return *error;
            const auto &s     = std::get<SceneGiSurface>(surface);
            dest.skipped      = false;
            dest.albedo       = s.albedo;
            dest.opacity      = s.opacity;
            dest.translucency = s.translucency;
            dest.emissive     = s.emissive;
            const auto bkey   = baseMeshKey(draw.instance);
            auto      &info   = uniqueMeshes[bkey];
            if (!info.geometry) {
                info.sourceTriangles = draw.geometry->views[draw.instance.subMesh].numTris;
                info.section         = draw.instance.subMesh;
                info.geometry        = draw.geometry;
                info.sampleInstance  = destinations[i];
            }
        }
        for (size_t i = 0; i < result->contributors.size(); ++i) {
            const auto &instance = result->contributors[i];
            if (instance.skipped)
                continue;
            const auto bkey = baseMeshKey(instance.source);
            auto      &info = uniqueMeshes[bkey];
            if (info.sourceTriangles == 0 && !info.geometry) {
                info.section        = instance.source.subMesh;
                info.sampleInstance = i;
                const auto before   = old.find(GetSceneGiInstanceKey(instance.source));
                if (before != old.end() && !before->second->skipped && before->second->mesh && baseMeshKey(before->second->source) == bkey) {
                    info.sourceTriangles = before->second->mesh->sourceTriangles;
                    if (const auto exactIt = meshes.find(makeMeshKey(bkey, 0u)); exactIt != meshes.end())
                        info.existingExact = exactIt->second.mesh;
                    else if (options.proxyGridResolution > 0) {
                        if (const auto proxyIt = meshes.find(makeMeshKey(bkey, options.proxyGridResolution)); proxyIt != meshes.end())
                            info.existingProxy = proxyIt->second.mesh;
                    }
                    if (!info.existingExact && !info.existingProxy) {
                        // Retain previous snapshot mesh when exact/proxy cache key was evicted.
                        if (before->second->mesh->triangles.size() / 3 == before->second->mesh->sourceTriangles ||
                            options.proxyDecimateThreshold == 0)
                            info.existingExact = before->second->mesh;
                        else
                            info.existingProxy = before->second->mesh;
                    }
                }
            }
            if (!info.existingExact) {
                if (const auto found = meshes.find(makeMeshKey(bkey, 0u)); found != meshes.end()) {
                    info.existingExact   = found->second.mesh;
                    info.sourceTriangles = found->second.mesh->sourceTriangles;
                }
            }
            if (!info.existingProxy && options.proxyGridResolution > 0) {
                if (const auto found = meshes.find(makeMeshKey(bkey, options.proxyGridResolution)); found != meshes.end()) {
                    info.existingProxy   = found->second.mesh;
                    info.sourceTriangles = found->second.mesh->sourceTriangles;
                }
            }
        }
        uint64_t sourceTriangles = 0;
        for (const auto &[bkey, info] : uniqueMeshes)
            sourceTriangles += info.sourceTriangles;
        if (sourceTriangles > options.maxSourceTriangles)
            return RendererError{RendererErrorCode::OUT_OF_MEMORY,
                                 "GI scene exceeds " + std::to_string(options.maxSourceTriangles) + " unique triangles"};
        const bool useProxy = options.proxyDecimateThreshold > 0 && sourceTriangles > options.maxBuiltTriangles;
        // If crossing into/out of proxy mode requires rebuilding a previously cached mesh without its CPU source, resolve it now.
        std::vector<PreparedDrawPacket> extraPending;
        std::vector<BaseMeshKey>        extraKeys;
        for (const auto &[bkey, info] : uniqueMeshes) {
            const uint32_t desiredGrid = (useProxy && info.sourceTriangles > options.proxyDecimateThreshold) ? options.proxyGridResolution : 0u;
            const auto    &cached      = desiredGrid == 0u ? info.existingExact : info.existingProxy;
            if (!cached && !info.geometry) {
                extraPending.push_back(result->contributors[info.sampleInstance].source);
                extraKeys.push_back(bkey);
            }
        }
        if (!extraPending.empty()) {
            auto values = resolver.Resolve(extraPending);
            if (const auto *error = std::get_if<RendererError>(&values))
                return *error;
            const auto extraResolved = std::get<std::vector<ResolvedSceneGeometry>>(std::move(values));
            if (extraResolved.size() != extraPending.size())
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Incomplete GI geometry resolution"};
            stats.resolvedInstances += static_cast<uint32_t>(extraPending.size());
            for (size_t i = 0; i < extraResolved.size(); ++i) {
                const auto &draw = extraResolved[i];
                if (!Same(draw.instance, extraPending[i]) || !draw.geometry || draw.instance.subMesh >= draw.geometry->views.size())
                    return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid resolved GI geometry"};
                auto &info           = uniqueMeshes[extraKeys[i]];
                info.geometry        = draw.geometry;
                info.sourceTriangles = draw.geometry->views[draw.instance.subMesh].numTris;
            }
        }
        struct Job {
            MeshKey                             key;
            BaseMeshKey                         baseKey;
            std::shared_ptr<const TriangleMesh> source;
            uint32_t                            section   = 0;
            uint32_t                            proxyGrid = 0;
            MeshResult                          result;
        };
        std::vector<Job>                                          jobs;
        std::map<BaseMeshKey, std::shared_ptr<const SceneGiMesh>> selectedByBase;
        std::map<MeshKey, std::shared_ptr<const SceneGiMesh>>     selected;
        for (const auto &[bkey, info] : uniqueMeshes) {
            const uint32_t desiredGrid = (useProxy && info.sourceTriangles > options.proxyDecimateThreshold) ? options.proxyGridResolution : 0u;
            const auto     fullKey     = makeMeshKey(bkey, desiredGrid);
            const auto    &cached      = desiredGrid == 0u ? info.existingExact : info.existingProxy;
            if (cached) {
                selected.emplace(fullKey, cached);
                selectedByBase.emplace(bkey, cached);
            } else {
                jobs.push_back({fullKey, bkey, info.geometry, info.section, desiredGrid, RendererError{}});
            }
        }
        const auto meshStarted = Clock::now();
        if (jobs.size() > 1) {
            if (!workers)
                workers = std::make_unique<ThreadPool>(std::clamp(std::thread::hardware_concurrency(), 1u, 4u));
            for (auto &job : jobs)
                workers->Schedule([job = &job](ThreadContext &) { job->result = BuildMesh(*job->source, job->section, job->proxyGrid); });
            // Every worker writes its own result; collect all jobs before inspecting failures or releasing inputs.
            workers->WaitIdle();
        } else if (!jobs.empty())
            jobs.front().result = BuildMesh(*jobs.front().source, jobs.front().section, jobs.front().proxyGrid);
        for (auto &job : jobs) {
            if (const auto *error = std::get_if<RendererError>(&job.result))
                return *error;
            auto mesh = std::get<std::shared_ptr<const SceneGiMesh>>(std::move(job.result));
            ++stats.builtMeshes;
            stats.builtTriangles += static_cast<uint32_t>(mesh->triangles.size() / 3);
            selectedByBase.emplace(job.baseKey, mesh);
            selected.emplace(job.key, std::move(mesh));
        }
        uint64_t totalBuiltTriangles = 0;
        for (const auto &[key, mesh] : selected)
            totalBuiltTriangles += mesh->triangles.size() / 3;
        if (totalBuiltTriangles > options.maxBuiltTriangles)
            return RendererError{RendererErrorCode::OUT_OF_MEMORY, "GI scene exceeds built triangle budget"};
        stats.meshMilliseconds                     = Milliseconds(meshStarted);
        const auto                 instanceStarted = Clock::now();
        std::vector<SceneGiBounds> bounds;
        for (size_t i = 0; i < result->contributors.size(); ++i) {
            auto &instance = result->contributors[i];
            if (instance.skipped)
                continue;
            const auto found = selectedByBase.find(baseMeshKey(instance.source));
            if (found == selectedByBase.end())
                return RendererError{RendererErrorCode::INTERNAL_ERROR, "Missing GI mesh version"};
            instance.mesh               = found->second;
            const auto before           = old.find(GetSceneGiInstanceKey(instance.source));
            const bool transformChanged = before == old.end() || before->second->skipped || before->second->mesh != instance.mesh ||
                                          std::memcmp(before->second->source.world.v, instance.source.world.v, sizeof(Matrix4));
            if (transformChanged && !SetTransform(instance))
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "GI requires finite invertible affine transforms"};
            if (!instance.mesh->nodes.empty())
                bounds.push_back({instance.bounds, static_cast<uint32_t>(i)});
        }
        Bvh<SceneGiBounds> top;
        top.Build(bounds);
        result->nodes     = PackNodes(top);
        result->nodeCount = top.GetNodeCount();
        std::map<const SceneGiMesh *, std::pair<uint32_t, uint32_t>> offsets;
        ++sequence;
        for (const auto &[key, mesh] : selected) {
            offsets.emplace(mesh.get(), std::pair{result->nodeCount, result->triangleCount});
            result->nodeCount += static_cast<uint32_t>(mesh->nodes.size() / 3);
            result->triangleCount += static_cast<uint32_t>(mesh->triangles.size() / 3);
            result->meshes.push_back(mesh);
            if (!meshes.contains(key))
                cachedTriangles += mesh->sourceTriangles;
            meshes[key] = {mesh, sequence};
        }
        result->instances.reserve(bounds.size() * 5);
        for (const auto &leaf : top.GetElements()) {
            const auto &instance = result->contributors[leaf.instance];
            const auto &m        = instance.inverse;
            const auto &world    = instance.source.world;
            for (uint32_t row = 0; row < 3; ++row)
                result->transforms.push_back({world.v[row], world.v[row + 4], world.v[row + 8], world.v[row + 12]});
            for (uint32_t row = 0; row < 3; ++row)
                result->instances.push_back({m.v[row], m.v[row + 4], m.v[row + 8], m.v[row + 12]});
            const auto [nodes, triangles] = offsets.at(instance.mesh.get());
            result->instances.push_back({instance.albedo.x, instance.albedo.y, instance.albedo.z, float(nodes)});
            result->instances.push_back({float(triangles), instance.opacity, instance.translucency, PackEmissiveRgb666(instance.emissive)});
        }
        stats.instanceMilliseconds = Milliseconds(instanceStarted);
        if (cachedTriangles > options.maxSourceTriangles || meshes.size() > options.maxInstances) {
            std::vector<std::pair<uint64_t, MeshKey>> oldest;
            oldest.reserve(meshes.size());
            for (const auto &[key, entry] : meshes)
                oldest.emplace_back(entry.lastUse, key);
            std::ranges::sort(oldest);
            for (const auto &[lastUse, key] : oldest) {
                if (cachedTriangles <= options.maxSourceTriangles && meshes.size() <= options.maxInstances)
                    break;
                const auto found = meshes.find(key);
                cachedTriangles -= found->second.mesh->sourceTriangles;
                meshes.erase(found);
            }
        }
        return result;
    }
    void SceneGiGeometryCache::Clear()
    {
        meshes.clear();
        workers.reset();
        sequence = cachedTriangles = 0;
    }
} // namespace sky::aurora
