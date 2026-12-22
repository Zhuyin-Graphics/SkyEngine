//
// Created on 2026/12/17.
//

#pragma once

#include <array>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <variant>
#include <water/WaterRendering.h>

namespace sky::water {
    struct WaterEncodedDrawExtras {
        uint32_t              flowResourceIndex = std::numeric_limits<uint32_t>::max();
        const WaterMeshPatch *customMesh        = nullptr;
        uint64_t              customMeshKey     = 0;
    };

    // Per-instance payload bound on stream 1 (PER_INSTANCE, 32 bytes).
    struct alignas(16) WaterPatchInstance {
        Vector4 originAndScaleX{};
        Vector4 scaleZStitchSubdivFlag{};
    };
    static_assert(sizeof(WaterPatchInstance) == 32);
    static_assert(std::is_trivially_copyable_v<WaterPatchInstance>);

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeWaterFrame(const WaterRenderFrame &, aurora::ViewportId);
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeWaterFrame(const WaterRenderFrame &, aurora::ViewportId, std::span<const WaterEncodedDrawExtras>);
    std::variant<aurora::RendererError, WaterRenderFrame>
    DecodeWaterRenderFrame(const aurora::FrameExtensionPayload &);

    class WaterRenderFeature final : public aurora::ISceneRenderExtension {
    public:
        explicit WaterRenderFeature(aurora::ShaderResources resources = {}) : files(std::move(resources))
        {
        }

        void RegisterCustomMesh(uint64_t key, std::shared_ptr<const WaterMeshPatch> patch);
        bool HasCustomMesh(uint64_t key) const;

        Name GetName() const override
        {
            return Name("water.surface");
        }

        uint32_t GetOrder() const override
        {
            return 75;
        }

        bool RequiresDepth() const override
        {
            return true;
        }

        bool RequiresSampledDepth() const override
        {
            return true;
        }

        bool SupportsReverseDepth() const override
        {
            return true;
        }

        aurora::SceneTemporalResponse GetTemporalResponse() const override
        {
            return aurora::SceneTemporalResponse::REACTIVE;
        }

        std::optional<aurora::RendererError> Validate(const aurora::FrameExtensionPayload &) const override;
        aurora::FrameOperationResult         Prepare(aurora::FrameFeaturePrepareContext &) override;
        aurora::FrameOperationResult
        Build(aurora::FrameGraphBuildContext &, const aurora::SceneRenderStageContext &, const aurora::FrameExtensionPayload &) override;
        void OnRetired() override;

    private:
        struct PersistentMeshGpu {
            aurora::BufferPtr vbStaging;
            aurora::BufferPtr ibStaging;
            aurora::BufferPtr vb;
            aurora::BufferPtr ib;
            uint32_t          vertexCount = 0;
            uint32_t          indexCount  = 0;
            uint64_t          vertexBytes = 0;
            uint64_t          indexBytes  = 0;
            aurora::IndexType indexType   = aurora::IndexType::U16;
            bool              uploaded    = false;
        };

        std::optional<aurora::FrameError> PreparePersistentMesh(aurora::FrameFeaturePrepareContext &context,
                                                                PersistentMeshGpu                &entry,
                                                                const void                       *vertexData,
                                                                uint32_t                          vertexCount,
                                                                uint64_t                          vertexBytes,
                                                                const void                       *indexData,
                                                                uint32_t                          indexCount,
                                                                uint64_t                          indexBytes,
                                                                aurora::IndexType                 indexType);

        enum class Program : uint32_t {
            FFT_INIT,
            FFT_HORIZ,
            FFT_VERT,
            FFT_MIP,
            HIZ_BASE,
            HIZ_MIP,
            MESHLET_INIT,
            MESHLET_CULL,
            SCENE_COPY,
            DEPTH,
            SURFACE,
            REACTIVE,
            END
        };
        struct PersistentColor1x1 {
            aurora::FramePersistentImage image;
            bool                         supported     = true;
            uint64_t                     uploadedGraph = 0;
            void                         Reset()
            {
                image         = {};
                supported     = true;
                uploadedGraph = 0;
            }
        };
        struct FftH0CacheKey {
            bool  valid         = false;
            float fetch         = 0.f;
            float effectiveWind = 0.f;
            float amp0          = 0.f;
            float amp1          = 0.f;
            float amp2          = 0.f;
            float windC0X       = 0.f;
            float windC0Z       = 0.f;
            float windC1X       = 0.f;
            float windC1Z       = 0.f;
            float windC2X       = 0.f;
            float windC2Z       = 0.f;

