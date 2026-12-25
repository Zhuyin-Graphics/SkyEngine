//
// Created on 2026/10/30.
//

#include <recast/render/NavigationRenderBridge.h>

#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/resource/MeshBuilder.h>
#include <core/profile/Profiler.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <vector>

namespace sky::ai {
    using namespace aurora;

    namespace {
        constexpr float DEBUG_Y_OFFSET = 0.02f;

        uint64_t GeometryHash(const NaviDebugGeometry &geometry)
        {
            uint64_t hash = 1469598103934665603ull;
            for (const auto &vertex : geometry.vertices) {
                for (const float value : {vertex.position.x, vertex.position.y, vertex.position.z}) {
                    hash = (hash ^ std::bit_cast<uint32_t>(value)) * 1099511628211ull;
                }
            }
            return hash;
        }

        void ConfigureProgram(RenderTechniqueData &program)
        {
            program.depth          = {true, false, CompareOp::LESS_OR_EQUAL};
            program.blend.blendEn  = true;
            program.blend.srcColor = BlendFactor::SRC_ALPHA;
            program.blend.dstColor = BlendFactor::ONE_MINUS_SRC_ALPHA;
            program.blend.srcAlpha = BlendFactor::ONE;
            program.blend.dstAlpha = BlendFactor::ONE_MINUS_SRC_ALPHA;
        }
    } // namespace

    void NavigationRenderBridge::SetTint(const Vector4 &color)
    {
        if (tint.x != color.x || tint.y != color.y || tint.z != color.z || tint.w != color.w) {
            tint      = color;
            tintDirty = true;
        }
    }

    bool NavigationRenderBridge::PrepareMaterial(FramePacket &, RendererInfo info, ISceneResourceSource &resources, const Uuid &asset)
    {
        SKY_PROFILE_NAME("NavRenderBridge::PrepareMaterial")
        const auto sourceRevision = resources.Revision();
        if (material.product && materialAsset == asset && resourceRevision == sourceRevision && !tintDirty)
            return true;
        if (!asset) {
            error = "Navigation overlay material asset is unavailable";
            return false;
        }
        VertexSemanticMask vertexMask;
        vertexMask.Set(VertexSemantic::POSITION);
        const auto resolved = resources.ResolveMaterial(asset, info, vertexMask);
        if (const auto *failure = std::get_if<RendererError>(&resolved)) {
            error = failure->message;
            return false;
        }
        const auto *ready = std::get_if<std::shared_ptr<const SceneMaterialResources>>(&resolved);
        if (!ready || !*ready)
            return false;
        const RenderMaterialData *baseMat =
            (*ready)->materialData ? (*ready)->materialData.get() : ((*ready)->material.material ? &*(*ready)->material.material : nullptr);
        if (!baseMat) {
            error = "Navigation overlay requires a scene material";
            return false;
        }
        auto copyData = std::make_shared<RenderMaterialData>(*baseMat);
        for (auto &technique : copyData->techniques) {
            ConfigureProgram(technique.program);
            for (auto &variant : technique.variants)
                ConfigureProgram(variant.program);
            for (auto &value : technique.parameters.values)
                if (value.name == Name("gMaterial.tint") || value.name == Name("tint"))
                    value.value = MakeShaderData(tint);
        }
        if (std::ranges::any_of((*ready)->dependencies, [](const auto &dependency) { return !dependency; }))
            return false;

        ReleaseMaterial();
        const RenderResourceKey nextKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
        if (auto host = resources.GetResourceHost(); host && !host->IsClosed()) {
            materialProxy = host->CreateMaterialWithData(std::move(copyData), nextKey.product, nextKey.revision, nextKey.usageVariant, info.deviceEpoch);
            if (!materialProxy.IsValid()) {
                error = "Failed to allocate navigation overlay RenderMaterial proxy";
                return false;
            }
            materialInstanceProxy = materialProxy.GetDefaultInstance();
            materialDependencies  = (*ready)->dependencyTextures;
        }
        material         = nextKey;
        materialAsset    = asset;
        resourceRevision = sourceRevision;
        tintDirty        = false;
        return true;
    }

