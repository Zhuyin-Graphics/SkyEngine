#pragma once

#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/ShaderParameters.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector2.h>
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
    class RenderMaterialInstance;

    struct CpuSubMeshRange {
        uint32_t firstIndex   = 0;
        uint32_t indexCount   = 0;
        uint32_t vertexOffset = 0;
        uint32_t materialSlot = 0;

        bool operator==(const CpuSubMeshRange &) const = default;
    };

    struct CpuPickableGeometry {
        std::vector<Vector3>         positions;
        std::vector<Vector3>         normals;
        std::vector<Vector2>         uvs;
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

    namespace detail {
        // Shared refcounted value-handle base; destructor safely no-ops if host expired or closed.
        template <class Tag>
        class ResourceProxyBase {
        public:
            using HandleType = ResourceHandle<Tag>;

            ResourceProxyBase() = default;
            ResourceProxyBase(const ResourceProxyBase &other);
            ResourceProxyBase &operator=(const ResourceProxyBase &other);
            ResourceProxyBase(ResourceProxyBase &&other) noexcept;
            ResourceProxyBase &operator=(ResourceProxyBase &&other) noexcept;
            ~ResourceProxyBase();

            bool       IsValid() const noexcept;
            HandleType GetHandle() const noexcept
            {
                return handle;
            }

        protected:
            friend class ::sky::aurora::RenderResourceHost;
            friend class ::sky::aurora::RenderMaterialInstance;

            ResourceProxyBase(HandleType handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept
                : handle(handleIn), host(std::move(hostIn))
            {
            }

            bool SameProxy(const ResourceProxyBase &other) const noexcept
            {
                return handle == other.handle && !host.owner_before(other.host) && !other.host.owner_before(host);
            }

            HandleType                        handle;
            std::weak_ptr<RenderResourceHost> host;
        };

        extern template class ResourceProxyBase<MeshResTag>;
        extern template class ResourceProxyBase<TextureResTag>;
        extern template class ResourceProxyBase<MaterialTemplateResTag>;
        extern template class ResourceProxyBase<MaterialInstanceResTag>;
    } // namespace detail

    class RenderMesh : public detail::ResourceProxyBase<MeshResTag> {
        using Base = detail::ResourceProxyBase<MeshResTag>;

    public:
        RenderMesh()                              = default;
        RenderMesh(const RenderMesh &)            = default;
        RenderMesh &operator=(const RenderMesh &) = default;
        RenderMesh(RenderMesh &&) noexcept        = default;
        RenderMesh &operator=(RenderMesh &&) noexcept = default;
        ~RenderMesh()                             = default;

        FrameOperationResult                       Update(MeshGeometryData data);
        FrameOperationResult                       SubscribeCpuGeometry();
        FrameOperationResult                       UnsubscribeCpuGeometry();
        std::shared_ptr<const CpuPickableGeometry> GetCpuGeometry() const;

        bool operator==(const RenderMesh &other) const noexcept
        {
            return SameProxy(other);
        }

    private:
        friend class RenderResourceHost;
        RenderMesh(MeshResHandle handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept : Base(handleIn, std::move(hostIn)) {}
    };

    class RenderTexture : public detail::ResourceProxyBase<TextureResTag> {
        using Base = detail::ResourceProxyBase<TextureResTag>;

    public:
        RenderTexture()                                 = default;
        RenderTexture(const RenderTexture &)            = default;
        RenderTexture &operator=(const RenderTexture &) = default;
        RenderTexture(RenderTexture &&) noexcept        = default;
        RenderTexture &operator=(RenderTexture &&) noexcept = default;
        ~RenderTexture()                                = default;

        FrameOperationResult UpdateSubRegion(const TextureSubRegionUpdate &update);

        bool operator==(const RenderTexture &other) const noexcept
        {
            return SameProxy(other);
        }

    private:
        friend class RenderResourceHost;
        friend class RenderMaterialInstance;
        RenderTexture(TextureResHandle handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept : Base(handleIn, std::move(hostIn)) {}
    };

    class RenderMaterialInstance : public detail::ResourceProxyBase<MaterialInstanceResTag> {
        using Base = detail::ResourceProxyBase<MaterialInstanceResTag>;

    public:
        RenderMaterialInstance()                                          = default;
        RenderMaterialInstance(const RenderMaterialInstance &)            = default;
        RenderMaterialInstance &operator=(const RenderMaterialInstance &) = default;
        RenderMaterialInstance(RenderMaterialInstance &&) noexcept        = default;
        RenderMaterialInstance &operator=(RenderMaterialInstance &&) noexcept = default;
        ~RenderMaterialInstance()                                         = default;

        MaterialTemplateResHandle GetTemplateHandle() const noexcept;

        FrameOperationResult SetFloat(Name name, float value);
        FrameOperationResult SetVector(Name name, const Vector4 &value);
        FrameOperationResult SetInt(Name name, int32_t value);
        FrameOperationResult SetMatrix(Name name, const Matrix4 &value);
        FrameOperationResult SetTexture(Name name, const RenderTexture &texture);
        FrameOperationResult ResetOverride(Name name);

        bool operator==(const RenderMaterialInstance &other) const noexcept
        {
            return SameProxy(other);
        }

    private:
        friend class RenderResourceHost;
        friend class RenderMaterial;
        RenderMaterialInstance(MaterialInstanceResHandle handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept
            : Base(handleIn, std::move(hostIn))
        {
        }
    };

    class RenderMaterial : public detail::ResourceProxyBase<MaterialTemplateResTag> {
        using Base = detail::ResourceProxyBase<MaterialTemplateResTag>;

    public:
        RenderMaterial()                                  = default;
        RenderMaterial(const RenderMaterial &)            = default;
        RenderMaterial &operator=(const RenderMaterial &) = default;
        RenderMaterial(RenderMaterial &&) noexcept        = default;
        RenderMaterial &operator=(RenderMaterial &&) noexcept = default;
        ~RenderMaterial()                                 = default;

        RenderMaterialInstance CreateInstance(Uuid assetKey = {}, uint64_t revision = 1) const;
        RenderMaterialInstance GetDefaultInstance() const;

        bool operator==(const RenderMaterial &other) const noexcept
        {
            return SameProxy(other);
        }

    private:
        friend class RenderResourceHost;
        RenderMaterial(MaterialTemplateResHandle handleIn, std::weak_ptr<RenderResourceHost> hostIn) noexcept
            : Base(handleIn, std::move(hostIn))
        {
        }
    };

} // namespace sky::aurora
