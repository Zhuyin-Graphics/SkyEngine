#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <core/util/Uuid.h>
#include <particle/render/ParticleRenderPayload.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace sky::aurora {
    struct ShaderResources;
}

namespace sky::particle {

    // Global GPU Pool & Wave-Batched Compute particle simulator.
    // All active GPU emitters share persistent global pool buffers and execute in O(waves) batched compute dispatches.
    class GpuParticleSimulator {
    public:
        aurora::FrameOperationResult Prepare(aurora::FrameFeaturePrepareContext      &context,
                                             const aurora::ShaderResources           &files,
                                             std::span<const DecodedGpuEmitterRecord> gpuRecords);

        aurora::FrameOperationResult SimulateAndBindBatch(aurora::FrameGraphBuildContext          &context,
                                                          std::span<const DecodedGpuEmitterRecord> records,
                                                          std::vector<ParticleRenderDataBinding>  &outBindings);

        void OnFrameCommitted(uint64_t sequence);
        void OnFrameDiscarded(uint64_t sequence);
        void OnRetired();

    private:
        // First-fit coalescing range allocator in element units.
        class RangeAllocator {
        public:
            struct Block {
                uint32_t offset = 0u;
                uint32_t count  = 0u;
            };

            void                    Reset(uint32_t totalCapacity = 0u);
            void                    GrowTo(uint32_t newTotalCapacity);
            std::optional<uint32_t> Allocate(uint32_t count);
            void                    Free(uint32_t offset, uint32_t count);
            uint32_t                Capacity() const noexcept { return totalCap; }

        private:
            uint32_t           totalCap = 0u;
            std::vector<Block> freeBlocks;
        };

        // Per-buffer persistent pool tracking frame-committed initialization and pending growth migration.
        struct PooledBuffer {
            aurora::BufferHandle    buf;
            uint64_t                bytes     = 0u;
            bool                    committed = false;
            std::optional<uint64_t> initRecordedSeq;
            aurora::BufferHandle    migrateSrc;
            uint64_t                migrateBytes = 0u;

            void Reset()
            {
                buf       = {};
                bytes     = 0u;
                committed = false;
                initRecordedSeq.reset();
                migrateSrc   = {};
                migrateBytes = 0u;
            }
        };

        struct ScratchBuffer {
            aurora::BufferHandle buf;
            uint64_t             bytes = 0u;

            void Reset()
            {
                buf   = {};
                bytes = 0u;
            }
        };

        struct ProgramAtlasEntry {
            uint32_t opOffset     = 0u;
            uint32_t opBytes      = 0u;
            uint32_t paramOffset  = 0u;
            uint32_t paramBytes   = 0u;
            uint32_t lutRowOffset = 0u;
            uint32_t lutRowBytes  = 0u;
            uint32_t lutBytes     = 0u;
        };

        struct RibbonSlotAlloc {
            uint32_t                maxPoints            = 0u;
            uint32_t                metaBase             = 0u;
            uint32_t                metaCount            = 0u;
            uint32_t                pointsBase           = 0u;
            uint32_t                pointsCount          = 0u;
            uint32_t                segmentsBase         = 0u;
            uint32_t                segmentsCount        = 0u;
            uint32_t                drawArgsSlot         = UINT32_MAX;
            bool                    committedInitialized = false;
            std::optional<uint64_t> builtSeq;
        };

        struct MeshSlotAlloc {
            uint32_t                drawArgsSlot = UINT32_MAX;
            uint32_t                vertexCount  = 0u;
            bool                    dirty        = true;
            std::optional<uint64_t> builtSeq;
        };

        struct InstancePoolAlloc {
            uint32_t                     capacity             = 0u;
            uint32_t                     particleBase         = 0u;
            uint32_t                     particleAlignedCount = 0u;
            uint32_t                     slotId               = UINT32_MAX;
            uint32_t                     eventSlice           = UINT32_MAX;
            uint64_t                     programHash          = 0u;
            uint32_t                     pingPong             = 0u;
            uint32_t                     committedPingPong    = 0u;
            bool                         committedInitialized = false;
            std::optional<uint64_t>      committedSimulatedRevision;
            std::optional<uint64_t>      pendingResetSeq;
            std::optional<uint64_t>      pendingSimSeq;
            std::optional<uint64_t>      pendingSimRevision;
            uint64_t                     lastSeenFrame        = 0u;
            std::vector<RibbonSlotAlloc> ribbonSlots;
            std::vector<MeshSlotAlloc>   meshSlots;
        };

