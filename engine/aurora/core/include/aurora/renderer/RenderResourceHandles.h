#pragma once

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/BindlessTypes.h>
#include <core/util/Uuid.h>

#include <compare>
#include <cstdint>
#include <limits>
#include <mutex>
#include <vector>

namespace sky::aurora {

    // Generational value handle addressing one slot in RenderResourceManager's PagedSlotMap.
    template <class Tag>
    struct ResourceHandle {
        uint32_t index      = std::numeric_limits<uint32_t>::max();
        uint32_t generation = 0;

        constexpr bool IsValid() const noexcept
        {
            return index != std::numeric_limits<uint32_t>::max() && generation != 0;
        }

        bool operator==(const ResourceHandle &) const  = default;
        auto operator<=>(const ResourceHandle &) const = default;
    };

    struct MeshResTag {};
    struct TextureResTag {};
    struct MaterialTemplateResTag {};
    struct MaterialInstanceResTag {};
    struct BufferResTag {};
    struct ImageResTag {};

    using MeshResHandle             = ResourceHandle<MeshResTag>;
    using TextureResHandle          = ResourceHandle<TextureResTag>;
    using MaterialTemplateResHandle = ResourceHandle<MaterialTemplateResTag>;
    using MaterialInstanceResHandle = ResourceHandle<MaterialInstanceResTag>;
    using BufferResHandle           = ResourceHandle<BufferResTag>;
    using ImageResHandle            = ResourceHandle<ImageResTag>;

    enum class ResidencyState : uint8_t {
        UNLOADED = 0,
        LOADING_CPU,
        UPLOADING,
        PARTIAL_RESIDENT,
        RESIDENT,
        EVICTING,
        FAILED,
        END,
    };

    enum class FallbackTextureKind : uint8_t {
        WHITE = 0,
        BLACK,
        FLAT_NORMAL,
        ERROR_CHECKER,
        END,
    };

    struct MaterialParamTextureSlot {
        uint32_t            binding  = 0;
        TextureResHandle    texture;
        FallbackTextureKind fallback = FallbackTextureKind::WHITE;
        SamplerHandle       sampler;

        bool operator==(const MaterialParamTextureSlot &) const = default;
    };

    // Pre-packed Set-2 material instance payload built off-coordinator on RenderBackgroundPool.
    struct MaterialParamBlob {
        std::vector<uint8_t>                  uniformBytes;
        std::vector<MaterialParamTextureSlot> textures;
        uint64_t                              contentHash = 0;
    };

    struct UnifiedGeometryPoolConfig {
        bool     enabled            = true;
        uint64_t vertexPageBytes    = 16ull * 1024 * 1024;
        uint64_t indexPageBytes     = 8ull * 1024 * 1024;
        uint32_t vertexAlignment    = 16u;
        uint32_t indexAlignment     = 4u;
        bool     enableStorageUsage = true;
    };

    struct RenderResourceBudgetConfig {
        uint64_t                  maxCpuDecodeBytes      = 128ull * 1024 * 1024;
        uint64_t                  maxUploadBytesPerFrame = 16ull * 1024 * 1024;
        uint64_t                  maxInflightUploadBytes = 64ull * 1024 * 1024;
        uint64_t                  maxGpuTextureBytes     = 512ull * 1024 * 1024;
        uint64_t                  maxGpuGeometryBytes    = 256ull * 1024 * 1024;
        uint32_t                  maxCreatesPerFrame     = 64;
        UnifiedGeometryPoolConfig geometryPool;
    };

    struct RenderResourceTelemetry {
        uint64_t cpuDecodeBytes            = 0;
        uint64_t inflightUploadBytes       = 0;
        uint64_t gpuTextureBytes           = 0;
        uint64_t gpuGeometryBytes          = 0;
        uint32_t residentTextures          = 0;
        uint32_t residentMeshes            = 0;
        uint32_t residentTemplates         = 0;
        uint32_t residentInstances         = 0;
        uint32_t persistentBuffers         = 0;
        uint32_t persistentImages          = 0;
        uint32_t geometryVertexPages       = 0;
        uint32_t geometryIndexPages        = 0;
        uint32_t geometryDedicatedBuffers  = 0;
        uint64_t geometryPoolCapacityBytes = 0;
        uint64_t geometryPoolUsedBytes     = 0;
        uint64_t evictedCount              = 0;
        uint64_t hotReloadCount            = 0;
    };

    // Thread-safe host-side handle allocator; retired slots never wrap past UINT32_MAX generation.
    template <class Tag>
    class ResourceHandleAllocator final {
    public:
        ResourceHandle<Tag> Allocate()
        {
            std::lock_guard lock(mutex);
            if (!freeList.empty()) {
                const uint32_t idx = freeList.back();
                freeList.pop_back();
                ++activeCount;
                return ResourceHandle<Tag>{idx, generations[idx]};
            }
            const uint32_t idx = static_cast<uint32_t>(generations.size());
            if (idx == std::numeric_limits<uint32_t>::max()) {
                return {};
            }
            generations.push_back(1u);
            ++activeCount;
            return ResourceHandle<Tag>{idx, 1u};
        }

        bool Recycle(ResourceHandle<Tag> handle)
        {
            if (!handle.IsValid()) {
                return false;
            }
            std::lock_guard lock(mutex);
            if (handle.index >= generations.size() || generations[handle.index] != handle.generation) {
                return false;
            }
            if (activeCount > 0) {
                --activeCount;
            }
            if (generations[handle.index] == std::numeric_limits<uint32_t>::max()) {
                generations[handle.index] = 0; // Generation exhausted; permanently retire slot.
                return true;
            }
            ++generations[handle.index];
            freeList.push_back(handle.index);
            return true;
        }

        uint32_t ActiveCount() const noexcept
        {
            std::lock_guard lock(mutex);
            return activeCount;
        }

    private:
        mutable std::mutex    mutex;
        std::vector<uint32_t> generations;
        std::vector<uint32_t> freeList;
        uint32_t              activeCount = 0;
    };

    // Host-side allocator bundle for asset-driven handles (Coordinator allocates Buffer/Image handles).
    class RenderResourceHandlePool final {
    public:
        MeshResHandle AllocateMesh() { return meshes.Allocate(); }
        bool          RecycleMesh(MeshResHandle h) { return meshes.Recycle(h); }

        TextureResHandle AllocateTexture() { return textures.Allocate(); }
        bool             RecycleTexture(TextureResHandle h) { return textures.Recycle(h); }

        MaterialTemplateResHandle AllocateMaterialTemplate() { return materialTemplates.Allocate(); }
        bool                      RecycleMaterialTemplate(MaterialTemplateResHandle h) { return materialTemplates.Recycle(h); }

        MaterialInstanceResHandle AllocateMaterialInstance() { return materialInstances.Allocate(); }
        bool                      RecycleMaterialInstance(MaterialInstanceResHandle h) { return materialInstances.Recycle(h); }

    private:
        ResourceHandleAllocator<MeshResTag>             meshes;
        ResourceHandleAllocator<TextureResTag>          textures;
        ResourceHandleAllocator<MaterialTemplateResTag> materialTemplates;
        ResourceHandleAllocator<MaterialInstanceResTag> materialInstances;
    };

} // namespace sky::aurora
