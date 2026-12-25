#include "resource/RenderResourceManager.h"

#include "graph/FrameComposer.h"
#include "resource/CpuGeometryExtract.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <core/shapes/TriangleMesh.h>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace sky::aurora {

    namespace {
        constexpr uint32_t kMaterialParamPageBytes = 65536u;

        using ResourceLookupKey = std::tuple<Uuid, uint64_t, uint64_t, uint64_t>;
        using ProductLookupKey  = std::pair<Uuid, uint64_t>;

        ResourceLookupKey MakeResourceLookupKey(const RenderResourceKey &key) noexcept
        {
            return {key.product, key.usageVariant, key.deviceEpoch, key.revision};
        }

        ProductLookupKey MakeProductLookupKey(const RenderResourceKey &key) noexcept
        {
            return {key.product, key.usageVariant};
        }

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

        bool SameSamplerDesc(const Sampler::Descriptor &a, const Sampler::Descriptor &b) noexcept
        {
            return a.magFilter == b.magFilter && a.minFilter == b.minFilter && a.mipmapMode == b.mipmapMode &&
                   a.addressModeU == b.addressModeU && a.addressModeV == b.addressModeV && a.addressModeW == b.addressModeW &&
                   a.anisotropyEnable == b.anisotropyEnable && a.maxAnisotropy == b.maxAnisotropy && a.minLod == b.minLod &&
                   a.maxLod == b.maxLod;
        }

        BackendSamplerDesc ToBackendSamplerDesc(const Sampler::Descriptor &desc) noexcept
        {
            return BackendSamplerDesc{
                .magFilter        = desc.magFilter,
                .minFilter        = desc.minFilter,
                .mipmapMode       = desc.mipmapMode,
                .addressModeU     = desc.addressModeU,
                .addressModeV     = desc.addressModeV,
                .addressModeW     = desc.addressModeW,
                .minLod           = desc.minLod,
                .maxLod           = desc.maxLod,
                .maxAnisotropy    = desc.maxAnisotropy,
                .anisotropyEnable = desc.anisotropyEnable,
            };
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

        FrameError MakeDeviceLostError()
        {
            return FrameError{FrameErrorCode::DEVICE_LOST, "RenderResourceManager device is lost"};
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

    RenderResourceManager::RenderResourceManager(IRenderBackend &backend, RenderThreadSystem &threads, SerialRetirementQueue &retirementQueue,
                                                 const RenderResourceBudgetConfig &budget)
        : backend(backend), threads(threads), retirementQueue(retirementQueue), budget(budget), geometryPool(backend, budget.geometryPool)
    {
    }

    std::variant<FrameError, std::unique_ptr<RenderResourceManager>>
    RenderResourceManager::Create(IRenderBackend &backend, RenderThreadSystem &threads, SerialRetirementQueue &retirementQueue,
                                  const RenderResourceBudgetConfig &budget)
    {
        if (budget.maxCpuDecodeBytes == 0 || budget.maxUploadBytesPerFrame == 0 || budget.maxInflightUploadBytes == 0 ||
            budget.maxGpuTextureBytes == 0 || budget.maxGpuGeometryBytes == 0 || budget.maxCreatesPerFrame == 0) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "RenderResourceManager budgets must be nonzero"};
        }
        auto mgr = std::unique_ptr<RenderResourceManager>(new RenderResourceManager(backend, threads, retirementQueue, budget));
        const auto initRes = mgr->InitFallbacks();
        if (const auto *error = std::get_if<FrameError>(&initRes)) {
            mgr->Shutdown();
            return *error;
        }
        return mgr;
    }

    RenderResourceManager::~RenderResourceManager()
    {
        Shutdown();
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

        StreamingUploadBatch batch;
        batch.queue = QueueClass::TRANSFER;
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

            ImageUploadSpan span;
            span.destination = fallbacks[i];
            span.mipLevel    = 0;
            span.arrayLayer  = 0;
            span.imageExtent = {1u, 1u, 1u};
            span.rowPitch    = 4u;
            span.data.assign(kPixels[i].begin(), kPixels[i].end());
            batch.images.push_back(std::move(span));
        }

        const auto submitted = backend.SubmitUploadBatch(batch);
        if (const auto *error = std::get_if<FrameError>(&submitted)) {
            return *error;
        }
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

    std::variant<FrameError, SamplerHandle> RenderResourceManager::GetOrCreateCachedSampler(const Sampler::Descriptor &desc)
    {
        for (const auto &[existingDesc, handle] : cachedSamplers) {
            if (SameSamplerDesc(existingDesc, desc)) {
                return handle;
            }
        }
        auto created = backend.CreateSampler(ToBackendSamplerDesc(desc));
        if (const auto *error = std::get_if<FrameError>(&created)) {
            return *error;
        }
        const SamplerHandle handle = std::get<SamplerHandle>(created);
        cachedSamplers.emplace_back(desc, handle);
        return handle;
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

        const uint32_t    pageBytes = std::max(kMaterialParamPageBytes, alignedSize);
        BackendBufferDesc desc;
        desc.size      = pageBytes;
        desc.usage     = BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
        desc.memory    = MemoryType::CPU_TO_GPU;
        desc.debugName = "Aurora.MaterialParamPool";

        auto created = backend.CreateBuffer(desc);
        if (const auto *error = std::get_if<FrameError>(&created)) {
            if (error->code == FrameErrorCode::DEVICE_LOST) {
                OnDeviceLost();
            }
            return *error;
        }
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
            if (error->code == FrameErrorCode::DEVICE_LOST) {
                OnDeviceLost();
            }
            return *error;
        }
        telemetry.materialParamBytesUploaded += bytes.size();
        return FrameOperationComplete{};
    }

    void RenderResourceManager::ReturnMaterialParamSliceNow(const MaterialParamSlice &slice) noexcept
    {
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

    void RenderResourceManager::ScheduleFreeMaterialParamSlice(MaterialParamSlice slice, uint64_t retireAfterSerial)
    {
        if (!slice.IsValid()) {
            return;
        }
        if (retireAfterSerial == 0u) {
            ReturnMaterialParamSliceNow(slice);
            return;
        }
        auto token = aliveToken;
        retirementQueue.Enqueue(retireAfterSerial, [this, token, slice]() {
            if (!token->load(std::memory_order_acquire)) {
                return;
            }
            ReturnMaterialParamSliceNow(slice);
        });
    }

    FrameOperationResult RenderResourceManager::SyncInstanceParamSlice(MaterialInstanceSlot &slot, uint64_t retireSerial)
    {
        const uint64_t pinnedSerial    = slot.pinnedUntilSerial.Load();
        const uint64_t effectiveRetire = std::max(retireSerial, pinnedSerial);
        if (slot.params.uniformBytes.empty()) {
            if (slot.paramSlice.IsValid()) {
                ScheduleFreeMaterialParamSlice(slot.paramSlice, effectiveRetire);
                slot.paramSlice = {};
            }
            return FrameOperationComplete{};
        }
        if (slot.params.uniformBytes.size() > std::numeric_limits<uint32_t>::max()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material parameter payload exceeds maximum slice size"};
        }
        const uint32_t needed            = static_cast<uint32_t>(slot.params.uniformBytes.size());
        const uint64_t observedCompleted = std::max(lastCompletedSerial, backend.PollCompletedSerial());
        lastCompletedSerial              = observedCompleted;
        // Copy-on-write when the current slice is still pinned by an in-flight GPU frame.
        const bool inFlight = slot.paramSlice.IsValid() && pinnedSerial > observedCompleted;
        if (!slot.paramSlice.IsValid() || slot.paramSlice.size < needed || inFlight) {
            auto allocated = AllocateMaterialParamSlice(needed);
            if (const auto *error = std::get_if<FrameError>(&allocated)) {
                return *error;
            }
            const MaterialParamSlice freshSlice = std::get<MaterialParamSlice>(allocated);
            const auto               uploadRes  = UploadMaterialParamSlice(freshSlice, slot.params.uniformBytes);
            if (const auto *error = std::get_if<FrameError>(&uploadRes)) {
                ReturnMaterialParamSliceNow(freshSlice);
                return *error;
            }
            if (slot.paramSlice.IsValid()) {
                ScheduleFreeMaterialParamSlice(slot.paramSlice, effectiveRetire);
            }
            slot.paramSlice = freshSlice;
            return FrameOperationComplete{};
        }
        return UploadMaterialParamSlice(slot.paramSlice, slot.params.uniformBytes);
    }

    void RenderResourceManager::PatchSubscribedMaterialsForTexture(TextureResHandle texHandle, bool residentNow)
    {
        if (!texHandle.IsValid()) {
            return;
        }
        const auto *texSlot = textures.Find(texHandle);
        const bool  hasLiveBindless =
            residentNow && texSlot && texSlot->bindless.IsValid() &&
            (texSlot->state == ResidencyState::RESIDENT || texSlot->state == ResidencyState::PARTIAL_RESIDENT);

        materialInstances.ForEachAlive([&](MaterialInstanceResHandle, MaterialInstanceSlot &inst) {
            if (inst.state == ResidencyState::EVICTING) {
                return;
            }
            bool patched = false;
            for (auto &binding : inst.params.textures) {
                bool matches = (binding.texture == texHandle);
                if (!matches) {
                    if (const auto keyIt = inst.textureKeyBindings.find(binding.binding); keyIt != inst.textureKeyBindings.end()) {
                        if ((!binding.texture.IsValid() || textures.Find(binding.texture) == nullptr) &&
                            FindTextureHandleByKey(keyIt->second) == texHandle) {
                            matches = true;
                        }
                    }
                }
                if (!matches) {
                    continue;
                }
                if (residentNow && binding.texture != texHandle) {
                    binding.texture = texHandle;
                }
                if (binding.bindlessUniformOffset != UINT32_MAX && binding.bindlessUniformOffset <= inst.params.uniformBytes.size() &&
                    inst.params.uniformBytes.size() - binding.bindlessUniformOffset >= sizeof(uint32_t)) {
                    uint32_t idx = 0u;
                    if (hasLiveBindless) {
                        idx = texSlot->bindless.index;
                    } else {
                        const BindlessHandle fb = GetFallbackTextureBindless(binding.fallback);
                        idx                     = fb.IsValid() ? fb.index : 0u;
                    }
                    inst.params.uniformBytes[binding.bindlessUniformOffset + 0] = static_cast<uint8_t>(idx & 0xFFu);
                    inst.params.uniformBytes[binding.bindlessUniformOffset + 1] = static_cast<uint8_t>((idx >> 8u) & 0xFFu);
                    inst.params.uniformBytes[binding.bindlessUniformOffset + 2] = static_cast<uint8_t>((idx >> 16u) & 0xFFu);
                    inst.params.uniformBytes[binding.bindlessUniformOffset + 3] = static_cast<uint8_t>((idx >> 24u) & 0xFFu);
                    patched                                                     = true;
                }
            }
            if (patched) {
                inst.params.contentHash = MaterialBinder::ComputeContentHash(inst.params);
                (void)SyncInstanceParamSlice(inst, std::max(lastSubmitSerial, inst.pinnedUntilSerial.Load()));
                inst.bindingVersion += 1;
            }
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

    void RenderResourceManager::ScheduleDestroyImage(ImageHandle img, BindlessHandle bindless, uint64_t retireAfterSerial)
    {
        if (!img.IsValid() && !bindless.IsValid()) {
            return;
        }
        IRenderBackend *rawBackend = &backend;
        retirementQueue.Enqueue(retireAfterSerial, [rawBackend, img, bindless]() {
            if (bindless.IsValid()) {
                (void)rawBackend->UnregisterBindless(bindless);
            }
            if (img.IsValid()) {
                (void)rawBackend->DestroyImage(img);
            }
        });
    }

    void RenderResourceManager::ScheduleDestroyBuffer(BufferHandle buf, BindlessHandle bindless, uint64_t retireAfterSerial)
    {
        if (!buf.IsValid() && !bindless.IsValid()) {
            return;
        }
        IRenderBackend *rawBackend = &backend;
        retirementQueue.Enqueue(retireAfterSerial, [rawBackend, buf, bindless]() {
            if (bindless.IsValid()) {
                (void)rawBackend->UnregisterBindless(bindless);
            }
            if (buf.IsValid()) {
                (void)rawBackend->DestroyBuffer(buf);
            }
        });
    }

    void RenderResourceManager::ScheduleDestroyShader(ShaderHandle shader, uint64_t retireAfterSerial)
    {
        if (!shader.IsValid()) {
            return;
        }
        IRenderBackend *rawBackend = &backend;
        retirementQueue.Enqueue(retireAfterSerial, [rawBackend, shader]() { (void)rawBackend->DestroyShader(shader); });
    }

    void RenderResourceManager::LruPushTexture(uint32_t index, TextureResourceSlot &slot) noexcept
    {
        if (slot.inLru || slot.refCount != 0u || !slot.gpuImage.IsValid()) {
            return;
        }
        slot.inLru   = true;
        slot.lruPrev = textureLru.tail;
        slot.lruNext = UINT32_MAX;
        if (textureLru.tail != UINT32_MAX) {
            if (auto *prevSlot = textures.FindByIndex(textureLru.tail)) {
                prevSlot->lruNext = index;
            }
        } else {
            textureLru.head = index;
        }
        textureLru.tail = index;
        ++textureLru.count;
    }

    void RenderResourceManager::LruRemoveTexture(uint32_t index, TextureResourceSlot &slot) noexcept
    {
        if (!slot.inLru) {
            return;
        }
        if (slot.lruPrev != UINT32_MAX) {
            if (auto *prevSlot = textures.FindByIndex(slot.lruPrev)) {
                prevSlot->lruNext = slot.lruNext;
            }
        } else {
            textureLru.head = slot.lruNext;
        }
        if (slot.lruNext != UINT32_MAX) {
            if (auto *nextSlot = textures.FindByIndex(slot.lruNext)) {
                nextSlot->lruPrev = slot.lruPrev;
            }
        } else {
            textureLru.tail = slot.lruPrev;
        }
        slot.lruPrev = UINT32_MAX;
        slot.lruNext = UINT32_MAX;
        slot.inLru   = false;
        if (textureLru.count > 0u) {
            --textureLru.count;
        }
    }

    void RenderResourceManager::LruPushMesh(uint32_t index, MeshResourceSlot &slot) noexcept
    {
        if (slot.inLru || slot.refCount != 0u || !slot.vertexBuffer.IsValid()) {
            return;
        }
        slot.inLru   = true;
        slot.lruPrev = meshLru.tail;
        slot.lruNext = UINT32_MAX;
        if (meshLru.tail != UINT32_MAX) {
            if (auto *prevSlot = meshes.FindByIndex(meshLru.tail)) {
                prevSlot->lruNext = index;
            }
        } else {
            meshLru.head = index;
        }
        meshLru.tail = index;
        ++meshLru.count;
    }

    void RenderResourceManager::LruRemoveMesh(uint32_t index, MeshResourceSlot &slot) noexcept
    {
        if (!slot.inLru) {
            return;
        }
        if (slot.lruPrev != UINT32_MAX) {
            if (auto *prevSlot = meshes.FindByIndex(slot.lruPrev)) {
                prevSlot->lruNext = slot.lruNext;
            }
        } else {
            meshLru.head = slot.lruNext;
        }
        if (slot.lruNext != UINT32_MAX) {
            if (auto *nextSlot = meshes.FindByIndex(slot.lruNext)) {
                nextSlot->lruPrev = slot.lruPrev;
            }
        } else {
            meshLru.tail = slot.lruPrev;
        }
        slot.lruPrev = UINT32_MAX;
        slot.lruNext = UINT32_MAX;
        slot.inLru   = false;
        if (meshLru.count > 0u) {
            --meshLru.count;
        }
    }

    FrameOperationResult
    RenderResourceManager::RequestTextureLoad(TextureResHandle handle, Uuid assetKey, uint64_t revision, TextureDecodeFn decodeFn)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        if (!handle.IsValid() || revision == 0 || !decodeFn) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid texture load arguments"};
        }
        auto *slot = textures.Find(handle);
        if (!slot) {
            TextureResourceSlot entry;
            entry.assetKey = assetKey;
            entry.revision = revision;
            entry.state    = ResidencyState::LOADING_CPU;
            slot           = textures.InsertAt(handle, std::move(entry));
            if (!slot) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture slot handle conflict"};
            }
        } else {
            if (revision < slot->revision) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture load revision regressed"};
            }
            slot->assetKey = assetKey;
            if (!slot->gpuImage.IsValid()) {
                slot->revision = revision;
                slot->state    = ResidencyState::LOADING_CPU;
            }
        }

        auto resultBox = std::make_shared<std::variant<FrameError, DecodedTextureData>>(FrameError{});
        auto token     = aliveToken;
        const bool ok  = threads.SubmitBackgroundJob(
            [decodeFn = std::move(decodeFn), resultBox](BackgroundWorkerContext &ctx) { *resultBox = decodeFn(ctx); },
            [this, token, handle, revision, resultBox]() {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                OnTextureDecoded(handle, revision, false, std::move(*resultBox));
            });
        if (!ok) {
            slot->state     = ResidencyState::FAILED;
            slot->lastError = "Background pool rejected texture decode";
            return FrameError{FrameErrorCode::INVALID_STATE, slot->lastError};
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::RequestTextureHotReload(TextureResHandle handle, uint64_t newRevision, TextureDecodeFn decodeFn)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        auto *slot = textures.Find(handle);
        if (!slot || slot->revision == 0u || !decodeFn || newRevision <= slot->revision) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture hot-reload requires existing handle and newer revision"};
        }

        auto resultBox = std::make_shared<std::variant<FrameError, DecodedTextureData>>(FrameError{});
        auto token     = aliveToken;
        const bool ok  = threads.SubmitBackgroundJob(
            [decodeFn = std::move(decodeFn), resultBox](BackgroundWorkerContext &ctx) { *resultBox = decodeFn(ctx); },
            [this, token, handle, newRevision, resultBox]() {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                OnTextureDecoded(handle, newRevision, true, std::move(*resultBox));
            });
        if (!ok) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Background pool rejected texture hot-reload"};
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::RequestMeshLoad(MeshResHandle handle, Uuid assetKey, uint64_t revision, MeshDecodeFn decodeFn)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        if (!handle.IsValid() || revision == 0 || !decodeFn) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mesh load arguments"};
        }
        auto *slot = meshes.Find(handle);
        if (!slot) {
            MeshResourceSlot entry;
            entry.assetKey = assetKey;
            entry.revision = revision;
            entry.state    = ResidencyState::LOADING_CPU;
            slot           = meshes.InsertAt(handle, std::move(entry));
            if (!slot) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh slot handle conflict"};
            }
        } else {
            if (revision < slot->revision) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh load revision regressed"};
            }
            slot->assetKey = assetKey;
            if (!slot->vertexBuffer.IsValid()) {
                slot->revision = revision;
                slot->state    = ResidencyState::LOADING_CPU;
            }
        }

        auto resultBox = std::make_shared<std::variant<FrameError, DecodedMeshData>>(FrameError{});
        auto token     = aliveToken;
        const bool ok  = threads.SubmitBackgroundJob(
            [decodeFn = std::move(decodeFn), resultBox](BackgroundWorkerContext &ctx) { *resultBox = decodeFn(ctx); },
            [this, token, handle, revision, resultBox]() {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                OnMeshDecoded(handle, revision, false, std::move(*resultBox));
            });
        if (!ok) {
            slot->state     = ResidencyState::FAILED;
            slot->lastError = "Background pool rejected mesh decode";
            return FrameError{FrameErrorCode::INVALID_STATE, slot->lastError};
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::RequestMeshHotReload(MeshResHandle handle, uint64_t newRevision, MeshDecodeFn decodeFn)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        auto *slot = meshes.Find(handle);
        if (!slot || slot->revision == 0u || !decodeFn || newRevision <= slot->revision) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh hot-reload requires existing handle and newer revision"};
        }

        auto resultBox = std::make_shared<std::variant<FrameError, DecodedMeshData>>(FrameError{});
        auto token     = aliveToken;
        const bool ok  = threads.SubmitBackgroundJob(
            [decodeFn = std::move(decodeFn), resultBox](BackgroundWorkerContext &ctx) { *resultBox = decodeFn(ctx); },
            [this, token, handle, newRevision, resultBox]() {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                OnMeshDecoded(handle, newRevision, true, std::move(*resultBox));
            });
        if (!ok) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Background pool rejected mesh hot-reload"};
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::RegisterMaterialTemplate(MaterialTemplateResHandle               handle,
                                                                         Uuid                                    assetKey,
                                                                         uint64_t                                revision,
                                                                         ShaderHandle                            placeholderShader,
                                                                         std::vector<MaterialVariantShaderEntry> variants,
                                                                         bool                                    ownsShaders)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        if (!handle.IsValid() || revision == 0) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid material template registration"};
        }
        if (materialTemplates.Find(handle) != nullptr) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material template handle already registered"};
        }
        std::vector<ShaderHandle> ownedShaders;
        if (ownsShaders) {
            if (placeholderShader.IsValid()) {
                ownedShaders.push_back(placeholderShader);
            }
            for (const auto &v : variants) {
                if (v.shader.IsValid()) {
                    ownedShaders.push_back(v.shader);
                }
            }
        }
        MaterialTemplateSlot slot;
        slot.assetKey          = assetKey;
        slot.revision          = revision;
        slot.bindingVersion    = 1;
        slot.state             = ResidencyState::RESIDENT;
        slot.placeholderShader = placeholderShader;
        slot.variants          = std::move(variants);
        slot.ownsShaders       = ownsShaders;
        if (!materialTemplates.InsertAt(handle, std::move(slot))) {
            for (const auto sh : ownedShaders) {
                (void)backend.DestroyShader(sh);
            }
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material template handle conflict"};
        }
        ++telemetry.residentTemplates;
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::RegisterMaterialTemplateLayout(MaterialTemplateResHandle               handle,
                                                                               Uuid                                    assetKey,
                                                                               uint64_t                                revision,
                                                                               MaterialSchema                          schema,
                                                                               MaterialParamBlob                       defaultBlob,
                                                                               MaterialRenderState                     opaqueRenderState,
                                                                               ShaderHandle                            placeholderShader,
                                                                               std::vector<MaterialVariantShaderEntry> variants,
                                                                               bool                                    usesBindless,
                                                                               bool                                    ownsShaders)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        if (!handle.IsValid() || revision == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid material template layout registration"};
        }
        if (materialTemplates.Find(handle) != nullptr) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material template handle already registered"};
        }
        if (defaultBlob.layoutFingerprint != schema.set2Layout.layoutFingerprint ||
            defaultBlob.uniformBytes.size() != schema.set2Layout.uniformByteSize) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material template defaultBlob does not match Set-2 layout"};
        }
        defaultBlob.contentHash = MaterialBinder::ComputeContentHash(defaultBlob);

        std::vector<ShaderHandle> ownedShaders;
        if (ownsShaders) {
            if (placeholderShader.IsValid()) {
                ownedShaders.push_back(placeholderShader);
            }
            for (const auto &v : variants) {
                if (v.shader.IsValid()) {
                    ownedShaders.push_back(v.shader);
                }
            }
        }
        MaterialTemplateSlot slot;
        slot.assetKey          = assetKey;
        slot.revision          = revision;
        slot.bindingVersion    = 1;
        slot.state             = ResidencyState::RESIDENT;
        slot.schema            = std::move(schema);
        slot.hasSchemaLayout   = true;
        slot.defaultBlob       = std::move(defaultBlob);
        slot.opaqueRenderState = opaqueRenderState;
        slot.usesBindless      = usesBindless;
        slot.placeholderShader = placeholderShader;
        slot.variants          = std::move(variants);
        slot.ownsShaders       = ownsShaders;
        if (!materialTemplates.InsertAt(handle, std::move(slot))) {
            for (const auto sh : ownedShaders) {
                (void)backend.DestroyShader(sh);
            }
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material template handle conflict"};
        }
        ++telemetry.residentTemplates;
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::HotReloadMaterialTemplate(MaterialTemplateResHandle               handle,
                                                                          uint64_t                                newRevision,
                                                                          std::vector<MaterialVariantShaderEntry> variants,
                                                                          uint64_t                                retireAfterSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        auto *slot = materialTemplates.Find(handle);
        if (!slot || newRevision <= slot->revision) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material template hot-reload requires existing handle and newer revision"};
        }
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial.Load());
        if (slot->ownsShaders) {
            for (const auto &oldVar : slot->variants) {
                ScheduleDestroyShader(oldVar.shader, retireSerial);
            }
        }
        slot->variants       = std::move(variants);
        slot->revision       = newRevision;
        slot->bindingVersion += 1;
        slot->state          = ResidencyState::RESIDENT;
        ++telemetry.hotReloadCount;
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::RequestMaterialInstancePack(MaterialInstanceResHandle handle,
                                                                            Uuid                      assetKey,
                                                                            uint64_t                  revision,
                                                                            MaterialTemplateResHandle templateHandle,
                                                                            MaterialParamPackFn       packFn)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        if (!handle.IsValid() || !templateHandle.IsValid() || revision == 0 || !packFn || !materialTemplates.Find(templateHandle)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid material instance pack request"};
        }
        auto *slot = materialInstances.Find(handle);
        if (!slot) {
            MaterialInstanceSlot entry;
            entry.assetKey       = assetKey;
            entry.revision       = revision;
            entry.templateHandle = templateHandle;
            entry.state          = ResidencyState::LOADING_CPU;
            slot                 = materialInstances.InsertAt(handle, std::move(entry));
            if (!slot) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material instance handle conflict"};
            }
        } else {
            if (slot->state == ResidencyState::EVICTING) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Material instance is being destroyed"};
            }
            if (revision < slot->revision) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material instance revision regressed"};
            }
            slot->assetKey       = assetKey;
            slot->revision       = revision;
            slot->templateHandle = templateHandle;
        }

        auto resultBox = std::make_shared<std::variant<FrameError, MaterialParamBlob>>(FrameError{});
        auto token     = aliveToken;
        const bool ok  = threads.SubmitBackgroundJob(
            [packFn = std::move(packFn), resultBox](BackgroundWorkerContext &ctx) {
                auto packed = packFn(ctx);
                if (auto *blob = std::get_if<MaterialParamBlob>(&packed)) {
                    blob->contentHash = MaterialBinder::ComputeContentHash(*blob);
                }
                *resultBox = std::move(packed);
            },
            [this, token, handle, revision, resultBox]() {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                OnMaterialInstancePacked(handle, revision, std::move(*resultBox));
            });
        if (!ok) {
            slot->state     = ResidencyState::FAILED;
            slot->lastError = "Background pool rejected material pack";
            return FrameError{FrameErrorCode::INVALID_STATE, slot->lastError};
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::ApplyMaterialInstanceBlob(MaterialInstanceResHandle handle,
                                                                          Uuid                      assetKey,
                                                                          uint64_t                  revision,
                                                                          MaterialTemplateResHandle templateHandle,
                                                                          MaterialParamBlob         blob,
                                                                          SceneSurfaceFacts         surfaceFacts,
                                                                          uint64_t                  currentSubmitSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        if (!handle.IsValid() || !templateHandle.IsValid() || revision == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid material instance blob arguments"};
        }
        const auto *tpl = materialTemplates.Find(templateHandle);
        if (!tpl) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown material template handle"};
        }
        if (blob.layoutFingerprint != tpl->schema.set2Layout.layoutFingerprint ||
            blob.uniformBytes.size() != tpl->schema.set2Layout.uniformByteSize) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material instance blob does not match template Set-2 layout"};
        }
        blob.contentHash = MaterialBinder::ComputeContentHash(blob);

        auto      *slot        = materialInstances.Find(handle);
        const bool wasResident = slot && slot->state == ResidencyState::RESIDENT;
        if (!slot) {
            MaterialInstanceSlot entry;
            entry.assetKey       = assetKey;
            entry.revision       = revision;
            entry.templateHandle = templateHandle;
            entry.state          = ResidencyState::RESIDENT;
            entry.bindingVersion = 1;
            slot                 = materialInstances.InsertAt(handle, std::move(entry));
            if (!slot) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material instance handle conflict"};
            }
        } else {
            if (slot->state == ResidencyState::EVICTING) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Material instance is being destroyed"};
            }
            if (revision < slot->revision) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material instance revision regressed"};
            }
            slot->assetKey       = assetKey;
            slot->revision       = revision;
            slot->templateHandle = templateHandle;
            slot->bindingVersion += 1;
        }

        const uint64_t retireSerial = std::max(currentSubmitSerial, slot->pinnedUntilSerial.Load());
        slot->params                = std::move(blob);
        slot->surfaceFacts          = surfaceFacts;
        const auto syncRes          = SyncInstanceParamSlice(*slot, retireSerial);
        if (const auto *error = std::get_if<FrameError>(&syncRes)) {
            return *error;
        }
        slot->state = ResidencyState::RESIDENT;
        slot->lastError.clear();
        if (!wasResident) {
            ++telemetry.residentInstances;
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::UpdateMaterialInstanceOverride(MaterialInstanceResHandle      handle,
                                                                               Name                           paramName,
                                                                               std::optional<ShaderDataValue> scalarValue,
                                                                               TextureResHandle               textureHandle,
                                                                               uint64_t                       currentSubmitSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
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
            if (scalarValue.has_value()) {
                if (!IsFiniteScalarValue(*scalarValue)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material scalar override must contain finite values"};
                }
                slot->scalarOverrides[paramName] = *scalarValue;
            }
            if (textureHandle.IsValid()) {
                slot->textureOverrides[paramName] = textureHandle;
            }
            slot->bindingVersion += 1;
            return FrameOperationComplete{};
        }

        if (scalarValue.has_value()) {
            const auto patchRes = MaterialBinder::PatchScalarOverride(tpl->schema.set2Layout, slot->params, paramName, *scalarValue);
            if (const auto *error = std::get_if<FrameError>(&patchRes)) {
                return *error;
            }
            slot->scalarOverrides[paramName] = *scalarValue;
        }
        if (textureHandle.IsValid()) {
            const auto         *texDesc  = tpl->schema.set2Layout.FindTexture(paramName);
            const FallbackTextureKind fb = texDesc ? texDesc->fallback : FallbackTextureKind::WHITE;
            const uint32_t      bindlessIdx = ResolveTextureBindlessIndex(textureHandle, fb);
            const auto patchRes = MaterialBinder::PatchTextureOverride(tpl->schema.set2Layout, slot->params, paramName, textureHandle, bindlessIdx);
            if (const auto *error = std::get_if<FrameError>(&patchRes)) {
                return *error;
            }
            slot->textureOverrides[paramName] = textureHandle;
        }

        slot->surfaceFacts = MaterialBinder::ExtractSurfaceFacts(tpl->schema.set2Layout, slot->params, tpl->opaqueRenderState,
                                                                 slot->surfaceFacts.revision + 1u);
        const auto syncRes = SyncInstanceParamSlice(*slot, std::max(currentSubmitSerial, slot->pinnedUntilSerial.Load()));
        if (const auto *error = std::get_if<FrameError>(&syncRes)) {
            return *error;
        }
        slot->bindingVersion += 1;
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::ResetMaterialInstanceOverride(MaterialInstanceResHandle handle,
                                                                              Name                      paramName,
                                                                              uint64_t                  currentSubmitSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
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

        const auto resetRes = MaterialBinder::ResetOverride(tpl->schema.set2Layout, tpl->defaultBlob, slot->params, paramName);
        if (const auto *error = std::get_if<FrameError>(&resetRes)) {
            return *error;
        }
        slot->scalarOverrides.erase(paramName);
        slot->textureOverrides.erase(paramName);

        if (const auto *texDesc = tpl->schema.set2Layout.FindTexture(paramName)) {
            for (const auto &binding : slot->params.textures) {
                if (binding.binding == texDesc->binding && binding.bindlessUniformOffset != UINT32_MAX &&
                    binding.bindlessUniformOffset <= slot->params.uniformBytes.size() &&
                    slot->params.uniformBytes.size() - binding.bindlessUniformOffset >= sizeof(uint32_t)) {
                    const uint32_t idx = ResolveTextureBindlessIndex(binding.texture, binding.fallback);
                    if (idx != UINT32_MAX) {
                        slot->params.uniformBytes[binding.bindlessUniformOffset + 0] = static_cast<uint8_t>(idx & 0xFFu);
                        slot->params.uniformBytes[binding.bindlessUniformOffset + 1] = static_cast<uint8_t>((idx >> 8u) & 0xFFu);
                        slot->params.uniformBytes[binding.bindlessUniformOffset + 2] = static_cast<uint8_t>((idx >> 16u) & 0xFFu);
                        slot->params.uniformBytes[binding.bindlessUniformOffset + 3] = static_cast<uint8_t>((idx >> 24u) & 0xFFu);
                        slot->params.contentHash                                     = MaterialBinder::ComputeContentHash(slot->params);
                    }
                    break;
                }
            }
        }

        slot->surfaceFacts = MaterialBinder::ExtractSurfaceFacts(tpl->schema.set2Layout, slot->params, tpl->opaqueRenderState,
                                                                 slot->surfaceFacts.revision + 1u);
        const auto syncRes = SyncInstanceParamSlice(*slot, std::max(currentSubmitSerial, slot->pinnedUntilSerial.Load()));
        if (const auto *error = std::get_if<FrameError>(&syncRes)) {
            return *error;
        }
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
        const VertexInputCacheKey key{meshHandle.index, meshHandle.generation, shader.index, shader.generation, shader.epoch};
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

    std::variant<FrameError, BufferResHandle> RenderResourceManager::CreatePersistentBuffer(const BackendBufferDesc &desc, bool registerBindless)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        auto created = backend.CreateBuffer(desc);
        if (const auto *error = std::get_if<FrameError>(&created)) {
            return *error;
        }
        BufferHandle   gpuBuf = std::get<BufferHandle>(created);
        BindlessHandle bindless;
        if (registerBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
            auto reg = backend.RegisterBindlessBuffer(gpuBuf, BindlessResourceKind::STORAGE_BUFFER);
            if (const auto *error = std::get_if<FrameError>(&reg)) {
                (void)backend.DestroyBuffer(gpuBuf);
                return *error;
            }
            bindless = std::get<BindlessHandle>(reg);
        }
        PersistentBufferSlot slot;
        slot.desc      = desc;
        slot.gpuBuffer = gpuBuf;
        slot.bindless  = bindless;
        auto [handle, ptr] = buffers.Emplace(std::move(slot));
        if (!ptr) {
            if (bindless.IsValid()) {
                (void)backend.UnregisterBindless(bindless);
            }
            (void)backend.DestroyBuffer(gpuBuf);
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Persistent buffer slot table exhausted"};
        }
        ++telemetry.persistentBuffers;
        return handle;
    }

    FrameOperationResult RenderResourceManager::DestroyPersistentBuffer(BufferResHandle handle, uint64_t retireAfterSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = buffers.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown persistent buffer handle"};
        }
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial.Load());
        ScheduleDestroyBuffer(slot->gpuBuffer, slot->bindless, retireSerial);
        buffers.Erase(handle, true);
        if (telemetry.persistentBuffers > 0) {
            --telemetry.persistentBuffers;
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ImageResHandle> RenderResourceManager::CreatePersistentImage(const BackendImageDesc &desc, bool registerBindless)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        auto created = backend.CreateImage(desc);
        if (const auto *error = std::get_if<FrameError>(&created)) {
            return *error;
        }
        ImageHandle    gpuImg = std::get<ImageHandle>(created);
        BindlessHandle bindless;
        if (registerBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
            auto reg = backend.RegisterBindlessImage(gpuImg, BindlessResourceKind::SAMPLED_IMAGE);
            if (const auto *error = std::get_if<FrameError>(&reg)) {
                (void)backend.DestroyImage(gpuImg);
                return *error;
            }
            bindless = std::get<BindlessHandle>(reg);
        }
        PersistentImageSlot slot;
        slot.desc     = desc;
        slot.gpuImage = gpuImg;
        slot.bindless = bindless;
        auto [handle, ptr] = images.Emplace(std::move(slot));
        if (!ptr) {
            if (bindless.IsValid()) {
                (void)backend.UnregisterBindless(bindless);
            }
            (void)backend.DestroyImage(gpuImg);
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Persistent image slot table exhausted"};
        }
        ++telemetry.persistentImages;
        return handle;
    }

    FrameOperationResult RenderResourceManager::DestroyPersistentImage(ImageResHandle handle, uint64_t retireAfterSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = images.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown persistent image handle"};
        }
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial.Load());
        ScheduleDestroyImage(slot->gpuImage, slot->bindless, retireSerial);
        images.Erase(handle, true);
        if (telemetry.persistentImages > 0) {
            --telemetry.persistentImages;
        }
        return FrameOperationComplete{};
    }

    void RenderResourceManager::AddTextureRef(TextureResHandle handle)
    {
        if (IsPrepareReadActive() || !handle.IsValid()) {
            return;
        }
        auto *slot = textures.Find(handle);
        if (!slot) {
            slot = textures.InsertAt(handle, TextureResourceSlot{});
            if (!slot) {
                return;
            }
        }
        if (slot->refCount == 0u) {
            LruRemoveTexture(handle.index, *slot);
        }
        ++slot->refCount;
    }

    void RenderResourceManager::ReleaseTextureRef(TextureResHandle handle)
    {
        if (IsPrepareReadActive()) {
            return;
        }
        if (auto *slot = textures.Find(handle)) {
            if (slot->refCount > 0u) {
                --slot->refCount;
                if (slot->refCount == 0u && slot->pendingUploadCount == 0u && slot->gpuImage.IsValid()) {
                    LruPushTexture(handle.index, *slot);
                }
            }
        }
    }

    void RenderResourceManager::AddMeshRef(MeshResHandle handle)
    {
        if (IsPrepareReadActive() || !handle.IsValid()) {
            return;
        }
        auto *slot = meshes.Find(handle);
        if (!slot) {
            slot = meshes.InsertAt(handle, MeshResourceSlot{});
            if (!slot) {
                return;
            }
        }
        if (slot->refCount == 0u) {
            LruRemoveMesh(handle.index, *slot);
        }
        ++slot->refCount;
    }

    void RenderResourceManager::ReleaseMeshRef(MeshResHandle handle)
    {
        if (IsPrepareReadActive()) {
            return;
        }
        if (auto *slot = meshes.Find(handle)) {
            if (slot->refCount > 0u) {
                --slot->refCount;
                if (slot->refCount == 0u && slot->vertexBuffer.IsValid()) {
                    LruPushMesh(handle.index, *slot);
                }
            }
        }
    }

    void RenderResourceManager::PinTexture(TextureResHandle handle, uint64_t serial)
    {
        if (auto *slot = textures.Find(handle)) {
            slot->pinnedUntilSerial.RaiseTo(serial);
        }
    }

    void RenderResourceManager::PinMesh(MeshResHandle handle, uint64_t serial)
    {
        if (auto *slot = meshes.Find(handle)) {
            slot->pinnedUntilSerial.RaiseTo(serial);
        }
    }

    void RenderResourceManager::PinMaterialTemplate(MaterialTemplateResHandle handle, uint64_t serial)
    {
        if (auto *slot = materialTemplates.Find(handle)) {
            slot->pinnedUntilSerial.RaiseTo(serial);
        }
    }

    void RenderResourceManager::PinMaterialInstance(MaterialInstanceResHandle handle, uint64_t serial)
    {
        if (auto *slot = materialInstances.Find(handle)) {
            slot->pinnedUntilSerial.RaiseTo(serial);
        }
    }

    void RenderResourceManager::PinPersistentBuffer(BufferResHandle handle, uint64_t serial)
    {
        if (auto *slot = buffers.Find(handle)) {
            slot->pinnedUntilSerial.RaiseTo(serial);
        }
    }

    void RenderResourceManager::PinPersistentImage(ImageResHandle handle, uint64_t serial)
    {
        if (auto *slot = images.Find(handle)) {
            slot->pinnedUntilSerial.RaiseTo(serial);
        }
    }

    FrameOperationResult RenderResourceManager::DestroyTexture(TextureResHandle handle, uint64_t retireAfterSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = textures.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown texture handle"};
        }
        lastSubmitSerial = std::max(lastSubmitSerial, retireAfterSerial);
        LruRemoveTexture(handle.index, *slot);
        if (slot->gpuImage.IsValid()) {
            const uint64_t retireSerial = std::max({retireAfterSerial, slot->pinnedUntilSerial.Load(), slot->pendingUploadSerial});
            ScheduleDestroyImage(slot->gpuImage, slot->bindless, retireSerial);
            if (telemetry.gpuTextureBytes >= slot->gpuBytes) {
                telemetry.gpuTextureBytes -= slot->gpuBytes;
            } else {
                telemetry.gpuTextureBytes = 0;
            }
            if ((slot->state == ResidencyState::RESIDENT || slot->state == ResidencyState::PARTIAL_RESIDENT) && telemetry.residentTextures > 0) {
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

    FrameOperationResult RenderResourceManager::DestroyMesh(MeshResHandle handle, uint64_t retireAfterSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = meshes.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown mesh handle"};
        }
        LruRemoveMesh(handle.index, *slot);
        InvalidateVertexInputCacheForMesh(handle);
        const uint64_t retireSerial = std::max({retireAfterSerial, slot->pinnedUntilSerial.Load(), slot->pendingUploadSerial});
        if (slot->vertexAlloc.IsValid()) {
            geometryPool.ScheduleFree(slot->vertexAlloc, retirementQueue, retireSerial);
        }
        if (slot->indexAlloc.IsValid()) {
            geometryPool.ScheduleFree(slot->indexAlloc, retirementQueue, retireSerial);
        }
        if (telemetry.gpuGeometryBytes >= slot->gpuBytes) {
            telemetry.gpuGeometryBytes -= slot->gpuBytes;
        } else {
            telemetry.gpuGeometryBytes = 0;
        }
        if (slot->state == ResidencyState::RESIDENT && telemetry.residentMeshes > 0) {
            --telemetry.residentMeshes;
        }
        meshes.Erase(handle, false);
        if (const auto host = resourceHost.lock()) {
            host->NotifyMeshRetired(handle);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::DestroyMaterialTemplate(MaterialTemplateResHandle handle, uint64_t retireAfterSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = materialTemplates.Find(handle);
        if (!slot) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown material template handle"};
        }
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial.Load());
        if (slot->ownsShaders) {
            ScheduleDestroyShader(slot->placeholderShader, retireSerial);
            for (const auto &entry : slot->variants) {
                ScheduleDestroyShader(entry.shader, retireSerial);
            }
        }
        if (slot->state == ResidencyState::RESIDENT && telemetry.residentTemplates > 0) {
            --telemetry.residentTemplates;
        }
        materialTemplates.Erase(handle, false);
        if (const auto host = resourceHost.lock()) {
            host->NotifyMaterialTemplateRetired(handle);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceManager::DestroyMaterialInstance(MaterialInstanceResHandle handle, uint64_t retireAfterSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        auto *slot = materialInstances.Find(handle);
        if (!slot || slot->state == ResidencyState::EVICTING) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown material instance handle"};
        }
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial.Load());
        if (slot->paramSlice.IsValid()) {
            ScheduleFreeMaterialParamSlice(slot->paramSlice, retireSerial);
            slot->paramSlice = {};
        }
        if (slot->state == ResidencyState::RESIDENT && telemetry.residentInstances > 0) {
            --telemetry.residentInstances;
        }
        if (retireSerial > 0u) {
            slot->state = ResidencyState::EVICTING;
            auto token  = aliveToken;
            retirementQueue.Enqueue(retireSerial, [this, token, handle]() {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                materialInstances.Erase(handle, false);
                if (const auto host = resourceHost.lock()) {
                    host->NotifyMaterialInstanceRetired(handle);
                }
            });
            return FrameOperationComplete{};
        }
        materialInstances.Erase(handle, false);
        if (const auto host = resourceHost.lock()) {
            host->NotifyMaterialInstanceRetired(handle);
        }
        return FrameOperationComplete{};
    }

    void RenderResourceManager::OnTextureDecoded(TextureResHandle                           handle,
                                                 uint64_t                                   revision,
                                                 bool                                       isHotReload,
                                                 std::variant<FrameError, DecodedTextureData> result)
    {
        auto *slot = textures.Find(handle);
        if (!slot) {
            return;
        }
        if (!isHotReload && revision < slot->revision) {
            return;
        }
        if (isHotReload && revision <= slot->revision) {
            return;
        }
        if (const auto *error = std::get_if<FrameError>(&result)) {
            slot->lastError = error->message;
            // Preserve prior valid GPU image on failed hot-reload; transition only if nothing is resident.
            if (!slot->gpuImage.IsValid()) {
                slot->state = ResidencyState::FAILED;
            }
            return;
        }
        auto &decoded = std::get<DecodedTextureData>(result);
        const uint64_t cpuBytes = EstimateTextureBytes(decoded);
        if (decoded.mips.empty() || cpuBytes == 0) {
            slot->lastError = "Decoded texture has no mip data";
            if (!slot->gpuImage.IsValid()) {
                slot->state = ResidencyState::FAILED;
            }
            return;
        }
        if (WouldExceedBudget(telemetry.cpuDecodeBytes, cpuBytes, budget.maxCpuDecodeBytes)) {
            slot->lastError = "CPU decode memory budget exceeded";
            if (!slot->gpuImage.IsValid()) {
                slot->state = ResidencyState::FAILED;
            }
            return;
        }
        telemetry.cpuDecodeBytes += cpuBytes;
        if (!slot->gpuImage.IsValid()) {
            slot->state = ResidencyState::UPLOADING;
        }
        // Sort mips from smallest (tail) to largest (mip 0) so streaming tail mip can arrive first.
        std::sort(decoded.mips.begin(), decoded.mips.end(),
                  [](const DecodedImageMip &a, const DecodedImageMip &b) {
                      if (a.mipLevel != b.mipLevel) {
                          return a.mipLevel > b.mipLevel;
                      }
                      return a.arrayLayer < b.arrayLayer;
                  });
        LruRemoveTexture(handle.index, *slot);
        ++slot->pendingUploadCount;
        PendingTextureUpload pending;
        pending.handle      = handle;
        pending.revision    = revision;
        pending.isHotReload = isHotReload;
        pending.decoded     = std::move(decoded);
        pending.cpuBytes    = cpuBytes;
        pendingTextureUploads.push_back(std::move(pending));
    }

    void RenderResourceManager::OnMeshDecoded(MeshResHandle handle, uint64_t revision, bool isHotReload, std::variant<FrameError, DecodedMeshData> result)
    {
        auto *slot = meshes.Find(handle);
        if (!slot) {
            return;
        }
        if (!isHotReload && revision < slot->revision) {
            return;
        }
        if (isHotReload && revision <= slot->revision) {
            return;
        }
        if (const auto *error = std::get_if<FrameError>(&result)) {
            slot->lastError = error->message;
            if (!slot->vertexBuffer.IsValid()) {
                slot->state = ResidencyState::FAILED;
            }
            return;
        }
        auto &decoded = std::get<DecodedMeshData>(result);
        const uint64_t cpuBytes = EstimateMeshBytes(decoded);
        if (decoded.vertexBytes.empty() || cpuBytes == 0) {
            slot->lastError = "Decoded mesh has empty vertex bytes";
            if (!slot->vertexBuffer.IsValid()) {
                slot->state = ResidencyState::FAILED;
            }
            return;
        }
        if (WouldExceedBudget(telemetry.cpuDecodeBytes, cpuBytes, budget.maxCpuDecodeBytes)) {
            slot->lastError = "CPU decode memory budget exceeded";
            if (!slot->vertexBuffer.IsValid()) {
                slot->state = ResidencyState::FAILED;
            }
            return;
        }
        telemetry.cpuDecodeBytes += cpuBytes;
        if (!slot->vertexBuffer.IsValid()) {
            slot->state = ResidencyState::UPLOADING;
        }
        PendingMeshUpload pending;
        pending.handle      = handle;
        pending.revision    = revision;
        pending.isHotReload = isHotReload;
        pending.decoded     = std::move(decoded);
        pending.cpuBytes    = cpuBytes;
        pendingMeshUploads.push_back(std::move(pending));
    }

    void RenderResourceManager::OnMaterialInstancePacked(MaterialInstanceResHandle                 handle,
                                                         uint64_t                                  revision,
                                                         std::variant<FrameError, MaterialParamBlob> result)
    {
        auto *slot = materialInstances.Find(handle);
        if (!slot || slot->state == ResidencyState::EVICTING || revision < slot->revision) {
            return;
        }
        if (const auto *error = std::get_if<FrameError>(&result)) {
            slot->lastError = error->message;
            if (slot->state != ResidencyState::RESIDENT) {
                slot->state = ResidencyState::FAILED;
            }
            return;
        }
        const bool wasResident = (slot->state == ResidencyState::RESIDENT);
        slot->params           = std::move(std::get<MaterialParamBlob>(result));
        if (const auto *tpl = materialTemplates.Find(slot->templateHandle)) {
            slot->surfaceFacts = MaterialBinder::ExtractSurfaceFacts(tpl->schema.set2Layout, slot->params, tpl->opaqueRenderState, revision);
        }
        const auto syncRes = SyncInstanceParamSlice(*slot, std::max(lastSubmitSerial, slot->pinnedUntilSerial.Load()));
        if (const auto *error = std::get_if<FrameError>(&syncRes)) {
            slot->lastError = error->message;
            if (!wasResident) {
                slot->state = ResidencyState::FAILED;
            }
            return;
        }
        slot->revision         = revision;
        slot->bindingVersion += 1;
        slot->state            = ResidencyState::RESIDENT;
        slot->lastError.clear();
        if (!wasResident) {
            ++telemetry.residentInstances;
        }
    }

    void RenderResourceManager::AdvanceCompletedUploads(uint64_t currentSubmitSerial, uint64_t completedSerial)
    {
        lastCompletedSerial = std::max(lastCompletedSerial, completedSerial);
        lastSubmitSerial    = std::max(lastSubmitSerial, currentSubmitSerial);
        while (!inflightUploads.empty() && inflightUploads.front().serial <= completedSerial) {
            auto ticket = std::move(inflightUploads.front());
            inflightUploads.pop_front();
            if (telemetry.inflightUploadBytes >= ticket.bytes) {
                telemetry.inflightUploadBytes -= ticket.bytes;
            } else {
                telemetry.inflightUploadBytes = 0;
            }
            if (ticket.isStagedIntermediate || ticket.isSubRegionUpdate) {
                continue;
            }
            if (ticket.isTexture) {
                auto *slot = textures.Find(ticket.textureHandle);
                if (ticket.isHotReloadSwap) {
                    const bool staleSwap = !slot || (ticket.requireNewerRevision ? (ticket.revision <= slot->revision) : (ticket.revision < slot->revision));
                    if (staleSwap) {
                        if (ticket.stagedImage.IsValid()) {
                            ScheduleDestroyImage(ticket.stagedImage, {}, completedSerial);
                        }
                        continue;
                    }
                    const bool     wasSampleable = (slot->state == ResidencyState::RESIDENT || slot->state == ResidencyState::PARTIAL_RESIDENT);
                    const uint64_t retireSerial =
                        std::max({currentSubmitSerial, ticket.submitSerial, slot->pinnedUntilSerial.Load(), slot->pendingUploadSerial, completedSerial});
                    if (slot->gpuImage.IsValid() && slot->gpuImage != ticket.stagedImage) {
                        ScheduleDestroyImage(slot->gpuImage, slot->bindless, retireSerial);
                        telemetry.gpuTextureBytes = telemetry.gpuTextureBytes >= slot->gpuBytes ? (telemetry.gpuTextureBytes - slot->gpuBytes) : 0u;
                        slot->bindless = {};
                    }
                    slot->gpuImage         = ticket.stagedImage;
                    slot->desc             = ticket.stagedImageDesc;
                    slot->registerBindless = ticket.stagedRegisterBindless;
                    slot->gpuBytes         = ticket.stagedImageBytes;
                    slot->revision         = ticket.revision;
                    slot->bindingVersion += 1;
                    slot->residentTopMip   = ticket.topMip;
                    slot->state            = ResidencyState::RESIDENT;
                    telemetry.gpuTextureBytes += ticket.stagedImageBytes;
                    ++telemetry.hotReloadCount;
                    if (slot->registerBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
                        auto reg = backend.RegisterBindlessImage(slot->gpuImage, BindlessResourceKind::SAMPLED_IMAGE);
                        if (const auto *bh = std::get_if<BindlessHandle>(&reg)) {
                            slot->bindless = *bh;
                        }
                    }
                    PatchSubscribedMaterialsForTexture(ticket.textureHandle, true);
                    if (!wasSampleable) {
                        ++telemetry.residentTextures;
                    }
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant, slot->deviceEpoch}, slot->state, ticket.serial);
                    }
                    if (slot->refCount == 0u && slot->pendingUploadCount == 0u && slot->gpuImage.IsValid()) {
                        LruPushTexture(ticket.textureHandle.index, *slot);
                    }
                } else if (slot && ticket.revision == slot->revision) {
                    const bool wasSampleable = (slot->state == ResidencyState::RESIDENT || slot->state == ResidencyState::PARTIAL_RESIDENT);
                    slot->residentTopMip     = std::min(slot->residentTopMip, ticket.topMip);
                    if (ticket.isFullCompletion) {
                        slot->state = ResidencyState::RESIDENT;
                    } else if (slot->state != ResidencyState::RESIDENT) {
                        slot->state = ResidencyState::PARTIAL_RESIDENT;
                    }
                    if (!wasSampleable) {
                        ++telemetry.residentTextures;
                    }
                    if (slot->bindless.IsValid()) {
                        PatchSubscribedMaterialsForTexture(ticket.textureHandle, true);
                    }
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant, slot->deviceEpoch}, slot->state, ticket.serial);
                    }
                    if (slot->refCount == 0u && slot->pendingUploadCount == 0u && slot->gpuImage.IsValid()) {
                        LruPushTexture(ticket.textureHandle.index, *slot);
                    }
                }
            } else {
                auto *slot = meshes.Find(ticket.meshHandle);
                if (ticket.isHotReloadSwap) {
                    const bool staleSwap = !slot || !ticket.stagedMesh ||
                                           (ticket.requireNewerRevision ? (ticket.revision <= slot->revision) : (ticket.revision < slot->revision));
                    if (staleSwap) {
                        if (ticket.stagedMesh) {
                            if (ticket.stagedMesh->vertexAlloc.IsValid()) {
                                geometryPool.ScheduleFree(ticket.stagedMesh->vertexAlloc, retirementQueue, completedSerial);
                            }
                            if (ticket.stagedMesh->indexAlloc.IsValid()) {
                                geometryPool.ScheduleFree(ticket.stagedMesh->indexAlloc, retirementQueue, completedSerial);
                            }
                        }
                        continue;
                    }
                    const bool     wasResident = (slot->state == ResidencyState::RESIDENT);
                    const uint64_t retireSerial =
                        std::max({currentSubmitSerial, ticket.submitSerial, slot->pinnedUntilSerial.Load(), slot->pendingUploadSerial, completedSerial});
                    if (slot->vertexAlloc.IsValid()) {
                        geometryPool.ScheduleFree(slot->vertexAlloc, retirementQueue, retireSerial);
                    }
                    if (slot->indexAlloc.IsValid()) {
                        geometryPool.ScheduleFree(slot->indexAlloc, retirementQueue, retireSerial);
                    }
                    telemetry.gpuGeometryBytes = telemetry.gpuGeometryBytes >= slot->gpuBytes ? (telemetry.gpuGeometryBytes - slot->gpuBytes) : 0u;
                    auto &staged               = *ticket.stagedMesh;
                    slot->vertexSemanticMask   = staged.vertexSemanticMask;
                    slot->bounds               = staged.bounds;
                    slot->lods                 = std::move(staged.lods);
                    if (staged.renderMeshData) {
                        slot->renderMeshData = std::move(*staged.renderMeshData);
                        slot->lodDistances   = std::move(staged.lodDistances);
                    }
                    slot->vertexBuffer         = staged.vertexAlloc.buffer;
                    slot->vertexBufferOffset   = staged.vertexAlloc.offset;
                    slot->vertexBufferSize     = staged.vertexAlloc.dataSize;
                    slot->vertexPoolPage       = staged.vertexAlloc.pageIndex;
                    slot->indexBuffer          = staged.indexAlloc.buffer;
                    slot->indexBufferOffset    = staged.indexAlloc.offset;
                    slot->indexBufferSize      = staged.indexAlloc.dataSize;
                    slot->indexPoolPage        = staged.indexAlloc.pageIndex;
                    slot->vertexAlloc          = staged.vertexAlloc;
                    slot->indexAlloc           = staged.indexAlloc;
                    slot->gpuBytes             = staged.gpuBytes;
                    slot->retainCpuGeometry    = staged.retainCpuGeometry;
                    slot->cpuVertices          = std::move(staged.cpuVertices);
                    slot->cpuIndices           = std::move(staged.cpuIndices);
                    if (slot->cpuGeometryRefCount > 0u && staged.cpuGeometry) {
                        slot->cpuGeometry = std::move(staged.cpuGeometry);
                        if (const auto host = resourceHost.lock()) {
                            host->PublishCpuGeometry(ticket.meshHandle, slot->cpuGeometry);
                        }
                    }
                    slot->revision             = ticket.revision;
                    slot->bindingVersion += 1;
                    slot->state                = ResidencyState::RESIDENT;
                    InvalidateVertexInputCacheForMesh(ticket.meshHandle);
                    telemetry.gpuGeometryBytes += staged.gpuBytes;
                    ++telemetry.hotReloadCount;
                    if (!wasResident) {
                        ++telemetry.residentMeshes;
                    }
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant, slot->deviceEpoch}, ResidencyState::RESIDENT, ticket.serial);
                    }
                    if (slot->refCount == 0u && slot->vertexBuffer.IsValid()) {
                        LruPushMesh(ticket.meshHandle.index, *slot);
                    }
                } else if (slot && ticket.revision == slot->revision) {
                    const bool wasResident = (slot->state == ResidencyState::RESIDENT);
                    slot->state            = ResidencyState::RESIDENT;
                    if (!wasResident) {
                        ++telemetry.residentMeshes;
                    }
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, slot->revision, slot->usageVariant, slot->deviceEpoch}, ResidencyState::RESIDENT, ticket.serial);
                    }
                    if (slot->refCount == 0u && slot->vertexBuffer.IsValid()) {
                        LruPushMesh(ticket.meshHandle.index, *slot);
                    }
                }
            }
        }
        (void)retirementQueue.Reclaim(completedSerial);
    }

    FrameOperationResult RenderResourceManager::ProcessPendingUploads(uint64_t currentSubmitSerial)
    {
        uint64_t bytesThisFrame   = 0;
        uint32_t createsThisFrame = 0;

        auto popPendingTexture = [&](TextureResourceSlot *slot, TextureResHandle handle) {
            if (slot && slot->pendingUploadCount > 0u) {
                --slot->pendingUploadCount;
                if (slot->pendingUploadCount == 0u && slot->refCount == 0u && slot->gpuImage.IsValid() &&
                    (slot->state == ResidencyState::RESIDENT || slot->state == ResidencyState::PARTIAL_RESIDENT)) {
                    LruPushTexture(handle.index, *slot);
                }
            }
            pendingTextureUploads.pop_front();
        };

        // 1. Admit texture uploads within frame & inflight budgets (supporting partial tail-mip streaming).
        while (!pendingTextureUploads.empty()) {
            auto &pending = pendingTextureUploads.front();
            auto *slot    = textures.Find(pending.handle);
            const bool stale = !slot || (pending.stagedOwnedBySlot && slot->gpuImage != pending.stagedImage) ||
                               (pending.isHotReload ? (pending.revision <= slot->revision) : (pending.revision < slot->revision));
            if (stale) {
                if (!pending.stagedOwnedBySlot && pending.stagedImage.IsValid()) {
                    ScheduleDestroyImage(pending.stagedImage, {}, std::max(currentSubmitSerial, pending.lastUploadSerial));
                }
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                popPendingTexture(slot, pending.handle);
                continue;
            }
            if (pending.decoded.mips.empty()) {
                if (!pending.stagedOwnedBySlot && pending.stagedImage.IsValid()) {
                    ScheduleDestroyImage(pending.stagedImage, {}, std::max(currentSubmitSerial, pending.lastUploadSerial));
                }
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                popPendingTexture(slot, pending.handle);
                continue;
            }
            if (!pending.stagedImage.IsValid() && createsThisFrame >= budget.maxCreatesPerFrame) {
                break;
            }

            StreamingUploadBatch batch;
            batch.queue               = QueueClass::TRANSFER;
            uint64_t batchBytes       = 0;
            uint32_t batchTopMip      = UINT32_MAX;
            size_t   admittedMips     = 0;
            const size_t totalMips    = pending.decoded.mips.size();

            for (size_t i = pending.nextMipCursor; i < totalMips; ++i) {
                const uint64_t mipBytes        = pending.decoded.mips[i].bytes.size();
                const bool     exceedsFrame    = WouldExceedBudget(bytesThisFrame + batchBytes, mipBytes, budget.maxUploadBytesPerFrame);
                const bool     exceedsInflight = WouldExceedBudget(telemetry.inflightUploadBytes + batchBytes, mipBytes, budget.maxInflightUploadBytes);
                const bool     allowOversized  = (admittedMips == 0u && bytesThisFrame == 0u && telemetry.inflightUploadBytes == 0u);
                if ((exceedsFrame || exceedsInflight) && !allowOversized) {
                    break;
                }
                batchBytes += mipBytes;
                batchTopMip = std::min(batchTopMip, pending.decoded.mips[i].mipLevel);
                ++admittedMips;
            }
            if (admittedMips == 0) {
                break;
            }

            if (!pending.stagedImage.IsValid()) {
                auto created = backend.CreateImage(pending.decoded.desc);
                if (const auto *error = std::get_if<FrameError>(&created)) {
                    slot->lastError = error->message;
                    if (error->code == FrameErrorCode::DEVICE_LOST) {
                        OnDeviceLost();
                        return *error;
                    }
                    if (!slot->gpuImage.IsValid()) {
                        slot->state = ResidencyState::FAILED;
                    }
                    telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                    popPendingTexture(slot, pending.handle);
                    continue;
                }
                pending.stagedImage = std::get<ImageHandle>(created);
                ++createsThisFrame;
            }

            for (size_t k = 0; k < admittedMips; ++k) {
                auto &mip = pending.decoded.mips[pending.nextMipCursor + k];
                ImageUploadSpan span;
                span.destination = pending.stagedImage;
                span.mipLevel    = mip.mipLevel;
                span.arrayLayer  = mip.arrayLayer;
                span.imageExtent = mip.extent;
                span.rowPitch    = mip.rowPitch;
                span.data        = std::move(mip.bytes);
                batch.images.push_back(std::move(span));
            }

            auto submitted = backend.SubmitUploadBatch(batch);
            if (const auto *error = std::get_if<FrameError>(&submitted)) {
                slot->lastError = error->message;
                if (error->code == FrameErrorCode::DEVICE_LOST) {
                    OnDeviceLost();
                    return *error;
                }
                if (!pending.stagedOwnedBySlot && pending.stagedImage.IsValid()) {
                    ScheduleDestroyImage(pending.stagedImage, {}, std::max(currentSubmitSerial, pending.lastUploadSerial));
                }
                if (!slot->gpuImage.IsValid()) {
                    slot->state = ResidencyState::FAILED;
                }
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                popPendingTexture(slot, pending.handle);
                continue;
            }

            const uint64_t uploadSerial = std::get<uint64_t>(submitted);
            bytesThisFrame += batchBytes;
            telemetry.inflightUploadBytes += batchBytes;
            telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= batchBytes ? (telemetry.cpuDecodeBytes - batchBytes) : 0u;
            pending.cpuBytes         = pending.cpuBytes >= batchBytes ? (pending.cpuBytes - batchBytes) : 0u;
            pending.stagedGpuBytes += batchBytes;
            pending.lastUploadSerial = uploadSerial;
            pending.minUploadedMip   = std::min(pending.minUploadedMip, batchTopMip);
            pending.nextMipCursor += static_cast<uint32_t>(admittedMips);
            const bool fullDone = (pending.nextMipCursor >= totalMips);

            const bool deferHotReloadSwap = slot->gpuImage.IsValid() && slot->gpuImage != pending.stagedImage;
            if (!deferHotReloadSwap) {
                if (slot->gpuImage != pending.stagedImage) {
                    slot->gpuImage         = pending.stagedImage;
                    slot->desc             = pending.decoded.desc;
                    slot->registerBindless = pending.decoded.registerBindless;
                    slot->gpuBytes         = pending.stagedGpuBytes;
                    if (pending.revision > slot->revision) {
                        slot->revision = pending.revision;
                    }
                    if (pending.isHotReload) {
                        slot->bindingVersion += 1;
                        ++telemetry.hotReloadCount;
                    }
                    telemetry.gpuTextureBytes += pending.stagedGpuBytes;
                    pending.stagedOwnedBySlot = true;
                    if (slot->registerBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
                        auto reg = backend.RegisterBindlessImage(slot->gpuImage, BindlessResourceKind::SAMPLED_IMAGE);
                        if (const auto *bh = std::get_if<BindlessHandle>(&reg)) {
                            slot->bindless = *bh;
                        }
                    }
                    if (slot->bindless.IsValid() &&
                        (slot->state == ResidencyState::RESIDENT || slot->state == ResidencyState::PARTIAL_RESIDENT)) {
                        PatchSubscribedMaterialsForTexture(pending.handle, true);
                    }
                } else {
                    slot->gpuBytes += batchBytes;
                    telemetry.gpuTextureBytes += batchBytes;
                }
                slot->pendingUploadSerial = std::max(slot->pendingUploadSerial, uploadSerial);
            }

            InflightUploadTicket ticket;
            ticket.serial           = uploadSerial;
            ticket.submitSerial     = currentSubmitSerial;
            ticket.bytes            = batchBytes;
            ticket.revision         = pending.revision;
            ticket.isTexture        = true;
            ticket.isFullCompletion = fullDone;
            ticket.topMip           = deferHotReloadSwap ? pending.minUploadedMip : batchTopMip;
            ticket.textureHandle    = pending.handle;
            if (deferHotReloadSwap && fullDone) {
                // Publish replacement image only after GPU upload completes; old image retires after pinSerial.
                ticket.isHotReloadSwap        = true;
                ticket.requireNewerRevision   = pending.isHotReload;
                ticket.stagedImage            = pending.stagedImage;
                ticket.stagedImageDesc        = pending.decoded.desc;
                ticket.stagedImageBytes       = pending.stagedGpuBytes;
                ticket.stagedRegisterBindless = pending.decoded.registerBindless;
            } else if (deferHotReloadSwap) {
                ticket.isStagedIntermediate = true;
            }
            inflightUploads.push_back(std::move(ticket));

            if (fullDone) {
                popPendingTexture(slot, pending.handle);
            } else {
                break; // Yield remaining higher mips to subsequent frame budgets.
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

            uint32_t vbCreates = 0u;
            auto     vbRes     = geometryPool.AllocateVertices(pending.decoded.vertexBytes.size(), &vbCreates);
            if (const auto *error = std::get_if<FrameError>(&vbRes)) {
                slot->lastError = error->message;
                if (error->code == FrameErrorCode::DEVICE_LOST) {
                    OnDeviceLost();
                    return *error;
                }
                if (!slot->vertexBuffer.IsValid()) {
                    slot->state = ResidencyState::FAILED;
                }
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingMeshUploads.pop_front();
                continue;
            }
            GeometryPoolAllocation newVbAlloc = std::get<GeometryPoolAllocation>(vbRes);
            GeometryPoolAllocation newIbAlloc{};
            uint32_t               ibCreates = 0u;
            if (!pending.decoded.indexBytes.empty()) {
                auto ibRes = geometryPool.AllocateIndices(pending.decoded.indexBytes.size(), &ibCreates);
                if (const auto *error = std::get_if<FrameError>(&ibRes)) {
                    geometryPool.Free(newVbAlloc);
                    slot->lastError = error->message;
                    if (error->code == FrameErrorCode::DEVICE_LOST) {
                        OnDeviceLost();
                        return *error;
                    }
                    if (!slot->vertexBuffer.IsValid()) {
                        slot->state = ResidencyState::FAILED;
                    }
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
                if (!pending.decoded.indexBytes.empty()) {
                    keptIb = std::make_shared<std::vector<uint8_t>>(pending.decoded.indexBytes);
                }
            }

            StreamingUploadBatch batch;
            batch.queue = QueueClass::TRANSFER;
            batch.buffers.push_back(BufferUploadSpan{newVbAlloc.buffer, newVbAlloc.offset, std::move(pending.decoded.vertexBytes)});
            if (newIbAlloc.IsValid()) {
                batch.buffers.push_back(BufferUploadSpan{newIbAlloc.buffer, newIbAlloc.offset, std::move(pending.decoded.indexBytes)});
            }

            auto submitted = backend.SubmitUploadBatch(batch);
            if (const auto *error = std::get_if<FrameError>(&submitted)) {
                geometryPool.Free(newVbAlloc);
                if (newIbAlloc.IsValid()) {
                    geometryPool.Free(newIbAlloc);
                }
                slot->lastError = error->message;
                if (error->code == FrameErrorCode::DEVICE_LOST) {
                    OnDeviceLost();
                    return *error;
                }
                if (!slot->vertexBuffer.IsValid()) {
                    slot->state = ResidencyState::FAILED;
                }
                telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;
                pendingMeshUploads.pop_front();
                continue;
            }

            const uint64_t uploadSerial       = std::get<uint64_t>(submitted);
            const uint64_t allocatedGpuBytes  = newVbAlloc.size + newIbAlloc.size;
            const bool     deferHotReloadSwap = slot->vertexAlloc.IsValid();

            InflightUploadTicket ticket;
            ticket.serial           = uploadSerial;
            ticket.submitSerial     = currentSubmitSerial;
            ticket.bytes            = meshBytes;
            ticket.revision         = pending.revision;
            ticket.isTexture        = false;
            ticket.isFullCompletion = true;
            ticket.meshHandle       = pending.handle;

            if (deferHotReloadSwap) {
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
                staged->cpuGeometry         = std::move(pending.stagedCpuGeometry);
                staged->cpuVertices         = std::move(keptVb);
                staged->cpuIndices          = std::move(keptIb);
                ticket.isHotReloadSwap      = true;
                ticket.requireNewerRevision = pending.isHotReload;
                ticket.stagedMesh           = std::move(staged);
            } else {
                slot->vertexSemanticMask  = pending.decoded.vertexSemanticMask;
                slot->bounds              = pending.decoded.bounds;
                slot->lods                = std::move(pending.decoded.lods);
                if (pending.renderMeshData) {
                    slot->renderMeshData = std::move(*pending.renderMeshData);
                    slot->lodDistances   = std::move(pending.lodDistances);
                }
                slot->vertexBuffer        = newVbAlloc.buffer;
                slot->vertexBufferOffset  = newVbAlloc.offset;
                slot->vertexBufferSize    = newVbAlloc.dataSize;
                slot->vertexPoolPage      = newVbAlloc.pageIndex;
                slot->indexBuffer         = newIbAlloc.buffer;
                slot->indexBufferOffset   = newIbAlloc.offset;
                slot->indexBufferSize     = newIbAlloc.dataSize;
                slot->indexPoolPage       = newIbAlloc.pageIndex;
                slot->vertexAlloc         = newVbAlloc;
                slot->indexAlloc          = newIbAlloc;
                slot->gpuBytes            = allocatedGpuBytes;
                slot->retainCpuGeometry   = pending.decoded.retainCpuGeometry;
                if (pending.stagedCpuGeometry) {
                    slot->cpuGeometry = std::move(pending.stagedCpuGeometry);
                }
                slot->cpuVertices         = std::move(keptVb);
                slot->cpuIndices          = std::move(keptIb);
                if (pending.revision > slot->revision) {
                    slot->revision = pending.revision;
                }
                if (pending.isHotReload) {
                    slot->bindingVersion += 1;
                    InvalidateVertexInputCacheForMesh(pending.handle);
                    ++telemetry.hotReloadCount;
                }
                slot->pendingUploadSerial = std::max(slot->pendingUploadSerial, uploadSerial);
                telemetry.gpuGeometryBytes += allocatedGpuBytes;
            }
            bytesThisFrame += meshBytes;
            telemetry.inflightUploadBytes += meshBytes;
            telemetry.cpuDecodeBytes = telemetry.cpuDecodeBytes >= pending.cpuBytes ? (telemetry.cpuDecodeBytes - pending.cpuBytes) : 0u;

            inflightUploads.push_back(std::move(ticket));
            pendingMeshUploads.pop_front();
        }
        return FrameOperationComplete{};
    }

    void RenderResourceManager::EvictOverBudget(uint64_t completedSerial)
    {
        // O(1)-unlink LRU eviction for unreferenced, unpinned textures over budget.
        uint32_t cursor = textureLru.head;
        while (telemetry.gpuTextureBytes > budget.maxGpuTextureBytes && cursor != UINT32_MAX) {
            TextureResHandle handle;
            auto            *slot = textures.FindByIndex(cursor, &handle);
            if (!slot) {
                break;
            }
            const uint32_t next       = slot->lruNext;
            const uint64_t safeSerial = std::max(slot->pinnedUntilSerial.Load(), slot->pendingUploadSerial);
            if (slot->refCount == 0u && slot->pendingUploadCount == 0u && completedSerial >= safeSerial &&
                (slot->state == ResidencyState::RESIDENT || slot->state == ResidencyState::PARTIAL_RESIDENT)) {
                slot->state = ResidencyState::EVICTING;
                LruRemoveTexture(cursor, *slot);
                ScheduleDestroyImage(slot->gpuImage, slot->bindless, completedSerial);
                slot->gpuImage       = {};
                slot->bindless       = {};
                slot->residentTopMip = UINT32_MAX;
                if (telemetry.gpuTextureBytes >= slot->gpuBytes) {
                    telemetry.gpuTextureBytes -= slot->gpuBytes;
                } else {
                    telemetry.gpuTextureBytes = 0;
                }
                slot->gpuBytes = 0;
                slot->state    = ResidencyState::UNLOADED;
                slot->bindingVersion += 1;
                PatchSubscribedMaterialsForTexture(handle, false);
                if (telemetry.residentTextures > 0) {
                    --telemetry.residentTextures;
                }
                ++telemetry.evictedCount;
            }
            cursor = next;
        }

        // O(1)-unlink LRU eviction for unreferenced, unpinned meshes over budget.
        cursor = meshLru.head;
        while (telemetry.gpuGeometryBytes > budget.maxGpuGeometryBytes && cursor != UINT32_MAX) {
            MeshResHandle handle;
            auto         *slot = meshes.FindByIndex(cursor, &handle);
            if (!slot) {
                break;
            }
            const uint32_t next       = slot->lruNext;
            const uint64_t safeSerial = std::max(slot->pinnedUntilSerial.Load(), slot->pendingUploadSerial);
            if (slot->refCount == 0u && completedSerial >= safeSerial && slot->state == ResidencyState::RESIDENT) {
                slot->state = ResidencyState::EVICTING;
                LruRemoveMesh(cursor, *slot);
                if (slot->vertexAlloc.IsValid()) {
                    geometryPool.ScheduleFree(slot->vertexAlloc, retirementQueue, completedSerial);
                }
                if (slot->indexAlloc.IsValid()) {
                    geometryPool.ScheduleFree(slot->indexAlloc, retirementQueue, completedSerial);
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
                slot->cpuVertices.reset();
                slot->cpuIndices.reset();
                if (telemetry.gpuGeometryBytes >= slot->gpuBytes) {
                    telemetry.gpuGeometryBytes -= slot->gpuBytes;
                } else {
                    telemetry.gpuGeometryBytes = 0;
                }
                slot->gpuBytes = 0;
                slot->state    = ResidencyState::UNLOADED;
                slot->bindingVersion += 1;
                InvalidateVertexInputCacheForMesh(handle);
                if (telemetry.residentMeshes > 0) {
                    --telemetry.residentMeshes;
                }
                ++telemetry.evictedCount;
            }
            cursor = next;
        }
    }

    FrameOperationResult RenderResourceManager::BeginFrameBoundary(uint64_t currentSubmitSerial, uint64_t completedSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        lastCompletedSerial = std::max(lastCompletedSerial, completedSerial);
        lastSubmitSerial    = std::max(lastSubmitSerial, currentSubmitSerial);
        threads.AsyncCompletions().Drain();
        AdvanceCompletedUploads(currentSubmitSerial, completedSerial);
        const auto uploaded = ProcessPendingUploads(currentSubmitSerial);
        if (const auto *error = std::get_if<FrameError>(&uploaded)) {
            return *error;
        }
        EvictOverBudget(completedSerial);
        (void)retirementQueue.Reclaim(completedSerial);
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
            if (slot->gpuImage.IsValid() &&
                (slot->state == ResidencyState::RESIDENT || slot->state == ResidencyState::PARTIAL_RESIDENT)) {
                return slot->gpuImage;
            }
        }
        return GetFallbackTexture(fallback);
    }

    uint32_t RenderResourceManager::ResolveTextureBindlessIndex(TextureResHandle handle, FallbackTextureKind fallback) const noexcept
    {
        if (const auto *slot = textures.Find(handle)) {
            if (slot->bindless.IsValid() &&
                (slot->state == ResidencyState::RESIDENT || slot->state == ResidencyState::PARTIAL_RESIDENT)) {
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

    const PersistentBufferSlot *RenderResourceManager::FindPersistentBufferReadOnly(BufferResHandle handle) const noexcept
    {
        return buffers.Find(handle);
    }

    const PersistentImageSlot *RenderResourceManager::FindPersistentImageReadOnly(ImageResHandle handle) const noexcept
    {
        return images.Find(handle);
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

    bool RenderResourceManager::IsDeviceLost() const noexcept
    {
        return deviceLost.load(std::memory_order_acquire);
    }

    uint32_t RenderResourceManager::PendingUploadCount() const noexcept
    {
        return static_cast<uint32_t>(pendingTextureUploads.size() + pendingMeshUploads.size());
    }

    void RenderResourceManager::OnDeviceLost() noexcept
    {
        deviceLost.store(true, std::memory_order_release);
    }

    void RenderResourceManager::Shutdown() noexcept
    {
        if (shutdownDone) {
            return;
        }
        shutdownDone = true;
        aliveToken->store(false, std::memory_order_release);
        threads.BackgroundPool().WaitIdle();
        threads.AsyncCompletions().Drain();

        for (auto &pending : pendingTextureUploads) {
            if (!pending.stagedOwnedBySlot && pending.stagedImage.IsValid()) {
                (void)backend.DestroyImage(pending.stagedImage);
            }
        }
        for (auto &ticket : inflightUploads) {
            if (ticket.isTexture && ticket.isHotReloadSwap && ticket.stagedImage.IsValid()) {
                (void)backend.DestroyImage(ticket.stagedImage);
            }
        }
        pendingTextureUploads.clear();
        pendingMeshUploads.clear();
        inflightUploads.clear();

        textures.ForEachAlive([this](TextureResHandle, TextureResourceSlot &slot) {
            if (slot.bindless.IsValid()) {
                (void)backend.UnregisterBindless(slot.bindless);
            }
            if (slot.gpuImage.IsValid()) {
                (void)backend.DestroyImage(slot.gpuImage);
            }
        });
        geometryPool.Shutdown();
        materialTemplates.ForEachAlive([this](MaterialTemplateResHandle, MaterialTemplateSlot &slot) {
            if (slot.ownsShaders) {
                if (slot.placeholderShader.IsValid()) {
                    (void)backend.DestroyShader(slot.placeholderShader);
                }
                for (const auto &entry : slot.variants) {
                    if (entry.shader.IsValid()) {
                        (void)backend.DestroyShader(entry.shader);
                    }
                }
            }
        });
        for (auto &page : materialParamPages) {
            if (page.buffer.IsValid()) {
                (void)backend.DestroyBuffer(page.buffer);
                page.buffer = {};
            }
        }
        materialParamPages.clear();
        for (auto &[desc, smp] : cachedSamplers) {
            if (smp.IsValid()) {
                (void)backend.DestroySampler(smp);
            }
        }
        cachedSamplers.clear();
        vertexInputCache.clear();
        buffers.ForEachAlive([this](BufferResHandle, PersistentBufferSlot &slot) {
            if (slot.bindless.IsValid()) {
                (void)backend.UnregisterBindless(slot.bindless);
            }
            if (slot.gpuBuffer.IsValid()) {
                (void)backend.DestroyBuffer(slot.gpuBuffer);
            }
        });
        images.ForEachAlive([this](ImageResHandle, PersistentImageSlot &slot) {
            if (slot.bindless.IsValid()) {
                (void)backend.UnregisterBindless(slot.bindless);
            }
            if (slot.gpuImage.IsValid()) {
                (void)backend.DestroyImage(slot.gpuImage);
            }
        });

        for (auto &fbBindless : fallbackBindless) {
            if (fbBindless.IsValid()) {
                (void)backend.UnregisterBindless(fbBindless);
                fbBindless = {};
            }
        }
        for (auto &fb : fallbacks) {
            if (fb.IsValid()) {
                (void)backend.DestroyImage(fb);
                fb = {};
            }
        }
        (void)retirementQueue.FlushAll();

        textures.Clear();
        meshes.Clear();
        materialTemplates.Clear();
        materialInstances.Clear();
        buffers.Clear();
        images.Clear();
        textureLru          = {};
        meshLru             = {};
        telemetry           = {};
        lastCompletedSerial = 0;
        lastSubmitSerial    = 0;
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

    FrameOperationResult RenderResourceManager::UpdateTextureSubRegion(TextureResHandle              handle,
                                                                       const TextureSubRegionUpdate &update,
                                                                       uint64_t                      currentSubmitSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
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
        if (!update.pixels || update.pixels->empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region pixels must not be empty"};
        }
        const auto &desc = slot->desc;
        if (update.mipLevel >= desc.mipLevels || update.arrayLayer >= desc.arrayLayers || update.extent.width == 0u || update.extent.height == 0u ||
            update.extent.depth == 0u || update.offset.x < 0 || update.offset.y < 0 || update.offset.z < 0) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region parameters are invalid"};
        }
        const uint32_t mipW = std::max(1u, desc.extent.width >> update.mipLevel);
        const uint32_t mipH = std::max(1u, desc.extent.height >> update.mipLevel);
        const uint32_t mipD = std::max(1u, desc.extent.depth >> update.mipLevel);
        if (static_cast<uint32_t>(update.offset.x) >= mipW || static_cast<uint32_t>(update.offset.y) >= mipH ||
            static_cast<uint32_t>(update.offset.z) >= mipD || update.extent.width > mipW - static_cast<uint32_t>(update.offset.x) ||
            update.extent.height > mipH - static_cast<uint32_t>(update.offset.y) ||
            update.extent.depth > mipD - static_cast<uint32_t>(update.offset.z)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region exceeds mip bounds"};
        }
        const auto &fmt = GetImageFormatInfo(desc.format);
        if (fmt.blockSize == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region format has invalid block size"};
        }
        const uint32_t bw      = std::max(1u, fmt.blockWidth);
        const uint32_t bh      = std::max(1u, fmt.blockHeight);
        const uint64_t blocksW = (static_cast<uint64_t>(update.extent.width) + bw - 1u) / bw;
        const uint64_t rows    = (static_cast<uint64_t>(update.extent.height) + bh - 1u) / bh;
        if (blocksW > std::numeric_limits<uint64_t>::max() / fmt.blockSize) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region row size overflows"};
        }
        const uint64_t tightRow = blocksW * fmt.blockSize;
        if (update.rowPitch != 0u && update.rowPitch < tightRow) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region rowPitch is smaller than tight row size"};
        }
        const uint64_t srcPitch = update.rowPitch != 0u ? static_cast<uint64_t>(update.rowPitch) : tightRow;
        if (rows == 0u || rows > std::numeric_limits<uint64_t>::max() / update.extent.depth) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region slice count overflows"};
        }
        const uint64_t totalSlices = rows * update.extent.depth;
        if (totalSlices == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region has zero rows"};
        }
        if (srcPitch > 0u && (totalSlices - 1u) > (std::numeric_limits<uint64_t>::max() - tightRow) / srcPitch) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region byte size overflows"};
        }
        const uint64_t minBytes = (totalSlices - 1u) * srcPitch + tightRow;
        if (update.pixels->size() < minBytes) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region pixel buffer is truncated"};
        }

        StreamingUploadBatch batch;
        batch.queue = QueueClass::GRAPHICS;
        ImageUploadSpan span;
        span.destination      = slot->gpuImage;
        span.mipLevel         = update.mipLevel;
        span.arrayLayer       = update.arrayLayer;
        span.imageOffset      = update.offset;
        span.imageExtent      = update.extent;
        span.rowPitch         = update.rowPitch;
        span.data             = *update.pixels;
        span.preserveContents = true;
        const uint64_t bytes  = span.data.size();
        batch.images.push_back(std::move(span));

        auto submitted = backend.SubmitUploadBatch(batch);
        if (const auto *error = std::get_if<FrameError>(&submitted)) {
            if (error->code == FrameErrorCode::DEVICE_LOST) {
                OnDeviceLost();
            }
            return *error;
        }
        const uint64_t uploadSerial = std::get<uint64_t>(submitted);
        slot->pendingUploadSerial   = std::max(slot->pendingUploadSerial, uploadSerial);
        slot->bindingVersion += 1;
        telemetry.inflightUploadBytes += bytes;

        InflightUploadTicket ticket;
        ticket.serial            = uploadSerial;
        ticket.submitSerial      = currentSubmitSerial;
        ticket.bytes             = bytes;
        ticket.revision          = slot->revision;
        ticket.isTexture         = true;
        ticket.isSubRegionUpdate = true;
        ticket.textureHandle     = handle;
        inflightUploads.push_back(std::move(ticket));

        AdvanceCompletedUploads(currentSubmitSerial, backend.PollCompletedSerial());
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

        MaterialSchema mergedSchema               = data.schema;
        const bool     buildSchemaFromReflection  = (data.schema.set2Layout.layoutFingerprint == 0u);
        std::vector<Name> seenTags;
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
                const auto &prog = tech.variants.empty() ? tech.program : tech.variants.front().program;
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
            const auto &prog = tech.variants.empty() ? tech.program : tech.variants.front().program;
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
                    auto created = GetOrCreateCachedSampler(smp.descriptor);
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
        for (const auto &tech : data.techniques) {
            if (tech.tag.Empty()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material technique requires a non-empty tag"};
            }
            const auto addIfMissing = [&](const RenderTechniqueData &program, const ShaderVariant &pipeline, bool skinned, bool agnostic,
                                          uint16_t vertexMask) -> std::optional<FrameError> {
                const bool exists = std::ranges::any_of(tpl.variants, [&](const MaterialVariantShaderEntry &existing) {
                    return existing.tag == tech.tag && existing.skinned == skinned && existing.vertexMask == vertexMask &&
                           existing.pipelineAgnostic == agnostic && SameVariant(existing.pipeline, pipeline);
                });
                if (exists) {
                    return std::nullopt;
                }
                if (program.backend != backend.GetAPI() || !program.vertex || !program.fragment) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material technique program backend or stages are invalid"};
                }
                auto shaderRes = CreateFrameShader(backend, program);
                if (const auto *error = std::get_if<FrameError>(&shaderRes)) {
                    return *error;
                }
                const ShaderHandle handle = std::get<ShaderHandle>(shaderRes);
                MaterialVariantShaderEntry entry;
                entry.tag              = tech.tag;
                entry.vertexMask       = vertexMask;
                entry.skinned          = skinned;
                entry.shader           = handle;
                entry.pipeline         = pipeline;
                entry.pipelineAgnostic = agnostic;
                entry.renderState      = MaterialRenderState{program.blend, program.depth, program.cullMode};
                entry.reflection       = backend.GetShaderReflection(handle);
                tpl.variants.push_back(std::move(entry));
                return std::nullopt;
            };
            if (!tech.variants.empty()) {
                for (const auto &v : tech.variants) {
                    if (const auto err = addIfMissing(v.program, v.pipeline, v.skinned, false, v.vertexMask)) {
                        return *err;
                    }
                }
            } else {
                if (const auto err = addIfMissing(tech.program, {}, false, true, 0u)) {
                    return *err;
                }
            }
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
        std::map<uint32_t, RenderResourceKey> textureKeys;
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
                    auto created = GetOrCreateCachedSampler(smp.descriptor);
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

    FrameOperationResult RenderResourceManager::ApplyResourceOps(std::span<const ResourceOp> ops, uint64_t currentSubmitSerial)
    {
        if (IsPrepareReadActive()) {
            return MakePrepareScopeError();
        }
        if (deviceLost.load(std::memory_order_acquire) || shutdownDone) {
            return MakeDeviceLostError();
        }
        if (ops.empty()) {
            return FrameOperationComplete{};
        }

        lastSubmitSerial    = std::max(lastSubmitSerial, currentSubmitSerial);
        lastCompletedSerial = std::max(lastCompletedSerial, backend.PollCompletedSerial());

        std::unordered_set<uint64_t> batchSubscribedMeshes;
        for (const auto &op : ops) {
            if (op.kind == ResourceOpKind::SUBSCRIBE_CPU_GEOMETRY && op.mesh.IsValid()) {
                batchSubscribedMeshes.insert(PackMeshHandleKey(op.mesh));
            }
        }

        const uint64_t            defaultEpoch  = backend.GetDeviceEpoch();
        bool                      queuedUploads = false;
        const auto                hostLocked    = resourceHost.lock();
        std::optional<FrameError> firstError;
        const auto                isReleaseOp = [](ResourceOpKind kind) noexcept {
            return kind == ResourceOpKind::RELEASE_MESH || kind == ResourceOpKind::RELEASE_TEXTURE ||
                   kind == ResourceOpKind::RELEASE_MATERIAL_TEMPLATE || kind == ResourceOpKind::RELEASE_MATERIAL_INSTANCE ||
                   kind == ResourceOpKind::UNSUBSCRIBE_CPU_GEOMETRY;
        };
        // Continue draining RELEASE_* ops after a non-fatal error so dropped proxies never leak.
        const auto recordError = [&](FrameError err) -> bool {
            if (err.code == FrameErrorCode::DEVICE_LOST) {
                firstError = std::move(err);
                return true;
            }
            if (!firstError) {
                firstError = std::move(err);
            }
            return false;
        };

        for (const auto &op : ops) {
            if (firstError && !isReleaseOp(op.kind)) {
                continue;
            }
            switch (op.kind) {
            case ResourceOpKind::CREATE_MESH: {
                if (!op.mesh.IsValid() || !op.meshData || !op.meshData->IsValid()) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MESH requires a valid handle and MeshGeometryData"})) {
                        return *firstError;
                    }
                    break;
                }
                if (op.deviceEpoch != 0u && op.deviceEpoch != defaultEpoch) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MESH deviceEpoch does not match active backend epoch"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t rev   = op.revision ? op.revision : 1u;
                const uint64_t epoch = op.deviceEpoch ? op.deviceEpoch : defaultEpoch;
                auto          *slot  = meshes.Find(op.mesh);
                const auto makeLoader = [&]() -> std::function<std::shared_ptr<const CpuPickableGeometry>()> {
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

                if (!slot) {
                    MeshResourceSlot entry;
                    entry.assetKey          = op.assetKey;
                    entry.revision          = rev;
                    entry.usageVariant      = op.usageVariant;
                    entry.deviceEpoch       = epoch;
                    entry.refCount          = 1u;
                    entry.state             = ResidencyState::UPLOADING;
                    entry.cpuGeometryLoader = makeLoader();
                    slot                    = meshes.InsertAt(op.mesh, std::move(entry));
                    if (!slot) {
                        if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_MESH handle conflict"})) {
                            return *firstError;
                        }
                        break;
                    }
                } else {
                    slot->assetKey          = op.assetKey;
                    slot->revision          = rev;
                    slot->usageVariant      = op.usageVariant;
                    slot->deviceEpoch       = epoch;
                    slot->cpuGeometryLoader = makeLoader();
                    if (slot->refCount == 0u) {
                        LruRemoveMesh(op.mesh.index, *slot);
                        slot->refCount = 1u;
                    }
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
                const uint64_t nextRev = (op.revision > slot->revision) ? op.revision : (slot->revision + 1u);
                if (op.cpuGeometryLoader) {
                    slot->cpuGeometryLoader = op.cpuGeometryLoader;
                } else if (auto compact = ExtractCpuPickableGeometry(*op.meshData)) {
                    slot->cpuGeometryLoader = [value = *compact]() -> std::shared_ptr<const CpuPickableGeometry> {
                        return std::make_shared<CpuPickableGeometry>(value);
                    };
                } else {
                    slot->cpuGeometryLoader = {};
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
                } else {
                    slot->cpuGeometry.reset();
                    if (hostLocked) {
                        hostLocked->PublishCpuGeometry(op.mesh, nullptr);
                    }
                }

                PendingMeshUpload pending;
                pending.handle            = op.mesh;
                pending.revision          = nextRev;
                pending.isHotReload       = true;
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
            case ResourceOpKind::RELEASE_MESH: {
                if (meshes.Find(op.mesh) != nullptr) {
                    if (const auto res = DestroyMesh(op.mesh, currentSubmitSerial); std::holds_alternative<FrameError>(res)) {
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
                if (op.deviceEpoch != 0u && op.deviceEpoch != defaultEpoch) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_TEXTURE deviceEpoch does not match active backend epoch"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t rev   = op.revision ? op.revision : 1u;
                const uint64_t epoch = op.deviceEpoch ? op.deviceEpoch : defaultEpoch;
                auto          *slot  = textures.Find(op.texture);
                if (!slot) {
                    TextureResourceSlot entry;
                    entry.assetKey     = op.assetKey;
                    entry.revision     = rev;
                    entry.usageVariant = op.usageVariant;
                    entry.deviceEpoch  = epoch;
                    entry.desc         = op.textureData->desc;
                    entry.refCount     = 1u;
                    entry.state        = ResidencyState::UPLOADING;
                    slot               = textures.InsertAt(op.texture, std::move(entry));
                    if (!slot) {
                        if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT, "CREATE_TEXTURE handle conflict"})) {
                            return *firstError;
                        }
                        break;
                    }
                } else {
                    slot->assetKey     = op.assetKey;
                    slot->revision     = rev;
                    slot->usageVariant = op.usageVariant;
                    slot->deviceEpoch  = epoch;
                    if (slot->refCount == 0u) {
                        LruRemoveTexture(op.texture.index, *slot);
                        slot->refCount = 1u;
                    }
                }

                DecodedTextureData decoded = *op.textureData;
                decoded.desc.usage |= ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
                if (decoded.mips.empty()) {
                    const bool wasSampleable = slot->gpuImage.IsValid() && slot->state != ResidencyState::FAILED &&
                                               slot->state != ResidencyState::EVICTING;
                    auto created = backend.CreateImage(decoded.desc);
                    if (const auto *error = std::get_if<FrameError>(&created)) {
                        if (error->code == FrameErrorCode::DEVICE_LOST) {
                            OnDeviceLost();
                        }
                        if (!slot->gpuImage.IsValid()) {
                            slot->state = ResidencyState::FAILED;
                        }
                        if (recordError(*error)) {
                            return *firstError;
                        }
                        break;
                    }
                    if (slot->gpuImage.IsValid() || slot->bindless.IsValid()) {
                        const uint64_t retireSerial = std::max({currentSubmitSerial, slot->pinnedUntilSerial.Load(), slot->pendingUploadSerial});
                        ScheduleDestroyImage(slot->gpuImage, slot->bindless, retireSerial);
                        if (telemetry.gpuTextureBytes >= slot->gpuBytes) {
                            telemetry.gpuTextureBytes -= slot->gpuBytes;
                        } else {
                            telemetry.gpuTextureBytes = 0;
                        }
                        slot->gpuBytes = 0;
                        slot->bindless = {};
                    }
                    slot->gpuImage         = std::get<ImageHandle>(created);
                    slot->desc             = decoded.desc;
                    slot->registerBindless = decoded.registerBindless;
                    slot->state            = ResidencyState::RESIDENT;
                    slot->bindingVersion += 1;
                    if (!wasSampleable) {
                        ++telemetry.residentTextures;
                    }
                    if (slot->registerBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
                        auto reg = backend.RegisterBindlessImage(slot->gpuImage, BindlessResourceKind::SAMPLED_IMAGE);
                        if (const auto *bh = std::get_if<BindlessHandle>(&reg)) {
                            slot->bindless = *bh;
                        }
                    }
                    if (slot->bindless.IsValid() || wasSampleable) {
                        PatchSubscribedMaterialsForTexture(op.texture, true);
                    }
                    break;
                }
                slot->desc = op.textureData->desc;
                std::sort(decoded.mips.begin(), decoded.mips.end(), [](const DecodedImageMip &a, const DecodedImageMip &b) {
                    return a.mipLevel != b.mipLevel ? (a.mipLevel > b.mipLevel) : (a.arrayLayer < b.arrayLayer);
                });
                const uint64_t cpuBytes = EstimateTextureBytes(decoded);
                telemetry.cpuDecodeBytes += cpuBytes;
                ++slot->pendingUploadCount;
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
                    if (const auto res = ProcessPendingUploads(currentSubmitSerial); std::holds_alternative<FrameError>(res)) {
                        if (recordError(std::get<FrameError>(res))) {
                            return *firstError;
                        }
                        break;
                    }
                    AdvanceCompletedUploads(currentSubmitSerial, backend.PollCompletedSerial());
                    queuedUploads = false;
                }
                if (const auto res = UpdateTextureSubRegion(op.texture, op.subRegionUpdate, currentSubmitSerial);
                    std::holds_alternative<FrameError>(res)) {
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
                const uint64_t     nextRev = (op.revision > slot->revision) ? op.revision : (slot->revision + 1u);
                DecodedTextureData decoded = *op.textureData;
                decoded.desc.usage |= ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
                if (decoded.mips.empty()) {
                    const bool wasSampleable = slot->gpuImage.IsValid() && slot->state != ResidencyState::FAILED &&
                                               slot->state != ResidencyState::EVICTING;
                    auto created = backend.CreateImage(decoded.desc);
                    if (const auto *error = std::get_if<FrameError>(&created)) {
                        if (error->code == FrameErrorCode::DEVICE_LOST) {
                            OnDeviceLost();
                        }
                        if (recordError(*error)) {
                            return *firstError;
                        }
                        break;
                    }
                    LruRemoveTexture(op.texture.index, *slot);
                    if (slot->gpuImage.IsValid() || slot->bindless.IsValid()) {
                        const uint64_t retireSerial = std::max({currentSubmitSerial, slot->pinnedUntilSerial.Load(), slot->pendingUploadSerial});
                        ScheduleDestroyImage(slot->gpuImage, slot->bindless, retireSerial);
                        if (telemetry.gpuTextureBytes >= slot->gpuBytes) {
                            telemetry.gpuTextureBytes -= slot->gpuBytes;
                        } else {
                            telemetry.gpuTextureBytes = 0;
                        }
                        slot->gpuBytes = 0;
                        slot->bindless = {};
                    }
                    slot->gpuImage         = std::get<ImageHandle>(created);
                    slot->desc             = decoded.desc;
                    slot->registerBindless = decoded.registerBindless;
                    slot->revision         = nextRev;
                    slot->bindingVersion += 1;
                    slot->state            = ResidencyState::RESIDENT;
                    ++telemetry.hotReloadCount;
                    if (!wasSampleable) {
                        ++telemetry.residentTextures;
                    }
                    if (slot->registerBindless && backend.GetCapabilities().bindless != BindlessCapability::NONE) {
                        auto reg = backend.RegisterBindlessImage(slot->gpuImage, BindlessResourceKind::SAMPLED_IMAGE);
                        if (const auto *bh = std::get_if<BindlessHandle>(&reg)) {
                            slot->bindless = *bh;
                        }
                    }
                    PatchSubscribedMaterialsForTexture(op.texture, true);
                    if (slot->assetKey) {
                        EmitStateEvent({slot->assetKey, nextRev, slot->usageVariant, slot->deviceEpoch}, ResidencyState::RESIDENT,
                                       currentSubmitSerial);
                    }
                    break;
                }
                std::sort(decoded.mips.begin(), decoded.mips.end(), [](const DecodedImageMip &a, const DecodedImageMip &b) {
                    return a.mipLevel != b.mipLevel ? (a.mipLevel > b.mipLevel) : (a.arrayLayer < b.arrayLayer);
                });
                const uint64_t cpuBytes = EstimateTextureBytes(decoded);
                telemetry.cpuDecodeBytes += cpuBytes;
                LruRemoveTexture(op.texture.index, *slot);
                ++slot->pendingUploadCount;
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
                    if (const auto res = DestroyTexture(op.texture, currentSubmitSerial); std::holds_alternative<FrameError>(res)) {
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
                if (op.deviceEpoch != 0u && op.deviceEpoch != defaultEpoch) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT,
                                               "CREATE_MATERIAL_TEMPLATE deviceEpoch does not match active backend epoch"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t       rev   = op.revision ? op.revision : 1u;
                const uint64_t       epoch = op.deviceEpoch ? op.deviceEpoch : defaultEpoch;
                MaterialTemplateSlot entry;
                entry.assetKey     = op.assetKey;
                entry.revision     = rev;
                entry.usageVariant = op.usageVariant;
                entry.deviceEpoch  = epoch;
                entry.refCount     = 1u;
                entry.ownsShaders  = true;
                entry.state        = ResidencyState::RESIDENT;
                entry.materialData = op.materialData;
                if (op.materialData) {
                    std::map<uint32_t, RenderResourceKey> texKeys;
                    if (const auto res = CompileTemplateVariants(*op.materialData, entry.variants, entry.schema, entry.opaqueRenderState,
                                                                 entry.defaultBlob, texKeys);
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
                    EmitStateEvent({op.assetKey, rev, op.usageVariant, epoch}, ResidencyState::RESIDENT, currentSubmitSerial);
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
                const uint64_t nextRev      = (op.revision > slot->revision) ? op.revision : (slot->revision + 1u);
                const uint64_t retireSerial = std::max(currentSubmitSerial, slot->pinnedUntilSerial.Load());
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
                            ScheduleDestroyShader(v.shader, retireSerial);
                        }
                    }
                    slot->variants          = std::move(newVariants);
                    slot->schema            = std::move(newSchema);
                    slot->hasSchemaLayout   = true;
                    slot->opaqueRenderState = newOpaqueState;
                    slot->defaultBlob       = std::move(newDefaultBlob);
                    slot->materialData      = op.materialData;
                }
                slot->revision = nextRev;
                slot->bindingVersion += 1;
                ++telemetry.hotReloadCount;

                // Re-sync instances sharing this template so their Set-2 parameter slices reflect updated defaults/schema.
                materialInstances.ForEachAlive([&](MaterialInstanceResHandle, MaterialInstanceSlot &inst) {
                    if (inst.state == ResidencyState::EVICTING || inst.templateHandle != op.materialTemplate) {
                        return;
                    }
                    if (inst.materialData && inst.materialData != slot->materialData && inst.assetKey != slot->assetKey) {
                        std::map<uint32_t, RenderResourceKey> instTexKeys;
                        if (std::holds_alternative<FrameOperationComplete>(
                                BuildInstanceBlobFromData(*slot, *inst.materialData, inst.params, inst.surfaceFacts, instTexKeys))) {
                            inst.textureKeyBindings = std::move(instTexKeys);
                        }
                    } else {
                        inst.params             = slot->defaultBlob;
                        inst.materialData       = slot->materialData;
                        inst.surfaceFacts       = MaterialBinder::ExtractSurfaceFacts(slot->schema.set2Layout, inst.params, slot->opaqueRenderState,
                                                                                      inst.surfaceFacts.revision + 1u);
                    }
                    for (const auto &[pName, val] : inst.scalarOverrides) {
                        (void)MaterialBinder::PatchScalarOverride(slot->schema.set2Layout, inst.params, pName, val);
                    }
                    for (const auto &[pName, texH] : inst.textureOverrides) {
                        const auto               *td = slot->schema.set2Layout.FindTexture(pName);
                        const FallbackTextureKind fb = td ? td->fallback : FallbackTextureKind::WHITE;
                        (void)MaterialBinder::PatchTextureOverride(slot->schema.set2Layout, inst.params, pName, texH,
                                                                   ResolveTextureBindlessIndex(texH, fb));
                    }
                    inst.surfaceFacts = MaterialBinder::ExtractSurfaceFacts(slot->schema.set2Layout, inst.params, slot->opaqueRenderState,
                                                                            inst.surfaceFacts.revision + 1u);
                    (void)SyncInstanceParamSlice(inst, std::max(currentSubmitSerial, inst.pinnedUntilSerial.Load()));
                    inst.bindingVersion += 1;
                });

                if (slot->assetKey) {
                    EmitStateEvent({slot->assetKey, nextRev, slot->usageVariant, slot->deviceEpoch}, ResidencyState::RESIDENT, currentSubmitSerial);
                }
                break;
            }
            case ResourceOpKind::RELEASE_MATERIAL_TEMPLATE: {
                if (materialTemplates.Find(op.materialTemplate) != nullptr) {
                    if (const auto res = DestroyMaterialTemplate(op.materialTemplate, currentSubmitSerial); std::holds_alternative<FrameError>(res)) {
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
                if (op.deviceEpoch != 0u && op.deviceEpoch != defaultEpoch) {
                    if (recordError(FrameError{FrameErrorCode::INVALID_ARGUMENT,
                                               "CREATE_MATERIAL_INSTANCE deviceEpoch does not match active backend epoch"})) {
                        return *firstError;
                    }
                    break;
                }
                const uint64_t       rev   = op.revision ? op.revision : 1u;
                const uint64_t       epoch = op.deviceEpoch ? op.deviceEpoch : defaultEpoch;
                MaterialInstanceSlot entry;
                entry.assetKey       = op.assetKey;
                entry.revision       = rev;
                entry.usageVariant   = op.usageVariant;
                entry.deviceEpoch    = epoch;
                entry.templateHandle = op.materialTemplate;
                entry.refCount       = 1u;
                entry.state          = ResidencyState::RESIDENT;
                entry.materialData   = op.materialData;

                auto                   *tpl = materialTemplates.Find(op.materialTemplate);
                const RenderResourceKey key{op.assetKey, rev, op.usageVariant, epoch};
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
                        tpl->materialData    = op.materialData;
                        tpl->hasSchemaLayout = true;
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
                    entry.params       = tpl->defaultBlob;
                    entry.surfaceFacts = MaterialBinder::ExtractSurfaceFacts(tpl->schema.set2Layout, entry.params, tpl->opaqueRenderState, rev);
                }

                if (const auto syncRes = SyncInstanceParamSlice(entry, currentSubmitSerial); std::holds_alternative<FrameError>(syncRes)) {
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
                    EmitStateEvent(key, ResidencyState::RESIDENT, currentSubmitSerial);
                }
                break;
            }
            case ResourceOpKind::UPDATE_MATERIAL_OVERRIDE: {
                if (const auto res = UpdateMaterialInstanceOverride(op.materialInstance, op.overrideName, op.overrideValue, op.overrideTexture,
                                                                    currentSubmitSerial);
                    std::holds_alternative<FrameError>(res)) {
                    if (recordError(std::get<FrameError>(res))) {
                        return *firstError;
                    }
                }
                break;
            }
            case ResourceOpKind::RESET_MATERIAL_OVERRIDE: {
                if (const auto res = ResetMaterialInstanceOverride(op.materialInstance, op.overrideName, currentSubmitSerial);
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
                const uint64_t                            nextRev      = (op.revision > slot->revision) ? op.revision : (slot->revision + 1u);
                const uint64_t                            retireSerial = std::max(currentSubmitSerial, slot->pinnedUntilSerial.Load());
                const RenderResourceKey                   key{slot->assetKey, nextRev, slot->usageVariant, slot->deviceEpoch};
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
                        tpl->materialData    = op.materialData;
                        tpl->hasSchemaLayout = true;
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
                    newTexKeys.clear();
                }
                if (tpl) {
                    newFacts = MaterialBinder::ExtractSurfaceFacts(tpl->schema.set2Layout, newParams, tpl->opaqueRenderState, nextRev);
                }
                // Clear stale overrides so removed .mati parameters revert to parent template defaults.
                slot->scalarOverrides.clear();
                slot->textureOverrides.clear();
                slot->params             = std::move(newParams);
                slot->textureKeyBindings = std::move(newTexKeys);
                slot->materialData       = std::move(newMatData);
                slot->surfaceFacts       = newFacts;
                if (const auto syncRes = SyncInstanceParamSlice(*slot, retireSerial); std::holds_alternative<FrameError>(syncRes)) {
                    if (recordError(std::get<FrameError>(syncRes))) {
                        return *firstError;
                    }
                    break;
                }
                slot->revision = nextRev;
                slot->bindingVersion += 1;
                ++telemetry.hotReloadCount;
                const bool isDefaultTemplateInstance = tpl && tpl->assetKey == key.product && tpl->usageVariant == key.usageVariant;
                if (slot->assetKey && !isDefaultTemplateInstance) {
                    EmitStateEvent(key, ResidencyState::RESIDENT, currentSubmitSerial);
                }
                break;
            }
            case ResourceOpKind::RELEASE_MATERIAL_INSTANCE: {
                if (auto *slot = materialInstances.Find(op.materialInstance); slot && slot->state != ResidencyState::EVICTING) {
                    if (const auto res = DestroyMaterialInstance(op.materialInstance, currentSubmitSerial);
                        std::holds_alternative<FrameError>(res)) {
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
            if (const auto res = ProcessPendingUploads(currentSubmitSerial); std::holds_alternative<FrameError>(res)) {
                const auto &err = std::get<FrameError>(res);
                if (err.code == FrameErrorCode::DEVICE_LOST || !firstError) {
                    firstError = err;
                }
            } else {
                AdvanceCompletedUploads(currentSubmitSerial, backend.PollCompletedSerial());
            }
        }
        if (firstError) {
            return *firstError;
        }
        return FrameOperationComplete{};
    }

    std::optional<RenderResourceMetadata> RenderResourceManager::FindMeshMetadata(const RenderResourceKey &key) const
    {
        auto found = FindResidentMesh(key);
        return found ? std::optional<RenderResourceMetadata>{std::move(found->second)} : std::nullopt;
    }

    std::optional<std::pair<RenderResourceKey, RenderResourceMetadata>>
    RenderResourceManager::FindResidentMesh(const RenderResourceKey &key) const
    {
        const uint64_t          defaultEpoch = backend.GetDeviceEpoch();
        const MeshResourceSlot *exact        = nullptr;
        const MeshResourceSlot *product      = nullptr;
        const_cast<PagedSlotMap<MeshResTag, MeshResourceSlot> &>(meshes).ForEachAlive([&](MeshResHandle, const MeshResourceSlot &slot) {
            if (!slot.assetKey || slot.assetKey != key.product || !slot.vertexBuffer.IsValid() || slot.renderMeshData.lods.empty()) {
                return;
            }
            const uint64_t slotEpoch = slot.deviceEpoch ? slot.deviceEpoch : defaultEpoch;
            if (key.deviceEpoch != 0u && slotEpoch != key.deviceEpoch) {
                return;
            }
            if (slot.usageVariant == key.usageVariant && slot.revision == key.revision) {
                exact = &slot;
            } else if (slot.usageVariant == key.usageVariant && (!product || slot.revision > product->revision)) {
                product = &slot;
            }
        });
        const MeshResourceSlot *selected = exact ? exact : product;
        if (!selected) {
            return std::nullopt;
        }
        RenderResourceKey      selectedKey{selected->assetKey, selected->revision, selected->usageVariant,
                                      selected->deviceEpoch ? selected->deviceEpoch : defaultEpoch};
        RenderResourceMetadata meta;
        meta.bounds       = selected->bounds;
        meta.lodDistances = selected->lodDistances;
        for (const auto &lod : selected->renderMeshData.lods) {
            meta.lodSectionCounts.push_back(lod.sections.empty() ? 1u : static_cast<uint32_t>(lod.sections.size()));
        }
        return std::pair<RenderResourceKey, RenderResourceMetadata>{selectedKey, std::move(meta)};
    }

    std::optional<RenderResourceKey> RenderResourceManager::FindResidentMaterialKey(const RenderResourceKey &key) const
    {
        const uint64_t              defaultEpoch = backend.GetDeviceEpoch();
        const MaterialInstanceSlot *exact        = nullptr;
        const MaterialInstanceSlot *product      = nullptr;
        const_cast<PagedSlotMap<MaterialInstanceResTag, MaterialInstanceSlot> &>(materialInstances)
            .ForEachAlive([&](MaterialInstanceResHandle, const MaterialInstanceSlot &slot) {
                if (slot.state == ResidencyState::EVICTING || !slot.assetKey || slot.assetKey != key.product) {
                    return;
                }
                const auto *tpl = materialTemplates.Find(slot.templateHandle);
                if (!tpl || (tpl->variants.empty() && !tpl->placeholderShader.IsValid())) {
                    return;
                }
                const uint64_t slotEpoch = slot.deviceEpoch ? slot.deviceEpoch : defaultEpoch;
                if (key.deviceEpoch != 0u && slotEpoch != key.deviceEpoch) {
                    return;
                }
                if (slot.usageVariant == key.usageVariant && slot.revision == key.revision) {
                    exact = &slot;
                } else if (slot.usageVariant == key.usageVariant && (!product || slot.revision > product->revision)) {
                    product = &slot;
                }
            });
        const MaterialInstanceSlot *selected = exact ? exact : product;
        if (!selected) {
            return std::nullopt;
        }
        return RenderResourceKey{selected->assetKey, selected->revision, selected->usageVariant,
                                 selected->deviceEpoch ? selected->deviceEpoch : defaultEpoch};
    }

    MeshResHandle RenderResourceManager::FindMeshHandleByKey(const RenderResourceKey &desired) const noexcept
    {
        if (!desired.product) {
            return {};
        }
        const uint64_t defaultEpoch = backend.GetDeviceEpoch();
        MeshResHandle  exact;
        MeshResHandle  latest;
        uint64_t       latestRev = 0;
        const_cast<PagedSlotMap<MeshResTag, MeshResourceSlot> &>(meshes).ForEachAlive([&](MeshResHandle handle, const MeshResourceSlot &slot) {
            if (!slot.assetKey || slot.assetKey != desired.product || !slot.vertexBuffer.IsValid()) {
                return;
            }
            const uint64_t slotEpoch = slot.deviceEpoch ? slot.deviceEpoch : defaultEpoch;
            if (desired.deviceEpoch != 0u && slotEpoch != desired.deviceEpoch) {
                return;
            }
            if (slot.usageVariant == desired.usageVariant && slot.revision == desired.revision) {
                exact = handle;
            } else if (slot.usageVariant == desired.usageVariant && (!latest.IsValid() || slot.revision > latestRev)) {
                latest    = handle;
                latestRev = slot.revision;
            }
        });
        return exact.IsValid() ? exact : latest;
    }

    MaterialInstanceResHandle RenderResourceManager::FindMaterialInstanceHandleByKey(const RenderResourceKey &desired) const noexcept
    {
        if (!desired.product) {
            return {};
        }
        const uint64_t            defaultEpoch = backend.GetDeviceEpoch();
        MaterialInstanceResHandle exact;
        MaterialInstanceResHandle latest;
        uint64_t                  latestRev = 0;
        const_cast<PagedSlotMap<MaterialInstanceResTag, MaterialInstanceSlot> &>(materialInstances)
            .ForEachAlive([&](MaterialInstanceResHandle handle, const MaterialInstanceSlot &slot) {
                if (slot.state == ResidencyState::EVICTING || !slot.assetKey || slot.assetKey != desired.product) {
                    return;
                }
                const uint64_t slotEpoch = slot.deviceEpoch ? slot.deviceEpoch : defaultEpoch;
                if (desired.deviceEpoch != 0u && slotEpoch != desired.deviceEpoch) {
                    return;
                }
                if (slot.usageVariant == desired.usageVariant && slot.revision == desired.revision) {
                    exact = handle;
                } else if (slot.usageVariant == desired.usageVariant && (!latest.IsValid() || slot.revision > latestRev)) {
                    latest    = handle;
                    latestRev = slot.revision;
                }
            });
        return exact.IsValid() ? exact : latest;
    }

    TextureResHandle RenderResourceManager::FindTextureHandleByKey(const RenderResourceKey &desired) const noexcept
    {
        if (!desired.product) {
            return {};
        }
        const uint64_t   defaultEpoch = backend.GetDeviceEpoch();
        TextureResHandle exact;
        TextureResHandle latest;
        uint64_t         latestRev = 0;
        const_cast<PagedSlotMap<TextureResTag, TextureResourceSlot> &>(textures)
            .ForEachAlive([&](TextureResHandle handle, const TextureResourceSlot &slot) {
                if (!slot.assetKey || slot.assetKey != desired.product) {
                    return;
                }
                const uint64_t slotEpoch = slot.deviceEpoch ? slot.deviceEpoch : defaultEpoch;
                if (desired.deviceEpoch != 0u && slotEpoch != desired.deviceEpoch) {
                    return;
                }
                if (slot.usageVariant == desired.usageVariant && slot.revision == desired.revision) {
                    exact = handle;
                } else if (slot.usageVariant == desired.usageVariant && (!latest.IsValid() || slot.revision > latestRev)) {
                    latest    = handle;
                    latestRev = slot.revision;
                }
            });
        return exact.IsValid() ? exact : latest;
    }

    void RenderResourceManager::PinActiveFrameResources(uint64_t submitSerial)
    {
        if (submitSerial == 0u) {
            return;
        }
        lastSubmitSerial = std::max(lastSubmitSerial, submitSerial);
        meshes.ForEachAlive([&](MeshResHandle, MeshResourceSlot &slot) { slot.pinnedUntilSerial.RaiseTo(submitSerial); });
        textures.ForEachAlive([&](TextureResHandle, TextureResourceSlot &slot) { slot.pinnedUntilSerial.RaiseTo(submitSerial); });
        materialTemplates.ForEachAlive([&](MaterialTemplateResHandle, MaterialTemplateSlot &slot) { slot.pinnedUntilSerial.RaiseTo(submitSerial); });
        materialInstances.ForEachAlive([&](MaterialInstanceResHandle, MaterialInstanceSlot &slot) { slot.pinnedUntilSerial.RaiseTo(submitSerial); });
        buffers.ForEachAlive([&](BufferResHandle, PersistentBufferSlot &slot) { slot.pinnedUntilSerial.RaiseTo(submitSerial); });
        images.ForEachAlive([&](ImageResHandle, PersistentImageSlot &slot) { slot.pinnedUntilSerial.RaiseTo(submitSerial); });
    }

    std::shared_ptr<const ISceneGeometryResolver> RenderResourceManager::CreateSceneGeometryResolverSnapshot() const
    {
        class ResourceManagerGeometryResolver final : public ISceneGeometryResolver {
        public:
            struct MaterialSnapshot {
                std::shared_ptr<const RenderMaterialData> data;
                SceneSurfaceFacts                         surfaceFacts;
            };
            std::map<ResourceLookupKey, std::shared_ptr<const TriangleMesh>> meshExact;
            std::map<ProductLookupKey, std::shared_ptr<const TriangleMesh>>  meshLatest;
            std::map<ResourceLookupKey, MaterialSnapshot>                    matExact;
            std::map<ProductLookupKey, MaterialSnapshot>                     matLatest;

            SceneGeometryResult Resolve(std::span<const PreparedDrawPacket> packets) const override
            {
                std::vector<ResolvedSceneGeometry> out;
                out.reserve(packets.size());
                for (const auto &packet : packets) {
                    const auto                          mk = MakeResourceLookupKey(packet.mesh.resource);
                    std::shared_ptr<const TriangleMesh> tri;
                    if (const auto it = meshExact.find(mk); it != meshExact.end()) {
                        tri = it->second;
                    } else if (const auto lt = meshLatest.find(MakeProductLookupKey(packet.mesh.resource)); lt != meshLatest.end()) {
                        tri = lt->second;
                    }
                    if (!tri) {
                        continue;
                    }
                    const auto       matK = MakeResourceLookupKey(packet.material.resource);
                    MaterialSnapshot matSnap;
                    if (const auto it = matExact.find(matK); it != matExact.end()) {
                        matSnap = it->second;
                    } else if (const auto lt = matLatest.find(MakeProductLookupKey(packet.material.resource)); lt != matLatest.end()) {
                        matSnap = lt->second;
                    }
                    out.push_back(ResolvedSceneGeometry{packet, std::move(tri), std::move(matSnap.data), matSnap.surfaceFacts});
                }
                return out;
            }
        };

        auto           resolver     = std::make_shared<ResourceManagerGeometryResolver>();
        const uint64_t defaultEpoch = backend.GetDeviceEpoch();
        const_cast<PagedSlotMap<MeshResTag, MeshResourceSlot> &>(meshes).ForEachAlive([&](MeshResHandle, const MeshResourceSlot &slot) {
            std::shared_ptr<const CpuPickableGeometry> cpu = slot.cpuGeometry;
            if (!cpu && slot.cpuGeometryLoader) {
                cpu = slot.cpuGeometryLoader();
            }
            if (!cpu) {
                return;
            }
            auto tri = BuildTriangleMeshFromCpuGeometry(*cpu);
            if (!tri) {
                return;
            }
            const RenderResourceKey key{slot.assetKey, slot.revision, slot.usageVariant, slot.deviceEpoch ? slot.deviceEpoch : defaultEpoch};
            resolver->meshExact[MakeResourceLookupKey(key)]  = tri;
            resolver->meshLatest[MakeProductLookupKey(key)]  = std::move(tri);
        });
        const_cast<PagedSlotMap<MaterialInstanceResTag, MaterialInstanceSlot> &>(materialInstances)
            .ForEachAlive([&](MaterialInstanceResHandle, const MaterialInstanceSlot &slot) {
                if (slot.state == ResidencyState::EVICTING) {
                    return;
                }
                std::shared_ptr<const RenderMaterialData> matData = slot.materialData;
                if (!matData) {
                    if (const auto *tpl = materialTemplates.Find(slot.templateHandle)) {
                        matData = tpl->materialData;
                    }
                }
                const RenderResourceKey key{slot.assetKey, slot.revision, slot.usageVariant, slot.deviceEpoch ? slot.deviceEpoch : defaultEpoch};
                ResourceManagerGeometryResolver::MaterialSnapshot snap{std::move(matData), slot.surfaceFacts};
                resolver->matExact[MakeResourceLookupKey(key)]  = snap;
                resolver->matLatest[MakeProductLookupKey(key)]  = std::move(snap);
            });
        return resolver;
    }

} // namespace sky::aurora