    bool NavigationRenderBridge::Append(FramePacket             &packet,
                                        RenderEntityRef          slot,
                                        RendererInfo             info,
                                        const NaviDebugGeometry &geometry,
                                        ISceneResourceSource    &resources,
                                        const Uuid              &materialAsset)
    {
        SKY_PROFILE_NAME("NavRenderBridge::Append")
        error.clear();
        if (info.deviceEpoch != deviceEpoch) {
            OnRendererStopped();
            deviceEpoch = info.deviceEpoch;
        }
        if (!info.deviceEpoch || !slot.scene.IsValid() || !slot.entity.IsValid()) {
            error = "Navigation overlay requires a live renderer and entity slot";
            return false;
        }
        if (geometry.vertices.empty()) {
            Clear(packet);
            return true;
        }
        if (geometry.vertices.size() % 3 || geometry.vertices.size() > 3 * 1024 * 1024 ||
            !std::ranges::all_of(geometry.vertices, [](const auto &vertex) {
                return std::isfinite(vertex.position.x) && std::isfinite(vertex.position.y) && std::isfinite(vertex.position.z);
            })) {
            error = "Navigation debug geometry must contain finite, complete triangles within the vertex budget";
            return false;
        }
        if (created && (entity.scene != slot.scene || entity.entity.index != slot.entity.index))
            Clear(packet);
        if (retiring)
            return true;
        if (created && meshUploadPending)
            return true;
        const auto previousMaterial = material;
        if (!PrepareMaterial(packet, info, resources, materialAsset))
            return false;
        const auto hash = GeometryHash(geometry);
        if (created && hash == geometryHash && previousMaterial == material)
            return true;
        if (revision == std::numeric_limits<uint64_t>::max() - 1) {
            error = "Navigation overlay revision exhausted";
            return false;
        }
        const auto count = static_cast<uint32_t>(geometry.vertices.size());
        std::vector<Vector3>  positions(count);
        std::vector<uint32_t> indices(count);
        for (uint32_t i = 0; i < count; ++i) {
            Vector3 p = geometry.vertices[i].position;
            p.y += DEBUG_Y_OFFSET;
            positions[i] = p;
            indices[i]   = i;
        }
        auto built = MeshBuilder().SetPositions(positions).SetIndices(indices).Build();
        if (const auto *err = std::get_if<FrameError>(&built)) {
            error = err->message;
            return false;
        }
        auto geom = std::get<MeshGeometryData>(std::move(built));

        const RenderResourceKey nextMeshKey{mesh.product ? mesh.product : Uuid::Create(), revision + 1, 1, info.deviceEpoch};
        if (auto host = resources.GetResourceHost(); host && !host->IsClosed()) {
            if (meshProxy.IsValid()) {
                const auto hr = host->HotReloadMesh(meshProxy, std::move(geom), nextMeshKey.revision);
                if (const auto *err = std::get_if<FrameError>(&hr)) {
                    error = err->message;
                    return false;
                }
            } else {
                meshProxy = host->CreateMeshWithMetadata(std::move(geom), nextMeshKey.product, nextMeshKey.revision, 1u, info.deviceEpoch);
                if (!meshProxy.IsValid()) {
                    error = "Failed to allocate navigation overlay RenderMesh proxy";
                    return false;
                }
            }
        }

        RenderMeshDesc meshDesc;
        meshDesc.mesh           = {nextMeshKey, revision + 1};
        meshDesc.material       = {material, revision + 1};
        meshDesc.meshHandle     = meshProxy.GetHandle();
        meshDesc.materialHandle = materialInstanceProxy.GetHandle();
        meshDesc.castShadow = meshDesc.receiveShadow = false;
        // The scene pass sorts tags first; draw translucent debug surfaces after ordinary geometry.
        RenderVisibilityDesc visibility;
        visibility.tags = (uint64_t{1} << 63) | visibility.tags;
        entity          = {slot.scene, {slot.entity.index, generation}};
        if (created) {
            packet.commands.emplace_back(SetRenderMesh{entity, meshDesc, revision + 1});
        } else {
            packet.commands.emplace_back(CreateRenderEntity{.id = entity, .visibility = visibility, .mesh = meshDesc});
        }
        mesh              = nextMeshKey;
        geometryHash      = hash;
        ++revision;
        created           = true;
        meshUploadPending = true;
        return true;
    }

    void NavigationRenderBridge::Clear(FramePacket &packet)
    {
        if (created && !retiring) {
            packet.commands.emplace_back(DestroyRenderEntity{entity});
            retiring = true;
        }
        ReleaseMaterial();
        meshProxy         = {};
        mesh              = {};
        geometryHash      = 0;
        meshUploadPending = false;
    }

    void NavigationRenderBridge::ReleaseMaterial()
    {
        materialDependencies.clear();
        materialInstanceProxy = {};
        materialProxy         = {};
        material              = {};
        materialAsset         = {};
        resourceRevision      = 0;
    }

    void NavigationRenderBridge::OnEvent(const RendererEvent &event)
    {
        if (const auto *changed = std::get_if<ResourceStateChanged>(&event); changed && changed->resource == mesh) {
            if (changed->state == ResidencyState::RESIDENT || changed->state == ResidencyState::FAILED ||
                changed->state == ResidencyState::EVICTING || changed->state == ResidencyState::UNLOADED) {
                meshUploadPending = false;
            }
        }
        if (const auto *destroyed = std::get_if<EntityDestroyed>(&event); destroyed && destroyed->entity == entity) {
            created = retiring = meshUploadPending = false;
            if (generation != std::numeric_limits<uint32_t>::max())
                ++generation;
        }
        if (const auto *destroyed = std::get_if<SceneDestroyed>(&event); destroyed && destroyed->scene == entity.scene) {
            created = retiring = meshUploadPending = false;
            entity                                 = {};
            generation                             = 1;
        }
        if (std::holds_alternative<RendererStopped>(event))
            OnRendererStopped();
    }

    void NavigationRenderBridge::OnRendererStopped()
    {
        created = retiring = meshUploadPending = false;
        entity             = {};
        meshProxy          = {};
        mesh = material    = {};
        ReleaseMaterial();
        deviceEpoch = geometryHash = revision = 0;
        generation                            = 1;
        tintDirty                             = false;
        error.clear();
    }

} // namespace sky::ai
