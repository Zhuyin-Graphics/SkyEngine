#include "resource/RenderResourceManager.h"

#include "BackendHandleOwner.h"
#include "graph/FrameComposer.h"
#include "resource/CpuGeometryExtract.h"
#include "resource/TextureSubRegionValidate.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <core/logger/Logger.h>
#include <core/shapes/TriangleMesh.h>
#include <cstring>
#include <limits>
#include <numeric>
#include <unordered_set>

namespace sky::aurora {

    namespace {
        constexpr uint32_t kMaterialParamPageBytes = 65536u;

        uint64_t EstimateTextureBytes(const DecodedTextureData &decoded) noexcept
        {
            uint64_t total = 0;
            for (const auto &mip : decoded.mips) {
                total += mip.bytes.size();
            }
            return total;
        }

        uint64_t EstimateMeshBytes(const DecodedMeshData &decoded) noexcept
        {
            return decoded.vertexBytes.size() + decoded.indexBytes.size();
        }

        bool SameVariant(const ShaderVariant &a, const ShaderVariant &b)
        {
            if (a.entries.size() != b.entries.size()) {
                return false;
            }
            for (const auto &entryA : a.entries) {
                const auto found = std::find_if(b.entries.begin(), b.entries.end(),
                                                [&](const ShaderVariantEntry &entryB) { return entryB.key == entryA.key; });
                if (found == b.entries.end() || found->value != entryA.value || found->type != entryA.type) {
                    return false;
                }
            }
            return true;
        }

        struct VertexFormatInfo {
            ShaderScalarType scalar     = ShaderScalarType::UNKNOWN;
            uint32_t         components = 0u;
        };

        VertexFormatInfo DescribeVertexFormat(Format format) noexcept
        {
            switch (format) {
            case Format::F_R32:
            case Format::F_R8:
                return {ShaderScalarType::FLOAT, 1u};
            case Format::F_RG32:
            case Format::F_RG8:
                return {ShaderScalarType::FLOAT, 2u};
            case Format::F_RGB32:
            case Format::F_RGB8:
                return {ShaderScalarType::FLOAT, 3u};
            case Format::F_RGBA32:
            case Format::F_RGBA8:
                return {ShaderScalarType::FLOAT, 4u};
            case Format::U_R8:
            case Format::U_R16:
            case Format::U_R32:
                return {ShaderScalarType::UINT, 1u};
            case Format::U_RG8:
            case Format::U_RG16:
            case Format::U_RG32:
                return {ShaderScalarType::UINT, 2u};
            case Format::U_RGB8:
            case Format::U_RGB16:
            case Format::U_RGB32:
                return {ShaderScalarType::UINT, 3u};
            case Format::U_RGBA8:
            case Format::U_RGBA16:
            case Format::U_RGBA32:
                return {ShaderScalarType::UINT, 4u};
            case Format::UNDEFINED:
            default:
                return {ShaderScalarType::UNKNOWN, 0u};
            }
        }

