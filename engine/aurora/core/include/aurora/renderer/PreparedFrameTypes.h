#pragma once

#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/renderer/RenderCommands.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <type_traits>
#include <vector>

namespace sky::aurora {
    class ISceneGeometryResolver;

    enum PreparedDrawFlags : uint32_t {
        PREPARED_DRAW_NONE           = 0,
        PREPARED_DRAW_SKINNED        = 1u << 0,
        PREPARED_DRAW_INSTANCED      = 1u << 1,
        PREPARED_DRAW_CAST_SHADOW    = 1u << 2,
        PREPARED_DRAW_RECEIVE_SHADOW = 1u << 3,
        PREPARED_DRAW_ALPHA_MASKED   = 1u << 4,
        PREPARED_DRAW_TRANSPARENT    = 1u << 5,
        PREPARED_DRAW_MOTION_VALID   = 1u << 6,
        PREPARED_DRAW_DEPTH_WRITE    = 1u << 7,
        PREPARED_DRAW_SELECTED       = 1u << 8,
    };

    struct alignas(8) PreparedDrawItem {
        uint32_t                  entityIndex      = 0;
        uint32_t                  entityGeneration = 0;
        MeshResHandle             mesh;
        MaterialInstanceResHandle material;
        uint32_t                  subMeshIndex     = 0;
        uint32_t                  lodIndex         = 0;
        uint32_t                  objectIndex      = 0;
        uint32_t                  auxIndex         = UINT32_MAX;
        uint32_t                  drawFlags        = 0;
        float                     sortDepth        = 0.f;
    };
    static_assert(sizeof(PreparedDrawItem) == 48 && std::is_trivially_copyable_v<PreparedDrawItem> &&
                  std::is_trivially_destructible_v<PreparedDrawItem>);

    inline constexpr uint32_t kDrawPushFlagReceiveShadow = 1u << 0;
    inline constexpr uint32_t kDrawPushFlagMotionValid   = 1u << 1;
    inline constexpr uint32_t kDrawPushFlagSkinned       = 1u << 2;
    inline constexpr uint32_t kDrawPushFlagInstanced     = 1u << 3;

    struct SceneDrawPushConstants {
        uint32_t objectIndex         = 0;
        uint32_t materialParamOffset = 0;
        uint32_t auxOffset           = 0;
        uint32_t flags               = 0;

        bool operator==(const SceneDrawPushConstants &) const = default;
    };
    static_assert(sizeof(SceneDrawPushConstants) == 16 && std::is_trivially_copyable_v<SceneDrawPushConstants>);

    struct PreparedObjectData {
        RenderEntityRef     entity;
        Matrix4             world = RenderIdentityMatrix();
        std::optional<AABB> worldBounds;
        uint64_t            temporalReset = 0;
        RenderResourceKey   meshResource;
        RenderResourceKey   materialResource;
        uint32_t            subMesh = 0;
    };

    // Freeze exact bindings/fallbacks before prepare and pin their versions in provider caches.
    // Finalize must not replace the mesh used for bounds/culling.
    struct PreparedDrawPacket {
        RenderEntityRef       entity;
        Matrix4               world = RenderIdentityMatrix();
        RenderResourceBinding mesh;
        RenderResourceBinding material;
        uint32_t              subMesh       = 0;
        uint32_t              lod           = 0;
        uint64_t              tags          = 1;
        std::optional<AABB>   worldBounds;
        bool                  receiveShadow = true;
        uint32_t              skinning      = UINT32_MAX;
        uint32_t              instances     = UINT32_MAX;
        uint64_t              temporalReset = 0;
    };

    struct PreparedPointLight {
        RenderEntityRef entity;
        Vector3         position;
        RenderLightDesc light;
    };

    struct PreparedViewData {
        ViewId                                                                        id;
        ViewDesc                                                                      view;
        uint64_t                                                                      sceneRevision = 0;
        std::vector<PreparedDrawItem>                                                 preparedDraws;
        std::vector<PreparedDrawItem>                                                 preparedShadowCasters;
        std::vector<PreparedObjectData>                                               preparedObjects;
        std::vector<PreparedDrawPacket>                                               draws;
        std::vector<PreparedPointLight>                                               lights;
        std::vector<PreparedDrawPacket>                                               shadowCasters;
        std::shared_ptr<const std::vector<std::shared_ptr<const RenderSkinningData>>> skinning;
        std::shared_ptr<const std::vector<std::shared_ptr<const RenderInstanceData>>> instances;
        std::vector<PreparedDrawPacket>                                               sceneGeometry;
        std::vector<PreparedPointLight>                                               sceneLights;
    };

    enum class PreparedDrawList : uint8_t { VISIBLE, SHADOW_CASTERS, END };

    struct PreparedFrame {
        uint64_t                                                    packetSequence = 0;
        double                                                      timeSeconds    = 0;
        float                                                       deltaSeconds   = 0;
        std::vector<PreparedViewData>                               views;
        std::vector<FrameExtensionPayload>                          extensions;
        std::shared_ptr<const std::vector<ResolvedResourceBinding>> resources;
    };

    struct FrameOutputInfo {
        ViewportId  viewport;
        uint64_t    surfaceRevision = 0;
        Extent2D    extent{1, 1}; // actual acquired/output extent
        PixelFormat format = PixelFormat::RGBA8_UNORM;
    };

    class ISceneRenderExtension;
    struct SceneRenderExtensionInput {
        Name                                   scene;
        std::shared_ptr<ISceneRenderExtension> extension;
    };

    // Provider build-context storage owns native outputs/uploads/pins for this frame slot.
    // Freeze transfers recording/GPU retention to the backend plan.
    struct FrameBuildInputs {
        std::shared_ptr<const PreparedFrame>          prepared;
        BackendFrameSlot                              slot;
        std::vector<FrameOutputInfo>                  outputs;
        std::vector<SceneRenderExtensionInput>        sceneExtensions;
        std::shared_ptr<const ISceneGeometryResolver> sceneGeometry;
    };

} // namespace sky::aurora
