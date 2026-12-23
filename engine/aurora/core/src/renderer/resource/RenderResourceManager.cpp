#include "resource/RenderResourceManager.h"

#include <algorithm>
#include <cstring>

namespace sky::aurora {

    namespace {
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

        uint64_t ComputeParamBlobHash(const MaterialParamBlob &blob) noexcept
        {
            uint64_t hash = 14695981039346656037ull;
            for (const uint8_t b : blob.uniformBytes) {
                hash = (hash ^ b) * 1099511628211ull;
            }
            for (const auto &tex : blob.textures) {
                hash = (hash ^ tex.binding) * 1099511628211ull;
                hash = (hash ^ tex.texture.index) * 1099511628211ull;
                hash = (hash ^ tex.texture.generation) * 1099511628211ull;
                hash = (hash ^ static_cast<uint8_t>(tex.fallback)) * 1099511628211ull;
                hash = (hash ^ tex.sampler.index) * 1099511628211ull;
            }
            return hash;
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
        return FrameOperationComplete{};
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
        MaterialTemplateSlot slot;
        slot.assetKey          = assetKey;
        slot.revision          = revision;
        slot.bindingVersion    = 1;
        slot.state             = ResidencyState::RESIDENT;
        slot.placeholderShader = placeholderShader;
        slot.variants          = std::move(variants);
        slot.ownsShaders       = ownsShaders;
        if (!materialTemplates.InsertAt(handle, std::move(slot))) {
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
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial);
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
                    blob->contentHash = ComputeParamBlobHash(*blob);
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
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial);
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
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial);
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
        if (IsPrepareReadActive()) {
            return;
        }
        if (auto *slot = textures.Find(handle)) {
            slot->pinnedUntilSerial = std::max(slot->pinnedUntilSerial, serial);
        }
    }

    void RenderResourceManager::PinMesh(MeshResHandle handle, uint64_t serial)
    {
        if (IsPrepareReadActive()) {
            return;
        }
        if (auto *slot = meshes.Find(handle)) {
            slot->pinnedUntilSerial = std::max(slot->pinnedUntilSerial, serial);
        }
    }

    void RenderResourceManager::PinMaterialTemplate(MaterialTemplateResHandle handle, uint64_t serial)
    {
        if (IsPrepareReadActive()) {
            return;
        }
        if (auto *slot = materialTemplates.Find(handle)) {
            slot->pinnedUntilSerial = std::max(slot->pinnedUntilSerial, serial);
        }
    }

    void RenderResourceManager::PinMaterialInstance(MaterialInstanceResHandle handle, uint64_t serial)
    {
        if (IsPrepareReadActive()) {
            return;
        }
        if (auto *slot = materialInstances.Find(handle)) {
            slot->pinnedUntilSerial = std::max(slot->pinnedUntilSerial, serial);
        }
    }

    void RenderResourceManager::PinPersistentBuffer(BufferResHandle handle, uint64_t serial)
    {
        if (IsPrepareReadActive()) {
            return;
        }
        if (auto *slot = buffers.Find(handle)) {
            slot->pinnedUntilSerial = std::max(slot->pinnedUntilSerial, serial);
        }
    }

    void RenderResourceManager::PinPersistentImage(ImageResHandle handle, uint64_t serial)
    {
        if (IsPrepareReadActive()) {
            return;
        }
        if (auto *slot = images.Find(handle)) {
            slot->pinnedUntilSerial = std::max(slot->pinnedUntilSerial, serial);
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
        LruRemoveTexture(handle.index, *slot);
        if (slot->gpuImage.IsValid()) {
            const uint64_t retireSerial = std::max({retireAfterSerial, slot->pinnedUntilSerial, slot->pendingUploadSerial});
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
        const uint64_t retireSerial = std::max({retireAfterSerial, slot->pinnedUntilSerial, slot->pendingUploadSerial});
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
        const uint64_t retireSerial = std::max(retireAfterSerial, slot->pinnedUntilSerial);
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
        if (slot->state == ResidencyState::RESIDENT && telemetry.residentInstances > 0) {
            --telemetry.residentInstances;
        }
        if (slot->pinnedUntilSerial > 0u) {
            slot->state = ResidencyState::EVICTING;
            auto token  = aliveToken;
            retirementQueue.Enqueue(slot->pinnedUntilSerial, [this, token, handle]() {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                materialInstances.Erase(handle, false);
            });
            return FrameOperationComplete{};
        }
        materialInstances.Erase(handle, false);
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
        while (!inflightUploads.empty() && inflightUploads.front().serial <= completedSerial) {
            auto ticket = std::move(inflightUploads.front());
            inflightUploads.pop_front();
            if (telemetry.inflightUploadBytes >= ticket.bytes) {
                telemetry.inflightUploadBytes -= ticket.bytes;
            } else {
                telemetry.inflightUploadBytes = 0;
            }
            if (ticket.isStagedIntermediate) {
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
                        std::max({currentSubmitSerial, ticket.submitSerial, slot->pinnedUntilSerial, slot->pendingUploadSerial, completedSerial});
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
                    if (!wasSampleable) {
                        ++telemetry.residentTextures;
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
                        std::max({currentSubmitSerial, ticket.submitSerial, slot->pinnedUntilSerial, slot->pendingUploadSerial, completedSerial});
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
                    slot->revision             = ticket.revision;
                    slot->bindingVersion += 1;
                    slot->state                = ResidencyState::RESIDENT;
                    telemetry.gpuGeometryBytes += staged.gpuBytes;
                    ++telemetry.hotReloadCount;
                    if (!wasResident) {
                        ++telemetry.residentMeshes;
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
                auto staged                = std::make_shared<StagedMeshSwapData>();
                staged->vertexSemanticMask = pending.decoded.vertexSemanticMask;
                staged->bounds             = pending.decoded.bounds;
                staged->lods               = std::move(pending.decoded.lods);
                staged->vertexAlloc        = newVbAlloc;
                staged->indexAlloc         = newIbAlloc;
                staged->gpuBytes           = allocatedGpuBytes;
                staged->retainCpuGeometry  = pending.decoded.retainCpuGeometry;
                staged->cpuVertices        = std::move(keptVb);
                staged->cpuIndices         = std::move(keptIb);
                ticket.isHotReloadSwap     = true;
                ticket.requireNewerRevision = pending.isHotReload;
                ticket.stagedMesh          = std::move(staged);
            } else {
                slot->vertexSemanticMask  = pending.decoded.vertexSemanticMask;
                slot->bounds              = pending.decoded.bounds;
                slot->lods                = std::move(pending.decoded.lods);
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
                slot->cpuVertices         = std::move(keptVb);
                slot->cpuIndices          = std::move(keptIb);
                if (pending.revision > slot->revision) {
                    slot->revision = pending.revision;
                }
                if (pending.isHotReload) {
                    slot->bindingVersion += 1;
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
            const uint64_t safeSerial = std::max(slot->pinnedUntilSerial, slot->pendingUploadSerial);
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
            const uint64_t safeSerial = std::max(slot->pinnedUntilSerial, slot->pendingUploadSerial);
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
        textureLru = {};
        meshLru    = {};
        telemetry  = {};
    }

} // namespace sky::aurora
