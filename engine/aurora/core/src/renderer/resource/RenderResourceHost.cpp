#include <aurora/renderer/RenderResourceHost.h>

#include "resource/CpuGeometryExtract.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace sky::aurora {
    namespace {

        std::function<std::shared_ptr<const CpuPickableGeometry>()>
        MakeCpuGeometryLoader(const MeshGeometryData &geo, const std::function<std::shared_ptr<const CpuPickableGeometry>()> &explicitLoader)
        {
            if (explicitLoader) {
                return explicitLoader;
            }
            auto compact = ExtractCpuPickableGeometry(geo);
            if (!compact) {
                return {};
            }
            return [value = std::move(*compact)]() -> std::shared_ptr<const CpuPickableGeometry> {
                return std::make_shared<CpuPickableGeometry>(value);
            };
        }

        bool IsValidTextureDesc(const BackendImageDesc &desc) noexcept
        {
            return desc.extent.width > 0u && desc.extent.height > 0u && desc.extent.depth > 0u && desc.mipLevels > 0u &&
                   desc.arrayLayers > 0u && desc.format != PixelFormat::UNDEFINED && desc.format < PixelFormat::MAX;
        }

        std::optional<FrameError> ValidateSubRegion(const BackendImageDesc &desc, const TextureSubRegionUpdate &update) noexcept
        {
            if (!update.pixels || update.pixels->empty()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region pixels must not be empty"};
            }
            if (update.mipLevel >= desc.mipLevels || update.arrayLayer >= desc.arrayLayers) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region mipLevel or arrayLayer out of range"};
            }
            if (update.extent.width == 0u || update.extent.height == 0u || update.extent.depth == 0u) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region extent must be nonzero"};
            }
            if (update.offset.x < 0 || update.offset.y < 0 || update.offset.z < 0) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region offset must be non-negative"};
            }
            const uint32_t mipW = std::max(1u, desc.extent.width >> update.mipLevel);
            const uint32_t mipH = std::max(1u, desc.extent.height >> update.mipLevel);
            const uint32_t mipD = std::max(1u, desc.extent.depth >> update.mipLevel);
            if (static_cast<uint32_t>(update.offset.x) >= mipW || static_cast<uint32_t>(update.offset.y) >= mipH ||
                static_cast<uint32_t>(update.offset.z) >= mipD ||
                update.extent.width > mipW - static_cast<uint32_t>(update.offset.x) ||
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
            return std::nullopt;
        }

    } // namespace

    // --- RenderMesh ---

    RenderMesh::RenderMesh(const RenderMesh &other)
    {
        if (other.handle.IsValid()) {
            if (const auto locked = other.host.lock(); locked && locked->RetainMesh(other.handle)) {
                handle = other.handle;
                host   = other.host;
            }
        }
    }

    RenderMesh &RenderMesh::operator=(const RenderMesh &other)
    {
        if (this == &other) {
            return *this;
        }
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMesh(handle);
            }
        }
        handle = {};
        host.reset();
        if (other.handle.IsValid()) {
            if (const auto locked = other.host.lock(); locked && locked->RetainMesh(other.handle)) {
                handle = other.handle;
                host   = other.host;
            }
        }
        return *this;
    }

    RenderMesh::RenderMesh(RenderMesh &&other) noexcept : handle(other.handle), host(std::move(other.host))
    {
        other.handle = {};
        other.host.reset();
    }

    RenderMesh &RenderMesh::operator=(RenderMesh &&other) noexcept
    {
        if (this == &other) {
            return *this;
        }
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMesh(handle);
            }
        }
        handle       = other.handle;
        host         = std::move(other.host);
        other.handle = {};
        other.host.reset();
        return *this;
    }

    RenderMesh::~RenderMesh()
    {
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMesh(handle);
            }
        }
    }

    bool RenderMesh::IsValid() const noexcept
    {
        if (!handle.IsValid()) {
            return false;
        }
        const auto locked = host.lock();
        return locked && !locked->IsClosed();
    }

    FrameOperationResult RenderMesh::Update(MeshGeometryData data)
    {
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid RenderMesh proxy"};
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->UpdateMesh(handle, std::move(data));
    }

    FrameOperationResult RenderMesh::SubscribeCpuGeometry()
    {
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid RenderMesh proxy"};
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->SubscribeCpuGeometry(handle);
    }

    FrameOperationResult RenderMesh::UnsubscribeCpuGeometry()
    {
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid RenderMesh proxy"};
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->UnsubscribeCpuGeometry(handle);
    }

    std::shared_ptr<const CpuPickableGeometry> RenderMesh::GetCpuGeometry() const
    {
        if (!handle.IsValid()) {
            return {};
        }
        const auto locked = host.lock();
        return locked ? locked->GetCpuGeometry(handle) : nullptr;
    }

    // --- RenderTexture ---

    RenderTexture::RenderTexture(const RenderTexture &other)
    {
        if (other.handle.IsValid()) {
            if (const auto locked = other.host.lock(); locked && locked->RetainTexture(other.handle)) {
                handle = other.handle;
                host   = other.host;
            }
        }
    }

    RenderTexture &RenderTexture::operator=(const RenderTexture &other)
    {
        if (this == &other) {
            return *this;
        }
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseTexture(handle);
            }
        }
        handle = {};
        host.reset();
        if (other.handle.IsValid()) {
            if (const auto locked = other.host.lock(); locked && locked->RetainTexture(other.handle)) {
                handle = other.handle;
                host   = other.host;
            }
        }
        return *this;
    }

    RenderTexture::RenderTexture(RenderTexture &&other) noexcept : handle(other.handle), host(std::move(other.host))
    {
        other.handle = {};
        other.host.reset();
    }

    RenderTexture &RenderTexture::operator=(RenderTexture &&other) noexcept
    {
        if (this == &other) {
            return *this;
        }
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseTexture(handle);
            }
        }
        handle       = other.handle;
        host         = std::move(other.host);
        other.handle = {};
        other.host.reset();
        return *this;
    }

    RenderTexture::~RenderTexture()
    {
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseTexture(handle);
            }
        }
    }

    bool RenderTexture::IsValid() const noexcept
    {
        if (!handle.IsValid()) {
            return false;
        }
        const auto locked = host.lock();
        return locked && !locked->IsClosed();
    }

    FrameOperationResult RenderTexture::UpdateSubRegion(const TextureSubRegionUpdate &update)
    {
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid RenderTexture proxy"};
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->UpdateTextureSubRegion(handle, update);
    }

    // --- RenderMaterialInstance ---

    RenderMaterialInstance::RenderMaterialInstance(const RenderMaterialInstance &other)
    {
        if (other.handle.IsValid()) {
            if (const auto locked = other.host.lock(); locked && locked->RetainMaterialInstance(other.handle)) {
                handle = other.handle;
                host   = other.host;
            }
        }
    }

    RenderMaterialInstance &RenderMaterialInstance::operator=(const RenderMaterialInstance &other)
    {
        if (this == &other) {
            return *this;
        }
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMaterialInstance(handle);
            }
        }
        handle = {};
        host.reset();
        if (other.handle.IsValid()) {
            if (const auto locked = other.host.lock(); locked && locked->RetainMaterialInstance(other.handle)) {
                handle = other.handle;
                host   = other.host;
            }
        }
        return *this;
    }

    RenderMaterialInstance::RenderMaterialInstance(RenderMaterialInstance &&other) noexcept : handle(other.handle), host(std::move(other.host))
    {
        other.handle = {};
        other.host.reset();
    }

    RenderMaterialInstance &RenderMaterialInstance::operator=(RenderMaterialInstance &&other) noexcept
    {
        if (this == &other) {
            return *this;
        }
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMaterialInstance(handle);
            }
        }
        handle       = other.handle;
        host         = std::move(other.host);
        other.handle = {};
        other.host.reset();
        return *this;
    }

    RenderMaterialInstance::~RenderMaterialInstance()
    {
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMaterialInstance(handle);
            }
        }
    }

    bool RenderMaterialInstance::IsValid() const noexcept
    {
        if (!handle.IsValid()) {
            return false;
        }
        const auto locked = host.lock();
        return locked && !locked->IsClosed();
    }

    MaterialTemplateResHandle RenderMaterialInstance::GetTemplateHandle() const noexcept
    {
        if (!handle.IsValid()) {
            return {};
        }
        const auto locked = host.lock();
        return locked ? locked->GetInstanceTemplateHandle(handle) : MaterialTemplateResHandle{};
    }

    FrameOperationResult RenderMaterialInstance::SetFloat(Name name, float value)
    {
        if (!handle.IsValid() || name.Empty() || !std::isfinite(value)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid float material override"};
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->UpdateMaterialOverride(handle, name, MakeShaderData(value), {});
    }

    FrameOperationResult RenderMaterialInstance::SetVector(Name name, const Vector4 &value)
    {
        if (!handle.IsValid() || name.Empty() || !std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z) ||
            !std::isfinite(value.w)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid vector material override"};
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->UpdateMaterialOverride(handle, name, MakeShaderData(value), {});
    }

    FrameOperationResult RenderMaterialInstance::SetInt(Name name, int32_t value)
    {
        if (!handle.IsValid() || name.Empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid int material override"};
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->UpdateMaterialOverride(handle, name, MakeShaderData(value), {});
    }

    FrameOperationResult RenderMaterialInstance::SetMatrix(Name name, const Matrix4 &value)
    {
        if (!handle.IsValid() || name.Empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid matrix material override"};
        }
        for (float f : value.v) {
            if (!std::isfinite(f)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material matrix override contains non-finite value"};
            }
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->UpdateMaterialOverride(handle, name, MakeShaderData(value), {});
    }

    FrameOperationResult RenderMaterialInstance::SetTexture(Name name, const RenderTexture &texture)
    {
        if (!handle.IsValid() || name.Empty() || !texture.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid texture material override"};
        }
        const auto locked    = host.lock();
        const auto texLocked = texture.host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        if (locked != texLocked) {
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Texture belongs to a different RenderResourceHost"};
        }
        return locked->UpdateMaterialOverride(handle, name, std::nullopt, texture.GetHandle());
    }

    FrameOperationResult RenderMaterialInstance::ResetOverride(Name name)
    {
        if (!handle.IsValid() || name.Empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid material override reset name"};
        }
        const auto locked = host.lock();
        if (!locked) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost has expired"};
        }
        return locked->ResetMaterialOverride(handle, name);
    }

    // --- RenderMaterial ---

    RenderMaterial::RenderMaterial(const RenderMaterial &other)
    {
        if (other.handle.IsValid()) {
            if (const auto locked = other.host.lock(); locked && locked->RetainMaterial(other.handle)) {
                handle = other.handle;
                host   = other.host;
            }
        }
    }

    RenderMaterial &RenderMaterial::operator=(const RenderMaterial &other)
    {
        if (this == &other) {
            return *this;
        }
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMaterial(handle);
            }
        }
        handle = {};
        host.reset();
        if (other.handle.IsValid()) {
            if (const auto locked = other.host.lock(); locked && locked->RetainMaterial(other.handle)) {
                handle = other.handle;
                host   = other.host;
            }
        }
        return *this;
    }

    RenderMaterial::RenderMaterial(RenderMaterial &&other) noexcept : handle(other.handle), host(std::move(other.host))
    {
        other.handle = {};
        other.host.reset();
    }

    RenderMaterial &RenderMaterial::operator=(RenderMaterial &&other) noexcept
    {
        if (this == &other) {
            return *this;
        }
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMaterial(handle);
            }
        }
        handle       = other.handle;
        host         = std::move(other.host);
        other.handle = {};
        other.host.reset();
        return *this;
    }

    RenderMaterial::~RenderMaterial()
    {
        if (handle.IsValid()) {
            if (const auto locked = host.lock()) {
                locked->ReleaseMaterial(handle);
            }
        }
    }

    bool RenderMaterial::IsValid() const noexcept
    {
        if (!handle.IsValid()) {
            return false;
        }
        const auto locked = host.lock();
        return locked && !locked->IsClosed();
    }

    RenderMaterialInstance RenderMaterial::CreateInstance(Uuid assetKey, uint64_t revision) const
    {
        if (!handle.IsValid()) {
            return {};
        }
        const auto locked = host.lock();
        return locked ? locked->CreateMaterialInstance(handle, assetKey, revision) : RenderMaterialInstance{};
    }

    RenderMaterialInstance RenderMaterial::GetDefaultInstance() const
    {
        if (!handle.IsValid()) {
            return {};
        }
        const auto locked = host.lock();
        return locked ? locked->GetDefaultMaterialInstance(handle) : RenderMaterialInstance{};
    }

    // --- RenderResourceHost ---

    std::shared_ptr<RenderResourceHost> RenderResourceHost::Create()
    {
        return std::make_shared<RenderResourceHost>(CreateTag{});
    }

    RenderMesh RenderResourceHost::CreateMesh(MeshGeometryData data, Uuid assetKey, uint64_t revision)
    {
        return CreateMeshWithMetadata(std::move(data), assetKey, revision, 0u, 0u);
    }

    RenderMesh RenderResourceHost::CreateMeshWithMetadata(MeshGeometryData                                            data,
                                                          Uuid                                                        assetKey,
                                                          uint64_t                                                    revision,
                                                          uint64_t                                                    usageVariant,
                                                          uint64_t                                                    deviceEpoch,
                                                          std::vector<float>                                          lodDistances,
                                                          std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuLoader)
    {
        if (!data.IsValid()) {
            return {};
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return {};
        }
        const MeshResHandle handle = meshAllocator.Allocate();
        if (!handle.IsValid()) {
            return {};
        }
        auto hostLoader = MakeCpuGeometryLoader(data, cpuLoader);
        meshes.emplace(PackHandle(handle.index, handle.generation),
                       MeshEntry{.refCount = 1u, .assetKey = assetKey, .cpuGeometryLoader = std::move(hostLoader)});
        ResourceOp op;
        op.kind              = ResourceOpKind::CREATE_MESH;
        op.mesh              = handle;
        op.assetKey          = assetKey;
        op.revision          = revision;
        op.usageVariant      = usageVariant;
        op.deviceEpoch       = deviceEpoch;
        op.meshData          = std::make_shared<const MeshGeometryData>(std::move(data));
        op.meshLodDistances  = std::move(lodDistances);
        op.cpuGeometryLoader = std::move(cpuLoader);
        pendingOps.push_back(std::move(op));
        return RenderMesh(handle, weak_from_this());
    }

    RenderTexture RenderResourceHost::CreateTexture(DecodedTextureData data, Uuid assetKey, uint64_t revision)
    {
        return CreateTextureWithMetadata(std::move(data), assetKey, revision, 0u, 0u);
    }

    RenderTexture RenderResourceHost::CreateTextureWithMetadata(DecodedTextureData data,
                                                                Uuid               assetKey,
                                                                uint64_t           revision,
                                                                uint64_t           usageVariant,
                                                                uint64_t           deviceEpoch)
    {
        if (!IsValidTextureDesc(data.desc)) {
            return {};
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return {};
        }
        const TextureResHandle handle = textureAllocator.Allocate();
        if (!handle.IsValid()) {
            return {};
        }
        textures.emplace(PackHandle(handle.index, handle.generation), TextureEntry{.refCount = 1u, .assetKey = assetKey, .desc = data.desc});
        ResourceOp op;
        op.kind         = ResourceOpKind::CREATE_TEXTURE;
        op.texture      = handle;
        op.assetKey     = assetKey;
        op.revision     = revision;
        op.usageVariant = usageVariant;
        op.deviceEpoch  = deviceEpoch;
        op.textureData  = std::make_shared<const DecodedTextureData>(std::move(data));
        pendingOps.push_back(std::move(op));
        return RenderTexture(handle, weak_from_this());
    }

    RenderMaterial RenderResourceHost::CreateMaterial(Uuid assetKey, uint64_t revision)
    {
        return CreateMaterialWithData({}, assetKey, revision, 0u, 0u);
    }

    RenderMaterial RenderResourceHost::CreateMaterialWithData(std::shared_ptr<const RenderMaterialData> materialData,
                                                              Uuid                                      assetKey,
                                                              uint64_t                                  revision,
                                                              uint64_t                                  usageVariant,
                                                              uint64_t                                  deviceEpoch)
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return {};
        }
        const MaterialTemplateResHandle tplHandle = materialAllocator.Allocate();
        if (!tplHandle.IsValid()) {
            return {};
        }
        const MaterialInstanceResHandle defInstHandle = instanceAllocator.Allocate();
        if (!defInstHandle.IsValid()) {
            materialAllocator.Recycle(tplHandle);
            return {};
        }
        materials.emplace(PackHandle(tplHandle.index, tplHandle.generation),
                          MaterialEntry{.refCount = 1u, .assetKey = assetKey, .defaultInstance = defInstHandle});
        instances.emplace(PackHandle(defInstHandle.index, defInstHandle.generation),
                          MaterialInstanceEntry{.refCount = 0u, .assetKey = assetKey, .templateHandle = tplHandle, .ownedByTemplate = true});

        ResourceOp tplOp;
        tplOp.kind             = ResourceOpKind::CREATE_MATERIAL_TEMPLATE;
        tplOp.materialTemplate = tplHandle;
        tplOp.assetKey         = assetKey;
        tplOp.revision         = revision;
        tplOp.usageVariant     = usageVariant;
        tplOp.deviceEpoch      = deviceEpoch;
        tplOp.materialData     = materialData;
        pendingOps.push_back(std::move(tplOp));

        ResourceOp defOp;
        defOp.kind             = ResourceOpKind::CREATE_MATERIAL_INSTANCE;
        defOp.materialTemplate = tplHandle;
        defOp.materialInstance = defInstHandle;
        defOp.assetKey         = assetKey;
        defOp.revision         = revision;
        defOp.usageVariant     = usageVariant;
        defOp.deviceEpoch      = deviceEpoch;
        defOp.materialData     = std::move(materialData);
        pendingOps.push_back(std::move(defOp));

        return RenderMaterial(tplHandle, weak_from_this());
    }

    RenderMaterialInstance RenderResourceHost::CreateMaterialInstanceWithData(const RenderMaterial                     &material,
                                                                              std::shared_ptr<const RenderMaterialData> materialData,
                                                                              Uuid                                      assetKey,
                                                                              uint64_t                                  revision,
                                                                              uint64_t                                  usageVariant,
                                                                              uint64_t                                  deviceEpoch)
    {
        const MaterialTemplateResHandle templateHandle = material.GetHandle();
        if (!templateHandle.IsValid() || material.host.lock().get() != this) {
            return {};
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return {};
        }
        const auto matIt = materials.find(PackHandle(templateHandle.index, templateHandle.generation));
        if (matIt == materials.end()) {
            return {};
        }
        const MaterialInstanceResHandle instHandle = instanceAllocator.Allocate();
        if (!instHandle.IsValid()) {
            return {};
        }
        ++matIt->second.refCount;
        instances.emplace(PackHandle(instHandle.index, instHandle.generation),
                          MaterialInstanceEntry{
                              .refCount        = 1u,
                              .assetKey        = assetKey,
                              .templateHandle  = templateHandle,
                              .ownedByTemplate = false,
                              .retainsTemplate = true,
                          });

        ResourceOp op;
        op.kind             = ResourceOpKind::CREATE_MATERIAL_INSTANCE;
        op.materialTemplate = templateHandle;
        op.materialInstance = instHandle;
        op.assetKey         = assetKey;
        op.revision         = revision;
        op.usageVariant     = usageVariant;
        op.deviceEpoch      = deviceEpoch;
        op.materialData     = std::move(materialData);
        pendingOps.push_back(std::move(op));
        return RenderMaterialInstance(instHandle, weak_from_this());
    }

    FrameOperationResult RenderResourceHost::HotReloadMesh(const RenderMesh                                           &mesh,
                                                           MeshGeometryData                                            data,
                                                           uint64_t                                                    newRevision,
                                                           std::vector<float>                                          lodDistances,
                                                           std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuLoader)
    {
        const MeshResHandle handle = mesh.GetHandle();
        if (!handle.IsValid() || !data.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mesh hot-reload arguments"};
        }
        if (mesh.host.lock().get() != this) {
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Mesh belongs to a different RenderResourceHost"};
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        const auto it = meshes.find(PackHandle(handle.index, handle.generation));
        if (it == meshes.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Mesh handle is not active"};
        }
        it->second.cpuGeometryLoader = MakeCpuGeometryLoader(data, cpuLoader);
        if (it->second.cpuSubscriberCount > 0u) {
            it->second.cpuGeometry = ExtractCpuPickableGeometry(data);
        } else {
            it->second.cpuGeometry.reset();
        }
        ResourceOp op;
        op.kind              = ResourceOpKind::HOT_RELOAD_MESH;
        op.mesh              = handle;
        op.assetKey          = it->second.assetKey;
        op.revision          = newRevision;
        op.meshData          = std::make_shared<const MeshGeometryData>(std::move(data));
        op.meshLodDistances  = std::move(lodDistances);
        op.cpuGeometryLoader = std::move(cpuLoader);
        pendingOps.push_back(std::move(op));
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceHost::HotReloadTexture(const RenderTexture &texture, DecodedTextureData data, uint64_t newRevision)
    {
        const TextureResHandle handle = texture.GetHandle();
        if (!handle.IsValid() || !IsValidTextureDesc(data.desc)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid texture hot-reload arguments"};
        }
        if (texture.host.lock().get() != this) {
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Texture belongs to a different RenderResourceHost"};
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        const auto it = textures.find(PackHandle(handle.index, handle.generation));
        if (it == textures.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Texture handle is not active"};
        }
        it->second.desc = data.desc;
        ResourceOp op;
        op.kind        = ResourceOpKind::HOT_RELOAD_TEXTURE;
        op.texture     = handle;
        op.assetKey    = it->second.assetKey;
        op.revision    = newRevision;
        op.textureData = std::make_shared<const DecodedTextureData>(std::move(data));
        pendingOps.push_back(std::move(op));
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceHost::HotReloadMaterial(const RenderMaterial                     &material,
                                                               std::shared_ptr<const RenderMaterialData> materialData,
                                                               uint64_t                                  newRevision)
    {
        const MaterialTemplateResHandle handle = material.GetHandle();
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid material hot-reload handle"};
        }
        if (material.host.lock().get() != this) {
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Material belongs to a different RenderResourceHost"};
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        const auto it = materials.find(PackHandle(handle.index, handle.generation));
        if (it == materials.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Material handle is not active"};
        }
        ResourceOp tplOp;
        tplOp.kind             = ResourceOpKind::HOT_RELOAD_MATERIAL_TEMPLATE;
        tplOp.materialTemplate = handle;
        tplOp.assetKey         = it->second.assetKey;
        tplOp.revision         = newRevision;
        tplOp.materialData     = materialData;
        pendingOps.push_back(std::move(tplOp));

        if (it->second.defaultInstance.IsValid()) {
            ResourceOp defOp;
            defOp.kind             = ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE;
            defOp.materialTemplate = handle;
            defOp.materialInstance = it->second.defaultInstance;
            defOp.assetKey         = it->second.assetKey;
            defOp.revision         = newRevision;
            defOp.materialData     = std::move(materialData);
            pendingOps.push_back(std::move(defOp));
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceHost::HotReloadMaterialInstance(const RenderMaterialInstance             &instance,
                                                                       std::shared_ptr<const RenderMaterialData> materialData,
                                                                       uint64_t                                  newRevision)
    {
        const MaterialInstanceResHandle handle = instance.GetHandle();
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid material instance hot-reload handle"};
        }
        if (instance.host.lock().get() != this) {
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Material instance belongs to a different RenderResourceHost"};
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        const auto it = instances.find(PackHandle(handle.index, handle.generation));
        if (it == instances.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Material instance handle is not active"};
        }
        ResourceOp op;
        op.kind             = ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE;
        op.materialTemplate = it->second.templateHandle;
        op.materialInstance = handle;
        op.assetKey         = it->second.assetKey;
        op.revision         = newRevision;
        op.materialData     = std::move(materialData);
        pendingOps.push_back(std::move(op));
        return FrameOperationComplete{};
    }

    std::vector<ResourceOp> RenderResourceHost::DrainPendingOps()
    {
        std::lock_guard         lock(mutex);
        std::vector<ResourceOp> drained;
        drained.swap(pendingOps);
        return drained;
    }

    void RenderResourceHost::Close() noexcept
    {
        std::lock_guard lock(mutex);
        closed = true;
        pendingOps.clear();
        meshes.clear();
        textures.clear();
        materials.clear();
        instances.clear();
    }

    bool RenderResourceHost::IsClosed() const noexcept
    {
        std::lock_guard lock(mutex);
        return closed;
    }

    uint32_t RenderResourceHost::GetHostRefCount(MeshResHandle handle) const noexcept
    {
        if (!handle.IsValid()) {
            return 0u;
        }
        std::lock_guard lock(mutex);
        const auto      it = meshes.find(PackHandle(handle.index, handle.generation));
        return it != meshes.end() ? it->second.refCount : 0u;
    }

    uint32_t RenderResourceHost::GetHostRefCount(TextureResHandle handle) const noexcept
    {
        if (!handle.IsValid()) {
            return 0u;
        }
        std::lock_guard lock(mutex);
        const auto      it = textures.find(PackHandle(handle.index, handle.generation));
        return it != textures.end() ? it->second.refCount : 0u;
    }

    uint32_t RenderResourceHost::GetHostRefCount(MaterialTemplateResHandle handle) const noexcept
    {
        if (!handle.IsValid()) {
            return 0u;
        }
        std::lock_guard lock(mutex);
        const auto      it = materials.find(PackHandle(handle.index, handle.generation));
        return it != materials.end() ? it->second.refCount : 0u;
    }

    uint32_t RenderResourceHost::GetHostRefCount(MaterialInstanceResHandle handle) const noexcept
    {
        if (!handle.IsValid()) {
            return 0u;
        }
        std::lock_guard lock(mutex);
        const auto      it = instances.find(PackHandle(handle.index, handle.generation));
        return it != instances.end() ? it->second.refCount : 0u;
    }

    uint32_t RenderResourceHost::GetCpuGeometrySubscriberCount(MeshResHandle handle) const noexcept
    {
        if (!handle.IsValid()) {
            return 0u;
        }
        std::lock_guard lock(mutex);
        const auto      it = meshes.find(PackHandle(handle.index, handle.generation));
        return it != meshes.end() ? it->second.cpuSubscriberCount : 0u;
    }

    std::shared_ptr<const CpuPickableGeometry> RenderResourceHost::GetCpuGeometry(MeshResHandle handle) const
    {
        if (!handle.IsValid()) {
            return {};
        }
        std::lock_guard lock(mutex);
        const auto      it = meshes.find(PackHandle(handle.index, handle.generation));
        return it != meshes.end() ? it->second.cpuGeometry : nullptr;
    }

    void RenderResourceHost::PublishCpuGeometry(MeshResHandle handle, std::shared_ptr<const CpuPickableGeometry> geometry)
    {
        if (!handle.IsValid()) {
            return;
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return;
        }
        if (const auto it = meshes.find(PackHandle(handle.index, handle.generation)); it != meshes.end()) {
            it->second.cpuGeometry = std::move(geometry);
        }
    }

    void RenderResourceHost::NotifyMeshRetired(MeshResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!closed) {
            meshAllocator.Recycle(handle);
        }
    }

    void RenderResourceHost::NotifyTextureRetired(TextureResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!closed) {
            textureAllocator.Recycle(handle);
        }
    }

    void RenderResourceHost::NotifyMaterialTemplateRetired(MaterialTemplateResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!closed) {
            materialAllocator.Recycle(handle);
        }
    }

    void RenderResourceHost::NotifyMaterialInstanceRetired(MaterialInstanceResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!closed) {
            instanceAllocator.Recycle(handle);
        }
    }

    bool RenderResourceHost::RetainMesh(MeshResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return false;
        }
        const auto it = meshes.find(PackHandle(handle.index, handle.generation));
        if (it == meshes.end()) {
            return false;
        }
        ++it->second.refCount;
        return true;
    }

    void RenderResourceHost::ReleaseMesh(MeshResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return;
        }
        const auto it = meshes.find(PackHandle(handle.index, handle.generation));
        if (it == meshes.end() || it->second.refCount == 0u) {
            return;
        }
        --it->second.refCount;
        if (it->second.refCount == 0u) {
            meshes.erase(it);
            ResourceOp op;
            op.kind = ResourceOpKind::RELEASE_MESH;
            op.mesh = handle;
            pendingOps.push_back(std::move(op));
        }
    }

    bool RenderResourceHost::RetainTexture(TextureResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return false;
        }
        const auto it = textures.find(PackHandle(handle.index, handle.generation));
        if (it == textures.end()) {
            return false;
        }
        ++it->second.refCount;
        return true;
    }

    void RenderResourceHost::ReleaseTexture(TextureResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return;
        }
        const auto it = textures.find(PackHandle(handle.index, handle.generation));
        if (it == textures.end() || it->second.refCount == 0u) {
            return;
        }
        --it->second.refCount;
        if (it->second.refCount == 0u) {
            textures.erase(it);
            ResourceOp op;
            op.kind    = ResourceOpKind::RELEASE_TEXTURE;
            op.texture = handle;
            pendingOps.push_back(std::move(op));
        }
    }

    bool RenderResourceHost::RetainMaterial(MaterialTemplateResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return false;
        }
        const auto it = materials.find(PackHandle(handle.index, handle.generation));
        if (it == materials.end()) {
            return false;
        }
        ++it->second.refCount;
        return true;
    }

    void RenderResourceHost::ReleaseMaterial(MaterialTemplateResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return;
        }
        ReleaseMaterialLocked(handle);
    }

    void RenderResourceHost::ReleaseMaterialLocked(MaterialTemplateResHandle handle) noexcept
    {
        const auto it = materials.find(PackHandle(handle.index, handle.generation));
        if (it == materials.end() || it->second.refCount == 0u) {
            return;
        }
        --it->second.refCount;
        if (it->second.refCount == 0u) {
            const MaterialInstanceResHandle defInst = it->second.defaultInstance;
            materials.erase(it);

            if (defInst.IsValid()) {
                if (const auto defIt = instances.find(PackHandle(defInst.index, defInst.generation)); defIt != instances.end()) {
                    defIt->second.ownedByTemplate = false;
                    if (defIt->second.refCount == 0u) {
                        instances.erase(defIt);
                        ResourceOp relInst;
                        relInst.kind             = ResourceOpKind::RELEASE_MATERIAL_INSTANCE;
                        relInst.materialInstance = defInst;
                        pendingOps.push_back(std::move(relInst));
                    }
                }
            }

            ResourceOp relTpl;
            relTpl.kind             = ResourceOpKind::RELEASE_MATERIAL_TEMPLATE;
            relTpl.materialTemplate = handle;
            pendingOps.push_back(std::move(relTpl));
        }
    }

    bool RenderResourceHost::RetainMaterialInstance(MaterialInstanceResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return false;
        }
        const auto it = instances.find(PackHandle(handle.index, handle.generation));
        if (it == instances.end()) {
            return false;
        }
        ++it->second.refCount;
        return true;
    }

    void RenderResourceHost::ReleaseMaterialInstance(MaterialInstanceResHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return;
        }
        const auto it = instances.find(PackHandle(handle.index, handle.generation));
        if (it == instances.end() || it->second.refCount == 0u) {
            return;
        }
        --it->second.refCount;
        if (it->second.refCount == 0u) {
            const MaterialTemplateResHandle tplHandle        = it->second.templateHandle;
            const bool                      shouldReleaseTpl = it->second.retainsTemplate;
            if (!it->second.ownedByTemplate) {
                instances.erase(it);
                ResourceOp op;
                op.kind             = ResourceOpKind::RELEASE_MATERIAL_INSTANCE;
                op.materialInstance = handle;
                pendingOps.push_back(std::move(op));
            } else {
                it->second.retainsTemplate = false;
            }
            if (shouldReleaseTpl && tplHandle.IsValid()) {
                ReleaseMaterialLocked(tplHandle);
            }
        }
    }

    FrameOperationResult RenderResourceHost::UpdateMesh(MeshResHandle handle, MeshGeometryData data)
    {
        if (!data.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid MeshGeometryData for Update"};
        }
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        const auto it = meshes.find(PackHandle(handle.index, handle.generation));
        if (it == meshes.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Mesh handle is not active"};
        }
        it->second.cpuGeometryLoader = MakeCpuGeometryLoader(data, {});
        if (it->second.cpuSubscriberCount > 0u) {
            it->second.cpuGeometry = ExtractCpuPickableGeometry(data);
        } else {
            it->second.cpuGeometry.reset();
        }
        ResourceOp op;
        op.kind     = ResourceOpKind::UPDATE_MESH;
        op.mesh     = handle;
        op.assetKey = it->second.assetKey;
        op.meshData = std::make_shared<const MeshGeometryData>(std::move(data));
        pendingOps.push_back(std::move(op));
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceHost::SubscribeCpuGeometry(MeshResHandle handle)
    {
        std::function<std::shared_ptr<const CpuPickableGeometry>()> loader;
        {
            std::lock_guard lock(mutex);
            if (closed) {
                return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
            }
            const auto it = meshes.find(PackHandle(handle.index, handle.generation));
            if (it == meshes.end()) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Mesh handle is not active"};
            }
            ++it->second.cpuSubscriberCount;
            if (!it->second.cpuGeometry && it->second.cpuGeometryLoader) {
                loader = it->second.cpuGeometryLoader;
            }
            ResourceOp op;
            op.kind = ResourceOpKind::SUBSCRIBE_CPU_GEOMETRY;
            op.mesh = handle;
            pendingOps.push_back(std::move(op));
        }
        if (loader) {
            auto loaded = loader();
            if (loaded) {
                std::lock_guard lock(mutex);
                if (!closed) {
                    const auto it = meshes.find(PackHandle(handle.index, handle.generation));
                    if (it != meshes.end() && it->second.cpuSubscriberCount > 0u && !it->second.cpuGeometry) {
                        it->second.cpuGeometry = std::move(loaded);
                    }
                }
            }
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceHost::UnsubscribeCpuGeometry(MeshResHandle handle)
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        const auto it = meshes.find(PackHandle(handle.index, handle.generation));
        if (it == meshes.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Mesh handle is not active"};
        }
        if (it->second.cpuSubscriberCount == 0u) {
            return FrameError{FrameErrorCode::INVALID_STATE, "CPU geometry subscriber count is already zero"};
        }
        --it->second.cpuSubscriberCount;
        if (it->second.cpuSubscriberCount == 0u) {
            it->second.cpuGeometry.reset();
        }
        ResourceOp op;
        op.kind = ResourceOpKind::UNSUBSCRIBE_CPU_GEOMETRY;
        op.mesh = handle;
        pendingOps.push_back(std::move(op));
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceHost::UpdateTextureSubRegion(TextureResHandle handle, const TextureSubRegionUpdate &update)
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        const auto it = textures.find(PackHandle(handle.index, handle.generation));
        if (it == textures.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Texture handle is not active"};
        }
        if (const auto err = ValidateSubRegion(it->second.desc, update)) {
            return *err;
        }
        ResourceOp op;
        op.kind            = ResourceOpKind::UPDATE_TEXTURE_SUBREGION;
        op.texture         = handle;
        op.assetKey        = it->second.assetKey;
        op.subRegionUpdate = update;
        pendingOps.push_back(std::move(op));
        return FrameOperationComplete{};
    }

    RenderMaterialInstance RenderResourceHost::CreateMaterialInstance(MaterialTemplateResHandle templateHandle, Uuid assetKey, uint64_t revision)
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return {};
        }
        const auto matIt = materials.find(PackHandle(templateHandle.index, templateHandle.generation));
        if (matIt == materials.end()) {
            return {};
        }
        const MaterialInstanceResHandle instHandle = instanceAllocator.Allocate();
        if (!instHandle.IsValid()) {
            return {};
        }
        ++matIt->second.refCount;
        instances.emplace(PackHandle(instHandle.index, instHandle.generation),
                          MaterialInstanceEntry{
                              .refCount        = 1u,
                              .assetKey        = assetKey,
                              .templateHandle  = templateHandle,
                              .ownedByTemplate = false,
                              .retainsTemplate = true,
                          });
        ResourceOp op;
        op.kind             = ResourceOpKind::CREATE_MATERIAL_INSTANCE;
        op.materialTemplate = templateHandle;
        op.materialInstance = instHandle;
        op.assetKey         = assetKey;
        op.revision         = revision;
        pendingOps.push_back(std::move(op));
        return RenderMaterialInstance(instHandle, weak_from_this());
    }

    RenderMaterialInstance RenderResourceHost::GetDefaultMaterialInstance(MaterialTemplateResHandle templateHandle)
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return {};
        }
        const auto matIt = materials.find(PackHandle(templateHandle.index, templateHandle.generation));
        if (matIt == materials.end() || !matIt->second.defaultInstance.IsValid()) {
            return {};
        }
        const MaterialInstanceResHandle defHandle = matIt->second.defaultInstance;
        const auto                      instIt    = instances.find(PackHandle(defHandle.index, defHandle.generation));
        if (instIt == instances.end()) {
            return {};
        }
        if (!instIt->second.retainsTemplate) {
            instIt->second.retainsTemplate = true;
            ++matIt->second.refCount;
        }
        ++instIt->second.refCount;
        return RenderMaterialInstance(defHandle, weak_from_this());
    }

    MaterialTemplateResHandle RenderResourceHost::GetInstanceTemplateHandle(MaterialInstanceResHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto      it = instances.find(PackHandle(handle.index, handle.generation));
        return it != instances.end() ? it->second.templateHandle : MaterialTemplateResHandle{};
    }

    FrameOperationResult RenderResourceHost::UpdateMaterialOverride(MaterialInstanceResHandle      handle,
                                                                    Name                           name,
                                                                    std::optional<ShaderDataValue> value,
                                                                    TextureResHandle               texture)
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        if (instances.find(PackHandle(handle.index, handle.generation)) == instances.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Material instance handle is not active"};
        }
        if (texture.IsValid() && textures.find(PackHandle(texture.index, texture.generation)) == textures.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Override texture handle is not active"};
        }
        ResourceOp op;
        op.kind             = ResourceOpKind::UPDATE_MATERIAL_OVERRIDE;
        op.materialInstance = handle;
        op.overrideName     = name;
        op.overrideValue    = std::move(value);
        op.overrideTexture  = texture;
        pendingOps.push_back(std::move(op));
        return FrameOperationComplete{};
    }

    FrameOperationResult RenderResourceHost::ResetMaterialOverride(MaterialInstanceResHandle handle, Name name)
    {
        std::lock_guard lock(mutex);
        if (closed) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceHost is closed"};
        }
        if (instances.find(PackHandle(handle.index, handle.generation)) == instances.end()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Material instance handle is not active"};
        }
        ResourceOp op;
        op.kind             = ResourceOpKind::RESET_MATERIAL_OVERRIDE;
        op.materialInstance = handle;
        op.overrideName     = name;
        pendingOps.push_back(std::move(op));
        return FrameOperationComplete{};
    }

} // namespace sky::aurora
