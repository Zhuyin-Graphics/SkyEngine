//
// Created on 2026/12/17.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/event/Event.h>
#include <framework/interface/ITransformEvent.h>
#include <framework/world/Component.h>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <water/WaterRendering.h>
#include <water/body/LakeWaterBody.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

namespace sky::water {
    struct OceanWaterComponentData {
        OceanBodyParams             params;
        GerstnerWaveConfig          gerstner;
        bool                        enableWaveParticles = true;
        WaveParticleSimulatorConfig waveParticle;
        InfiniteOceanMeshSettings   geometry;
        WaterShadingSettings        shading;
        WaterWeatherBinding         weather;
    };

    struct RiverWaterComponentData {
        RiverBodyParams             params;
        WaveParticleSimulatorConfig waveParticle;
        SimpleMeshSettings          geometry;
        WaterShadingSettings        shading;
        WaterWeatherBinding         weather;
    };

    struct LakeWaterComponentData {
        LakeBodyParams              params;
        WaveParticleSimulatorConfig waveParticle;
        SimpleMeshSettings          geometry;
        WaterShadingSettings        shading;
        WaterWeatherBinding         weather;
    };

    struct WaterfallWaterComponentData {
        WaterfallBodyParams  params;
        SimpleMeshSettings   geometry;
        WaterShadingSettings shading;
        WaterWeatherBinding  weather;
    };

    struct WaterSurfaceDrifterComponentData {
        bool  enabled        = true;
        float driftScale     = 1.f;
        float normalBlend    = 0.85f;
        float verticalOffset = 0.f;
    };

    class IWaterBodySource {
    public:
        virtual ~IWaterBodySource()                                          = default;
        virtual WaterBodyType               GetBodyType() const              = 0;
        virtual WaterWeatherBinding         GetWeatherBinding() const        = 0;
        virtual uint64_t                    GetConfigRevision() const        = 0;
        virtual std::unique_ptr<IWaterBody> CreateBody(const Uuid &id) const = 0;
    };

    struct CollectedWaterBodySource {
        Uuid                        attachment;
        uint64_t                    revision = 0;
        WaterWeatherBinding         weather;
        std::unique_ptr<IWaterBody> body;
    };

    struct WaterBodySourceMeta {
        Uuid                    attachment;
        uint64_t                revision = 0;
        WaterWeatherBinding     weather;
        const IWaterBodySource *source   = nullptr;
    };

    // Main-thread World ownership; simulation and render packets receive snapshots or cloned bodies.
    class WaterBodyRegistry final : public Singleton<WaterBodyRegistry> {
        friend class Singleton<WaterBodyRegistry>;

    public:
        bool        Attach(const Uuid &world, const IWaterBodySource &source);
        void        Detach(const Uuid &world, const IWaterBodySource &source);
        void        CollectSources(const Uuid &world, std::vector<CollectedWaterBodySource> &out) const;
        void        CollectSourceMeta(const Uuid &world, std::vector<WaterBodySourceMeta> &out) const;
        WaterStatus BuildAuthoredRenderFrame(const Uuid       &world,
                                             double            presentationSeconds,
                                             const Vector3    *externalWind,
                                             WaterRenderFrame &out) const;
        WaterStatus QueryWeatherBinding(const Uuid &world, WaterWeatherBinding &out) const;

    private:
        struct Entry {
            const IWaterBodySource *source = nullptr;
            Uuid                    attachment;
        };
        std::unordered_map<Uuid, std::vector<Entry>> sourcesByWorld;
    };

    class OceanWaterComponent final : public ComponentAdaptor<OceanWaterComponentData>,
                                      public IWaterBodySource,
                                      public ITransformEvent {
    public:
        COMPONENT_RUNTIME_INFO(OceanWaterComponent)
        ~OceanWaterComponent() override;
        static void                    Reflect(SerializationContext *context);
        void                           LoadJson(JsonInputArchive &archive) override;
        void                           OnDataChanged(std::string_view fieldName) override;
        bool                           TryAttachToWorld(std::string &error) override;
        void                           OnDetachFromWorld() override;
        void                           OnTransformChanged(const Transform &global, const Transform &local) override;
        bool                           SetSettings(const OceanWaterComponentData &value);
        const OceanWaterComponentData &GetSettings() const { return data; }

        WaterBodyType               GetBodyType() const override { return WaterBodyType::OCEAN; }
        WaterWeatherBinding         GetWeatherBinding() const override { return data.weather; }
        uint64_t                    GetConfigRevision() const override;
        std::unique_ptr<IWaterBody> CreateBody(const Uuid &id) const override;

    private:
        Uuid                         attachedWorld;
        uint64_t                     revision          = 1;
        uint64_t                     transformRevision = 0;
        EventBinder<ITransformEvent> transformBinder;
    };

