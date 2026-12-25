#pragma once

#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/ShaderParameters.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/shapes/AABB.h>
#include <core/util/Uuid.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace sky::aurora {

    class RenderResourceHost;

    struct CpuSubMeshRange {
        uint32_t firstIndex   = 0;
        uint32_t indexCount   = 0;
        uint32_t vertexOffset = 0;
        uint32_t materialSlot = 0;

        bool operator==(const CpuSubMeshRange &) const = default;
    };

    struct CpuPickableGeometry {
        std::vector<Vector3>         positions;
        std::vector<uint32_t>        indices;
        std::vector<CpuSubMeshRange> subMeshes;
        AABB                         bounds;
    };

    struct DecodedImageMip {
        uint32_t             mipLevel   = 0;
        uint32_t             arrayLayer = 0;
        Extent3D             extent{1, 1, 1};
        uint32_t             rowPitch   = 0;
        std::vector<uint8_t> bytes;
    };

    struct DecodedTextureData {
        BackendImageDesc             desc;
        std::vector<DecodedImageMip> mips;
        bool                         registerBindless = false;
    };

    struct TextureSubRegionUpdate {
        Offset3D                                    offset{};
        Extent3D                                    extent{};
        uint32_t                                    mipLevel   = 0;
        uint32_t                                    arrayLayer = 0;
        uint32_t                                    rowPitch   = 0;
        std::shared_ptr<const std::vector<uint8_t>> pixels;
    };

    // Thin value-handle proxy; destructor safely no-ops if RenderResourceHost expired or closed.
    class RenderMesh {
    public:
        RenderMesh() = default;
        RenderMesh(const RenderMesh &other);
        RenderMesh &operator=(const RenderMesh &other);
        RenderMesh(RenderMesh &&other) noexcept;
        RenderMesh &operator=(RenderMesh &&other) noexcept;
        ~RenderMesh();

        bool          IsValid() const noexcept;
        MeshResHandle GetHandle() const noexcept
        {
            return handle;
        }

        FrameOperationResult                         Update(MeshGeometryData data);
        FrameOperationResult                         SubscribeCpuGeometry();
        FrameOperationResult                         UnsubscribeCpuGeometry();
        std::shared_ptr<const CpuPickableGeometry>   GetCpuGeometry() const;

        bool operator==(const RenderMesh &other) const noexcept
        {
            return handle == other.handle;
        }

    private:
        friend class RenderResourceHost;
        RenderMesh(MeshResHandle handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept : handle(handleIn), host(std::move(hostIn)) {}

        MeshResHandle                     handle;
        std::weak_ptr<RenderResourceHost> host;
    };

    class RenderTexture {
    public:
        RenderTexture() = default;
        RenderTexture(const RenderTexture &other);
        RenderTexture &operator=(const RenderTexture &other);
        RenderTexture(RenderTexture &&other) noexcept;
        RenderTexture &operator=(RenderTexture &&other) noexcept;
        ~RenderTexture();

        bool             IsValid() const noexcept;
        TextureResHandle GetHandle() const noexcept
        {
            return handle;
        }

        FrameOperationResult UpdateSubRegion(const TextureSubRegionUpdate &update);

        bool operator==(const RenderTexture &other) const noexcept
        {
            return handle == other.handle;
        }

    private:
        friend class RenderResourceHost;
        friend class RenderMaterialInstance;
        RenderTexture(TextureResHandle handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept : handle(handleIn), host(std::move(hostIn)) {}

        TextureResHandle                  handle;
        std::weak_ptr<RenderResourceHost> host;
    };

    class RenderMaterialInstance {
    public:
        RenderMaterialInstance() = default;
        RenderMaterialInstance(const RenderMaterialInstance &other);
        RenderMaterialInstance &operator=(const RenderMaterialInstance &other);
        RenderMaterialInstance(RenderMaterialInstance &&other) noexcept;
        RenderMaterialInstance &operator=(RenderMaterialInstance &&other) noexcept;
        ~RenderMaterialInstance();

        bool                      IsValid() const noexcept;
        MaterialInstanceResHandle GetHandle() const noexcept
        {
            return handle;
        }
        MaterialTemplateResHandle GetTemplateHandle() const noexcept;

        FrameOperationResult SetFloat(Name name, float value);
        FrameOperationResult SetVector(Name name, const Vector4 &value);
        FrameOperationResult SetInt(Name name, int32_t value);
        FrameOperationResult SetMatrix(Name name, const Matrix4 &value);
        FrameOperationResult SetTexture(Name name, const RenderTexture &texture);
        FrameOperationResult ResetOverride(Name name);

        bool operator==(const RenderMaterialInstance &other) const noexcept
        {
            return handle == other.handle;
        }

    private:
        friend class RenderResourceHost;
        friend class RenderMaterial;
        RenderMaterialInstance(MaterialInstanceResHandle handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept
            : handle(handleIn), host(std::move(hostIn))
        {
        }

        MaterialInstanceResHandle         handle;
        std::weak_ptr<RenderResourceHost> host;
    };

    class RenderMaterial {
    public:
        RenderMaterial() = default;
        RenderMaterial(const RenderMaterial &other);
        RenderMaterial &operator=(const RenderMaterial &other);
        RenderMaterial(RenderMaterial &&other) noexcept;
        RenderMaterial &operator=(RenderMaterial &&other) noexcept;
        ~RenderMaterial();

        bool                      IsValid() const noexcept;
        MaterialTemplateResHandle GetHandle() const noexcept
        {
            return handle;
        }

        RenderMaterialInstance CreateInstance(Uuid assetKey = {}, uint64_t revision = 1) const;
        RenderMaterialInstance GetDefaultInstance() const;

        bool operator==(const RenderMaterial &other) const noexcept
        {
            return handle == other.handle;
        }

    private:
        friend class RenderResourceHost;
        RenderMaterial(MaterialTemplateResHandle handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept
            : handle(handleIn), host(std::move(hostIn))
        {
        }

        MaterialTemplateResHandle         handle;
        std::weak_ptr<RenderResourceHost> host;
    };

} // namespace sky::aurora
