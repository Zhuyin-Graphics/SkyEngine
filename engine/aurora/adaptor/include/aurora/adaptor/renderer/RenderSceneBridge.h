#pragma once

#include <aurora/adaptor/renderer/SceneEntityIdAllocator.h>
#include <aurora/renderer/ISkeletalPoseSource.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/resource/Skin.h>
#include <memory>
#include <span>

namespace sky {
    class Actor;
    class World;
} // namespace sky

namespace sky::aurora {
    enum class SceneSurfaceCoverage { UNKNOWN, OPAQUE, ALPHA_TEST, BLENDED };
    enum class SceneSurfaceCull { NONE, FRONT, BACK };
    struct SceneSurfaceFacts {
        uint64_t             revision           = 0;
        bool                 positionsPreserved = false, standardDepth = false, counterClockwise = true;
        SceneSurfaceCoverage coverage                                    = SceneSurfaceCoverage::UNKNOWN;
        SceneSurfaceCull     cull                                        = SceneSurfaceCull::NONE;
        bool                 operator==(const SceneSurfaceFacts &) const = default;
        static SceneSurfaceFacts StaticOpaque(uint64_t revision = 1)
        {
            return {.revision = revision, .positionsPreserved = true, .standardDepth = true, .coverage = SceneSurfaceCoverage::OPAQUE};
        }
        bool SupportsGeometry() const
        {
            return revision && positionsPreserved && standardDepth && coverage == SceneSurfaceCoverage::OPAQUE;
        }
    };
    struct SceneResourcePart {
        uint32_t              part = 0;
        RenderResourceBinding mesh, material;
        SceneSurfaceFacts     surface;
    };
    struct SceneMeshResources {
        std::vector<SceneResourcePart>                            parts;
        std::vector<std::shared_ptr<const RenderResourcePayload>> payloads;
    };
    struct SceneMaterialResources {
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
    enum class SceneImageUsage { ENVIRONMENT, MATERIAL };
    using SceneImageResult = std::variant<std::monostate, RendererError, std::shared_ptr<const RenderResourcePayload>>;

    enum class SceneActorGeometryState : uint8_t { READY, PENDING, UNSUPPORTED, ERROR, END };
    struct SceneActorGeometryRecord {
        Uuid                                      actor;
        Uuid                                      component;
        Uuid                                      mesh;
        Uuid                                      material;
        Matrix4                                   world          = RenderIdentityMatrix();
        uint64_t                                  visibilityMask = ~uint64_t{0};
        SceneActorGeometryState                   state          = SceneActorGeometryState::PENDING;
        std::optional<AABB>                       bounds;
        std::shared_ptr<const SceneMeshResources> resources;
        std::string                               message;
        bool                                      selectable = true;
        bool                                      occluder   = true;
    };

    // Optional read-only geometry sync observer (e.g., editor picking/highlight tracking). Zero cost when null.
    class ISceneBridgeObserver {
    public:
        virtual ~ISceneBridgeObserver()                                                                        = default;
        virtual void OnWorldBound(World *world)                                                                = 0;
        virtual void OnWorldStructureChanged()                                                                 = 0;
        virtual void OnFullSyncBegin(uint64_t sourceRevision)                                                  = 0;
        virtual void OnFullSyncRecord(SceneActorGeometryRecord record)                                         = 0;
        virtual void OnFullSyncEnd()                                                                           = 0;
        virtual void OnIncrementalSyncBegin(uint64_t sourceRevision)                                           = 0;
        virtual void OnIncrementalActorRecords(const Uuid &actor, std::span<SceneActorGeometryRecord> records) = 0;
        virtual void OnIncrementalActorRemoved(const Uuid &actor)                                              = 0;
        // Returns true if the observer requires a full resync on the next Append.
        virtual bool OnIncrementalSyncEnd()                                                                    = 0;
    };

    class ISceneResourceSource {
    public:
        virtual ~ISceneResourceSource() = default;
        virtual uint64_t CachedCpuPayloadBytes() const
        {
            return 0;
        }
        // Pending is explicit; successful results own all CPU data and exact versions.
        virtual SceneResourceResult ResolveMesh(const Uuid &mesh, const Uuid &material, RendererInfo info) = 0;
        virtual SceneResourceResult ResolveInstancedMesh(const Uuid &mesh, const Uuid &material, RendererInfo info)
        {
            return ResolveMesh(mesh, material, info);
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
        virtual bool Invalidate(const Uuid &)
        {
            return false;
        }
        virtual SceneImageResult ResolveImage(const Uuid &, RendererInfo, SceneImageUsage = SceneImageUsage::ENVIRONMENT)
        {
            return RendererError{RendererErrorCode::UNSUPPORTED, "Scene source does not provide environment images"};
        }
    };

    class RenderSceneBridge {
    public:
        struct LiveEntityEntry {
            RenderEntityRef id;
            Uuid            component;
            uint32_t        part = 0;
        };

        RenderSceneBridge(RendererInfo                            info,
                          std::shared_ptr<ISceneResourceSource>   resources,
                          std::shared_ptr<SceneEntityIdAllocator> entityIds = {});
        ~RenderSceneBridge();
        RenderSceneBridge(const RenderSceneBridge &)            = delete;
        RenderSceneBridge &operator=(const RenderSceneBridge &) = delete;

        void SetWorld(World *world);
        void SetObserver(ISceneBridgeObserver *observer);
        // Resolve live bridge identities for the requested actors.
        std::vector<RenderEntityRef> Entities(std::span<const Uuid> actors) const;
        std::vector<LiveEntityEntry> LiveEntities(std::span<const Uuid> actors) const;
        // The sole host seals/submits this packet after World::Tick; BUSY retains that same packet.
        // Extra drawable actors are borrowed for this Append, use distinct identities, and are omitted from observer records.
        std::optional<RendererError>      Append(FramePacket &packet, SceneId scene, ViewportId output = {}, std::span<Actor *const> extraActors = {});
        std::optional<ViewDesc>           Camera(SceneId scene, ViewportId output, Extent2D extent) const;
        void                              OnEvent(const RendererEvent &event);
        const std::vector<RendererError> &GetIssues() const;
        // Number of actors evaluated during the most recent Append (0 on steady-state incremental frames).
        uint64_t LastAppendEvaluatedActorCount() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl;
    };
} // namespace sky::aurora
