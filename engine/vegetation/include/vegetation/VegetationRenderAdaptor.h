//
// Created on 2026/09/23.
//

#pragma once

#include <vegetation/VegetationTypes.h>

#include <core/environment/Singleton.h>
#include <core/math/Vector4.h>
#include <core/shapes/AABB.h>
#include <core/util/Uuid.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace sky::vegetation {

    inline constexpr uint32_t kMaxVegetationInteractors = 16u;
    inline constexpr uint32_t kMaxVegetationStyles      = 4u;

    // Plain-data global wind field driving per-instance foliage deformation (no GPU types).
    struct VegetationWindConfig {
        Vector3 direction       = Vector3(0.86f, 0.f, 0.51f);
        float   strength        = 0.45f;
        float   gustFrequency   = 1.6f;
        float   turbulenceScale = 0.08f;
        float   bendStiffness   = 1.0f;
    };

    // Bounded character/actor displacement emitter bending nearby foliage radially outward.
    struct VegetationInteractor {
        Vector3 position;
        float   radius   = 2.2f;
        float   strength = 1.0f;
    };

    // Per-species foliage visual style (base color, tip color, blade dimensions, wind response).
    struct VegetationSpeciesStyle {
        Vector4 baseColor    = Vector4(0.09f, 0.24f, 0.06f, 1.0f); // rgb = root linear albedo, a = wind response
        Vector4 tipColor     = Vector4(0.32f, 0.54f, 0.14f, 0.55f); // rgb = tip linear albedo, a = subsurface translucency
        float   width        = 0.65f;
        float   height       = 1.15f;
        float   densityWeight = 1.0f;
        float   reserved     = 0.0f;
    };

    // Plain-data render tiers, culling distances, and foliage material defaults consumed by render adaptors.
    struct VegetationRenderConfig {
        float nearTierDistance    = 64.f;
        float farTierDistance     = 140.f;
        float maxDrawDistance     = 220.f;
        float fadeWidth           = 20.f;
        float maxVegetationHeight = 4.f;
        bool  preferGpuDriven     = true;
        std::array<VegetationSpeciesStyle, kMaxVegetationStyles> styles = {
            // 0: Lush alpine meadow grass tuft
            VegetationSpeciesStyle{Vector4(0.10f, 0.22f, 0.06f, 1.0f), Vector4(0.24f, 0.42f, 0.11f, 0.55f), 1.05f, 0.95f, 1.0f, 0.f},
            // 1: Sunlit golden wildflower / tall meadow grass
            VegetationSpeciesStyle{Vector4(0.12f, 0.24f, 0.07f, 1.15f), Vector4(0.56f, 0.46f, 0.14f, 0.65f), 0.95f, 1.22f, 1.0f, 0.f},
            // 2: Low woodland fern / shrub cluster
            VegetationSpeciesStyle{Vector4(0.06f, 0.16f, 0.05f, 0.55f), Vector4(0.16f, 0.32f, 0.09f, 0.38f), 1.45f, 1.45f, 1.0f, 0.f},
            // 3: Tall highland bush / sedge clump
            VegetationSpeciesStyle{Vector4(0.05f, 0.14f, 0.05f, 0.35f), Vector4(0.13f, 0.27f, 0.10f, 0.32f), 1.85f, 2.25f, 1.0f, 0.f},
        };
    };

    // Plain-data handoff for one loaded cell (no render types).
    struct VegetationRenderCell {
        int32_t                         cellX        = 0;
        int32_t                         cellY        = 0;
        std::vector<VegetationInstance> instances;
        AABB                            bounds;
        float                           densityScale = 1.f;
    };

    // Render adaptor seam: implemented by the render layer (e.g. aurora). The core pushes plain data.
    class IVegetationRenderAdaptor {
    public:
        virtual ~IVegetationRenderAdaptor() = default;

        virtual void OnCellLoaded(const VegetationRenderCell &cell) = 0;
        virtual void OnCellUnloaded(int32_t cellX, int32_t cellY)   = 0;

        // Optional world/config/interactor hooks with no-op defaults so minimal adaptors stay source-compatible.
        virtual void OnWorldAttached(const Uuid & /*worldId*/) {}
        virtual void OnWorldDetached() {}
        virtual void OnRenderConfigChanged(const VegetationWindConfig & /*wind*/, const VegetationRenderConfig & /*config*/) {}
        virtual void OnInteractorsUpdated(const std::vector<VegetationInteractor> & /*interactors*/) {}
    };

    // Backend/render factory seam (no render types), mirroring the physics/navigation factories.
    class VegetationRenderFactory : public Singleton<VegetationRenderFactory> {
    public:
        class Impl {
        public:
            Impl()          = default;
            virtual ~Impl() = default;

            virtual std::shared_ptr<IVegetationRenderAdaptor> CreateAdaptor() = 0;
        };

        void                                      Register(std::shared_ptr<Impl> impl);
        void                                      UnRegister();
        std::shared_ptr<IVegetationRenderAdaptor> CreateAdaptor();

    private:
        std::shared_ptr<Impl> factory;
    };

} // namespace sky::vegetation