        static void                  CommitReplacedBuffer(aurora::FrameFeaturePrepareContext &context,
                                                          PooledBuffer                       &pb,
                                                          aurora::BufferHandle                newBuf,
                                                          uint64_t                            newBytes,
                                                          uint64_t                            oldValidBytes);
        aurora::FrameOperationResult EnsureShaders(aurora::FrameFeaturePrepareContext &context, const aurora::ShaderResources &files);
        aurora::FrameOperationResult EnsureMainPools(aurora::FrameFeaturePrepareContext &context,
                                                     uint32_t                            minParticles,
                                                     uint32_t                            minSlots,
                                                     uint32_t                            minEventSlices,
                                                     uint32_t                            minWaveGroups = 0u);
        aurora::FrameOperationResult EnsureRibbonPools(aurora::FrameFeaturePrepareContext &context,
                                                       uint32_t                            minMeta,
                                                       uint32_t                            minPoints,
                                                       uint32_t                            minSegments,
                                                       uint32_t                            minDrawSlots);
        aurora::FrameOperationResult EnsureMeshIndirectPool(aurora::FrameFeaturePrepareContext &context, uint32_t minDrawSlots);
        aurora::FrameOperationResult EnsureProgramEntry(aurora::FrameFeaturePrepareContext &context, const DecodedGpuEmitterRecord &rec);
        void                         CompactProgramAtlasIfNeeded();
        aurora::FrameOperationResult EnsureInstanceAlloc(aurora::FrameFeaturePrepareContext &context, const DecodedGpuEmitterRecord &rec);
        void                         ReleaseInstanceAlloc(InstancePoolAlloc &inst);
        void                         ReleaseRibbonSlot(RibbonSlotAlloc &slot);
        void                         ReleaseMeshSlot(MeshSlotAlloc &slot);

        // Compiled compute shaders (batched global-pool entry points).
        aurora::ShaderHandle zeroBufferShader;
        aurora::ShaderHandle initFreeListShader;
        aurora::ShaderHandle beginStepShader;
        aurora::ShaderHandle prepareSimShader;
        aurora::ShaderHandle buildDrawShader;
        aurora::ShaderHandle buildMeshDrawShader;
        aurora::ShaderHandle prepareEventSpawnShader;
        aurora::ShaderHandle spawnShader;
        aurora::ShaderHandle spawnFromEventsShader;
        aurora::ShaderHandle simulateShader;
        aurora::ShaderHandle clearTrailsShader;
        aurora::ShaderHandle prepareRibbonShader;
        aurora::ShaderHandle updateAndBuildRibbonShader;

        // Global persistent particle pools.
        RangeAllocator               particleAlloc;
        RangeAllocator               slotAlloc;
        RangeAllocator               eventSliceAlloc;
        PooledBuffer                 statePoolBuf;
        PooledBuffer                 freePoolBuf;
        std::array<PooledBuffer, 2>  alivePoolBuf;
        PooledBuffer                 counterPoolBuf;
        PooledBuffer                 indirectPoolBuf;
        PooledBuffer                 eventPoolBuf;
        ScratchBuffer                waveDispatchArgsBuf;
        ScratchBuffer                waveGroupMapBuf;
        uint32_t                     waveGroupMapCap = 0u;

        // Global persistent mesh indirect draw-argument pool (allocated on demand).
        RangeAllocator meshDrawSlotAlloc;
        PooledBuffer   meshIndirectPoolBuf;

        // Global persistent ribbon pools (allocated on demand).
        RangeAllocator ribbonMetaAlloc;
        RangeAllocator ribbonPointsAlloc;
        RangeAllocator ribbonSegmentsAlloc;
        RangeAllocator ribbonDrawSlotAlloc;
        PooledBuffer   ribbonMetaPoolBuf;
        PooledBuffer   ribbonPointsPoolBuf;
        PooledBuffer   ribbonSegmentsPoolBuf;
        PooledBuffer   ribbonDrawArgsPoolBuf;
        ScratchBuffer  ribbonDispatchArgsBuf;
        ScratchBuffer  ribbonGroupMapBuf;
        uint32_t       ribbonGroupMapCap = 0u;

        // Global persistent program atlas (opStream / paramArena / lutAtlas).
        std::unordered_map<uint64_t, ProgramAtlasEntry> programAtlas;
        std::vector<std::byte>                          opAtlasCpu;
        std::vector<std::byte>                          paramAtlasCpu;
        std::vector<std::byte>                          lutAtlasCpu;
        aurora::BufferHandle                            opAtlasBuf;
        aurora::BufferHandle                            paramAtlasBuf;
        aurora::BufferHandle                            lutAtlasBuf;
        uint64_t                                        opAtlasBufCap            = 0u;
        uint64_t                                        paramAtlasBufCap         = 0u;
        uint64_t                                        lutAtlasBufCap           = 0u;
        uint64_t                                        opAtlasCommittedBytes    = 0u;
        uint64_t                                        paramAtlasCommittedBytes = 0u;
        uint64_t                                        lutAtlasCommittedBytes   = 0u;
        uint64_t                                        pendingOpBytes           = 0u;
        uint64_t                                        pendingParamBytes        = 0u;
        uint64_t                                        pendingLutBytes          = 0u;
        bool                                            programAtlasDirty        = false;
        std::optional<uint64_t>                         programAtlasUploadSeq;

        aurora::API                                 shaderBackend = aurora::API::DEFAULT;
        uint64_t                                    shaderEpoch   = 0u;
        uint64_t                                    frameCounter  = 0u;
        std::vector<aurora::BufferHandle>           retiredBuffers;
        std::unordered_map<Uuid, InstancePoolAlloc> instances;
    };

} // namespace sky::particle
