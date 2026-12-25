#pragma once

#include <aurora/backend/BackendTypes.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/RenderResourceHandles.h>

#include <cstdint>
#include <map>
#include <span>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct MaterialBindingQuery {
        ShaderHandle                                           shader;
        MaterialInstanceResHandle                              instance;
        uint64_t                                               instanceVersion    = 0;
        uint64_t                                               templateVersion    = 0;
        uint64_t                                               textureVersionHash = 0;
        bool                                                   usesBindless       = false;
        GraphBufferHandle                                      paramBuffer;
        uint32_t                                               paramOffset        = 0;
        uint32_t                                               paramSize          = 0;
        uint32_t                                               uniformBinding     = 0;
        std::span<const std::pair<uint32_t, GraphImageHandle>> textures;
        std::span<const std::pair<uint32_t, SamplerHandle>>    samplers;
    };

    // Cross-stage and cross-frame Set-2 FrameBindingGroup cache with active-slot reflection filtering.
    class MaterialBindingCache final {
    public:
        struct Stats {
            uint64_t hits             = 0;
            uint64_t misses           = 0;
            uint64_t bindlessBypasses = 0;
            uint64_t emptySetBypasses = 0;
            uint32_t cachedEntries    = 0;
        };

        void                                           BeginFrame(uint64_t graphId, uint32_t deviceEpoch) noexcept;
        void                                           Reset() noexcept;
        std::variant<FrameError, FrameBindingGroupUse> Resolve(FrameGraphServices &services, const MaterialBindingQuery &query);
        Stats                                          GetStats() const noexcept;

    private:
        struct CacheKey {
            uint32_t shaderIndex   = 0;
            uint32_t shaderGen     = 0;
            uint32_t shaderEpoch   = 0;
            uint32_t instanceIndex = 0;
            uint32_t instanceGen   = 0;

            bool operator<(const CacheKey &rhs) const noexcept
            {
                return std::tie(shaderIndex, shaderGen, shaderEpoch, instanceIndex, instanceGen) <
                       std::tie(rhs.shaderIndex, rhs.shaderGen, rhs.shaderEpoch, rhs.instanceIndex, rhs.instanceGen);
            }
        };

        struct ActiveSlot {
            uint32_t           binding = 0;
            ShaderResourceType type    = ShaderResourceType::UNIFORM_BUFFER;
        };

        struct CacheEntry {
            uint64_t                                           instanceVersion    = 0;
            uint64_t                                           templateVersion    = 0;
            uint64_t                                           textureVersionHash = 0;
            uint32_t                                           deviceEpoch        = 0;
            uint64_t                                           graphId            = 0;
            std::vector<ActiveSlot>                            activeSlots;
            GraphBufferHandle                                  lastParamBuffer;
            uint32_t                                           lastParamOffset    = 0;
            uint32_t                                           lastParamSize      = 0;
            uint32_t                                           lastUniformBinding = 0;
            std::vector<std::pair<uint32_t, GraphImageHandle>> lastTextures;
            std::vector<std::pair<uint32_t, SamplerHandle>>    lastSamplers;
            FrameBindingGroupUse                               group;
        };

        static constexpr size_t kMaxEntries = 4096u;

        static std::variant<FrameError, RasterBindingDraft> BuildFilteredDraft(std::span<const ActiveSlot> activeSlots,
                                                                               const MaterialBindingQuery &query);
        void                                                EvictIfFull(uint64_t activeGraphId) noexcept;

        uint64_t                    currentGraphId     = 0;
        uint32_t                    currentDeviceEpoch = 0;
        std::map<CacheKey, CacheEntry> entries;
        Stats                       stats;
    };

} // namespace sky::aurora
