#include <aurora/pipeline/SceneDynamicBatchUploader.h>

#include <span>

namespace sky::aurora {

    void SceneDynamicBatchUploader::BeginFrame(uint64_t graphId) noexcept
    {
        Reset();
        activeGraphId = graphId;
    }

    void SceneDynamicBatchUploader::Reset() noexcept
    {
        activeGraphId = 0;
        objects.clear();
        skinningMatrices.clear();
        prevSkinningMatrices.clear();
        instanceMatrices.clear();
        prevInstanceMatrices.clear();
        skinCache.clear();
        prevSkinCache.clear();
        instanceCache.clear();
        prevInstanceCache.clear();
        retainedSkins.clear();
        retainedInstances.clear();
        uniqueSkinUploads     = 0;
        uniqueInstanceUploads = 0;
    }

    uint32_t SceneDynamicBatchUploader::AppendObject(const SceneObjectGpuData &obj)
    {
        const uint32_t index = static_cast<uint32_t>(objects.size());
        objects.push_back(obj);
        return index;
    }

    std::variant<FrameError, uint32_t>
    SceneDynamicBatchUploader::AppendSkinning(const std::shared_ptr<const RenderSkinningData> &skin, bool previous)
    {
        if (!skin || skin->matrices.empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Skinning payload must be non-null and non-empty"};
        }
        auto &cache  = previous ? prevSkinCache : skinCache;
        auto &buffer = previous ? prevSkinningMatrices : skinningMatrices;
        if (const auto it = cache.find(skin.get()); it != cache.end()) {
            return it->second;
        }
        // Offset is in Matrix4 elements (each bone slot consumes 2 Matrix4s: transform + inverse transpose).
        const uint32_t matrixOffset = static_cast<uint32_t>(buffer.size());
        buffer.insert(buffer.end(), skin->matrices.begin(), skin->matrices.end());
        cache.emplace(skin.get(), matrixOffset);
        retainedSkins.push_back(skin);
        ++uniqueSkinUploads;
        return matrixOffset;
    }

    std::variant<FrameError, uint32_t>
    SceneDynamicBatchUploader::AppendInstances(const std::shared_ptr<const RenderInstanceData> &inst, bool previous)
    {
        if (!inst || inst->transforms.empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Instance payload must be non-null and non-empty"};
        }
        auto &cache  = previous ? prevInstanceCache : instanceCache;
        auto &buffer = previous ? prevInstanceMatrices : instanceMatrices;
        if (const auto it = cache.find(inst.get()); it != cache.end()) {
            return it->second;
        }
        const uint32_t instOffset = static_cast<uint32_t>(buffer.size());
        buffer.insert(buffer.end(), inst->transforms.begin(), inst->transforms.end());
        cache.emplace(inst.get(), instOffset);
        retainedInstances.push_back(inst);
        ++uniqueInstanceUploads;
        return instOffset;
    }

    std::variant<FrameError, SceneDynamicBatchUploadResult> SceneDynamicBatchUploader::Flush(FrameGraphServices &services)
    {
        SceneDynamicBatchUploadResult result;
        result.objectCount           = static_cast<uint32_t>(objects.size());
        result.uniqueSkinUploads     = uniqueSkinUploads;
        result.uniqueInstanceUploads = uniqueInstanceUploads;

        if (!objects.empty()) {
            auto uploaded = services.Upload(std::as_bytes(std::span<const SceneObjectGpuData>{objects}), BufferUsageFlagBit::STORAGE, 16u);
            if (const auto *error = std::get_if<FrameError>(&uploaded)) {
                return *error;
            }
            result.objectsRange = std::get<RasterBufferRange>(uploaded);
        }
        if (!instanceMatrices.empty()) {
            auto uploaded = services.Upload(std::as_bytes(std::span<const Matrix4>{instanceMatrices}), BufferUsageFlagBit::STORAGE, 16u);
            if (const auto *error = std::get_if<FrameError>(&uploaded)) {
                return *error;
            }
            result.instancesRange = std::get<RasterBufferRange>(uploaded);
        }
        if (!skinningMatrices.empty()) {
            auto uploaded = services.Upload(std::as_bytes(std::span<const Matrix4>{skinningMatrices}), BufferUsageFlagBit::STORAGE, 16u);
            if (const auto *error = std::get_if<FrameError>(&uploaded)) {
                return *error;
            }
            result.skinningRange = std::get<RasterBufferRange>(uploaded);
        }
        if (!prevSkinningMatrices.empty()) {
            auto uploaded = services.Upload(std::as_bytes(std::span<const Matrix4>{prevSkinningMatrices}), BufferUsageFlagBit::STORAGE, 16u);
            if (const auto *error = std::get_if<FrameError>(&uploaded)) {
                return *error;
            }
            result.prevSkinningRange = std::get<RasterBufferRange>(uploaded);
        }
        if (!prevInstanceMatrices.empty()) {
            auto uploaded = services.Upload(std::as_bytes(std::span<const Matrix4>{prevInstanceMatrices}), BufferUsageFlagBit::STORAGE, 16u);
            if (const auto *error = std::get_if<FrameError>(&uploaded)) {
                return *error;
            }
            result.prevInstancesRange = std::get<RasterBufferRange>(uploaded);
        }
        skinCache.clear();
        prevSkinCache.clear();
        instanceCache.clear();
        prevInstanceCache.clear();
        retainedSkins.clear();
        retainedInstances.clear();
        return result;
    }

    std::variant<FrameError, FrameBindingGroupUse>
    SceneDynamicBatchUploader::BuildSet3Group(FrameGraphServices                  &services,
                                              ShaderHandle                         shader,
                                              const SceneDynamicBatchUploadResult &uploaded) const
    {
        if (!shader.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "BuildSet3Group requires a valid shader handle"};
        }
        const auto reflection = services.GetShaderReflection(shader);
        if (!reflection) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader reflection unavailable for Set-3 group"};
        }

        RasterBindingDraft draft;
        for (const auto &res : reflection->resources) {
            if (res.set != 3u) {
                continue;
            }
            const RasterBufferRange *range = nullptr;
            switch (res.binding) {
            case 0u: range = &uploaded.objectsRange; break;
            case 2u: range = &uploaded.instancesRange; break;
            case 3u: range = &uploaded.skinningRange; break;
            case 5u: range = &uploaded.prevSkinningRange; break;
            case 6u: range = &uploaded.prevInstancesRange; break;
            default: return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unsupported active Set-3 binding slot: " + res.name};
            }
            if (!range || range->buffer.graph == 0u || range->buffer.index == UINT32_MAX || range->size == 0u) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing uploaded Set-3 buffer for active slot: " + res.name};
            }
            draft.storage.push_back(RasterUniformBinding{3u, res.binding, *range, 0u});
        }

        if (draft.storage.empty()) {
            return FrameBindingGroupUse{};
        }
        return services.InternBindingGroup(shader, 3u, std::move(draft));
    }

} // namespace sky::aurora
