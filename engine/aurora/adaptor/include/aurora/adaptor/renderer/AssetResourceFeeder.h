#pragma once

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct MaterialAssetData;

    struct SceneMaterialCapabilitySource {
        std::function<SceneSurfaceFacts(const Uuid &, const MaterialAssetData &, uint64_t)> resolve;
    };

    enum class SceneMaterialCompilation : uint8_t { Synchronous, Asynchronous, END };

    std::variant<RendererError, MeshGeometryData>
    ConvertSceneMeshGeometry(const Asset<Mesh> &asset, RendererInfo info, std::vector<float> *outLodDistances = nullptr);

    std::variant<RendererError, DecodedTextureData> ConvertSceneTextureData(const Asset<Texture> &asset,
                                                                            RendererInfo          info,
                                                                            SceneImageUsage       usage     = SceneImageUsage::ENVIRONMENT,
                                                                            RenderImageLayout    *outLayout = nullptr);

    // Single shared L4 asset feeder caching L2 resource proxies with per-asset revision tracking and targeted invalidation.
    class AssetResourceFeeder final : public ISceneResourceSource {
    public:
        explicit AssetResourceFeeder(std::shared_ptr<RenderResourceHost>                  host,
                                     ShaderResources                                      shaders      = {},
                                     std::function<AssetPtr(const Uuid &)>                loader       = {},
                                     std::shared_ptr<const SceneMaterialCapabilitySource> capabilities = {},
                                     SceneMaterialCompilation                             compilation  = SceneMaterialCompilation::Synchronous);
        ~AssetResourceFeeder() override;

        AssetResourceFeeder(const AssetResourceFeeder &)            = delete;
        AssetResourceFeeder &operator=(const AssetResourceFeeder &) = delete;

        std::variant<RendererError, RenderMesh>             AcquireMesh(const Uuid &assetId, const RendererInfo &info);
        std::variant<RendererError, RenderTexture>          AcquireTexture(const Uuid &assetId, const RendererInfo &info, SceneImageUsage usage = SceneImageUsage::MATERIAL);
        std::variant<RendererError, RenderMaterial>         AcquireMaterial(const Uuid &assetId, const RendererInfo &info);
        std::variant<RendererError, RenderMaterialInstance> AcquireMaterialInstance(const Uuid &assetId, const RendererInfo &info);

        void Invalidate(const Uuid &assetId) override;
        void Refresh();

        uint64_t GetTrackedRevision(const Uuid &assetId) const noexcept;
        size_t   GetCachedMeshCount() const noexcept;
        size_t   GetCachedTextureCount() const noexcept;
        size_t   GetCachedMaterialCount() const noexcept;
        size_t   GetCachedMaterialInstanceCount() const noexcept;

        // ISceneResourceSource bridge methods.
        std::shared_ptr<RenderResourceHost> GetResourceHost() const noexcept override;
        uint64_t                            Revision() const override;
        std::optional<AABB>                 MeshBounds(const Uuid &id) const override;
        SceneResourceResult                 ResolveMesh(const Uuid &mesh, const Uuid &material, RendererInfo info) override;
        SceneResourceResult                 ResolveInstancedMesh(const Uuid &mesh, const Uuid &material, RendererInfo info) override;
        SceneMeshGeometryResult             ResolveMeshGeometry(const Uuid &mesh, RendererInfo info) override;
        SceneMaterialResult                 ResolveMaterial(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal = false) override;
        SceneSkeletalResult                 ResolveSkeletal(const Uuid &mesh, const Uuid &material, const Uuid &skin, const Uuid &skeleton, RendererInfo info) override;
        SceneImageResult                    ResolveImage(const Uuid &id, RendererInfo info, SceneImageUsage usage = SceneImageUsage::ENVIRONMENT) override;

        struct Impl;

    private:
        std::unique_ptr<Impl> impl;
    };

} // namespace sky::aurora
