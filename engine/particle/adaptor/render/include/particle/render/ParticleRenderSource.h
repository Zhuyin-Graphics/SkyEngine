#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <particle/ParticleGpuContract.h>
#include <particle/ParticleRenderTypes.h>
#include <particle/ParticleView.h>
#include <particle/render/ParticleRenderFeature.h>

#include <atomic>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace sky::particle {

    // World input, GPU capability publication, and resource publication belong to the host's main-thread packet producer.
    class ParticleRenderSource final : public aurora::ISceneRenderExtensionSource,
                                       public IParticleRenderSink,
                                       public IParticleViewProvider,
                                       public IParticleGpuCapabilityProvider {
    public:
        explicit ParticleRenderSource(aurora::RenderFeatureId id) : id(id) {}
        ~ParticleRenderSource() override;

        void                                 Submit(std::shared_ptr<const ParticleRenderFrame>) override;
        void                                 RequestRetire();
        void                                 RemoveWorld(const Uuid &) override;
        bool                                 GetView(const Uuid &, ParticleViewInfo &) const override;
        std::vector<ParticleViewInfo>        GetViews(const Uuid &) const override;
        ParticleGpuCapabilities              GetCapabilities() const noexcept override;
        std::optional<aurora::RendererError> Append(aurora::FramePacket &, const aurora::SceneExtensionSourceContext &) override;

    private:
        struct ViewBinding {
            aurora::ViewportId output;
            ParticleViewInfo   info;
        };
        struct PendingGpuAccum {
            uint32_t                       spawnCount     = 0u;
            float                          accumulatedDt  = 0.f;
            bool                           resetRequested = false;
            bool                           simulate       = false;
            std::vector<GpuSubEmitterLink> incomingSubEmitters;
        };
        struct CachedParticleMesh {
            uint64_t                                   revision = 0u;
            aurora::RenderMesh                         subscribedMesh;
            std::shared_ptr<const std::vector<Vector4>> vertices;
        };
        std::optional<aurora::RendererError> BuildAdditions(const aurora::SceneExtensionSourceContext &,
                                                            bool,
                                                            aurora::FramePacket &,
                                                            std::unordered_map<Uuid, std::vector<ViewBinding>> &,
                                                            std::vector<std::shared_ptr<const aurora::SceneImageResources>> &,
                                                            std::unordered_map<Uuid, std::vector<Uuid>> &,
                                                            std::unordered_map<Uuid, CachedParticleMesh> &,
                                                            std::vector<Uuid> &);
        void                                 MergeAdditions(aurora::FramePacket &, aurora::FramePacket &&);
        void                                 ClearMeshCache();

        std::shared_ptr<ParticleRenderFeature>                               feature;
        aurora::ShaderResources                                              shaders;
        aurora::RenderFeatureId                                              id;
        aurora::RenderFeatureId                                              registeredScene;
        uint64_t                                                             registeredEpoch       = 0u;
        uint64_t                                                             registeredDeviceEpoch = 0u;
        std::unordered_map<Uuid, std::shared_ptr<const ParticleRenderFrame>> frames;
        std::unordered_map<Uuid, std::unordered_map<Uuid, PendingGpuAccum>>  pendingGpuByWorld;
        std::unordered_map<Uuid, uint64_t>                                   consumedGpuRevisionByWorld;
        std::unordered_map<Uuid, std::vector<ViewBinding>>                   views;
        std::vector<std::shared_ptr<const aurora::SceneImageResources>>      retainedTextures;
        Uuid                                                                 whiteId = Uuid::Create();
        aurora::RenderResourceKey                                            whiteKey;
        aurora::RenderTexture                                                whiteTexture;
        uint64_t                                                             whiteDeviceEpoch = 0u;
        std::unordered_map<Uuid, CachedParticleMesh>                         meshCache;
        std::atomic<bool>                                                    gpuCapsReady{false};
    };

} // namespace sky::particle