    class RiverWaterComponent final : public ComponentAdaptor<RiverWaterComponentData>,
                                      public IWaterBodySource,
                                      public ITransformEvent {
    public:
        COMPONENT_RUNTIME_INFO(RiverWaterComponent)
        ~RiverWaterComponent() override;
        static void                    Reflect(SerializationContext *context);
        void                           LoadJson(JsonInputArchive &archive) override;
        void                           CollectAssetReferences(std::vector<ComponentAssetReference> &out) const override;
        void                           OnDataChanged(std::string_view fieldName) override;
        bool                           TryAttachToWorld(std::string &error) override;
        void                           OnDetachFromWorld() override;
        void                           OnTransformChanged(const Transform &global, const Transform &local) override;
        bool                           SetSettings(const RiverWaterComponentData &value);
        const RiverWaterComponentData &GetSettings() const { return data; }

        WaterBodyType               GetBodyType() const override { return WaterBodyType::RIVER; }
        WaterWeatherBinding         GetWeatherBinding() const override { return data.weather; }
        uint64_t                    GetConfigRevision() const override;
        std::unique_ptr<IWaterBody> CreateBody(const Uuid &id) const override;

    private:
        Uuid                         attachedWorld;
        uint64_t                     revision          = 1;
        uint64_t                     transformRevision = 0;
        EventBinder<ITransformEvent> transformBinder;
    };

    class LakeWaterComponent final : public ComponentAdaptor<LakeWaterComponentData>,
                                     public IWaterBodySource,
                                     public ITransformEvent {
    public:
        COMPONENT_RUNTIME_INFO(LakeWaterComponent)
        ~LakeWaterComponent() override;
        static void                   Reflect(SerializationContext *context);
        void                          LoadJson(JsonInputArchive &archive) override;
        void                          OnDataChanged(std::string_view fieldName) override;
        bool                          TryAttachToWorld(std::string &error) override;
        void                          OnDetachFromWorld() override;
        void                          OnTransformChanged(const Transform &global, const Transform &local) override;
        bool                          SetSettings(const LakeWaterComponentData &value);
        const LakeWaterComponentData &GetSettings() const { return data; }

        WaterBodyType               GetBodyType() const override { return WaterBodyType::LAKE; }
        WaterWeatherBinding         GetWeatherBinding() const override { return data.weather; }
        uint64_t                    GetConfigRevision() const override;
        std::unique_ptr<IWaterBody> CreateBody(const Uuid &id) const override;

    private:
        Uuid                         attachedWorld;
        uint64_t                     revision          = 1;
        uint64_t                     transformRevision = 0;
        EventBinder<ITransformEvent> transformBinder;
    };

    class WaterfallWaterComponent final : public ComponentAdaptor<WaterfallWaterComponentData>,
                                          public IWaterBodySource,
                                          public ITransformEvent {
    public:
        COMPONENT_RUNTIME_INFO(WaterfallWaterComponent)
        ~WaterfallWaterComponent() override;
        static void                        Reflect(SerializationContext *context);
        void                               LoadJson(JsonInputArchive &archive) override;
        void                               CollectAssetReferences(std::vector<ComponentAssetReference> &out) const override;
        void                               OnDataChanged(std::string_view fieldName) override;
        bool                               TryAttachToWorld(std::string &error) override;
        void                               OnDetachFromWorld() override;
        void                               OnTransformChanged(const Transform &global, const Transform &local) override;
        bool                               SetSettings(const WaterfallWaterComponentData &value);
        const WaterfallWaterComponentData &GetSettings() const { return data; }

        WaterBodyType               GetBodyType() const override { return WaterBodyType::WATERFALL; }
        WaterWeatherBinding         GetWeatherBinding() const override { return data.weather; }
        uint64_t                    GetConfigRevision() const override;
        std::unique_ptr<IWaterBody> CreateBody(const Uuid &id) const override;

    private:
        Uuid                         attachedWorld;
        uint64_t                     revision          = 1;
        uint64_t                     transformRevision = 0;
        EventBinder<ITransformEvent> transformBinder;
    };

    class WaterSurfaceDrifterComponent;

    class WaterDrifterRegistry final : public Singleton<WaterDrifterRegistry> {
        friend class Singleton<WaterDrifterRegistry>;

    public:
        bool Attach(const Uuid &world, WaterSurfaceDrifterComponent &component);
        void Detach(const Uuid &world, const WaterSurfaceDrifterComponent &component);
        void CollectDrifters(const Uuid &world, std::vector<WaterSurfaceDrifterComponent *> &out) const;

    private:
        std::unordered_map<Uuid, std::vector<WaterSurfaceDrifterComponent *>> driftersByWorld;
    };

    class WaterSurfaceDrifterComponent final : public ComponentAdaptor<WaterSurfaceDrifterComponentData> {
    public:
        COMPONENT_RUNTIME_INFO(WaterSurfaceDrifterComponent)
        ~WaterSurfaceDrifterComponent() override;
        static void                             Reflect(SerializationContext *context);
        void                                    LoadJson(JsonInputArchive &archive) override;
        bool                                    TryAttachToWorld(std::string &error) override;
        void                                    OnDetachFromWorld() override;
        bool                                    SetSettings(const WaterSurfaceDrifterComponentData &value);
        const WaterSurfaceDrifterComponentData &GetSettings() const { return data; }

    private:
        Uuid attachedWorld;
    };

    void ReflectWaterBodyComponents(SerializationContext *context);
} // namespace sky::water