        std::variant<FrameError, std::vector<RasterVertexAttribute>>
        MatchVertexInputs(std::span<const RasterVertexAttribute> attributes, const ShaderReflection &reflection)
        {
            if (attributes.size() > 16 || reflection.vertexInputs.size() > 16) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Vertex input budget exceeded"};
            }
            std::vector<RasterVertexAttribute> result;
            result.reserve(reflection.vertexInputs.size());
            std::array<uint32_t, 16> seenLocations{};
            uint32_t                 seenCount = 0;
            for (const auto &input : reflection.vertexInputs) {
                const RasterVertexAttribute *matched = nullptr;
                for (const auto &attribute : attributes) {
                    const bool sameName = attribute.semantic.size() == input.semantic.size() &&
                                          std::equal(attribute.semantic.begin(), attribute.semantic.end(), input.semantic.begin(),
                                                     [](unsigned char a, unsigned char b) { return std::toupper(a) == std::toupper(b); });
                    if (sameName && attribute.semanticIndex == input.semanticIndex) {
                        if (matched) {
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh has duplicate shader input semantics"};
                        }
                        matched = &attribute;
                    }
                }
                const bool duplicateLocation =
                    std::find(seenLocations.begin(), seenLocations.begin() + seenCount, input.location) != seenLocations.begin() + seenCount;
                if (!matched || duplicateLocation) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh is missing a shader input or shader locations overlap"};
                }
                seenLocations[seenCount++] = input.location;
                const auto fmtInfo         = DescribeVertexFormat(matched->format);
                if (fmtInfo.scalar != input.scalarType || fmtInfo.components != input.components) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh vertex format does not match the shader input type"};
                }
                result.push_back(*matched);
                result.back().location = input.location;
            }
            return result;
        }

        bool IsFiniteScalarValue(const ShaderDataValue &value) noexcept
        {
            const bool isFloat = value.type == ShaderDataType::FLOAT || value.type == ShaderDataType::FLOAT2 ||
                                 value.type == ShaderDataType::FLOAT4 || value.type == ShaderDataType::MAT4 ||
                                 value.type == ShaderDataType::FLOAT4_ARRAY;
            if (!isFloat) {
                return true;
            }
            if ((value.bytes.size() % sizeof(float)) != 0u) {
                return false;
            }
            const size_t count = value.bytes.size() / sizeof(float);
            for (size_t i = 0; i < count; ++i) {
                float lane = 0.f;
                std::memcpy(&lane, value.bytes.data() + i * sizeof(float), sizeof(float));
                if (!std::isfinite(lane)) {
                    return false;
                }
            }
            return true;
        }

        FrameError MakeShutdownError()
        {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceManager is shut down"};
        }

        FrameError MakePrepareScopeError()
        {
            return FrameError{FrameErrorCode::INVALID_STATE, "Coordinator resource mutation forbidden during active Prepare read scope"};
        }

        bool WouldExceedBudget(uint64_t current, uint64_t add, uint64_t limit) noexcept
        {
            return add > limit || current > limit - add;
        }

        uint64_t PackMeshHandleKey(MeshResHandle handle) noexcept
        {
            return (static_cast<uint64_t>(handle.generation) << 32u) | static_cast<uint64_t>(handle.index);
        }

        uint64_t AlignUpU64(uint64_t value, uint64_t alignment) noexcept
        {
            if (alignment <= 1u) {
                return value;
            }
            const uint64_t rem = value % alignment;
            if (rem == 0u) {
                return value;
            }
            const uint64_t add = alignment - rem;
            return value > UINT64_MAX - add ? UINT64_MAX : value + add;
        }

        RetireSet RetireSetFromSync(SyncPoint sync)
        {
            RetireSet retire;
            if (sync.IsValid()) {
                retire.points.push_back(sync);
            }
            return retire;
        }

        template <typename SlotT>
        uint64_t AllocateNextRevision(SlotT &slot, uint64_t requestedRevision) noexcept
        {
            const uint64_t floor    = std::max(slot.revision, slot.nextQueuedRevision);
            const uint64_t next     = (requestedRevision > floor) ? requestedRevision : (floor + 1u);
            slot.nextQueuedRevision = next;
            return next;
        }

        uint64_t ComputeImageStagingAlignment(PixelFormat format) noexcept
        {
            const auto    &fmt      = GetImageFormatInfo(format);
            const uint64_t minAlign = fmt.blockSize ? std::lcm<uint64_t>(16u, fmt.blockSize) : 512u;
            return std::max<uint64_t>(minAlign, 512u);
        }

        std::shared_ptr<const TriangleMesh> BuildTriangleMeshFromCpuGeometry(const CpuPickableGeometry &geo, uint32_t maxTriangles = 262144u)
        {
            if (geo.positions.empty() || geo.indices.empty()) {
                return {};
            }
            std::vector<CpuSubMeshRange> ranges = geo.subMeshes;
            if (ranges.empty()) {
                ranges.push_back(CpuSubMeshRange{0u, static_cast<uint32_t>(geo.indices.size()), 0u, 0u});
            }
            uint64_t totalTriangles = 0u;
            for (const auto &sm : ranges) {
                if ((sm.indexCount % 3u) != 0u || sm.firstIndex > geo.indices.size() || sm.indexCount > geo.indices.size() - sm.firstIndex) {
                    return {};
                }
                totalTriangles += sm.indexCount / 3u;
                if (totalTriangles > maxTriangles || totalTriangles > UINT32_MAX / 3u) {
                    return {};
                }
            }
            auto result = std::make_shared<TriangleMesh>();
            result->position.resize(static_cast<size_t>(totalTriangles) * 3u * sizeof(Vector3));
            result->indexRaw.resize(static_cast<size_t>(totalTriangles) * 3u * sizeof(uint32_t));
            uint32_t first = 0u;
            for (const auto &sm : ranges) {
                AABB bounds;
                for (uint32_t i = 0; i < sm.indexCount; i += 3u) {
                    for (uint32_t c = 0; c < 3u; ++c) {
                        const uint64_t vtx = static_cast<uint64_t>(geo.indices[sm.firstIndex + i + c]) + sm.vertexOffset;
                        if (vtx >= geo.positions.size()) {
                            return {};
                        }
                        const Vector3 &point = geo.positions[static_cast<size_t>(vtx)];
                        const uint32_t local = i + c;
                        const uint64_t dst   = static_cast<uint64_t>(first) + local;
                        std::memcpy(result->position.data() + dst * sizeof(Vector3), &point, sizeof(Vector3));
                        std::memcpy(result->indexRaw.data() + dst * sizeof(uint32_t), &local, sizeof(uint32_t));
                        if (local == 0u) {
                            bounds = {point, point};
                        } else {
                            for (uint32_t axis = 0; axis < 3u; ++axis) {
                                bounds.min.v[axis] = std::min(bounds.min.v[axis], point.v[axis]);
                                bounds.max.v[axis] = std::max(bounds.max.v[axis], point.v[axis]);
                            }
                        }
                    }
                }
                result->AddView(first, sm.indexCount, first, sm.indexCount, bounds);
                first += sm.indexCount;
            }
            return result;
        }

        DecodedMeshData BuildDecodedMeshData(const MeshGeometryData &geo)
        {
            DecodedMeshData out;
            out.vertexSemanticMask = geo.semanticMask.mask;
            out.bounds             = geo.bounds;
            out.vertexBytes        = geo.vertexBytes;
            out.indexBytes         = geo.indexBytes;
            out.retainCpuGeometry  = false;
            out.lods.reserve(geo.lods.size());
            for (const auto &lod : geo.lods) {
                out.lods.push_back(MeshLodRange{
                    .vertexOffset        = 0u,
                    .vertexCount         = geo.vertexCount,
                    .indexOffset         = lod.indexOffset,
                    .indexCount          = lod.indexCount,
                    .screenSizeThreshold = lod.screenSizeThreshold,
                });
            }
            return out;
        }

        std::vector<float> ResolveLodDistances(const MeshGeometryData &geo, const std::vector<float> &explicitDistances)
        {
            const size_t expected = geo.lods.size() > 1u ? (geo.lods.size() - 1u) : 0u;
            if (explicitDistances.size() == expected) {
                return explicitDistances;
            }
            std::vector<float> synthesized;
            synthesized.reserve(expected);
            float prev = 0.f;
            for (size_t i = 1; i < geo.lods.size(); ++i) {
                const float thresh = std::max(0.001f, geo.lods[i].screenSizeThreshold);
                const float dist   = std::max(prev + 1.f, 10.f / thresh);
                synthesized.push_back(dist);
                prev = dist;
            }
            return synthesized;
        }
    } // namespace

    struct RenderResourceManager::LazyTriangleMeshCache {
        struct Key {
            uint32_t handleIndex = 0;
            uint32_t handleGen   = 0;
            uint64_t revision    = 0;

            bool operator<(const Key &rhs) const noexcept
            {
                return std::tie(handleIndex, handleGen, revision) < std::tie(rhs.handleIndex, rhs.handleGen, rhs.revision);
            }
        };

        static constexpr size_t                            kMaxEntries = 4096u;
        mutable std::mutex                                 mutex;
        std::map<Key, std::shared_ptr<const TriangleMesh>> entries;

        void EvictHandle(MeshResHandle handle) noexcept
        {
            if (!handle.IsValid()) {
                return;
            }
            std::lock_guard lock(mutex);
            for (auto it = entries.begin(); it != entries.end();) {
                if (it->first.handleIndex == handle.index && it->first.handleGen == handle.generation) {
                    it = entries.erase(it);
                } else {
                    ++it;
                }
            }
        }

        void Clear() noexcept
        {
            std::lock_guard lock(mutex);
            entries.clear();
        }
    };

    RenderResourceManager::RenderResourceManager(IRenderBackend &backend, const RenderResourceBudgetConfig &budget)
        : backend(backend),
          budget(budget),
          geometryPool(backend, budget.geometryPool),
          samplerCache(std::make_unique<FrameSamplerCache>()),
          triangleMeshCache(std::make_shared<LazyTriangleMeshCache>())
    {
    }

    std::variant<FrameError, std::unique_ptr<RenderResourceManager>>
    RenderResourceManager::Create(IRenderBackend &backend, const RenderResourceBudgetConfig &budget)
    {
        if (budget.maxCpuDecodeBytes == 0 || budget.maxUploadBytesPerFrame == 0 || budget.maxInflightUploadBytes == 0 ||
            budget.maxGpuTextureBytes == 0 || budget.maxGpuGeometryBytes == 0 || budget.maxCreatesPerFrame == 0) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "RenderResourceManager budgets must be nonzero"};
        }
        auto       mgr     = std::unique_ptr<RenderResourceManager>(new RenderResourceManager(backend, budget));
        const auto initRes = mgr->InitFallbacks();
        if (const auto *error = std::get_if<FrameError>(&initRes)) {
            mgr->Shutdown();
            return *error;
        }
        return mgr;
    }

    std::variant<FrameError, std::unique_ptr<RenderResourceManager>>
    RenderResourceManager::Create(IRenderBackend &backend, RenderThreadSystem &threads, const RenderResourceBudgetConfig &budget)
    {
        (void)threads;
        return Create(backend, budget);
    }

    RenderResourceManager::~RenderResourceManager()
    {
        Shutdown();
    }

    RetireSet RenderResourceManager::CaptureSlotRetireSet(uint32_t index, const ResourceLastUse &lastUse, SyncPoint extraSync) const
    {
        RetireSet retire;
        {
            std::lock_guard lock(LastUseMutex(index));
            retire = lastUse.ToRetireSet();
        }
        if (extraSync.IsValid()) {
            bool merged = false;
            for (auto &pt : retire.points) {
                if (pt.timeline == extraSync.timeline) {
                    if (extraSync.value > pt.value) {
                        pt.value = extraSync.value;
                    }
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                retire.points.push_back(extraSync);
            }
        }
        return retire;
    }

    void RenderResourceManager::RecordSlotUse(uint32_t index, ResourceLastUse &lastUse, SyncPoint sync) noexcept
    {
        if (!sync.IsValid()) {
            return;
        }
        std::lock_guard lock(LastUseMutex(index));
        lastUse.Record(sync.timeline, sync.value);
    }

    void RenderResourceManager::DrainPendingInstanceErases() noexcept
    {
        std::vector<MaterialInstanceResHandle> toErase;
        {
            std::lock_guard lock(deferredEraseMutex);
            if (pendingInstanceErases.empty()) {
                return;
            }
            toErase.swap(pendingInstanceErases);
        }
        const auto hostLocked = resourceHost.lock();
        for (const auto handle : toErase) {
            materialInstances.Erase(handle, false);
            if (hostLocked) {
                hostLocked->NotifyMaterialInstanceRetired(handle);
            }
        }
    }

    FrameOperationResult RenderResourceManager::InitFallbacks()
    {
        constexpr std::array<std::array<uint8_t, 4>, 4> kPixels = {{
            {255u, 255u, 255u, 255u}, // WHITE
            {0u, 0u, 0u, 255u},       // BLACK
            {128u, 128u, 255u, 255u}, // FLAT_NORMAL
            {255u, 0u, 255u, 255u},   // ERROR_CHECKER
        }};
        constexpr std::array<const char *, 4> kNames = {"Fallback.White", "Fallback.Black", "Fallback.FlatNormal", "Fallback.ErrorChecker"};

        const uint64_t          imgAlign = ComputeImageStagingAlignment(PixelFormat::RGBA8_UNORM);
        std::array<uint64_t, 4> offsets{};
        uint64_t                totalBytes = 0u;
        for (size_t i = 0; i < fallbacks.size(); ++i) {
            BackendImageDesc desc;
            desc.imageType   = ImageType::IMAGE_2D;
            desc.format      = PixelFormat::RGBA8_UNORM;
            desc.extent      = {1u, 1u, 1u};
            desc.mipLevels   = 1u;
            desc.arrayLayers = 1u;
            desc.samples     = SampleCount::X1;
            desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
            desc.memory      = MemoryType::GPU_ONLY;
            desc.debugName   = kNames[i];

            auto created = backend.CreateImage(desc);
            if (const auto *error = std::get_if<FrameError>(&created)) {
                return *error;
            }
            fallbacks[i] = std::get<ImageHandle>(created);
            offsets[i]   = AlignUpU64(totalBytes, imgAlign);
            totalBytes   = offsets[i] + 4u;
        }

        auto acquired = backend.AcquireUploadStaging(totalBytes, imgAlign);
        if (const auto *error = std::get_if<FrameError>(&acquired)) {
            return *error;
        }
        const auto                 staging = std::get<UploadStaging>(acquired);
        std::vector<UploadCommand> cmds;
        cmds.reserve(fallbacks.size());
        for (size_t i = 0; i < fallbacks.size(); ++i) {
            std::memcpy(staging.cpuPtr + offsets[i], kPixels[i].data(), 4u);
            UploadCommand cmd{};
            cmd.kind          = UploadCommandKind::IMAGE;
            cmd.stagingToken  = staging.token;
            cmd.stagingOffset = offsets[i];
            cmd.byteSize      = 4u;
            cmd.dstImage      = fallbacks[i];
            cmd.mipLevel      = 0u;
            cmd.arrayLayer    = 0u;
            cmd.imageExtent   = {1u, 1u, 1u};
            cmd.rowPitch      = 4u;
            cmds.push_back(cmd);
        }

        const auto submitted = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
        if (const auto *error = std::get_if<FrameError>(&submitted)) {
            (void)backend.ReleaseUploadStaging(staging.token);
            return *error;
        }
        fallbackUploadSync = std::get<SyncPoint>(submitted);
        if (backend.GetCapabilities().bindless != BindlessCapability::NONE) {
            for (size_t i = 0; i < fallbacks.size(); ++i) {
                auto reg = backend.RegisterBindlessImage(fallbacks[i], BindlessResourceKind::SAMPLED_IMAGE);
                if (const auto *bh = std::get_if<BindlessHandle>(&reg)) {
                    fallbackBindless[i] = *bh;
                }
            }
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::CreateEmptyTextureImage(TextureResHandle          handle,
                                                                        TextureResourceSlot      &slot,
                                                                        const DecodedTextureData &decoded,
                                                                        uint64_t                  revision,
                                                                        bool                      isHotReload)
    {
        const bool wasResident = slot.gpuImage.IsValid() && slot.state == ResidencyState::RESIDENT;
        auto       created     = backend.CreateImage(decoded.desc);
        if (const auto *error = std::get_if<FrameError>(&created)) {
            slot.lastError = error->message;
            if (!slot.gpuImage.IsValid()) {
                slot.state = ResidencyState::FAILED;
                if (slot.assetKey) {
                    EmitStateEvent({slot.assetKey, slot.revision, slot.usageVariant}, ResidencyState::FAILED, 0u,
                                   {RendererErrorCode::INTERNAL_ERROR, slot.lastError});
                }
            }
            return *error;
        }
        const ImageHandle newImage = std::get<ImageHandle>(created);
        BindlessHandle    newBindless;
        if (decoded.registerBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
            auto reg = backend.RegisterBindlessImage(newImage, BindlessResourceKind::SAMPLED_IMAGE);
            if (const auto *error = std::get_if<FrameError>(&reg)) {
                (void)backend.DestroyImage(newImage);
                slot.lastError = error->message;
                if (!slot.gpuImage.IsValid()) {
                    slot.state = ResidencyState::FAILED;
                    if (slot.assetKey) {
                        EmitStateEvent({slot.assetKey, slot.revision, slot.usageVariant}, ResidencyState::FAILED, 0u,
                                       {RendererErrorCode::INTERNAL_ERROR, slot.lastError});
                    }
                }
                return *error;
            }
            newBindless = std::get<BindlessHandle>(reg);
        }
        const ImageHandle    oldImage    = slot.gpuImage;
        const BindlessHandle oldBindless = slot.bindless;
        const uint64_t       oldGpuBytes = slot.gpuBytes;
        const RetireSet      retireSet   = CaptureSlotRetireSet(handle.index, slot.lastUse, slot.pendingUploadSync);
        slot.gpuImage                    = newImage;
        slot.bindless                    = newBindless;
        slot.desc                        = decoded.desc;
        slot.registerBindless            = decoded.registerBindless;
        slot.gpuBytes                    = 0u;
        slot.revision                    = revision;
        slot.nextQueuedRevision          = std::max(slot.nextQueuedRevision, revision);
        slot.state                       = ResidencyState::RESIDENT;
        slot.lastError.clear();
        slot.bindingVersion += 1;
        telemetry.gpuTextureBytes = telemetry.gpuTextureBytes >= oldGpuBytes ? (telemetry.gpuTextureBytes - oldGpuBytes) : 0u;
        if (isHotReload) {
            ++telemetry.hotReloadCount;
        }
        if (!wasResident) {
            ++telemetry.residentTextures;
        }
        PatchSubscribedMaterialsForTexture(handle, true);
        if (oldImage.IsValid() || oldBindless.IsValid()) {
            ScheduleDestroyImage(oldImage, oldBindless, retireSet);
        }
        if (isHotReload && slot.assetKey) {
            EmitStateEvent({slot.assetKey, revision, slot.usageVariant}, ResidencyState::RESIDENT, 0u);
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, MaterialParamSlice> RenderResourceManager::AllocateMaterialParamSlice(uint32_t byteSize)
    {
        if (byteSize == 0u) {
            return MaterialParamSlice{};
        }
        if (byteSize > std::numeric_limits<uint32_t>::max() - (kMaterialParamSliceAlignment - 1u)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material parameter slice size overflows uint32"};
        }
        const uint32_t alignedSize = (byteSize + kMaterialParamSliceAlignment - 1u) & ~(kMaterialParamSliceAlignment - 1u);
        {
            std::lock_guard lock(paramPoolMutex);
            for (uint32_t pageIdx = 0; pageIdx < static_cast<uint32_t>(materialParamPages.size()); ++pageIdx) {
                auto &page = materialParamPages[pageIdx];
                for (auto it = page.freeRanges.begin(); it != page.freeRanges.end(); ++it) {
                    if (it->second >= alignedSize) {
                        const uint32_t offset = it->first;
                        if (it->second == alignedSize) {
                            page.freeRanges.erase(it);
                        } else {
                            it->first += alignedSize;
                            it->second -= alignedSize;
                        }
                        return MaterialParamSlice{page.buffer, offset, alignedSize, pageIdx};
                    }
                }
                if (page.capacity - page.cursor >= alignedSize) {
                    const uint32_t offset = page.cursor;
                    page.cursor += alignedSize;
                    return MaterialParamSlice{page.buffer, offset, alignedSize, pageIdx};
                }
            }
        }

        const uint32_t    pageBytes = std::max(kMaterialParamPageBytes, alignedSize);
        BackendBufferDesc desc;
        desc.size      = pageBytes;
        desc.usage     = BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
        desc.memory    = MemoryType::CPU_TO_GPU;
        desc.debugName = "Aurora.MaterialParamPool";

        auto created = backend.CreateBuffer(desc);
        if (const auto *error = std::get_if<FrameError>(&created)) {
            return *error;
        }
        std::lock_guard   lock(paramPoolMutex);
        const uint32_t    pageIdx = static_cast<uint32_t>(materialParamPages.size());
        MaterialParamPage page;
        page.buffer   = std::get<BufferHandle>(created);
        page.capacity = pageBytes;
        page.cursor   = alignedSize;
        materialParamPages.push_back(std::move(page));
        telemetry.materialParamPages = static_cast<uint32_t>(materialParamPages.size());
        return MaterialParamSlice{materialParamPages.back().buffer, 0u, alignedSize, pageIdx};
    }

    FrameOperationResult RenderResourceManager::UploadMaterialParamSlice(const MaterialParamSlice &slice, std::span<const uint8_t> bytes)
    {
        if (!slice.IsValid() || bytes.empty()) {
            return FrameOperationComplete{};
        }
        if (bytes.size() > slice.size) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material parameter payload exceeds allocated slice"};
        }
        const auto res = backend.WriteHostBuffer(slice.buffer, slice.offset, std::as_bytes(bytes));
        if (const auto *error = std::get_if<FrameError>(&res)) {
            return *error;
        }
        telemetry.materialParamBytesUploaded += bytes.size();
        return FrameOperationComplete{};
    }

    void RenderResourceManager::ReturnMaterialParamSliceNow(const MaterialParamSlice &slice) noexcept
    {
        std::lock_guard lock(paramPoolMutex);
        if (!slice.IsValid() || slice.pageIndex >= materialParamPages.size()) {
            return;
        }
        auto &freeRanges = materialParamPages[slice.pageIndex].freeRanges;
        freeRanges.emplace_back(slice.offset, slice.size);
        std::ranges::sort(freeRanges);
        std::vector<std::pair<uint32_t, uint32_t>> merged;
        merged.reserve(freeRanges.size());
        for (const auto &range : freeRanges) {
            if (!merged.empty() && merged.back().first + merged.back().second == range.first) {
                merged.back().second += range.second;
            } else {
                merged.push_back(range);
            }
        }
        freeRanges = std::move(merged);
    }

    void RenderResourceManager::ScheduleFreeMaterialParamSlice(MaterialParamSlice slice, RetireSet retireSet)
    {
        if (!slice.IsValid()) {
            return;
        }
        if (backend.IsRetired(retireSet)) {
            ReturnMaterialParamSliceNow(slice);
            return;
        }
        auto gate = retireGate;
        backend.EnqueueRetire(std::move(retireSet), [this, gate, slice]() {
            std::lock_guard gateLock(gate->mutex);
            if (!gate->alive) {
                return;
            }
            ReturnMaterialParamSliceNow(slice);
        });
    }

    FrameOperationResult RenderResourceManager::SyncCandidateParamSlice(MaterialInstanceResHandle handle,
                                                                        MaterialInstanceSlot     &slot,
                                                                        std::span<const uint8_t>  candidateUniformBytes)
    {
        const RetireSet sliceRetire = CaptureSlotRetireSet(handle.index, slot.paramSliceLastUse);
        if (candidateUniformBytes.empty()) {
            if (slot.paramSlice.IsValid()) {
                ScheduleFreeMaterialParamSlice(slot.paramSlice, sliceRetire);
                slot.paramSlice = {};
                std::lock_guard lock(LastUseMutex(handle.index));
                slot.paramSliceLastUse.Clear();
            }
            return FrameOperationComplete{};
        }
        if (candidateUniformBytes.size() > std::numeric_limits<uint32_t>::max()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material parameter payload exceeds maximum slice size"};
        }
        const uint32_t needed = static_cast<uint32_t>(candidateUniformBytes.size());
        // Copy-on-write whenever any timeline that touched this slice is still incomplete.
        const bool inFlight = slot.paramSlice.IsValid() && !backend.IsRetired(sliceRetire);
        if (!slot.paramSlice.IsValid() || slot.paramSlice.size < needed || inFlight) {
            auto allocated = AllocateMaterialParamSlice(needed);
            if (const auto *error = std::get_if<FrameError>(&allocated)) {
                return *error;
            }
            const MaterialParamSlice freshSlice = std::get<MaterialParamSlice>(allocated);
            const auto               uploadRes  = UploadMaterialParamSlice(freshSlice, candidateUniformBytes);
            if (const auto *error = std::get_if<FrameError>(&uploadRes)) {
                ReturnMaterialParamSliceNow(freshSlice);
                return *error;
            }
            if (slot.paramSlice.IsValid()) {
                ScheduleFreeMaterialParamSlice(slot.paramSlice, sliceRetire);
            }
            slot.paramSlice = freshSlice;
            {
                std::lock_guard lock(LastUseMutex(handle.index));
                slot.paramSliceLastUse.Clear();
            }
            return FrameOperationComplete{};
        }
        return UploadMaterialParamSlice(slot.paramSlice, candidateUniformBytes);
    }

    void RenderResourceManager::PatchSubscribedMaterialsForTexture(TextureResHandle texHandle, bool residentNow)
    {
        if (!texHandle.IsValid()) {
            return;
        }
        const auto *texSlot         = textures.Find(texHandle);
        const bool  hasLiveBindless = residentNow && texSlot && texSlot->bindless.IsValid() && texSlot->state == ResidencyState::RESIDENT;

        materialInstances.ForEachAlive([&](MaterialInstanceResHandle instHandle, MaterialInstanceSlot &inst) {
            if (inst.state == ResidencyState::EVICTING) {
                return;
            }
            const auto matchesBinding = [&](const MaterialParamTextureBinding &binding) {
                if (binding.texture == texHandle) {
                    return true;
                }
                if (const auto keyIt = inst.textureKeyBindings.find(binding.binding); keyIt != inst.textureKeyBindings.end()) {
                    const auto *boundSlot  = binding.texture.IsValid() ? textures.Find(binding.texture) : nullptr;
                    const bool  boundStale = !boundSlot || !boundSlot->gpuImage.IsValid() || boundSlot->state != ResidencyState::RESIDENT;
                    if (boundStale && FindTextureHandleByKey(keyIt->second) == texHandle) {
                        return true;
                    }
                }
                return false;
            };

            bool anyMatch = false;
            for (const auto &binding : inst.params.textures) {
                if (matchesBinding(binding)) {
                    anyMatch = true;
                    break;
                }
            }
            if (!anyMatch) {
                return;
            }

            bool              uniformChanged  = false;
            MaterialParamBlob candidateParams = inst.params;
            for (auto &binding : candidateParams.textures) {
                if (!matchesBinding(binding)) {
                    continue;
                }
                if (residentNow && binding.texture != texHandle) {
                    binding.texture = texHandle;
                }
                if (binding.bindlessUniformOffset != UINT32_MAX && binding.bindlessUniformOffset <= candidateParams.uniformBytes.size() &&
                    candidateParams.uniformBytes.size() - binding.bindlessUniformOffset >= sizeof(uint32_t)) {
                    uint32_t idx = 0u;
                    if (hasLiveBindless) {
                        idx = texSlot->bindless.index;
                    } else {
                        const BindlessHandle fb = GetFallbackTextureBindless(binding.fallback);
                        idx                     = fb.IsValid() ? fb.index : 0u;
                    }
                    candidateParams.uniformBytes[binding.bindlessUniformOffset + 0] = static_cast<uint8_t>(idx & 0xFFu);
                    candidateParams.uniformBytes[binding.bindlessUniformOffset + 1] = static_cast<uint8_t>((idx >> 8u) & 0xFFu);
                    candidateParams.uniformBytes[binding.bindlessUniformOffset + 2] = static_cast<uint8_t>((idx >> 16u) & 0xFFu);
                    candidateParams.uniformBytes[binding.bindlessUniformOffset + 3] = static_cast<uint8_t>((idx >> 24u) & 0xFFu);
                    uniformChanged                                                  = true;
                }
            }
            candidateParams.contentHash = MaterialBinder::ComputeContentHash(candidateParams);
            if (uniformChanged) {
                const auto syncRes = SyncCandidateParamSlice(instHandle, inst, candidateParams.uniformBytes);
                if (const auto *error = std::get_if<FrameError>(&syncRes)) {
                    LOG_E("AuroraResource", "Failed to sync material parameter slice on texture update: %s", error->message.c_str());
                    return;
                }
            }
            inst.params = std::move(candidateParams);
            inst.bindingVersion += 1;
        });
    }

    void RenderResourceManager::InvalidateVertexInputCacheForMesh(MeshResHandle handle) noexcept
    {
        for (auto it = vertexInputCache.begin(); it != vertexInputCache.end();) {
            if (it->first.meshIndex == handle.index && it->first.meshGeneration == handle.generation) {
                it = vertexInputCache.erase(it);
            } else {
                ++it;
            }
        }
    }

    void RenderResourceManager::ScheduleDestroyImage(ImageHandle img, BindlessHandle bindless, RetireSet retireSet)
    {
        if (!img.IsValid() && !bindless.IsValid()) {
            return;
        }
        IRenderBackend *rawBackend = &backend;
        auto            release    = [rawBackend, img, bindless]() {
            if (bindless.IsValid()) {
                (void)rawBackend->UnregisterBindless(bindless);
            }
            if (img.IsValid()) {
                (void)rawBackend->DestroyImage(img);
            }
        };
        if (backend.IsRetired(retireSet)) {
            release();
            return;
        }
        backend.EnqueueRetire(std::move(retireSet), std::move(release));
    }

    void RenderResourceManager::ScheduleDestroyBuffer(BufferHandle buf, BindlessHandle bindless, RetireSet retireSet)
    {
        if (!buf.IsValid() && !bindless.IsValid()) {
            return;
        }
        IRenderBackend *rawBackend = &backend;
        auto            release    = [rawBackend, buf, bindless]() {
            if (bindless.IsValid()) {
                (void)rawBackend->UnregisterBindless(bindless);
            }
            if (buf.IsValid()) {
                (void)rawBackend->DestroyBuffer(buf);
            }
        };
        if (backend.IsRetired(retireSet)) {
            release();
            return;
        }
        backend.EnqueueRetire(std::move(retireSet), std::move(release));
    }

    void RenderResourceManager::ScheduleDestroyShader(ShaderHandle shader, RetireSet retireSet)
    {
        if (!shader.IsValid()) {
            return;
        }
        IRenderBackend *rawBackend = &backend;
        auto            release    = [rawBackend, shader]() { (void)rawBackend->DestroyShader(shader); };
        if (backend.IsRetired(retireSet)) {
            release();
            return;
        }
        backend.EnqueueRetire(std::move(retireSet), std::move(release));
    }

    FrameOperationResult RenderResourceManager::UpdateMaterialInstanceOverride(MaterialInstanceResHandle      handle,
                                                                               Name                           paramName,
                                                                               std::optional<ShaderDataValue> scalarValue,
                                                                               TextureResHandle               textureHandle)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (shutdownDone) {
            return MakeShutdownError();
        }
        if (!handle.IsValid() || (!scalarValue.has_value() && !textureHandle.IsValid())) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "UpdateMaterialInstanceOverride requires a valid handle and value or texture"};
        }
        auto *slot = materialInstances.Find(handle);
        if (!slot || slot->state == ResidencyState::EVICTING) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Unknown material instance handle"};
        }
        const auto *tpl = materialTemplates.Find(slot->templateHandle);
        if (!tpl) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Material instance references missing template"};
        }

        if (!tpl->hasSchemaLayout) {
            if (paramName.Empty()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material override requires a non-empty parameter name"};
            }
            if (scalarValue.has_value() && !IsFiniteScalarValue(*scalarValue)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material scalar override must contain finite values"};
            }
            if (scalarValue.has_value()) {
                slot->scalarOverrides[paramName] = *scalarValue;
            }
            if (textureHandle.IsValid()) {
                slot->textureOverrides[paramName] = textureHandle;
            }
            slot->bindingVersion += 1;
            return FrameOperationComplete{};
        }

        // Stage override mutations on a candidate blob and sync GPU before committing CPU slot state.
        MaterialParamBlob candidateParams = slot->params;
        if (scalarValue.has_value()) {
            const auto patchRes = MaterialBinder::PatchScalarOverride(tpl->schema.set2Layout, candidateParams, paramName, *scalarValue);
            if (const auto *error = std::get_if<FrameError>(&patchRes)) {
                return *error;
            }
        }
        if (textureHandle.IsValid()) {
            const auto               *texDesc     = tpl->schema.set2Layout.FindTexture(paramName);
            const FallbackTextureKind fb          = texDesc ? texDesc->fallback : FallbackTextureKind::WHITE;
            const uint32_t            bindlessIdx = ResolveTextureBindlessIndex(textureHandle, fb);
            const auto patchRes = MaterialBinder::PatchTextureOverride(tpl->schema.set2Layout, candidateParams, paramName, textureHandle, bindlessIdx);
            if (const auto *error = std::get_if<FrameError>(&patchRes)) {
                return *error;
            }
        }

        const SceneSurfaceFacts candidateFacts = MaterialBinder::ExtractSurfaceFacts(
            tpl->schema.set2Layout, candidateParams, tpl->opaqueRenderState, slot->surfaceFacts.revision + 1u);
        const auto syncRes = SyncCandidateParamSlice(handle, *slot, candidateParams.uniformBytes);
        if (const auto *error = std::get_if<FrameError>(&syncRes)) {
            LOG_E("AuroraResource", "UpdateMaterialInstanceOverride GPU sync failed: %s", error->message.c_str());
            return *error;
        }
        if (scalarValue.has_value()) {
            slot->scalarOverrides[paramName] = *scalarValue;
        }
        if (textureHandle.IsValid()) {
            slot->textureOverrides[paramName] = textureHandle;
            if (const auto *texDesc = tpl->schema.set2Layout.FindTexture(paramName)) {
                if (const auto *texSlot = textures.Find(textureHandle); texSlot && texSlot->assetKey) {
                    slot->textureKeyBindings[texDesc->binding] = RenderResourceKey{texSlot->assetKey, texSlot->revision, texSlot->usageVariant};
                } else {
                    slot->textureKeyBindings.erase(texDesc->binding);
                }
            }
        }
        slot->params       = std::move(candidateParams);
        slot->surfaceFacts = candidateFacts;
        slot->bindingVersion += 1;
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::ResetMaterialInstanceOverride(MaterialInstanceResHandle handle, Name paramName)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (shutdownDone) {
            return MakeShutdownError();
        }
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid material instance handle"};
        }
        auto *slot = materialInstances.Find(handle);
        if (!slot || slot->state == ResidencyState::EVICTING) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Unknown material instance handle"};
        }
        const auto *tpl = materialTemplates.Find(slot->templateHandle);
        if (!tpl) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Material instance references missing template"};
        }

        if (!tpl->hasSchemaLayout) {
            if (paramName.Empty()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material override reset requires a non-empty parameter name"};
            }
            slot->scalarOverrides.erase(paramName);
            slot->textureOverrides.erase(paramName);
            slot->bindingVersion += 1;
            return FrameOperationComplete{};
        }

        MaterialParamBlob candidateParams = slot->params;
        const auto        resetRes        = MaterialBinder::ResetOverride(tpl->schema.set2Layout, tpl->defaultBlob, candidateParams, paramName);
        if (const auto *error = std::get_if<FrameError>(&resetRes)) {
            return *error;
        }

        if (const auto *texDesc = tpl->schema.set2Layout.FindTexture(paramName)) {
            for (const auto &binding : candidateParams.textures) {
                if (binding.binding == texDesc->binding && binding.bindlessUniformOffset != UINT32_MAX &&
                    binding.bindlessUniformOffset <= candidateParams.uniformBytes.size() &&
                    candidateParams.uniformBytes.size() - binding.bindlessUniformOffset >= sizeof(uint32_t)) {
                    const uint32_t idx = ResolveTextureBindlessIndex(binding.texture, binding.fallback);
                    if (idx != UINT32_MAX) {
                        candidateParams.uniformBytes[binding.bindlessUniformOffset + 0] = static_cast<uint8_t>(idx & 0xFFu);
                        candidateParams.uniformBytes[binding.bindlessUniformOffset + 1] = static_cast<uint8_t>((idx >> 8u) & 0xFFu);
                        candidateParams.uniformBytes[binding.bindlessUniformOffset + 2] = static_cast<uint8_t>((idx >> 16u) & 0xFFu);
                        candidateParams.uniformBytes[binding.bindlessUniformOffset + 3] = static_cast<uint8_t>((idx >> 24u) & 0xFFu);
                        candidateParams.contentHash                                     = MaterialBinder::ComputeContentHash(candidateParams);
                    }
                    break;
                }
            }
        }

        const SceneSurfaceFacts candidateFacts = MaterialBinder::ExtractSurfaceFacts(
            tpl->schema.set2Layout, candidateParams, tpl->opaqueRenderState, slot->surfaceFacts.revision + 1u);
        const auto syncRes = SyncCandidateParamSlice(handle, *slot, candidateParams.uniformBytes);
        if (const auto *error = std::get_if<FrameError>(&syncRes)) {
            LOG_E("AuroraResource", "ResetMaterialInstanceOverride GPU sync failed: %s", error->message.c_str());
            return *error;
        }
        slot->scalarOverrides.erase(paramName);
        slot->textureOverrides.erase(paramName);
        if (const auto *texDesc = tpl->schema.set2Layout.FindTexture(paramName)) {
            if (const auto it = tpl->defaultTextureKeyBindings.find(texDesc->binding); it != tpl->defaultTextureKeyBindings.end()) {
                slot->textureKeyBindings[texDesc->binding] = it->second;
            } else {
                slot->textureKeyBindings.erase(texDesc->binding);
            }
        }
        slot->params       = std::move(candidateParams);
        slot->surfaceFacts = candidateFacts;
        slot->bindingVersion += 1;
        return FrameOperationComplete{};
    }

    std::variant<FrameError, std::span<const RasterVertexAttribute>>
    RenderResourceManager::ResolveCachedVertexInputs(MeshResHandle meshHandle, ShaderHandle shader)
    {
        if (!meshHandle.IsValid() || !shader.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mesh or shader handle for vertex input match"};
        }
        const auto *mesh = meshes.Find(meshHandle);
        if (!mesh) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Unknown mesh handle for vertex input match"};
        }
        const VertexInputCacheKey key{meshHandle.index, meshHandle.generation, shader.index, shader.generation};
        if (const auto it = vertexInputCache.find(key); it != vertexInputCache.end() && it->second.meshBindingVersion == mesh->bindingVersion) {
            return std::span<const RasterVertexAttribute>(it->second.attributes);
        }
        const auto refl = backend.GetShaderReflection(shader);
        if (!refl) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader reflection unavailable for vertex input match"};
        }
        auto matched = MatchVertexInputs(mesh->renderMeshData.attributes, *refl);
        if (const auto *error = std::get_if<FrameError>(&matched)) {
            return *error;
        }
        auto &entry              = vertexInputCache[key];
        entry.meshBindingVersion = mesh->bindingVersion;
        entry.attributes         = std::move(std::get<std::vector<RasterVertexAttribute>>(matched));
        return std::span<const RasterVertexAttribute>(entry.attributes);
    }

    void RenderResourceManager::RecordTextureUse(TextureResHandle handle, SyncPoint sync) noexcept
    {
        if (auto *slot = textures.Find(handle)) {
            RecordSlotUse(handle.index, slot->lastUse, sync);
        }
    }

    void RenderResourceManager::RecordMeshUse(MeshResHandle handle, SyncPoint sync) noexcept
    {
        if (auto *slot = meshes.Find(handle)) {
            RecordSlotUse(handle.index, slot->lastUse, sync);
        }
    }

    void RenderResourceManager::RecordMaterialTemplateUse(MaterialTemplateResHandle handle, SyncPoint sync) noexcept
    {
        if (auto *slot = materialTemplates.Find(handle)) {
            RecordSlotUse(handle.index, slot->lastUse, sync);
        }
    }

    void RenderResourceManager::RecordMaterialInstanceUse(MaterialInstanceResHandle handle, SyncPoint sync) noexcept
    {
        if (!sync.IsValid()) {
            return;
        }
        MaterialTemplateResHandle tplHandle;
        if (auto *slot = materialInstances.Find(handle)) {
            {
                std::lock_guard lock(LastUseMutex(handle.index));
                slot->lastUse.Record(sync.timeline, sync.value);
                if (slot->paramSlice.IsValid()) {
                    slot->paramSliceLastUse.Record(sync.timeline, sync.value);
                }
            }
            tplHandle = slot->templateHandle;
        }
        if (tplHandle.IsValid()) {
            RecordMaterialTemplateUse(tplHandle, sync);
        }
    }

    FrameOperationResult RenderResourceManager::DestroyTexture(TextureResHandle handle)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = textures.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown texture handle"};
        }
        if (slot->gpuImage.IsValid() || slot->bindless.IsValid()) {
            const RetireSet retireSet = CaptureSlotRetireSet(handle.index, slot->lastUse, slot->pendingUploadSync);
            ScheduleDestroyImage(slot->gpuImage, slot->bindless, retireSet);
            telemetry.gpuTextureBytes = telemetry.gpuTextureBytes >= slot->gpuBytes ? (telemetry.gpuTextureBytes - slot->gpuBytes) : 0u;
            if (slot->state == ResidencyState::RESIDENT && telemetry.residentTextures > 0u) {
                --telemetry.residentTextures;
            }
        }
        textures.Erase(handle, false);
        PatchSubscribedMaterialsForTexture(handle, false);
        if (const auto host = resourceHost.lock()) {
            host->NotifyTextureRetired(handle);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::DestroyMesh(MeshResHandle handle)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = meshes.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown mesh handle"};
        }
        InvalidateVertexInputCacheForMesh(handle);
        if (triangleMeshCache) {
            triangleMeshCache->EvictHandle(handle);
        }
        const RetireSet retireSet = CaptureSlotRetireSet(handle.index, slot->lastUse, slot->pendingUploadSync);
        if (slot->vertexAlloc.IsValid()) {
            geometryPool.ScheduleFree(slot->vertexAlloc, retireSet);
        }
        if (slot->indexAlloc.IsValid()) {
            geometryPool.ScheduleFree(slot->indexAlloc, retireSet);
        }
        telemetry.gpuGeometryBytes = telemetry.gpuGeometryBytes >= slot->gpuBytes ? (telemetry.gpuGeometryBytes - slot->gpuBytes) : 0u;
        if (slot->state == ResidencyState::RESIDENT && telemetry.residentMeshes > 0u) {
            --telemetry.residentMeshes;
        }
        meshes.Erase(handle, false);
        if (const auto host = resourceHost.lock()) {
            host->NotifyMeshRetired(handle);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::DestroyMaterialTemplate(MaterialTemplateResHandle handle)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = materialTemplates.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown material template handle"};
        }
        const RetireSet retireSet = CaptureSlotRetireSet(handle.index, slot->lastUse);
        if (slot->ownsShaders) {
            ScheduleDestroyShader(slot->placeholderShader, retireSet);
            for (const auto &entry : slot->variants) {
                ScheduleDestroyShader(entry.shader, retireSet);
            }
        }
        if (slot->state == ResidencyState::RESIDENT && telemetry.residentTemplates > 0u) {
            --telemetry.residentTemplates;
        }
        materialTemplates.Erase(handle, false);
        if (const auto host = resourceHost.lock()) {
            host->NotifyMaterialTemplateRetired(handle);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::DestroyMaterialInstance(MaterialInstanceResHandle handle)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = materialInstances.Find(handle);
        if (!slot || slot->state == ResidencyState::EVICTING) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown material instance handle"};
        }
        const RetireSet sliceRetire = CaptureSlotRetireSet(handle.index, slot->paramSliceLastUse);
        const RetireSet instRetire  = CaptureSlotRetireSet(handle.index, slot->lastUse);
        if (slot->paramSlice.IsValid()) {
            ScheduleFreeMaterialParamSlice(slot->paramSlice, sliceRetire);
            slot->paramSlice = {};
        }
        if (slot->state == ResidencyState::RESIDENT && telemetry.residentInstances > 0u) {
            --telemetry.residentInstances;
        }
        if (!backend.IsRetired(instRetire)) {
            slot->state = ResidencyState::EVICTING;
            auto gate   = retireGate;
            // Defer PagedSlotMap::Erase to Coordinator boundary because ReclaimRetired may run on any thread.
            backend.EnqueueRetire(instRetire, [this, gate, handle]() {
                std::lock_guard gateLock(gate->mutex);
                if (!gate->alive) {
                    return;
                }
                std::lock_guard lock(deferredEraseMutex);
                pendingInstanceErases.push_back(handle);
            });
            return FrameOperationComplete{};
        }
        materialInstances.Erase(handle, false);
        if (const auto host = resourceHost.lock()) {
            host->NotifyMaterialInstanceRetired(handle);
        }
        return FrameOperationComplete{};
    }

    void RenderResourceManager::HandleFailedUpload(const InflightUploadTicket &ticket)
    {
        if (ticket.isSubRegionUpdate) {
            LOG_E("AuroraResource", "Texture sub-region GPU upload failed");
            return;
        }
        if (ticket.isTexture) {
            auto *slot = textures.Find(ticket.textureHandle);
            if (ticket.isHotReloadSwap) {
                if (ticket.stagedImage.IsValid()) {
                    ScheduleDestroyImage(ticket.stagedImage, {}, RetireSetFromSync(ticket.syncPoint));
                }
                if (slot) {
                    slot->lastError = "Texture GPU upload failed";
                    if (!slot->gpuImage.IsValid()) {
                        slot->state = ResidencyState::FAILED;
                        if (slot->assetKey) {
                            EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant}, ResidencyState::FAILED,
                                           ticket.syncPoint.value, {RendererErrorCode::INTERNAL_ERROR, slot->lastError});
                        }
                    }
                }
            } else if (slot && ticket.revision == slot->revision) {
                const bool wasResident = (slot->state == ResidencyState::RESIDENT);
                slot->lastError        = "Texture GPU upload failed";
                if (slot->gpuImage.IsValid() || slot->bindless.IsValid()) {
                    const RetireSet retireSet = CaptureSlotRetireSet(ticket.textureHandle.index, slot->lastUse, ticket.syncPoint);
                    ScheduleDestroyImage(slot->gpuImage, slot->bindless, retireSet);
                    telemetry.gpuTextureBytes = telemetry.gpuTextureBytes >= slot->gpuBytes ? (telemetry.gpuTextureBytes - slot->gpuBytes) : 0u;
                    slot->gpuImage            = {};
                    slot->bindless            = {};
                    slot->gpuBytes            = 0u;
                }
                slot->state = ResidencyState::FAILED;
                if (wasResident) {
                    if (telemetry.residentTextures > 0u) {
                        --telemetry.residentTextures;
                    }
                    slot->bindingVersion += 1;
                    PatchSubscribedMaterialsForTexture(ticket.textureHandle, false);
                }
                if (slot->assetKey) {
                    EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant}, ResidencyState::FAILED, ticket.syncPoint.value,
                                   {RendererErrorCode::INTERNAL_ERROR, slot->lastError});
                }
            }
            return;
        }
        if (ticket.isHotReloadSwap) {
            if (ticket.stagedMesh) {
                const RetireSet retireSet = RetireSetFromSync(ticket.syncPoint);
                if (ticket.stagedMesh->vertexAlloc.IsValid()) {
                    geometryPool.ScheduleFree(ticket.stagedMesh->vertexAlloc, retireSet);
                }
                if (ticket.stagedMesh->indexAlloc.IsValid()) {
                    geometryPool.ScheduleFree(ticket.stagedMesh->indexAlloc, retireSet);
                }
            }
            if (auto *slot = meshes.Find(ticket.meshHandle)) {
                slot->lastError = "Mesh GPU upload failed";
                if (!slot->vertexBuffer.IsValid()) {
                    slot->state = ResidencyState::FAILED;
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant}, ResidencyState::FAILED, ticket.syncPoint.value,
                                       {RendererErrorCode::INTERNAL_ERROR, slot->lastError});
                    }
                }
            }
            return;
        }
        if (auto *slot = meshes.Find(ticket.meshHandle); slot && ticket.revision == slot->revision) {
            const RetireSet retireSet = CaptureSlotRetireSet(ticket.meshHandle.index, slot->lastUse, ticket.syncPoint);
            if (slot->vertexAlloc.IsValid()) {
                geometryPool.ScheduleFree(slot->vertexAlloc, retireSet);
            }
            if (slot->indexAlloc.IsValid()) {
                geometryPool.ScheduleFree(slot->indexAlloc, retireSet);
            }
            telemetry.gpuGeometryBytes = telemetry.gpuGeometryBytes >= slot->gpuBytes ? (telemetry.gpuGeometryBytes - slot->gpuBytes) : 0u;
            if (slot->state == ResidencyState::RESIDENT && telemetry.residentMeshes > 0u) {
                --telemetry.residentMeshes;
            }
            slot->vertexBuffer       = {};
            slot->vertexBufferOffset = 0u;
            slot->vertexBufferSize   = 0u;
            slot->vertexPoolPage     = UINT32_MAX;
            slot->indexBuffer        = {};
            slot->indexBufferOffset  = 0u;
            slot->indexBufferSize    = 0u;
            slot->indexPoolPage      = UINT32_MAX;
            slot->vertexAlloc        = {};
            slot->indexAlloc         = {};
            slot->gpuBytes           = 0u;
            slot->lods.clear();
            slot->renderMeshData = {};
            slot->lodDistances.clear();
            slot->cpuVertices.reset();
            slot->cpuIndices.reset();
            slot->boundsVersion += 1u;
            slot->bindingVersion += 1u;
            slot->state     = ResidencyState::FAILED;
            slot->lastError = "Mesh GPU upload failed";
            InvalidateVertexInputCacheForMesh(ticket.meshHandle);
            if (triangleMeshCache) {
                triangleMeshCache->EvictHandle(ticket.meshHandle);
            }
            if (slot->assetKey) {
                EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant}, ResidencyState::FAILED, ticket.syncPoint.value,
                               {RendererErrorCode::INTERNAL_ERROR, slot->lastError});
            }
        }
    }

    void RenderResourceManager::AdvanceCompletedUploads()
    {
        for (auto it = inflightUploads.begin(); it != inflightUploads.end();) {
            const UploadStatus status = backend.QueryUpload(it->syncPoint);
            if (status == UploadStatus::PENDING) {
                ++it;
                continue;
            }
            auto ticket = std::move(*it);
            it          = inflightUploads.erase(it);
            telemetry.inflightUploadBytes =
                telemetry.inflightUploadBytes >= ticket.bytes ? (telemetry.inflightUploadBytes - ticket.bytes) : 0u;
            if (status == UploadStatus::FAILED) {
                HandleFailedUpload(ticket);
                continue;
            }
            if (ticket.isSubRegionUpdate) {
                continue;
            }
            if (ticket.isTexture) {
                auto *slot = textures.Find(ticket.textureHandle);
                if (ticket.isHotReloadSwap) {
                    const bool staleSwap =
                        !slot || (ticket.requireNewerRevision ? (ticket.revision <= slot->revision) : (ticket.revision < slot->revision));
                    if (staleSwap) {
                        if (ticket.stagedImage.IsValid()) {
                            ScheduleDestroyImage(ticket.stagedImage, {}, RetireSetFromSync(ticket.syncPoint));
                        }
                        continue;
                    }
                    // Allocate replacement bindless slot before retiring the old one for zero-gap cutover.
                    BindlessHandle newBindless;
                    if (ticket.stagedRegisterBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
                        auto reg = backend.RegisterBindlessImage(ticket.stagedImage, BindlessResourceKind::SAMPLED_IMAGE);
                        if (const auto *error = std::get_if<FrameError>(&reg)) {
                            LOG_E("AuroraResource", "Texture hot-reload bindless registration failed: %s", error->message.c_str());
                            slot->lastError = error->message;
                            ScheduleDestroyImage(ticket.stagedImage, {}, RetireSetFromSync(ticket.syncPoint));
                            continue;
                        }
                        newBindless = std::get<BindlessHandle>(reg);
                    }
                    const bool           wasResident = (slot->state == ResidencyState::RESIDENT);
                    const ImageHandle    oldImage    = slot->gpuImage;
                    const BindlessHandle oldBindless = slot->bindless;
                    const uint64_t       oldGpuBytes = slot->gpuBytes;
                    const RetireSet      retireSet   = CaptureSlotRetireSet(ticket.textureHandle.index, slot->lastUse, slot->pendingUploadSync);
                    slot->gpuImage                   = ticket.stagedImage;
                    slot->bindless                   = newBindless;
                    slot->desc                       = ticket.stagedImageDesc;
                    slot->registerBindless           = ticket.stagedRegisterBindless;
                    slot->gpuBytes                   = ticket.stagedImageBytes;
                    slot->revision                   = ticket.revision;
                    slot->nextQueuedRevision         = std::max(slot->nextQueuedRevision, ticket.revision);
                    slot->bindingVersion += 1;
                    slot->pendingUploadSync = ticket.syncPoint;
                    RecordSlotUse(ticket.textureHandle.index, slot->lastUse, ticket.syncPoint);
                    slot->state = ResidencyState::RESIDENT;
                    slot->lastError.clear();
                    telemetry.gpuTextureBytes = telemetry.gpuTextureBytes >= oldGpuBytes ? (telemetry.gpuTextureBytes - oldGpuBytes) : 0u;
                    telemetry.gpuTextureBytes += ticket.stagedImageBytes;
                    if (ticket.requireNewerRevision) {
                        ++telemetry.hotReloadCount;
                    }
                    PatchSubscribedMaterialsForTexture(ticket.textureHandle, true);
                    if ((oldImage.IsValid() && oldImage != ticket.stagedImage) || oldBindless.IsValid()) {
                        ScheduleDestroyImage(oldImage != ticket.stagedImage ? oldImage : ImageHandle{}, oldBindless, retireSet);
                    }
                    if (!wasResident) {
                        ++telemetry.residentTextures;
                    }
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant}, slot->state, ticket.syncPoint.value);
                    }
                } else if (slot && ticket.revision == slot->revision && slot->gpuImage.IsValid()) {
                    const bool wasResident = (slot->state == ResidencyState::RESIDENT);
                    slot->state            = ResidencyState::RESIDENT;
                    slot->lastError.clear();
                    if (!wasResident) {
                        ++telemetry.residentTextures;
                    }
                    // Unconditionally notify subscribed materials so non-bindless materials recover after release-and-recreate.
                    PatchSubscribedMaterialsForTexture(ticket.textureHandle, true);
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant}, slot->state, ticket.syncPoint.value);
                    }
                }
            } else {
                auto *slot = meshes.Find(ticket.meshHandle);
                if (ticket.isHotReloadSwap) {
                    const bool staleSwap = !slot || !ticket.stagedMesh ||
                                           (ticket.requireNewerRevision ? (ticket.revision <= slot->revision) : (ticket.revision < slot->revision));
                    if (staleSwap) {
                        if (ticket.stagedMesh) {
                            const RetireSet retireSet = RetireSetFromSync(ticket.syncPoint);
                            if (ticket.stagedMesh->vertexAlloc.IsValid()) {
                                geometryPool.ScheduleFree(ticket.stagedMesh->vertexAlloc, retireSet);
                            }
                            if (ticket.stagedMesh->indexAlloc.IsValid()) {
                                geometryPool.ScheduleFree(ticket.stagedMesh->indexAlloc, retireSet);
                            }
                        }
                        continue;
                    }
                    const bool      wasResident = (slot->state == ResidencyState::RESIDENT);
                    const RetireSet retireSet   = CaptureSlotRetireSet(ticket.meshHandle.index, slot->lastUse, slot->pendingUploadSync);
                    if (slot->vertexAlloc.IsValid()) {
                        geometryPool.ScheduleFree(slot->vertexAlloc, retireSet);
                    }
                    if (slot->indexAlloc.IsValid()) {
                        geometryPool.ScheduleFree(slot->indexAlloc, retireSet);
                    }
                    telemetry.gpuGeometryBytes = telemetry.gpuGeometryBytes >= slot->gpuBytes ? (telemetry.gpuGeometryBytes - slot->gpuBytes) : 0u;
                    auto &staged               = *ticket.stagedMesh;
                    slot->vertexSemanticMask   = staged.vertexSemanticMask;
                    slot->bounds               = staged.bounds;
                    slot->boundsVersion += 1u;
                    slot->lods = std::move(staged.lods);
                    if (staged.renderMeshData) {
                        slot->renderMeshData = std::move(*staged.renderMeshData);
                        slot->lodDistances   = std::move(staged.lodDistances);
                    }
                    slot->vertexBuffer       = staged.vertexAlloc.buffer;
                    slot->vertexBufferOffset = staged.vertexAlloc.offset;
                    slot->vertexBufferSize   = staged.vertexAlloc.dataSize;
                    slot->vertexPoolPage     = staged.vertexAlloc.pageIndex;
                    slot->indexBuffer        = staged.indexAlloc.buffer;
                    slot->indexBufferOffset  = staged.indexAlloc.offset;
                    slot->indexBufferSize    = staged.indexAlloc.dataSize;
                    slot->indexPoolPage      = staged.indexAlloc.pageIndex;
                    slot->vertexAlloc        = staged.vertexAlloc;
                    slot->indexAlloc         = staged.indexAlloc;
                    slot->gpuBytes           = staged.gpuBytes;
                    slot->retainCpuGeometry  = staged.retainCpuGeometry;
                    slot->cpuVertices        = std::move(staged.cpuVertices);
                    slot->cpuIndices         = std::move(staged.cpuIndices);
                    if (staged.hasStagedCpuUpdate) {
                        slot->cpuGeometryLoader = std::move(staged.cpuGeometryLoader);
                        const auto host         = resourceHost.lock();
                        const bool wantsCpu     = slot->cpuGeometryRefCount > 0u ||
                                                  (host && host->GetCpuGeometrySubscriberCount(ticket.meshHandle) > 0u);
                        if (wantsCpu) {
                            if (!staged.cpuGeometry && slot->cpuGeometryLoader) {
                                staged.cpuGeometry = slot->cpuGeometryLoader();
                            }
                            slot->cpuGeometry = std::move(staged.cpuGeometry);
                            if (host) {
                                host->PublishCpuGeometry(ticket.meshHandle, slot->cpuGeometry);
                            }
                        } else {
                            slot->cpuGeometry.reset();
                            if (host) {
                                host->PublishCpuGeometry(ticket.meshHandle, nullptr);
                            }
                        }
                    } else if (staged.cpuGeometry && (slot->cpuGeometryRefCount > 0u || !wasResident)) {
                        slot->cpuGeometry = std::move(staged.cpuGeometry);
                        if (slot->cpuGeometryRefCount > 0u) {
                            if (const auto host = resourceHost.lock()) {
                                host->PublishCpuGeometry(ticket.meshHandle, slot->cpuGeometry);
                            }
                        }
                    }
                    slot->revision           = ticket.revision;
                    slot->nextQueuedRevision = std::max(slot->nextQueuedRevision, ticket.revision);
                    if (wasResident || ticket.requireNewerRevision) {
                        slot->bindingVersion += 1;
                    }
                    slot->pendingUploadSync = ticket.syncPoint;
                    RecordSlotUse(ticket.meshHandle.index, slot->lastUse, ticket.syncPoint);
                    slot->state = ResidencyState::RESIDENT;
                    slot->lastError.clear();
                    InvalidateVertexInputCacheForMesh(ticket.meshHandle);
                    if (triangleMeshCache) {
                        triangleMeshCache->EvictHandle(ticket.meshHandle);
                    }
                    telemetry.gpuGeometryBytes += staged.gpuBytes;
                    if (ticket.requireNewerRevision) {
                        ++telemetry.hotReloadCount;
                    }
                    if (!wasResident) {
                        ++telemetry.residentMeshes;
                    }
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant}, ResidencyState::RESIDENT, ticket.syncPoint.value);
                    }
                } else if (slot && ticket.revision == slot->revision && slot->vertexBuffer.IsValid()) {
                    const bool wasResident = (slot->state == ResidencyState::RESIDENT);
                    slot->state            = ResidencyState::RESIDENT;
                    slot->lastError.clear();
                    if (!wasResident) {
                        ++telemetry.residentMeshes;
                    }
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant}, ResidencyState::RESIDENT, ticket.syncPoint.value);
                    }
                }
            }
        }
    }

    FrameOperationResult RenderResourceManager::ProcessPendingUploads()
    {
        uint64_t   bytesThisFrame        = 0;
        uint32_t   createsThisFrame      = 0;
        const auto markTextureUploadFail = [&](TextureResourceSlot &slot, const std::string &message, uint64_t serial = 0u) {
            slot.lastError = message;
            if (!slot.gpuImage.IsValid()) {
                slot.state = ResidencyState::FAILED;
                if (slot.assetKey) {
                    EmitStateEvent({slot.assetKey, slot.revision, slot.usageVariant}, ResidencyState::FAILED, serial,
                                   {RendererErrorCode::INTERNAL_ERROR, slot.lastError});
                }
            }
        };
        const auto markMeshUploadFail = [&](MeshResourceSlot &slot, const std::string &message, uint64_t serial = 0u) {
            slot.lastError = message;
            if (!slot.vertexBuffer.IsValid()) {
                slot.state = ResidencyState::FAILED;
                if (slot.assetKey) {
                    EmitStateEvent({slot.assetKey, slot.revision, slot.usageVariant}, ResidencyState::FAILED, serial,
                                   {RendererErrorCode::INTERNAL_ERROR, slot.lastError});
                }
            }
        };

        // 1. Admit whole-texture single-batch uploads within frame & inflight budgets.
        while (!pendingTextureUploads.empty()) {
            auto      &pending = pendingTextureUploads.front();
            auto      *slot    = textures.Find(pending.handle);
            const bool stale   = !slot || (pending.isHotReload ? (pending.revision <= slot->revision) : (pending.revision < slot->revision));
            if (stale || pending.decoded.mips.empty()) {
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingTextureUploads.pop_front();
                continue;
            }
            if (createsThisFrame >= budget.maxCreatesPerFrame) {
                break;
            }

            const uint64_t texBytes        = pending.cpuBytes;
            const bool     exceedsFrame    = WouldExceedBudget(bytesThisFrame, texBytes, budget.maxUploadBytesPerFrame);
            const bool     exceedsInflight = WouldExceedBudget(telemetry.inflightUploadBytes, texBytes, budget.maxInflightUploadBytes);
            const bool     allowOversized  = (bytesThisFrame == 0u && telemetry.inflightUploadBytes == 0u);
            if ((exceedsFrame || exceedsInflight) && !allowOversized) {
                break;
            }

            const uint64_t        imgAlign = ComputeImageStagingAlignment(pending.decoded.desc.format);
            std::vector<uint64_t> mipOffsets;
            mipOffsets.reserve(pending.decoded.mips.size());
            uint64_t stagingBytes    = 0u;
            bool     stagingOverflow = false;
            for (const auto &mip : pending.decoded.mips) {
                const uint64_t offset = AlignUpU64(stagingBytes, imgAlign);
                if (offset == UINT64_MAX || mip.bytes.size() > UINT64_MAX - offset) {
                    stagingOverflow = true;
                    break;
                }
                mipOffsets.push_back(offset);
                stagingBytes = offset + mip.bytes.size();
            }
            if (stagingOverflow || stagingBytes == 0u) {
                markTextureUploadFail(*slot, "Texture upload staging size invalid");
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingTextureUploads.pop_front();
                continue;
            }

            auto acquired = backend.AcquireUploadStaging(stagingBytes, imgAlign);
            if (const auto *error = std::get_if<FrameError>(&acquired)) {
                if (IsDeviceLostError(*error)) {
                    return *error;
                }
                if (error->code == FrameErrorCode::OUT_OF_MEMORY && !inflightUploads.empty()) {
                    break;
                }
                markTextureUploadFail(*slot, error->message);
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingTextureUploads.pop_front();
                continue;
            }
            const auto staging = std::get<UploadStaging>(acquired);

            auto created = backend.CreateImage(pending.decoded.desc);
            if (const auto *error = std::get_if<FrameError>(&created)) {
                (void)backend.ReleaseUploadStaging(staging.token);
                if (IsDeviceLostError(*error)) {
                    slot->lastError = error->message;
                    return *error;
                }
                markTextureUploadFail(*slot, error->message);
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingTextureUploads.pop_front();
                continue;
            }
            const ImageHandle dstImage = std::get<ImageHandle>(created);
            ++createsThisFrame;

            std::vector<UploadCommand> cmds;
            cmds.reserve(pending.decoded.mips.size());
            for (size_t k = 0; k < pending.decoded.mips.size(); ++k) {
                const auto &mip = pending.decoded.mips[k];
                if (!mip.bytes.empty()) {
                    std::memcpy(staging.cpuPtr + mipOffsets[k], mip.bytes.data(), mip.bytes.size());
                }
                UploadCommand cmd{};
                cmd.kind          = UploadCommandKind::IMAGE;
                cmd.stagingToken  = staging.token;
                cmd.stagingOffset = mipOffsets[k];
                cmd.byteSize      = mip.bytes.size();
                cmd.dstImage      = dstImage;
                cmd.mipLevel      = mip.mipLevel;
                cmd.arrayLayer    = mip.arrayLayer;
                cmd.imageExtent   = mip.extent;
                cmd.rowPitch      = mip.rowPitch;
                cmds.push_back(cmd);
            }

            auto submitted = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
            if (const auto *error = std::get_if<FrameError>(&submitted)) {
                (void)backend.ReleaseUploadStaging(staging.token);
                (void)backend.DestroyImage(dstImage);
                if (IsDeviceLostError(*error)) {
                    slot->lastError = error->message;
                    return *error;
                }
                markTextureUploadFail(*slot, error->message);
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingTextureUploads.pop_front();
                continue;
            }

            const SyncPoint        uploadSync         = std::get<SyncPoint>(submitted);
            const TextureResHandle texHandle          = pending.handle;
            const bool             deferHotReloadSwap = pending.isHotReload || slot->gpuImage.IsValid();

            InflightUploadTicket ticket;
            ticket.syncPoint     = uploadSync;
            ticket.bytes         = texBytes;
            ticket.revision      = pending.revision;
            ticket.isTexture     = true;
            ticket.textureHandle = texHandle;

            bool publishInitialTex = false;
            if (deferHotReloadSwap) {
                // Keep hot-reload replacement staged until QueryUpload completes so prior resident image stays intact.
                ticket.isHotReloadSwap        = true;
                ticket.requireNewerRevision   = pending.isHotReload;
                ticket.stagedImage            = dstImage;
                ticket.stagedImageDesc        = pending.decoded.desc;
                ticket.stagedImageBytes       = texBytes;
                ticket.stagedRegisterBindless = pending.decoded.registerBindless;
            } else {
                // Validate bindless registration before publishing RESIDENT so failures roll back cleanly.
                BindlessHandle initialBindless;
                if (pending.decoded.registerBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
                    auto reg = backend.RegisterBindlessImage(dstImage, BindlessResourceKind::SAMPLED_IMAGE);
                    if (const auto *error = std::get_if<FrameError>(&reg)) {
                        LOG_E("AuroraResource", "Initial texture bindless registration failed: %s", error->message.c_str());
                        ScheduleDestroyImage(dstImage, {}, RetireSetFromSync(uploadSync));
                        markTextureUploadFail(*slot, error->message, uploadSync.value);
                        telemetry.cpuDecodeBytes =
                            telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                        pendingTextureUploads.pop_front();
                        if (IsDeviceLostError(*error)) {
                            return *error;
                        }
                        continue;
                    }
                    initialBindless = std::get<BindlessHandle>(reg);
                }
                // Publish initial texture immediately after SubmitUploads so first-frame graphics syncs on upload timeline.
                const bool wasResident   = (slot->state == ResidencyState::RESIDENT);
                slot->gpuImage           = dstImage;
                slot->bindless           = initialBindless;
                slot->desc               = pending.decoded.desc;
                slot->registerBindless   = pending.decoded.registerBindless;
                slot->gpuBytes           = texBytes;
                slot->revision           = std::max(slot->revision, pending.revision);
                slot->nextQueuedRevision = std::max(slot->nextQueuedRevision, pending.revision);
                telemetry.gpuTextureBytes += texBytes;
                slot->pendingUploadSync = uploadSync;
                RecordSlotUse(texHandle.index, slot->lastUse, uploadSync);
                slot->state = ResidencyState::RESIDENT;
                slot->lastError.clear();
                if (!wasResident) {
                    ++telemetry.residentTextures;
                }
                publishInitialTex = true;
            }

            bytesThisFrame += texBytes;
            telemetry.inflightUploadBytes += texBytes;
            telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
            inflightUploads.push_back(std::move(ticket));
            pendingTextureUploads.pop_front();
            if (publishInitialTex) {
                PatchSubscribedMaterialsForTexture(texHandle, true);
            }
        }

        // 2. Admit mesh uploads within frame & inflight budgets.
        while (!pendingMeshUploads.empty()) {
            auto      &pending = pendingMeshUploads.front();
            auto      *slot    = meshes.Find(pending.handle);
            const bool stale   = !slot || (pending.isHotReload ? (pending.revision <= slot->revision) : (pending.revision < slot->revision));
            if (stale) {
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingMeshUploads.pop_front();
                continue;
            }
            if (createsThisFrame >= budget.maxCreatesPerFrame) {
                break;
            }
            const uint64_t meshBytes       = pending.cpuBytes;
            const bool     exceedsFrame    = WouldExceedBudget(bytesThisFrame, meshBytes, budget.maxUploadBytesPerFrame);
            const bool     exceedsInflight = WouldExceedBudget(telemetry.inflightUploadBytes, meshBytes, budget.maxInflightUploadBytes);
            const bool     allowOversized  = (bytesThisFrame == 0u && telemetry.inflightUploadBytes == 0u);
            if ((exceedsFrame || exceedsInflight) && !allowOversized) {
                break;
            }

            const uint64_t vbSize       = pending.decoded.vertexBytes.size();
            const uint64_t ibSize       = pending.decoded.indexBytes.size();
            const uint64_t ibOffset     = AlignUpU64(vbSize, 16u);
            const bool     sizeOverflow = (ibSize > 0u && (ibOffset == UINT64_MAX || ibSize > UINT64_MAX - ibOffset));
            const uint64_t stagingBytes = ibSize > 0u ? (ibOffset + ibSize) : vbSize;
            if (sizeOverflow || stagingBytes == 0u) {
                markMeshUploadFail(*slot, "Mesh upload staging size invalid");
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingMeshUploads.pop_front();
                continue;
            }

            auto acquired = backend.AcquireUploadStaging(stagingBytes, 16u);
            if (const auto *error = std::get_if<FrameError>(&acquired)) {
                if (IsDeviceLostError(*error)) {
                    return *error;
                }
                if (error->code == FrameErrorCode::OUT_OF_MEMORY && !inflightUploads.empty()) {
                    break;
                }
                markMeshUploadFail(*slot, error->message);
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingMeshUploads.pop_front();
                continue;
            }
            const auto staging = std::get<UploadStaging>(acquired);

            uint32_t vbCreates = 0u;
            auto     vbRes     = geometryPool.AllocateVertices(vbSize, &vbCreates);
            if (const auto *error = std::get_if<FrameError>(&vbRes)) {
                (void)backend.ReleaseUploadStaging(staging.token);
                if (IsDeviceLostError(*error)) {
                    slot->lastError = error->message;
                    return *error;
                }
                markMeshUploadFail(*slot, error->message);
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingMeshUploads.pop_front();
                continue;
            }
            GeometryPoolAllocation newVbAlloc = std::get<GeometryPoolAllocation>(vbRes);
            GeometryPoolAllocation newIbAlloc{};
            uint32_t               ibCreates = 0u;
            if (ibSize > 0u) {
                auto ibRes = geometryPool.AllocateIndices(ibSize, &ibCreates);
                if (const auto *error = std::get_if<FrameError>(&ibRes)) {
                    (void)backend.ReleaseUploadStaging(staging.token);
                    geometryPool.Free(newVbAlloc);
                    if (IsDeviceLostError(*error)) {
                        slot->lastError = error->message;
                        return *error;
                    }
                    markMeshUploadFail(*slot, error->message);
                    telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                    pendingMeshUploads.pop_front();
                    continue;
                }
                newIbAlloc = std::get<GeometryPoolAllocation>(ibRes);
            }
            createsThisFrame += vbCreates + ibCreates;

            std::shared_ptr<const std::vector<uint8_t>> keptVb;
            std::shared_ptr<const std::vector<uint8_t>> keptIb;
            if (pending.decoded.retainCpuGeometry) {
                keptVb = std::make_shared<std::vector<uint8_t>>(pending.decoded.vertexBytes);
                if (ibSize > 0u) {
                    keptIb = std::make_shared<std::vector<uint8_t>>(pending.decoded.indexBytes);
                }
            }

            std::vector<UploadCommand> cmds;
            cmds.reserve(newIbAlloc.IsValid() ? 2u : 1u);
            std::memcpy(staging.cpuPtr, pending.decoded.vertexBytes.data(), vbSize);
            UploadCommand vbCmd{};
            vbCmd.kind          = UploadCommandKind::BUFFER;
            vbCmd.stagingToken  = staging.token;
            vbCmd.stagingOffset = 0u;
            vbCmd.byteSize      = vbSize;
            vbCmd.dstBuffer     = newVbAlloc.buffer;
            vbCmd.dstOffset     = newVbAlloc.offset;
            cmds.push_back(vbCmd);
            if (newIbAlloc.IsValid()) {
                std::memcpy(staging.cpuPtr + ibOffset, pending.decoded.indexBytes.data(), ibSize);
                UploadCommand ibCmd{};
                ibCmd.kind          = UploadCommandKind::BUFFER;
                ibCmd.stagingToken  = staging.token;
                ibCmd.stagingOffset = ibOffset;
                ibCmd.byteSize      = ibSize;
                ibCmd.dstBuffer     = newIbAlloc.buffer;
                ibCmd.dstOffset     = newIbAlloc.offset;
                cmds.push_back(ibCmd);
            }

            auto submitted = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
            if (const auto *error = std::get_if<FrameError>(&submitted)) {
                (void)backend.ReleaseUploadStaging(staging.token);
                geometryPool.Free(newVbAlloc);
                if (newIbAlloc.IsValid()) {
                    geometryPool.Free(newIbAlloc);
                }
                if (IsDeviceLostError(*error)) {
                    slot->lastError = error->message;
                    return *error;
                }
                markMeshUploadFail(*slot, error->message);
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingMeshUploads.pop_front();
                continue;
            }

            const SyncPoint uploadSync         = std::get<SyncPoint>(submitted);
            const uint64_t  allocatedGpuBytes  = newVbAlloc.size + newIbAlloc.size;
            const bool      deferHotReloadSwap = pending.isHotReload || slot->vertexBuffer.IsValid();

            InflightUploadTicket ticket;
            ticket.syncPoint  = uploadSync;
            ticket.bytes      = meshBytes;
            ticket.revision   = pending.revision;
            ticket.isTexture  = false;
            ticket.meshHandle = pending.handle;

            if (deferHotReloadSwap) {
                // Keep hot-reload replacements staged until QueryUpload completes so the prior resident mesh stays intact.
                auto staged                 = std::make_shared<StagedMeshSwapData>();
                staged->vertexSemanticMask  = pending.decoded.vertexSemanticMask;
                staged->bounds              = pending.decoded.bounds;
                staged->lods                = std::move(pending.decoded.lods);
                staged->renderMeshData      = std::move(pending.renderMeshData);
                staged->lodDistances        = std::move(pending.lodDistances);
                staged->vertexAlloc         = newVbAlloc;
                staged->indexAlloc          = newIbAlloc;
                staged->gpuBytes            = allocatedGpuBytes;
                staged->retainCpuGeometry   = pending.decoded.retainCpuGeometry;
                staged->hasStagedCpuUpdate  = pending.hasStagedCpuUpdate;
                staged->cpuGeometryLoader   = std::move(pending.stagedCpuGeometryLoader);
                staged->cpuGeometry         = std::move(pending.stagedCpuGeometry);
                staged->cpuVertices         = std::move(keptVb);
                staged->cpuIndices          = std::move(keptIb);
                ticket.isHotReloadSwap      = true;
                ticket.requireNewerRevision = pending.isHotReload;
                ticket.stagedMesh           = std::move(staged);
            } else {
                // Publish initial mesh immediately after SubmitUploads so first-frame graphics syncs on upload timeline.
                const bool wasResident   = (slot->state == ResidencyState::RESIDENT);
                slot->vertexSemanticMask = pending.decoded.vertexSemanticMask;
                slot->bounds             = pending.decoded.bounds;
                slot->boundsVersion += 1u;
                slot->lods = std::move(pending.decoded.lods);
                if (pending.renderMeshData) {
                    slot->renderMeshData = std::move(*pending.renderMeshData);
                    slot->lodDistances   = std::move(pending.lodDistances);
                }
                slot->vertexBuffer       = newVbAlloc.buffer;
                slot->vertexBufferOffset = newVbAlloc.offset;
                slot->vertexBufferSize   = newVbAlloc.dataSize;
                slot->vertexPoolPage     = newVbAlloc.pageIndex;
                slot->indexBuffer        = newIbAlloc.buffer;
                slot->indexBufferOffset  = newIbAlloc.offset;
                slot->indexBufferSize    = newIbAlloc.dataSize;
                slot->indexPoolPage      = newIbAlloc.pageIndex;
                slot->vertexAlloc        = newVbAlloc;
                slot->indexAlloc         = newIbAlloc;
                slot->gpuBytes           = allocatedGpuBytes;
                slot->retainCpuGeometry  = pending.decoded.retainCpuGeometry;
                if (pending.hasStagedCpuUpdate) {
                    slot->cpuGeometryLoader = std::move(pending.stagedCpuGeometryLoader);
                    const auto host         = resourceHost.lock();
                    const bool wantsCpu     = slot->cpuGeometryRefCount > 0u ||
                                              (host && host->GetCpuGeometrySubscriberCount(pending.handle) > 0u);
                    if (wantsCpu) {
                        if (!pending.stagedCpuGeometry && slot->cpuGeometryLoader) {
                            pending.stagedCpuGeometry = slot->cpuGeometryLoader();
                        }
                        slot->cpuGeometry = std::move(pending.stagedCpuGeometry);
                        if (host) {
                            host->PublishCpuGeometry(pending.handle, slot->cpuGeometry);
                        }
                    } else {
                        slot->cpuGeometry.reset();
                        if (host) {
                            host->PublishCpuGeometry(pending.handle, nullptr);
                        }
                    }
                } else if (pending.stagedCpuGeometry) {
                    slot->cpuGeometry = std::move(pending.stagedCpuGeometry);
                }
                slot->cpuVertices        = std::move(keptVb);
                slot->cpuIndices         = std::move(keptIb);
                slot->revision           = std::max(slot->revision, pending.revision);
                slot->nextQueuedRevision = std::max(slot->nextQueuedRevision, pending.revision);
                slot->pendingUploadSync  = uploadSync;
                RecordSlotUse(pending.handle.index, slot->lastUse, uploadSync);
                slot->state = ResidencyState::RESIDENT;
                slot->lastError.clear();
                InvalidateVertexInputCacheForMesh(pending.handle);
                if (triangleMeshCache) {
                    triangleMeshCache->EvictHandle(pending.handle);
                }
                telemetry.gpuGeometryBytes += allocatedGpuBytes;
                if (!wasResident) {
                    ++telemetry.residentMeshes;
                }
            }

            bytesThisFrame += meshBytes;
            telemetry.inflightUploadBytes += meshBytes;
            telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;

            inflightUploads.push_back(std::move(ticket));
            pendingMeshUploads.pop_front();
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::BeginFrameBoundary()
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (shutdownDone) {
            return MakeShutdownError();
        }
        DrainPendingInstanceErases();
        AdvanceCompletedUploads();
        const auto uploaded = ProcessPendingUploads();
        if (const auto *error = std::get_if<FrameError>(&uploaded)) {
            return *error;
        }
        (void)backend.ReclaimRetired();
        DrainPendingInstanceErases();
        (void)geometryPool.TrimEmptyPages();
        return FrameOperationComplete{};
    }

    void RenderResourceManager::BeginPrepareReadScope() noexcept
    {
        prepareReadDepth.fetch_add(1u, std::memory_order_acq_rel);
    }

    void RenderResourceManager::EndPrepareReadScope() noexcept
    {
        uint32_t current = prepareReadDepth.load(std::memory_order_acquire);
        while (current > 0u && !prepareReadDepth.compare_exchange_weak(current, current - 1u, std::memory_order_acq_rel)) {
        }
    }

    bool RenderResourceManager::IsPrepareReadActive() const noexcept
    {
        return prepareReadDepth.load(std::memory_order_acquire) != 0u;
    }

    ImageHandle RenderResourceManager::GetFallbackTexture(FallbackTextureKind kind) const noexcept
    {
        const auto idx = static_cast<size_t>(kind);
        if (idx >= fallbacks.size()) {
            return fallbacks[static_cast<size_t>(FallbackTextureKind::ERROR_CHECKER)];
        }
        return fallbacks[idx];
    }

    BindlessHandle RenderResourceManager::GetFallbackTextureBindless(FallbackTextureKind kind) const noexcept
    {
        const auto idx = static_cast<size_t>(kind);
        if (idx >= fallbackBindless.size()) {
            return fallbackBindless[static_cast<size_t>(FallbackTextureKind::ERROR_CHECKER)];
        }
        return fallbackBindless[idx];
    }

    ImageHandle RenderResourceManager::ResolveTextureImage(TextureResHandle handle, FallbackTextureKind fallback) const noexcept
    {
        if (const auto *slot = textures.Find(handle)) {
            if (slot->gpuImage.IsValid() && slot->state == ResidencyState::RESIDENT) {
                return slot->gpuImage;
            }
        }
        return GetFallbackTexture(fallback);
    }

    uint32_t RenderResourceManager::ResolveTextureBindlessIndex(TextureResHandle handle, FallbackTextureKind fallback) const noexcept
    {
        if (const auto *slot = textures.Find(handle)) {
            if (slot->bindless.IsValid() && slot->state == ResidencyState::RESIDENT) {
                return slot->bindless.index;
            }
        }
        const BindlessHandle fb = GetFallbackTextureBindless(fallback);
        return fb.IsValid() ? fb.index : UINT32_MAX;
    }

    ShaderHandle
    RenderResourceManager::ResolveMaterialShader(MaterialInstanceResHandle handle, Name tag, uint16_t vertexMask, bool skinned) const noexcept
    {
        const auto *inst = materialInstances.Find(handle);
        if (!inst) {
            return {};
        }
        const auto *tmpl = materialTemplates.Find(inst->templateHandle);
        if (!tmpl) {
            return {};
        }
        ShaderHandle fallbackTagMatch;
        for (const auto &v : tmpl->variants) {
            if (v.tag == tag) {
                if (v.vertexMask == vertexMask && v.skinned == skinned) {
                    return v.shader;
                }
                if (v.vertexMask == 0u && !v.skinned && !fallbackTagMatch.IsValid()) {
                    fallbackTagMatch = v.shader;
                }
            }
        }
        return fallbackTagMatch.IsValid() ? fallbackTagMatch : tmpl->placeholderShader;
    }

    const MaterialVariantShaderEntry *RenderResourceManager::ResolveMaterialVariant(MaterialInstanceResHandle handle,
                                                                                    Name                      tag,
                                                                                    uint16_t                  vertexMask,
                                                                                    bool                      skinned,
                                                                                    const ShaderVariant      &pipelineValues) const noexcept
    {
        const auto *inst = materialInstances.Find(handle);
        if (!inst || inst->state == ResidencyState::EVICTING) {
            return nullptr;
        }
        const auto *tmpl = materialTemplates.Find(inst->templateHandle);
        if (!tmpl) {
            return nullptr;
        }
        const MaterialVariantShaderEntry *matched = nullptr;
        for (const auto &candidate : tmpl->variants) {
            if (candidate.tag != tag || candidate.skinned != skinned) {
                continue;
            }
            const bool maskOk     = candidate.pipelineAgnostic || !vertexMask || candidate.vertexMask == vertexMask;
            const bool pipelineOk = candidate.pipelineAgnostic || SameVariant(candidate.pipeline, pipelineValues);
            if (maskOk && pipelineOk) {
                if (!matched || (!candidate.pipelineAgnostic && matched->pipelineAgnostic)) {
                    matched = &candidate;
                }
            }
        }
        return matched;
    }

    const TextureResourceSlot *RenderResourceManager::FindTextureReadOnly(TextureResHandle handle) const noexcept
    {
        return textures.Find(handle);
    }

    const MeshResourceSlot *RenderResourceManager::FindMeshReadOnly(MeshResHandle handle) const noexcept
    {
        return meshes.Find(handle);
    }

    const MaterialTemplateSlot *RenderResourceManager::FindMaterialTemplateReadOnly(MaterialTemplateResHandle handle) const noexcept
    {
        return materialTemplates.Find(handle);
    }

    const MaterialInstanceSlot *RenderResourceManager::FindMaterialInstanceReadOnly(MaterialInstanceResHandle handle) const noexcept
    {
        return materialInstances.Find(handle);
    }

    RenderResourceTelemetry RenderResourceManager::GetTelemetry() const noexcept
    {
        RenderResourceTelemetry result   = telemetry;
        result.geometryVertexPages       = geometryPool.VertexPageCount();
        result.geometryIndexPages        = geometryPool.IndexPageCount();
        result.geometryDedicatedBuffers  = geometryPool.DedicatedBufferCount();
        result.geometryPoolCapacityBytes = geometryPool.CapacityBytes();
        result.geometryPoolUsedBytes     = geometryPool.UsedBytes();
        return result;
    }

    uint32_t RenderResourceManager::PendingUploadCount() const noexcept
    {
        return static_cast<uint32_t>(pendingTextureUploads.size() + pendingMeshUploads.size());
    }

    bool RenderResourceManager::HasInflightUploads() const noexcept
    {
        return !inflightUploads.empty() || !pendingTextureUploads.empty() || !pendingMeshUploads.empty() ||
               (fallbackUploadSync.IsValid() && !backend.IsPointCompleted(fallbackUploadSync));
    }

    void RenderResourceManager::Shutdown(bool backendIsIdle) noexcept
    {
        if (shutdownDone) {
            return;
        }
        shutdownDone = true;
        // Gate retire callbacks before tearing down pools so any in-flight retire callback exits first.
        {
            std::lock_guard gateLock(retireGate->mutex);
            retireGate->alive = false;
        }
        if (backendIsIdle && fallbackUploadSync.IsValid() && !backend.IsPointCompleted(fallbackUploadSync)) {
            backend.WaitIdle();
        }

        RetireSet shutdownRetire;
        if (!backendIsIdle) {
            shutdownRetire = backend.CaptureRetireSet();
            if (fallbackUploadSync.IsValid()) {
                bool merged = false;
                for (auto &pt : shutdownRetire.points) {
                    if (pt.timeline == fallbackUploadSync.timeline) {
                        if (fallbackUploadSync.value > pt.value) {
                            pt.value = fallbackUploadSync.value;
                        }
                        merged = true;
                        break;
                    }
                }
                if (!merged) {
                    shutdownRetire.points.push_back(fallbackUploadSync);
                }
            }
        }
        fallbackUploadSync = {};

        const auto retireImage = [&](ImageHandle img, BindlessHandle bh) {
            if (!img.IsValid() && !bh.IsValid()) {
                return;
            }
            if (backendIsIdle) {
                if (bh.IsValid()) {
                    (void)backend.UnregisterBindless(bh);
                }
                if (img.IsValid()) {
                    (void)backend.DestroyImage(img);
                }
            } else {
                ScheduleDestroyImage(img, bh, shutdownRetire);
            }
        };
        const auto retireBuffer = [&](BufferHandle buf, BindlessHandle bh) {
            if (!buf.IsValid() && !bh.IsValid()) {
                return;
            }
            if (backendIsIdle) {
                if (bh.IsValid()) {
                    (void)backend.UnregisterBindless(bh);
                }
                if (buf.IsValid()) {
                    (void)backend.DestroyBuffer(buf);
                }
            } else {
                ScheduleDestroyBuffer(buf, bh, shutdownRetire);
            }
        };
        const auto retireShader = [&](ShaderHandle sh) {
            if (!sh.IsValid()) {
                return;
            }
            if (backendIsIdle) {
                (void)backend.DestroyShader(sh);
            } else {
                ScheduleDestroyShader(sh, shutdownRetire);
            }
        };

        for (auto &ticket : inflightUploads) {
            if (ticket.isTexture && ticket.isHotReloadSwap && ticket.stagedImage.IsValid()) {
                retireImage(ticket.stagedImage, {});
            }
        }
        pendingTextureUploads.clear();
        pendingMeshUploads.clear();
        inflightUploads.clear();

        textures.ForEachAlive([&](TextureResHandle, TextureResourceSlot &slot) {
            retireImage(slot.gpuImage, slot.bindless);
        });
        geometryPool.Shutdown(backendIsIdle);
        materialTemplates.ForEachAlive([&](MaterialTemplateResHandle, MaterialTemplateSlot &slot) {
            if (slot.ownsShaders) {
                retireShader(slot.placeholderShader);
                for (const auto &entry : slot.variants) {
                    retireShader(entry.shader);
                }
            }
        });
        {
            std::lock_guard lock(paramPoolMutex);
            for (auto &page : materialParamPages) {
                if (page.buffer.IsValid()) {
                    retireBuffer(page.buffer, {});
                    page.buffer = {};
                }
            }
            materialParamPages.clear();
        }
        if (samplerCache) {
            samplerCache->Clear(backendIsIdle);
        }
        vertexInputCache.clear();

        for (size_t i = 0; i < fallbacks.size(); ++i) {
            retireImage(fallbacks[i], fallbackBindless[i]);
            fallbacks[i]        = {};
            fallbackBindless[i] = {};
        }
        (void)backend.ReclaimRetired();
        {
            std::lock_guard lock(deferredEraseMutex);
            pendingInstanceErases.clear();
        }
        if (triangleMeshCache) {
            triangleMeshCache->Clear();
        }

        textures.Clear();
        meshes.Clear();
        materialTemplates.Clear();
        materialInstances.Clear();
        telemetry = {};
        stateEvents.clear();
    }

    void RenderResourceManager::SetResourceHost(std::weak_ptr<RenderResourceHost> host) noexcept
    {
        resourceHost = std::move(host);
    }

    void RenderResourceManager::EmitStateEvent(const RenderResourceKey &key, ResidencyState state, uint64_t serial, RendererError error)
    {
        stateEvents.push_back(ResourceStateChanged{key, state, serial, std::move(error)});
    }

    std::vector<ResourceStateChanged> RenderResourceManager::DrainStateEvents()
    {
        std::vector<ResourceStateChanged> out;
        out.swap(stateEvents);
        return out;
    }

    FrameOperationResult RenderResourceManager::UpdateTextureSubRegion(TextureResHandle handle, const TextureSubRegionUpdate &update)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (shutdownDone) {
            return MakeShutdownError();
        }
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid texture handle"};
        }
        auto *slot = textures.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Unknown texture handle"};
        }
        if (!slot->gpuImage.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Texture has no resident GPU image"};
        }
        const auto &desc = slot->desc;
        if (const auto err = ValidateTextureSubRegion(desc, update)) {
            return *err;
        }

        const uint64_t imgAlign = ComputeImageStagingAlignment(desc.format);
        const uint64_t bytes    = update.pixels->size();
        auto           acquired = backend.AcquireUploadStaging(bytes, imgAlign);
        if (const auto *error = std::get_if<FrameError>(&acquired)) {
            return *error;
        }
        const auto staging = std::get<UploadStaging>(acquired);
        std::memcpy(staging.cpuPtr, update.pixels->data(), bytes);

        UploadCommand cmd{};
        cmd.kind             = UploadCommandKind::IMAGE;
        cmd.stagingToken     = staging.token;
        cmd.stagingOffset    = 0u;
        cmd.byteSize         = bytes;
        cmd.dstImage         = slot->gpuImage;
        cmd.mipLevel         = update.mipLevel;
        cmd.arrayLayer       = update.arrayLayer;
        cmd.imageOffset      = update.offset;
        cmd.imageExtent      = update.extent;
        cmd.rowPitch         = update.rowPitch;
        cmd.preserveContents = true;

        auto submitted = backend.SubmitUploads(std::span<const UploadCommand>(&cmd, 1u), QueueClass::GRAPHICS);
        if (const auto *error = std::get_if<FrameError>(&submitted)) {
            (void)backend.ReleaseUploadStaging(staging.token);
            return *error;
        }
        const SyncPoint uploadSync = std::get<SyncPoint>(submitted);
        slot->pendingUploadSync    = uploadSync;
        RecordSlotUse(handle.index, slot->lastUse, uploadSync);
        slot->bindingVersion += 1;
        telemetry.inflightUploadBytes += bytes;

        InflightUploadTicket ticket;
        ticket.syncPoint         = uploadSync;
        ticket.bytes             = bytes;
        ticket.revision          = slot->revision;
        ticket.isTexture         = true;
        ticket.isSubRegionUpdate = true;
        ticket.textureHandle     = handle;
        inflightUploads.push_back(std::move(ticket));

        AdvanceCompletedUploads();
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::SubscribeCpuGeometry(MeshResHandle handle)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mesh handle"};
        }
        auto *slot = meshes.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Unknown mesh handle"};
        }
        ++slot->cpuGeometryRefCount;
        if (!slot->cpuGeometry) {
            if (slot->cpuGeometryLoader) {
                slot->cpuGeometry = slot->cpuGeometryLoader();
            } else {
                for (const auto &pending : pendingMeshUploads) {
                    if (pending.handle == handle && pending.stagedCpuGeometry) {
                        slot->cpuGeometry = pending.stagedCpuGeometry;
                        break;
                    }
                }
            }
        }
        if (slot->cpuGeometry) {
            if (const auto host = resourceHost.lock()) {
                host->PublishCpuGeometry(handle, slot->cpuGeometry);
            }
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::UnsubscribeCpuGeometry(MeshResHandle handle)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mesh handle"};
        }
        auto *slot = meshes.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Unknown mesh handle"};
        }
        if (slot->cpuGeometryRefCount == 0u) {
            return FrameError{FrameErrorCode::INVALID_STATE, "CPU geometry subscriber count is already zero"};
        }
        --slot->cpuGeometryRefCount;
        if (slot->cpuGeometryRefCount == 0u) {
            slot->cpuGeometry.reset();
            slot->cpuVertices.reset();
            slot->cpuIndices.reset();
            if (const auto host = resourceHost.lock()) {
                host->PublishCpuGeometry(handle, nullptr);
            }
        }
        return FrameOperationComplete{};
    }

    std::shared_ptr<const CpuPickableGeometry> RenderResourceManager::GetCpuGeometry(MeshResHandle handle) const
    {
        const auto *slot = meshes.Find(handle);
        return slot ? slot->cpuGeometry : nullptr;
    }

    FrameOperationResult RenderResourceManager::CompileTemplateVariants(const RenderMaterialData                &data,
                                                                        std::vector<MaterialVariantShaderEntry> &outVariants,
                                                                        MaterialSchema                          &outSchema,
                                                                        MaterialRenderState                     &outOpaqueState,
                                                                        MaterialParamBlob                       &outDefaultBlob,
                                                                        std::map<uint32_t, RenderResourceKey>   &outTextureKeys)
    {
        std::vector<MaterialVariantShaderEntry> variants;
        std::vector<ShaderHandle>               createdShaders;
        const auto                              cleanup = [&]() {
            for (const auto sh : createdShaders) {
                if (sh.IsValid()) {
                    (void)backend.DestroyShader(sh);
                }
            }
            createdShaders.clear();
        };

        const auto compileOne = [&](Name tag, const RenderTechniqueData &program, const ShaderVariant &pipeline, bool skinned, bool agnostic,
                                    uint16_t vertexMask) -> std::optional<FrameError> {
            if (program.backend != backend.GetAPI() || !program.vertex || !program.fragment) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material technique program backend or stages are invalid"};
            }
            auto shaderRes = CreateFrameShader(backend, program);
            if (const auto *error = std::get_if<FrameError>(&shaderRes)) {
                return *error;
            }
            const ShaderHandle handle = std::get<ShaderHandle>(shaderRes);
            createdShaders.push_back(handle);
            MaterialVariantShaderEntry entry;
            entry.tag              = tag;
            entry.vertexMask       = vertexMask;
            entry.skinned          = skinned;
            entry.shader           = handle;
            entry.pipeline         = pipeline;
            entry.pipelineAgnostic = agnostic;
            entry.renderState      = MaterialRenderState{program.blend, program.depth, program.cullMode};
            entry.reflection       = backend.GetShaderReflection(handle);
            variants.push_back(std::move(entry));
            return std::nullopt;
        };

        MaterialSchema                 mergedSchema              = data.schema;
        const bool                     buildSchemaFromReflection = (data.schema.set2Layout.layoutFingerprint == 0u);
        std::vector<Name>              seenTags;
        const RenderMaterialTechnique *primaryTech = nullptr;
        for (const auto &tech : data.techniques) {
            if (tech.tag.Empty()) {
                cleanup();
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material technique requires a non-empty tag"};
            }
            if (std::find(seenTags.begin(), seenTags.end(), tech.tag) != seenTags.end()) {
                cleanup();
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material contains duplicate technique tags"};
            }
            seenTags.push_back(tech.tag);
            if (!primaryTech || tech.tag == Name("opaque")) {
                primaryTech = &tech;
            }
            if (!tech.variants.empty()) {
                for (size_t i = 0; i < tech.variants.size(); ++i) {
                    for (size_t j = 0; j < i; ++j) {
                        if (tech.variants[i].pipeline.ToString() == tech.variants[j].pipeline.ToString() &&
                            tech.variants[i].skinned == tech.variants[j].skinned &&
                            tech.variants[i].vertexMask == tech.variants[j].vertexMask) {
                            cleanup();
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material technique contains duplicate variants"};
                        }
                    }
                }
                for (const auto &variant : tech.variants) {
                    if (const auto err = compileOne(tech.tag, variant.program, variant.pipeline, variant.skinned, false, variant.vertexMask)) {
                        cleanup();
                        return *err;
                    }
                }
            } else {
                if (const auto err = compileOne(tech.tag, tech.program, {}, false, true, 0u)) {
                    cleanup();
                    return *err;
                }
            }
            if (buildSchemaFromReflection) {
                const auto    &prog = tech.variants.empty() ? tech.program : tech.variants.front().program;
                MaterialSchema techSchema;
                std::string    schemaErr;
                if (BuildMaterialSchema(prog.reflection, prog.variantSchema, techSchema, schemaErr)) {
                    (void)MergeMaterialSchemas(techSchema, mergedSchema, schemaErr);
                }
            }
        }

        MaterialRenderState opaqueState;
        if (primaryTech) {
            const auto &prog = primaryTech->variants.empty() ? primaryTech->program : primaryTech->variants.front().program;
            opaqueState      = MaterialRenderState{prog.blend, prog.depth, prog.cullMode};
        }

        MaterialOverrideInput                 defaults;
        std::map<uint32_t, RenderResourceKey> textureKeys;
        const auto                            collectParams = [&](const RenderMaterialTechnique &tech) -> std::optional<FrameError> {
            const auto &prog       = tech.variants.empty() ? tech.program : tech.variants.front().program;
            const auto  remapAlias = [&](Name name) -> Name {
                for (const auto &alias : prog.parameterAliases) {
                    if (alias.alias == name.GetStr()) {
                        return Name(alias.target.c_str());
                    }
                }
                return name;
            };
            for (const auto &val : tech.parameters.values) {
                const Name targetName = remapAlias(val.name);
                if (mergedSchema.set2Layout.FindField(targetName)) {
                    defaults.fields.emplace_back(targetName, val.value);
                }
            }
            for (const auto &img : tech.parameters.images) {
                const Name targetName = remapAlias(img.name);
                if (const auto *slotDesc = mergedSchema.set2Layout.FindTexture(targetName)) {
                    textureKeys[slotDesc->binding] = img.resource;
                    defaults.textures.emplace_back(targetName, FindTextureHandleByKey(img.resource));
                }
            }
            for (const auto &smp : tech.parameters.samplers) {
                const Name targetName = remapAlias(smp.name);
                if (mergedSchema.set2Layout.FindSampler(targetName)) {
                    auto created = samplerCache->Acquire(backend, smp.descriptor);
                    if (const auto *error = std::get_if<FrameError>(&created)) {
                        return *error;
                    }
                    defaults.samplers.emplace_back(targetName, std::get<SamplerHandle>(created));
                }
            }
            return std::nullopt;
        };

        if (primaryTech) {
            if (const auto err = collectParams(*primaryTech)) {
                cleanup();
                return *err;
            }
        }

        auto packed = MaterialBinder::PackDefaultBlob(
            mergedSchema.set2Layout, defaults,
            [this](TextureResHandle tex) { return ResolveTextureBindlessIndex(tex, FallbackTextureKind::WHITE); });
        if (const auto *error = std::get_if<FrameError>(&packed)) {
            cleanup();
            return *error;
        }

        outVariants    = std::move(variants);
        outSchema      = std::move(mergedSchema);
        outOpaqueState = opaqueState;
        outDefaultBlob = std::move(std::get<MaterialParamBlob>(packed));
        outTextureKeys = std::move(textureKeys);
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::MergeMissingTemplateVariants(MaterialTemplateSlot &tpl, const RenderMaterialData &data)
    {
        std::vector<MaterialVariantShaderEntry> staged;
        const auto                              cleanup = [&]() {
            for (const auto &entry : staged) {
                if (entry.shader.IsValid()) {
                    (void)backend.DestroyShader(entry.shader);
                }
            }
            staged.clear();
        };
        for (const auto &tech : data.techniques) {
            if (tech.tag.Empty()) {
                cleanup();
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material technique requires a non-empty tag"};
            }
            const auto addIfMissing = [&](const RenderTechniqueData &program, const ShaderVariant &pipeline, bool skinned, bool agnostic,
                                          uint16_t vertexMask) -> std::optional<FrameError> {
                const auto matches = [&](const MaterialVariantShaderEntry &existing) {
                    return existing.tag == tech.tag && existing.skinned == skinned && existing.vertexMask == vertexMask &&
                           existing.pipelineAgnostic == agnostic && SameVariant(existing.pipeline, pipeline);
                };
                if (std::ranges::any_of(tpl.variants, matches) || std::ranges::any_of(staged, matches)) {
                    return std::nullopt;
                }
                if (program.backend != backend.GetAPI() || !program.vertex || !program.fragment) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material technique program backend or stages are invalid"};
                }
                auto shaderRes = CreateFrameShader(backend, program);
                if (const auto *error = std::get_if<FrameError>(&shaderRes)) {
                    return *error;
                }
                const ShaderHandle         handle = std::get<ShaderHandle>(shaderRes);
                MaterialVariantShaderEntry entry;
                entry.tag              = tech.tag;
                entry.vertexMask       = vertexMask;
                entry.skinned          = skinned;
                entry.shader           = handle;
                entry.pipeline         = pipeline;
                entry.pipelineAgnostic = agnostic;
                entry.renderState      = MaterialRenderState{program.blend, program.depth, program.cullMode};
                entry.reflection       = backend.GetShaderReflection(handle);
                staged.push_back(std::move(entry));
                return std::nullopt;
            };
            if (!tech.variants.empty()) {
                for (const auto &v : tech.variants) {
                    if (const auto err = addIfMissing(v.program, v.pipeline, v.skinned, false, v.vertexMask)) {
                        cleanup();
                        return *err;
                    }
                }
            } else {
                if (const auto err = addIfMissing(tech.program, {}, false, true, 0u)) {
                    cleanup();
                    return *err;
                }
            }
        }
        tpl.variants.reserve(tpl.variants.size() + staged.size());
        for (auto &entry : staged) {
            tpl.variants.push_back(std::move(entry));
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::BuildInstanceBlobFromData(const MaterialTemplateSlot            &tpl,
                                                                          const RenderMaterialData              &data,
                                                                          MaterialParamBlob                     &outBlob,
                                                                          SceneSurfaceFacts                     &outFacts,
                                                                          std::map<uint32_t, RenderResourceKey> &outTextureKeys)
    {
        const RenderMaterialTechnique *primaryTech = nullptr;
        for (const auto &tech : data.techniques) {
            if (!primaryTech || tech.tag == Name("opaque")) {
                primaryTech = &tech;
            }
        }
        MaterialOverrideInput                 overrides;
        std::map<uint32_t, RenderResourceKey> textureKeys = tpl.defaultTextureKeyBindings;
        if (primaryTech) {
            const auto &prog       = primaryTech->variants.empty() ? primaryTech->program : primaryTech->variants.front().program;
            const auto  remapAlias = [&](Name name) -> Name {
                for (const auto &alias : prog.parameterAliases) {
                    if (alias.alias == name.GetStr()) {
                        return Name(alias.target.c_str());
                    }
                }
                return name;
            };
            for (const auto &val : primaryTech->parameters.values) {
                const Name targetName = remapAlias(val.name);
                if (tpl.schema.set2Layout.FindField(targetName)) {
                    overrides.fields.emplace_back(targetName, val.value);
                }
            }
            for (const auto &img : primaryTech->parameters.images) {
                const Name targetName = remapAlias(img.name);
                if (const auto *slotDesc = tpl.schema.set2Layout.FindTexture(targetName)) {
                    textureKeys[slotDesc->binding] = img.resource;
                    overrides.textures.emplace_back(targetName, FindTextureHandleByKey(img.resource));
                }
            }
            for (const auto &smp : primaryTech->parameters.samplers) {
                const Name targetName = remapAlias(smp.name);
                if (tpl.schema.set2Layout.FindSampler(targetName)) {
                    auto created = samplerCache->Acquire(backend, smp.descriptor);
                    if (const auto *error = std::get_if<FrameError>(&created)) {
                        return *error;
                    }
                    overrides.samplers.emplace_back(targetName, std::get<SamplerHandle>(created));
                }
            }
        }
        auto packed = MaterialBinder::PackInstance(
            tpl.schema, tpl.defaultBlob, overrides, tpl.opaqueRenderState,
            [this](TextureResHandle tex) { return ResolveTextureBindlessIndex(tex, FallbackTextureKind::WHITE); });
        if (const auto *error = std::get_if<FrameError>(&packed)) {
            return *error;
        }
        auto &bound    = std::get<MaterialBindOutput>(packed);
        outBlob        = std::move(bound.blob);
        outFacts       = bound.surfaceFacts;
        outTextureKeys = std::move(textureKeys);
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::ApplyResourceOps(std::span<const ResourceOp> ops)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (shutdownDone) {
            return MakeShutdownError();
        }
        DrainPendingInstanceErases();
        if (ops.empty()) {
            return FrameOperationComplete{};
        }

        std::unordered_set<uint64_t> batchSubscribedMeshes;
        for (const auto &op : ops) {
            if (op.kind == ResourceOpKind::SUBSCRIBE_CPU_GEOMETRY && op.mesh.IsValid()) {
                batchSubscribedMeshes.insert(PackMeshHandleKey(op.mesh));
            }
        }

        bool                      queuedUploads = false;
        const auto                hostLocked    = resourceHost.lock();
        std::optional<FrameError> firstError;
        // Isolate non-fatal op failures so subsequent valid ops in the same batch still execute.
        const auto recordError = [&](FrameError err) -> bool {
            if (IsDeviceLostError(err)) {
                firstError = std::move(err);
                return true;
            }
            if (!firstError) {
                firstError = std::move(err);
            }
            return false;
        };

        for (const auto &op : ops) {
            switch (op.kind) {
            case ResourceOpKind::CREATE_MESH: {
                if (!op.mesh.IsValid() || !op.meshData || !op.meshData->IsValid()) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MESH requires a valid handle and MeshGeometryData"})) {
                        return *firstError;
                    }
                    break;
                }
                if (meshes.Find(op.mesh) != nullptr) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MESH handle conflict"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t rev        = op.revision ? op.revision : 1u;
                const auto     makeLoader = [&]() -> std::function<std::shared_ptr<const CpuPickableGeometry>()> {
                    if (op.cpuGeometryLoader) {
                        return op.cpuGeometryLoader;
                    }
                    auto compact = ExtractCpuPickableGeometry(*op.meshData);
                    if (!compact) {
                        return {};
                    }
                    return [value = *compact]() -> std::shared_ptr<const CpuPickableGeometry> {
                        return std::make_shared<CpuPickableGeometry>(value);
                    };
                };

                MeshResourceSlot entry;
                entry.assetKey           = op.assetKey;
                entry.revision           = rev;
                entry.nextQueuedRevision = rev;
                entry.usageVariant       = op.usageVariant;
                entry.state              = ResidencyState::UPLOADING;
                entry.cpuGeometryLoader  = makeLoader();
                auto *slot               = meshes.InsertAt(op.mesh, std::move(entry));
                if (!slot) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MESH handle conflict"})) {
                        return *firstError;
                    }
                    break;
                }

                const bool wantsCpu = slot->cpuGeometryRefCount > 0u || batchSubscribedMeshes.contains(PackMeshHandleKey(op.mesh)) ||
                                      (hostLocked && hostLocked->GetCpuGeometrySubscriberCount(op.mesh) > 0u);
                std::shared_ptr<const CpuPickableGeometry> extractedCpu;
                if (wantsCpu) {
                    extractedCpu      = ExtractCpuPickableGeometry(*op.meshData);
                    slot->cpuGeometry = extractedCpu;
                    if (hostLocked && extractedCpu) {
                        hostLocked->PublishCpuGeometry(op.mesh, extractedCpu);
                    }
                }

                PendingMeshUpload pending;
                pending.handle            = op.mesh;
                pending.revision          = rev;
                pending.isHotReload       = false;
                pending.decoded           = BuildDecodedMeshData(*op.meshData);
                pending.renderMeshData    = op.meshData->ToRenderMeshData();
                pending.lodDistances      = ResolveLodDistances(*op.meshData, op.meshLodDistances);
                pending.stagedCpuGeometry = std::move(extractedCpu);
                pending.cpuBytes          = EstimateMeshBytes(pending.decoded);
                telemetry.cpuDecodeBytes += pending.cpuBytes;
                pendingMeshUploads.push_back(std::move(pending));
                queuedUploads = true;
                break;
            }
            case ResourceOpKind::UPDATE_MESH:
            case ResourceOpKind::HOT_RELOAD_MESH: {
                if (!op.mesh.IsValid() || !op.meshData || !op.meshData->IsValid()) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh update requires a valid handle and MeshGeometryData"})) {
                        return *firstError;
                    }
                    break;
                }
                auto *slot = meshes.Find(op.mesh);
                if (!slot) {
                    if (recordError(FrameError{FrameErrorCode::STALE_LEASE, "Mesh update targets an unknown handle"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t nextRev = AllocateNextRevision(*slot, op.revision);
                std::function<std::shared_ptr<const CpuPickableGeometry>()> stagedLoader;
                if (op.cpuGeometryLoader) {
                    stagedLoader = op.cpuGeometryLoader;
                } else if (auto compact = ExtractCpuPickableGeometry(*op.meshData)) {
                    stagedLoader = [value = *compact]() -> std::shared_ptr<const CpuPickableGeometry> {
                        return std::make_shared<CpuPickableGeometry>(value);
                    };
                }
                const bool wantsCpu = slot->cpuGeometryRefCount > 0u || batchSubscribedMeshes.contains(PackMeshHandleKey(op.mesh)) ||
                                      (hostLocked && hostLocked->GetCpuGeometrySubscriberCount(op.mesh) > 0u);
                std::shared_ptr<const CpuPickableGeometry> extractedCpu;
                if (wantsCpu) {
                    extractedCpu = ExtractCpuPickableGeometry(*op.meshData);
                }

                // Stage CPU geometry/loader alongside GPU upload; publish only when the GPU swap succeeds.
                PendingMeshUpload pending;
                pending.handle                  = op.mesh;
                pending.revision                = nextRev;
                pending.isHotReload             = true;
                pending.decoded                 = BuildDecodedMeshData(*op.meshData);
                pending.renderMeshData          = op.meshData->ToRenderMeshData();
                pending.lodDistances            = ResolveLodDistances(*op.meshData, op.meshLodDistances);
                pending.hasStagedCpuUpdate      = true;
                pending.stagedCpuGeometryLoader = std::move(stagedLoader);
                pending.stagedCpuGeometry       = std::move(extractedCpu);
                pending.cpuBytes                = EstimateMeshBytes(pending.decoded);
                telemetry.cpuDecodeBytes += pending.cpuBytes;
                pendingMeshUploads.push_back(std::move(pending));
                queuedUploads = true;
                break;
            }
            case ResourceOpKind::RELEASE_MESH: {
                if (meshes.Find(op.mesh) != nullptr) {
                    if (const auto res = DestroyMesh(op.mesh); std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                    }
                } else if (hostLocked) {
                    hostLocked->NotifyMeshRetired(op.mesh);
                }
                break;
            }
            case ResourceOpKind::SUBSCRIBE_CPU_GEOMETRY: {
                if (const auto res = SubscribeCpuGeometry(op.mesh); std::holds_alternative<FrameError>(res)) {
                    if (recordError(std::get<FrameError>(res))) {
                        return *firstError;
                    }
                }
                break;
            }
            case ResourceOpKind::UNSUBSCRIBE_CPU_GEOMETRY: {
                if (meshes.Find(op.mesh) != nullptr) {
                    if (const auto res = UnsubscribeCpuGeometry(op.mesh); std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                    }
                }
                break;
            }
            case ResourceOpKind::CREATE_TEXTURE: {
                if (!op.texture.IsValid() || !op.textureData) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_TEXTURE requires a valid handle and texture data"})) {
                        return *firstError;
                    }
                    break;
                }
                if (textures.Find(op.texture) != nullptr) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_TEXTURE handle conflict"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t      rev = op.revision ? op.revision : 1u;
                TextureResourceSlot entry;
                entry.assetKey           = op.assetKey;
                entry.revision           = rev;
                entry.nextQueuedRevision = rev;
                entry.usageVariant       = op.usageVariant;
                entry.desc               = op.textureData->desc;
                entry.state              = ResidencyState::UPLOADING;
                auto *slot               = textures.InsertAt(op.texture, std::move(entry));
                if (!slot) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_TEXTURE handle conflict"})) {
                        return *firstError;
                    }
                    break;
                }

                DecodedTextureData decoded = *op.textureData;
                decoded.desc.usage |= ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
                if (decoded.mips.empty()) {
                    if (const auto res = CreateEmptyTextureImage(op.texture, *slot, decoded, rev, false); std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                    }
                    break;
                }
                slot->desc = op.textureData->desc;
                std::sort(decoded.mips.begin(), decoded.mips.end(), [](const DecodedImageMip &a, const DecodedImageMip &b) {
                    return a.mipLevel != b.mipLevel ? (a.mipLevel < b.mipLevel) : (a.arrayLayer < b.arrayLayer);
                });
                const uint64_t cpuBytes = EstimateTextureBytes(decoded);
                telemetry.cpuDecodeBytes += cpuBytes;
                PendingTextureUpload pending;
                pending.handle      = op.texture;
                pending.revision    = rev;
                pending.isHotReload = false;
                pending.decoded     = std::move(decoded);
                pending.cpuBytes    = cpuBytes;
                pendingTextureUploads.push_back(std::move(pending));
                queuedUploads = true;
                break;
            }
            case ResourceOpKind::UPDATE_TEXTURE_SUBREGION: {
                if (queuedUploads) {
                    if (const auto res = ProcessPendingUploads(); std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                    }
                    AdvanceCompletedUploads();
                    queuedUploads = false;
                }
                if (const auto res = UpdateTextureSubRegion(op.texture, op.subRegionUpdate); std::holds_alternative<FrameError>(res)) {
                    if (recordError(std::get<FrameError>(res))) {
                        return *firstError;
                    }
                }
                break;
            }
            case ResourceOpKind::HOT_RELOAD_TEXTURE: {
                if (!op.texture.IsValid() || !op.textureData) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "HOT_RELOAD_TEXTURE requires valid handle and data"})) {
                        return *firstError;
                    }
                    break;
                }
                auto *slot = textures.Find(op.texture);
                if (!slot) {
                    if (recordError(FrameError{FrameErrorCode::STALE_LEASE, "HOT_RELOAD_TEXTURE targets an unknown handle"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t     nextRev = AllocateNextRevision(*slot, op.revision);
                DecodedTextureData decoded = *op.textureData;
                decoded.desc.usage |= ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
                if (decoded.mips.empty()) {
                    if (const auto res = CreateEmptyTextureImage(op.texture, *slot, decoded, nextRev, true);
                        std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                    }
                    break;
                }
                std::sort(decoded.mips.begin(), decoded.mips.end(), [](const DecodedImageMip &a, const DecodedImageMip &b) {
                    return a.mipLevel != b.mipLevel ? (a.mipLevel < b.mipLevel) : (a.arrayLayer < b.arrayLayer);
                });
                const uint64_t cpuBytes = EstimateTextureBytes(decoded);
                telemetry.cpuDecodeBytes += cpuBytes;
                PendingTextureUpload pending;
                pending.handle      = op.texture;
                pending.revision    = nextRev;
                pending.isHotReload = true;
                pending.decoded     = std::move(decoded);
                pending.cpuBytes    = cpuBytes;
                pendingTextureUploads.push_back(std::move(pending));
                queuedUploads = true;
                break;
            }
            case ResourceOpKind::RELEASE_TEXTURE: {
                if (textures.Find(op.texture) != nullptr) {
                    if (const auto res = DestroyTexture(op.texture); std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                    }
                } else if (hostLocked) {
                    hostLocked->NotifyTextureRetired(op.texture);
                }
                break;
            }
            case ResourceOpKind::CREATE_MATERIAL_TEMPLATE: {
                if (!op.materialTemplate.IsValid()) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MATERIAL_TEMPLATE requires a valid handle"})) {
                        return *firstError;
                    }
                    break;
                }
                if (materialTemplates.Find(op.materialTemplate) != nullptr) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MATERIAL_TEMPLATE handle conflict"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t       rev = op.revision ? op.revision : 1u;
                MaterialTemplateSlot entry;
                entry.assetKey           = op.assetKey;
                entry.revision           = rev;
                entry.nextQueuedRevision = rev;
                entry.usageVariant       = op.usageVariant;
                entry.ownsShaders        = true;
                entry.state              = ResidencyState::RESIDENT;
                entry.materialData       = op.materialData;
                if (op.materialData) {
                    if (const auto res = CompileTemplateVariants(*op.materialData, entry.variants, entry.schema, entry.opaqueRenderState,
                                                                 entry.defaultBlob, entry.defaultTextureKeyBindings);
                        std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                        break;
                    }
                    entry.hasSchemaLayout = true;
                }
                std::vector<ShaderHandle> compiledShaders;
                compiledShaders.reserve(entry.variants.size() + 1u);
                for (const auto &v : entry.variants) {
                    if (v.shader.IsValid()) {
                        compiledShaders.push_back(v.shader);
                    }
                }
                if (entry.placeholderShader.IsValid()) {
                    compiledShaders.push_back(entry.placeholderShader);
                }
                if (!materialTemplates.InsertAt(op.materialTemplate, std::move(entry))) {
                    for (const auto sh : compiledShaders) {
                        (void)backend.DestroyShader(sh);
                    }
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MATERIAL_TEMPLATE handle conflict"})) {
                        return *firstError;
                    }
                    break;
                }
                ++telemetry.residentTemplates;
                if (op.assetKey) {
                    EmitStateEvent({op.assetKey, rev, op.usageVariant}, ResidencyState::RESIDENT, 0u);
                }
                break;
            }
            case ResourceOpKind::HOT_RELOAD_MATERIAL_TEMPLATE: {
                auto *slot = materialTemplates.Find(op.materialTemplate);
                if (!slot) {
                    if (recordError(FrameError{FrameErrorCode::STALE_LEASE, "HOT_RELOAD_MATERIAL_TEMPLATE targets an unknown handle"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t  nextRev   = AllocateNextRevision(*slot, op.revision);
                const RetireSet retireSet = CaptureSlotRetireSet(op.materialTemplate.index, slot->lastUse);
                if (op.materialData) {
                    std::vector<MaterialVariantShaderEntry> newVariants;
                    MaterialSchema                          newSchema;
                    MaterialRenderState                     newOpaqueState;
                    MaterialParamBlob                       newDefaultBlob;
                    std::map<uint32_t, RenderResourceKey>   texKeys;
                    if (const auto res = CompileTemplateVariants(*op.materialData, newVariants, newSchema, newOpaqueState, newDefaultBlob, texKeys);
                        std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                        break;
                    }
                    if (slot->ownsShaders) {
                        for (const auto &v : slot->variants) {
                            ScheduleDestroyShader(v.shader, retireSet);
                        }
                    }
                    slot->variants                  = std::move(newVariants);
                    slot->schema                    = std::move(newSchema);
                    slot->hasSchemaLayout           = true;
                    slot->opaqueRenderState         = newOpaqueState;
                    slot->defaultBlob               = std::move(newDefaultBlob);
                    slot->defaultTextureKeyBindings = std::move(texKeys);
                    slot->materialData              = op.materialData;
                }
                slot->revision = nextRev;
                slot->bindingVersion += 1;
                ++telemetry.hotReloadCount;

                // Re-sync instances sharing this template transactionally before advancing bindingVersion.
                std::optional<FrameError> instanceSyncError;
                bool                      instanceDeviceLost = false;
                materialInstances.ForEachAlive([&](MaterialInstanceResHandle instHandle, MaterialInstanceSlot &inst) {
                    if (instanceDeviceLost || inst.state == ResidencyState::EVICTING || inst.templateHandle != op.materialTemplate) {
                        return;
                    }
                    MaterialParamBlob                         candidateParams  = inst.params;
                    SceneSurfaceFacts                         candidateFacts   = inst.surfaceFacts;
                    std::map<uint32_t, RenderResourceKey>     candidateTexKeys = inst.textureKeyBindings;
                    std::shared_ptr<const RenderMaterialData> candidateMatData = inst.materialData;
                    if (inst.materialData && inst.materialData != slot->materialData && inst.assetKey != slot->assetKey) {
                        std::map<uint32_t, RenderResourceKey> instTexKeys;
                        if (std::holds_alternative<FrameOperationComplete>(
                                BuildInstanceBlobFromData(*slot, *inst.materialData, candidateParams, candidateFacts, instTexKeys))) {
                            candidateTexKeys = std::move(instTexKeys);
                        }
                    } else {
                        candidateParams  = slot->defaultBlob;
                        candidateTexKeys = slot->defaultTextureKeyBindings;
                        candidateMatData = slot->materialData;
                        candidateFacts   = MaterialBinder::ExtractSurfaceFacts(slot->schema.set2Layout, candidateParams, slot->opaqueRenderState,
                                                                               inst.surfaceFacts.revision + 1u);
                    }
                    for (const auto &[pName, val] : inst.scalarOverrides) {
                        (void)MaterialBinder::PatchScalarOverride(slot->schema.set2Layout, candidateParams, pName, val);
                    }
                    for (const auto &[pName, texH] : inst.textureOverrides) {
                        const auto               *td = slot->schema.set2Layout.FindTexture(pName);
                        const FallbackTextureKind fb = td ? td->fallback : FallbackTextureKind::WHITE;
                        (void)MaterialBinder::PatchTextureOverride(slot->schema.set2Layout, candidateParams, pName, texH,
                                                                   ResolveTextureBindlessIndex(texH, fb));
                        if (td != nullptr) {
                            if (const auto *texSlot = textures.Find(texH); texSlot && texSlot->assetKey) {
                                candidateTexKeys[td->binding] = RenderResourceKey{texSlot->assetKey, texSlot->revision, texSlot->usageVariant};
                            } else if (const auto prevIt = inst.textureKeyBindings.find(td->binding); prevIt != inst.textureKeyBindings.end()) {
                                candidateTexKeys[td->binding] = prevIt->second;
                            } else {
                                candidateTexKeys.erase(td->binding);
                            }
                        }
                    }
                    candidateFacts = MaterialBinder::ExtractSurfaceFacts(slot->schema.set2Layout, candidateParams, slot->opaqueRenderState,
                                                                         inst.surfaceFacts.revision + 1u);
                    const auto syncRes = SyncCandidateParamSlice(instHandle, inst, candidateParams.uniformBytes);
                    if (const auto *error = std::get_if<FrameError>(&syncRes)) {
                        LOG_E("AuroraResource", "HOT_RELOAD_MATERIAL_TEMPLATE instance sync failed: %s", error->message.c_str());
                        if (IsDeviceLostError(*error)) {
                            instanceSyncError  = *error;
                            instanceDeviceLost = true;
                        } else if (!instanceSyncError) {
                            instanceSyncError = *error;
                        }
                        return;
                    }
                    inst.params             = std::move(candidateParams);
                    inst.textureKeyBindings = std::move(candidateTexKeys);
                    inst.materialData       = std::move(candidateMatData);
                    inst.surfaceFacts       = candidateFacts;
                    inst.bindingVersion += 1;
                });
                if (instanceSyncError) {
                    if (recordError(std::move(*instanceSyncError))) {
                        return *firstError;
                    }
                }

                if (slot->assetKey) {
                    EmitStateEvent({slot->assetKey, nextRev, slot->usageVariant}, ResidencyState::RESIDENT, 0u);
                }
                break;
            }
            case ResourceOpKind::RELEASE_MATERIAL_TEMPLATE: {
                if (materialTemplates.Find(op.materialTemplate) != nullptr) {
                    if (const auto res = DestroyMaterialTemplate(op.materialTemplate); std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                    }
                } else if (hostLocked) {
                    hostLocked->NotifyMaterialTemplateRetired(op.materialTemplate);
                }
                break;
            }
            case ResourceOpKind::CREATE_MATERIAL_INSTANCE: {
                if (!op.materialInstance.IsValid()) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MATERIAL_INSTANCE requires a valid handle"})) {
                        return *firstError;
                    }
                    break;
                }
                if (materialInstances.Find(op.materialInstance) != nullptr) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MATERIAL_INSTANCE handle conflict"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t       rev = op.revision ? op.revision : 1u;
                MaterialInstanceSlot entry;
                entry.assetKey           = op.assetKey;
                entry.revision           = rev;
                entry.nextQueuedRevision = rev;
                entry.usageVariant       = op.usageVariant;
                entry.templateHandle     = op.materialTemplate;
                entry.state              = ResidencyState::RESIDENT;
                entry.materialData       = op.materialData;

                auto                   *tpl = materialTemplates.Find(op.materialTemplate);
                const RenderResourceKey key{op.assetKey, rev, op.usageVariant};
                if (tpl && op.materialData) {
                    if (tpl->variants.empty()) {
                        std::map<uint32_t, RenderResourceKey> tplTexKeys;
                        if (const auto res = CompileTemplateVariants(*op.materialData, tpl->variants, tpl->schema, tpl->opaqueRenderState,
                                                                     tpl->defaultBlob, tplTexKeys);
                            std::holds_alternative<FrameError>(res)) {
                            if (recordError(std::get<FrameError>(res))) {
                                return *firstError;
                            }
                            break;
                        }
                        tpl->defaultTextureKeyBindings = std::move(tplTexKeys);
                        tpl->materialData              = op.materialData;
                        tpl->hasSchemaLayout           = true;
                    } else if (const auto mergeRes = MergeMissingTemplateVariants(*tpl, *op.materialData);
                               std::holds_alternative<FrameError>(mergeRes)) {
                        if (recordError(std::get<FrameError>(mergeRes))) {
                            return *firstError;
                        }
                        break;
                    }
                    if (const auto packRes =
                            BuildInstanceBlobFromData(*tpl, *op.materialData, entry.params, entry.surfaceFacts, entry.textureKeyBindings);
                        std::holds_alternative<FrameError>(packRes)) {
                        if (recordError(std::get<FrameError>(packRes))) {
                            return *firstError;
                        }
                        break;
                    }
                } else if (op.paramBlob) {
                    entry.params             = *op.paramBlob;
                    entry.params.contentHash = MaterialBinder::ComputeContentHash(entry.params);
                    if (tpl) {
                        entry.surfaceFacts = MaterialBinder::ExtractSurfaceFacts(tpl->schema.set2Layout, entry.params, tpl->opaqueRenderState, rev);
                    }
                } else if (tpl) {
                    entry.params             = tpl->defaultBlob;
                    entry.textureKeyBindings = tpl->defaultTextureKeyBindings;
                    entry.surfaceFacts       = MaterialBinder::ExtractSurfaceFacts(tpl->schema.set2Layout, entry.params, tpl->opaqueRenderState, rev);
                }

                if (const auto syncRes = SyncCandidateParamSlice(op.materialInstance, entry, entry.params.uniformBytes);
                    std::holds_alternative<FrameError>(syncRes)) {
                    if (recordError(std::get<FrameError>(syncRes))) {
                        return *firstError;
                    }
                    break;
                }
                const MaterialParamSlice allocatedSlice = entry.paramSlice;
                if (!materialInstances.InsertAt(op.materialInstance, std::move(entry))) {
                    if (allocatedSlice.IsValid()) {
                        ReturnMaterialParamSliceNow(allocatedSlice);
                    }
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MATERIAL_INSTANCE handle conflict"})) {
                        return *firstError;
                    }
                    break;
                }
                ++telemetry.residentInstances;
                const bool isDefaultTemplateInstance = tpl && tpl->assetKey == key.product && tpl->usageVariant == key.usageVariant;
                if (tpl && isDefaultTemplateInstance && !tpl->defaultInstanceHandle.IsValid()) {
                    tpl->defaultInstanceHandle = op.materialInstance;
                }
                if (op.assetKey && !isDefaultTemplateInstance) {
                    EmitStateEvent(key, ResidencyState::RESIDENT, 0u);
                }
                break;
            }
            case ResourceOpKind::UPDATE_MATERIAL_OVERRIDE: {
                if (const auto res = UpdateMaterialInstanceOverride(op.materialInstance, op.overrideName, op.overrideValue, op.overrideTexture);
                    std::holds_alternative<FrameError>(res)) {
                    if (recordError(std::get<FrameError>(res))) {
                        return *firstError;
                    }
                }
                break;
            }
            case ResourceOpKind::RESET_MATERIAL_OVERRIDE: {
                if (const auto res = ResetMaterialInstanceOverride(op.materialInstance, op.overrideName);
                    std::holds_alternative<FrameError>(res)) {
                    if (recordError(std::get<FrameError>(res))) {
                        return *firstError;
                    }
                }
                break;
            }
            case ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE: {
                auto *slot = materialInstances.Find(op.materialInstance);
                if (!slot || slot->state == ResidencyState::EVICTING) {
                    if (recordError(FrameError{FrameErrorCode::STALE_LEASE, "HOT_RELOAD_MATERIAL_INSTANCE targets an unknown handle"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t                            nextRev    = AllocateNextRevision(*slot, op.revision);
                const RenderResourceKey                   key{slot->assetKey, nextRev, slot->usageVariant};
                auto                                     *tpl        = materialTemplates.Find(slot->templateHandle);
                MaterialParamBlob                         newParams  = slot->params;
                SceneSurfaceFacts                         newFacts   = slot->surfaceFacts;
                std::map<uint32_t, RenderResourceKey>     newTexKeys = slot->textureKeyBindings;
                std::shared_ptr<const RenderMaterialData> newMatData = slot->materialData;
                if (tpl && op.materialData) {
                    if (tpl->variants.empty()) {
                        std::map<uint32_t, RenderResourceKey> tplTexKeys;
                        if (const auto res = CompileTemplateVariants(*op.materialData, tpl->variants, tpl->schema, tpl->opaqueRenderState,
                                                                     tpl->defaultBlob, tplTexKeys);
                            std::holds_alternative<FrameError>(res)) {
                            if (recordError(std::get<FrameError>(res))) {
                                return *firstError;
                            }
                            break;
                        }
                        tpl->defaultTextureKeyBindings = std::move(tplTexKeys);
                        tpl->materialData              = op.materialData;
                        tpl->hasSchemaLayout           = true;
                    } else if (const auto mergeRes = MergeMissingTemplateVariants(*tpl, *op.materialData);
                               std::holds_alternative<FrameError>(mergeRes)) {
                        if (recordError(std::get<FrameError>(mergeRes))) {
                            return *firstError;
                        }
                        break;
                    }
                    newMatData = op.materialData;
                    if (const auto packRes = BuildInstanceBlobFromData(*tpl, *op.materialData, newParams, newFacts, newTexKeys);
                        std::holds_alternative<FrameError>(packRes)) {
                        if (recordError(std::get<FrameError>(packRes))) {
                            return *firstError;
                        }
                        break;
                    }
                } else if (op.paramBlob) {
                    newParams             = *op.paramBlob;
                    newParams.contentHash = MaterialBinder::ComputeContentHash(newParams);
                    newTexKeys.clear();
                } else if (tpl) {
                    newParams  = tpl->defaultBlob;
                    newMatData = tpl->materialData;
                    newTexKeys = tpl->defaultTextureKeyBindings;
                }
                if (tpl) {
                    newFacts = MaterialBinder::ExtractSurfaceFacts(tpl->schema.set2Layout, newParams, tpl->opaqueRenderState, nextRev);
                }
                if (const auto syncRes = SyncCandidateParamSlice(op.materialInstance, *slot, newParams.uniformBytes);
                    std::holds_alternative<FrameError>(syncRes)) {
                    LOG_E("AuroraResource", "HOT_RELOAD_MATERIAL_INSTANCE GPU sync failed: %s", std::get<FrameError>(syncRes).message.c_str());
                    if (recordError(std::get<FrameError>(syncRes))) {
                        return *firstError;
                    }
                    break;
                }
                // Clear stale overrides only after GPU sync succeeds so failed hot-reloads preserve prior state.
                slot->scalarOverrides.clear();
                slot->textureOverrides.clear();
                slot->params             = std::move(newParams);
                slot->textureKeyBindings = std::move(newTexKeys);
                slot->materialData       = std::move(newMatData);
                slot->surfaceFacts       = newFacts;
                slot->revision           = nextRev;
                slot->bindingVersion += 1;
                ++telemetry.hotReloadCount;
                const bool isDefaultTemplateInstance = tpl && tpl->assetKey == key.product && tpl->usageVariant == key.usageVariant;
                if (slot->assetKey && !isDefaultTemplateInstance) {
                    EmitStateEvent(key, ResidencyState::RESIDENT, 0u);
                }
                break;
            }
            case ResourceOpKind::RELEASE_MATERIAL_INSTANCE: {
                if (auto *slot = materialInstances.Find(op.materialInstance); slot && slot->state != ResidencyState::EVICTING) {
                    if (const auto res = DestroyMaterialInstance(op.materialInstance); std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                    }
                } else if (hostLocked) {
                    hostLocked->NotifyMaterialInstanceRetired(op.materialInstance);
                }
                break;
            }
            default:
                if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unsupported ResourceOpKind"})) {
                    return *firstError;
                }
                break;
            }
        }

        if (queuedUploads) {
            if (const auto res = ProcessPendingUploads(); std::holds_alternative<FrameError>(res)) {
                const auto &err = std::get<FrameError>(res);
                if (IsDeviceLostError(err) || !firstError) {
                    firstError = err;
                }
            } else {
                AdvanceCompletedUploads();
            }
        }
        if (firstError) {
            return *firstError;
        }
        return FrameOperationComplete{};
    }

    TextureResHandle RenderResourceManager::FindTextureHandleByKey(const RenderResourceKey &desired) const noexcept
    {
        if (!desired.product) {
            return {};
        }
        TextureResHandle exactResident;
        TextureResHandle exactSubmitted;
        TextureResHandle latestResident;
        uint64_t         latestResidentRev = 0;
        TextureResHandle exactAny;
        TextureResHandle latestAny;
        uint64_t         latestAnyRev = 0;
        const_cast<PagedSlotMap<TextureResTag, TextureResourceSlot> &>(textures)
            .ForEachAlive([&](TextureResHandle handle, const TextureResourceSlot &slot) {
                if (!slot.assetKey || slot.assetKey != desired.product || slot.usageVariant != desired.usageVariant) {
                    return;
                }
                const bool resident  = slot.gpuImage.IsValid() && slot.state == ResidencyState::RESIDENT;
                const bool submitted = slot.gpuImage.IsValid() && slot.state != ResidencyState::EVICTING && slot.state != ResidencyState::FAILED;
                if (resident) {
                    if (slot.revision == desired.revision) {
                        exactResident = handle;
                    } else if (!latestResident.IsValid() || slot.revision > latestResidentRev) {
                        latestResident    = handle;
                        latestResidentRev = slot.revision;
                    }
                } else if (submitted && slot.revision == desired.revision) {
                    exactSubmitted = handle;
                }
                if (slot.revision == desired.revision) {
                    exactAny = handle;
                } else if (!latestAny.IsValid() || slot.revision > latestAnyRev) {
                    latestAny    = handle;
                    latestAnyRev = slot.revision;
                }
            });
        if (exactResident.IsValid()) {
            return exactResident;
        }
        if (exactSubmitted.IsValid()) {
            return exactSubmitted;
        }
        if (latestResident.IsValid()) {
            return latestResident;
        }
        return exactAny.IsValid() ? exactAny : latestAny;
    }

    std::shared_ptr<const ISceneGeometryResolver> RenderResourceManager::CreateSceneGeometryResolverSnapshot() const
    {
        class ResourceManagerGeometryResolver final : public ISceneGeometryResolver {
        public:
            struct MeshSnapshot {
                MeshResHandle                                               handle;
                uint64_t                                                    revision = 0;
                std::shared_ptr<const CpuPickableGeometry>                  cpuGeometry;
                std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuGeometryLoader;
            };
            struct MaterialSnapshot {
                std::shared_ptr<const RenderMaterialData> data;
                SceneSurfaceFacts                         surfaceFacts;
            };

            static uint64_t PackMaterialHandleKey(MaterialInstanceResHandle handle) noexcept
            {
                return (static_cast<uint64_t>(handle.generation) << 32u) | static_cast<uint64_t>(handle.index);
            }

            std::shared_ptr<LazyTriangleMeshCache> cache;
            std::map<uint64_t, MeshSnapshot>       meshByHandle;
            std::map<uint64_t, MaterialSnapshot>   matByHandle;

            std::shared_ptr<const TriangleMesh> ResolveTriangleMesh(const MeshSnapshot &entry) const
            {
                if (!entry.handle.IsValid()) {
                    return {};
                }
                const LazyTriangleMeshCache::Key cacheKey{entry.handle.index, entry.handle.generation, entry.revision};
                if (cache) {
                    std::lock_guard lock(cache->mutex);
                    if (const auto it = cache->entries.find(cacheKey); it != cache->entries.end()) {
                        return it->second;
                    }
                }

                std::shared_ptr<const CpuPickableGeometry> cpu = entry.cpuGeometry;
                if (!cpu && entry.cpuGeometryLoader) {
                    cpu = entry.cpuGeometryLoader();
                }
                if (!cpu) {
                    return {};
                }
                auto tri = BuildTriangleMeshFromCpuGeometry(*cpu);
                if (!tri) {
                    return {};
                }
                if (cache) {
                    std::lock_guard lock(cache->mutex);
                    if (const auto it = cache->entries.find(cacheKey); it != cache->entries.end()) {
                        return it->second;
                    }
                    if (cache->entries.size() >= LazyTriangleMeshCache::kMaxEntries) {
                        cache->entries.clear();
                    }
                    cache->entries.emplace(cacheKey, tri);
                }
                return tri;
            }

            SceneGeometryResult Resolve(std::span<const PreparedDrawPacket> packets) const override
            {
                std::vector<ResolvedSceneGeometry> out;
                out.reserve(packets.size());
                for (const auto &packet : packets) {
                    if (!packet.meshHandle.IsValid()) {
                        continue;
                    }
                    const auto meshIt = meshByHandle.find(PackMeshHandleKey(packet.meshHandle));
                    if (meshIt == meshByHandle.end()) {
                        continue;
                    }
                    auto tri = ResolveTriangleMesh(meshIt->second);
                    if (!tri) {
                        continue;
                    }
                    MaterialSnapshot matSnap;
                    if (packet.materialHandle.IsValid()) {
                        if (const auto matIt = matByHandle.find(PackMaterialHandleKey(packet.materialHandle)); matIt != matByHandle.end()) {
                            matSnap = matIt->second;
                        }
                    }
                    out.push_back(ResolvedSceneGeometry{packet, std::move(tri), std::move(matSnap.data), matSnap.surfaceFacts});
                }
                return out;
            }
        };

        // Capture lightweight handle/loader metadata only; TriangleMesh builds happen lazily on Resolve().
        auto resolver   = std::make_shared<ResourceManagerGeometryResolver>();
        resolver->cache = triangleMeshCache;
        const_cast<PagedSlotMap<MeshResTag, MeshResourceSlot> &>(meshes).ForEachAlive([&](MeshResHandle handle, const MeshResourceSlot &slot) {
            if (!slot.cpuGeometry && !slot.cpuGeometryLoader) {
                return;
            }
            resolver->meshByHandle[PackMeshHandleKey(handle)] =
                ResourceManagerGeometryResolver::MeshSnapshot{handle, slot.revision, slot.cpuGeometry, slot.cpuGeometryLoader};
        });
        const_cast<PagedSlotMap<MaterialInstanceResTag, MaterialInstanceSlot> &>(materialInstances)
            .ForEachAlive([&](MaterialInstanceResHandle handle, const MaterialInstanceSlot &slot) {
                if (slot.state == ResidencyState::EVICTING) {
                    return;
                }
                std::shared_ptr<const RenderMaterialData> matData = slot.materialData;
                if (!matData) {
                    if (const auto *tpl = materialTemplates.Find(slot.templateHandle)) {
                        matData = tpl->materialData;
                    }
                }
                resolver->matByHandle[ResourceManagerGeometryResolver::PackMaterialHandleKey(handle)] =
                    ResourceManagerGeometryResolver::MaterialSnapshot{std::move(matData), slot.surfaceFacts};
            });
        return resolver;
    }

} // namespace sky::aurora
