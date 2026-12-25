#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISkeletalPoseSource.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/resource/Skin.h>
#include <aurora/shader/ShaderFileSystem.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct SceneResourcePart {
        uint32_t                  part = 0;
        RenderResourceBinding     mesh, material;
        MeshResHandle             meshHandle;
        MaterialInstanceResHandle materialHandle;
        SceneSurfaceFacts         surface;
    };

    struct SceneMeshResources {
        std::vector<SceneResourcePart>                            parts;
        std::vector<RenderMesh>                                   meshes;
        std::vector<RenderMaterial>                               materials;
        std::vector<RenderMaterialInstance>                       materialInstances;
        std::vector<RenderTexture>                                textures;
        uint32_t                                                  lod0SubMeshCount = 0;
        std::vector<std::shared_ptr<const RenderResourcePayload>> payloads;
    };

    struct SceneMaterialResources {
        RenderResourceKey                                         resource;
        RenderMaterial                                            materialProxy;
        RenderMaterialInstance                                    instanceProxy;
        std::vector<RenderTexture>                                dependencyTextures;
        std::shared_ptr<const RenderMaterialData>                 materialData;
        RenderResourcePayload                                     material;
        std::vector<std::shared_ptr<const RenderResourcePayload>> dependencies;
        SceneSurfaceFacts                                         surface;
    };
    using SceneMaterialResult = std::variant<std::monostate, RendererError, std::shared_ptr<const SceneMaterialResources>>;

    struct SceneSkeletalResources {
        std::shared_ptr<const SceneMeshResources> geometry;
        ResolvedSkinBindingPtr                    binding;
        SkeletalRigVersion                        skeleton;
        std::vector<Matrix4>                      referenceModels;
        std::vector<SkinSlotBounds>               slotBounds;
    };
    using SceneSkeletalResult = std::variant<std::monostate, RendererError, std::shared_ptr<const SceneSkeletalResources>>;
    using SceneResourceResult = std::variant<std::monostate, RendererError, std::shared_ptr<const SceneMeshResources>>;

    struct SceneMeshGeometryHandle {
        RenderMesh mesh;
        uint64_t   revision = 0;
    };
    using SceneMeshGeometryResult = std::variant<std::monostate, RendererError, SceneMeshGeometryHandle>;

    enum class SceneImageUsage { ENVIRONMENT, MATERIAL };
    struct SceneImageResources {
        RenderResourceKey resource;
        RenderImageLayout layout;
        RenderTexture     texture;
    };
    using SceneImageResult = std::variant<std::monostate, RendererError, std::shared_ptr<const SceneImageResources>>;

    class ISceneResourceSource {
    public:
        virtual ~ISceneResourceSource() = default;
        virtual std::shared_ptr<RenderResourceHost> GetResourceHost() const noexcept
        {
            return {};
        }
        virtual uint64_t CachedCpuPayloadBytes() const
        {
            return 0;
        }
        // Pending is explicit; successful results own L2 resource proxies and exact revisions.
        virtual SceneResourceResult ResolveMesh(const Uuid &mesh, const Uuid &material, RendererInfo info) = 0;
        virtual SceneResourceResult ResolveInstancedMesh(const Uuid &mesh, const Uuid &material, RendererInfo info)
        {
            return ResolveMesh(mesh, material, info);
        }
        // Mesh-only acquisition without loading material assets or compiling shaders.
        virtual SceneMeshGeometryResult ResolveMeshGeometry(const Uuid &mesh, RendererInfo info)
        {
            const auto resolved = ResolveMesh(mesh, Uuid{}, info);
            if (const auto *error = std::get_if<RendererError>(&resolved)) {
                return *error;
            }
            const auto *ready = std::get_if<std::shared_ptr<const SceneMeshResources>>(&resolved);
            if (!ready || !*ready || (*ready)->meshes.empty()) {
                return std::monostate{};
            }
            const uint64_t revision = (*ready)->parts.empty() ? 1u : (*ready)->parts.front().mesh.resource.revision;
            return SceneMeshGeometryHandle{.mesh = (*ready)->meshes.front(), .revision = revision};
        }
        virtual SceneMaterialResult ResolveMaterial(const Uuid &, RendererInfo, VertexSemanticMask, bool skeletal = false)
        {
            return RendererError{RendererErrorCode::UNSUPPORTED, "Scene source does not provide independent materials"};
        }
        virtual SceneSkeletalResult ResolveSkeletal(const Uuid &, const Uuid &, const Uuid &, const Uuid &, RendererInfo)
        {
            return RendererError{RendererErrorCode::UNSUPPORTED, "Scene source does not provide skeletal resources"};
        }
        // Semantic changes advance this revision; initial asynchronous readiness does not.
        virtual uint64_t Revision() const
        {
            return 1;
        }
        virtual std::optional<AABB> MeshBounds(const Uuid &) const
        {
            return {};
        }
        virtual void Invalidate(const Uuid &) {}
        virtual SceneImageResult ResolveImage(const Uuid &, RendererInfo, SceneImageUsage = SceneImageUsage::ENVIRONMENT)
        {
            return RendererError{RendererErrorCode::UNSUPPORTED, "Scene source does not provide environment images"};
        }
    };

    struct SceneExtensionSourceView {
        Uuid       world;
        ViewportId output;
        Vector3    cameraPosition{};
    };

    struct SceneExtensionSourceContext {
        RenderFeatureId                           scene;
        uint64_t                                  hostEpoch = 0;
        RendererInfo                              renderer;
        std::shared_ptr<ISceneResourceSource>     resources;
        std::span<const SceneExtensionSourceView> views;
        // Selected by the host; provider identities stay fixed until hostEpoch changes.
        ShaderResources shaders;
    };

    // Appends atomically on the main thread. The host retains BUSY packets and stops its renderer on rejection.
    class ISceneRenderExtensionSource {
    public:
        virtual ~ISceneRenderExtensionSource()                                                          = default;
        virtual std::optional<RendererError> Append(FramePacket &, const SceneExtensionSourceContext &) = 0;
    };

} // namespace sky::aurora