            bool Matches(const FftH0CacheKey &o) const noexcept
            {
                return valid && o.valid && fetch == o.fetch && effectiveWind == o.effectiveWind && amp0 == o.amp0 && amp1 == o.amp1 &&
                       amp2 == o.amp2 && windC0X == o.windC0X && windC0Z == o.windC0Z && windC1X == o.windC1X && windC1Z == o.windC1Z &&
                       windC2X == o.windC2X && windC2Z == o.windC2Z;
            }
        };
        struct PersistentBufferSlot {
            aurora::BufferPtr staging;
            aurora::BufferPtr gpu;
            uint64_t          capacityBytes = 0;
            uint64_t          validBytes    = 0;
            uint64_t          contentHash   = 0;
            bool              uploaded      = false;
            void              Reset()
            {
                staging       = {};
                gpu           = {};
                capacityBytes = 0;
                validBytes    = 0;
                contentHash   = 0;
                uploaded      = false;
            }
        };
        struct OceanOctreeCacheKey {
            bool                  valid         = false;
            uint32_t              bodyIdx       = 0;
            float                 elevation     = 0.f;
            float                 extentX       = 0.f;
            float                 extentZ       = 0.f;
            uint32_t              lodLevels     = 0;
            uint32_t              meshletSubdiv = 0;
            float                 lodSplitRatio = 0.f;
            bool                  followCamera  = false;
            float                 cullVertPad   = 0.f;
            float                 projScaleY    = 0.f;
            Vector3               cameraPos{};
            std::array<float, 16> viewProj{};

            bool Matches(const OceanOctreeCacheKey &o) const noexcept
            {
                return valid && o.valid && bodyIdx == o.bodyIdx && elevation == o.elevation && extentX == o.extentX &&
                       extentZ == o.extentZ && lodLevels == o.lodLevels && meshletSubdiv == o.meshletSubdiv &&
                       lodSplitRatio == o.lodSplitRatio && followCamera == o.followCamera && cullVertPad == o.cullVertPad &&
                       projScaleY == o.projScaleY && cameraPos.x == o.cameraPos.x && cameraPos.y == o.cameraPos.y &&
                       cameraPos.z == o.cameraPos.z && viewProj == o.viewProj;
            }
        };
        aurora::ShaderResources                                                 files;
        std::array<aurora::ShaderPtr, static_cast<uint32_t>(Program::END)>      shaders;
        std::array<aurora::RasterVertexAttribute, 4>                            depthAttributes;
        aurora::SamplerPtr                                                      flowSampler;
        aurora::SamplerPtr                                                      sceneColorSampler;
        aurora::SamplerPtr                                                      depthSampler;
        aurora::API                                                             backend                    = aurora::API::DEFAULT;
        uint64_t                                                                epoch                      = 0;
        bool                                                                    persistentBuffersSupported = true;
        bool                                                                    detailImageSupported       = true;
        bool                                                                    surfaceTileLocalRead       = false;
        bool                                                                    depthDebugVariant          = false;
        bool                                                                    surfaceDebugVariant        = false;
        aurora::FramePersistentImage                                            detailImage;
        uint64_t                                                                detailImageUploadedGraph   = 0;
        aurora::FramePersistentImage                                            fftH0Image;
        bool                                                                    fftH0Supported             = true;
        FftH0CacheKey                                                           fftH0Key{};
        PersistentColor1x1                                                      flowFallback;
        PersistentColor1x1                                                      fftFallback;
        PersistentColor1x1                                                      sceneFallback;
        PersistentBufferSlot                                                    identityInstanceGpu;
        PersistentBufferSlot                                                    oceanSeedGpu;
        std::unordered_map<uint64_t, PersistentBufferSlot>                      staticInstanceCache;
        OceanOctreeCacheKey                                                     oceanOctreeKey{};
        std::vector<WaterPatchInstance>                                         cachedOceanSeeds;
        uint64_t                                                                cachedOceanSeedHash        = 0;
        std::vector<WaterPatchInstance>                                         seedDataScratch;
        mutable std::mutex                                                      customMeshMutex;
        std::unordered_map<uint64_t, std::shared_ptr<const WaterMeshPatch>>     registeredCustomMeshes;
        std::unordered_map<uint32_t, PersistentMeshGpu>                         unitGridCache;
        std::unordered_map<uint64_t, PersistentMeshGpu>                         customMeshGpuCache;
    };
} // namespace sky::water
