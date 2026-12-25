#pragma once

#include <aurora/backend/BackendTypes.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/RenderCommands.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector4.h>

#include <cstdint>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>

namespace sky::aurora {

    inline constexpr uint32_t kSceneObjectFloat4Stride = 10u;

    struct alignas(16) SceneObjectGpuData {
        Matrix4  world               = RenderIdentityMatrix();
        Matrix4  prevWorld           = RenderIdentityMatrix();
        Vector4  boundsCenterRadius{0.f, 0.f, 0.f, 0.f};
        uint32_t entityId            = 0;
        uint32_t flags               = 0;
        uint32_t materialParamOffset = 0;
        uint32_t auxOffset           = 0;
    };
    static_assert(sizeof(SceneObjectGpuData) == 160 && sizeof(SceneObjectGpuData) == kSceneObjectFloat4Stride * 16u &&
                  std::is_trivially_copyable_v<SceneObjectGpuData>);

    struct SceneDynamicBatchUploadResult {
        RasterBufferRange objectsRange;
        RasterBufferRange instancesRange;
        RasterBufferRange skinningRange;
        RasterBufferRange prevSkinningRange;
        RasterBufferRange prevInstancesRange;
        uint32_t          objectCount           = 0;
        uint32_t          uniqueSkinUploads     = 0;
        uint32_t          uniqueInstanceUploads = 0;
    };

    // Single per-frame Set-3 uploader for gSceneObjects[], skinning palettes, and instance transforms.
    class SceneDynamicBatchUploader final {
    public:
        void                                                  BeginFrame(uint64_t graphId) noexcept;
        void                                                  Reset() noexcept;
        uint32_t                                              AppendObject(const SceneObjectGpuData &obj);
        std::variant<FrameError, uint32_t>                    AppendSkinning(const std::shared_ptr<const RenderSkinningData> &skin, bool previous = false);
        std::variant<FrameError, uint32_t>                    AppendInstances(const std::shared_ptr<const RenderInstanceData> &inst, bool previous = false);
        std::variant<FrameError, SceneDynamicBatchUploadResult> Flush(FrameGraphServices &services);
        std::variant<FrameError, FrameBindingGroupUse>        BuildSet3Group(FrameGraphServices                  &services,
                                                                             ShaderHandle                         shader,
                                                                             const SceneDynamicBatchUploadResult &uploaded) const;

    private:
        uint64_t                                             activeGraphId = 0;
        std::vector<SceneObjectGpuData>                      objects;
        std::vector<Matrix4>                                 skinningMatrices;
        std::vector<Matrix4>                                 prevSkinningMatrices;
        std::vector<Matrix4>                                 instanceMatrices;
        std::vector<Matrix4>                                 prevInstanceMatrices;
        std::unordered_map<const RenderSkinningData *, uint32_t> skinCache;
        std::unordered_map<const RenderSkinningData *, uint32_t> prevSkinCache;
        std::unordered_map<const RenderInstanceData *, uint32_t> instanceCache;
        std::unordered_map<const RenderInstanceData *, uint32_t> prevInstanceCache;
        // Retain payloads for the duration of dedup caches to eliminate pointer-reuse ABA hazards.
        std::vector<std::shared_ptr<const RenderSkinningData>>   retainedSkins;
        std::vector<std::shared_ptr<const RenderInstanceData>>   retainedInstances;
        uint32_t                                                 uniqueSkinUploads     = 0;
        uint32_t                                                 uniqueInstanceUploads = 0;
    };

} // namespace sky::aurora
