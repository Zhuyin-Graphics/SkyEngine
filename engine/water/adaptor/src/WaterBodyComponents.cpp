//
// Created on 2026/12/17.
//

#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterBuoyancyComponent.h>

#include <algorithm>
#include <cmath>
#include <core/hash/Fnv1a.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <span>
#include <string_view>
#include <water/WaterSnapshot.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/wave/CompositeWaveSimulator.h>

namespace sky::water {
    namespace {
        template <typename T, WaterStatus (*ValidateFn)(const T &)>
        bool ValidateComponentData(const T &value, std::string &error)
        {
            if (const auto invalid = ValidateFn(value)) {
                error = invalid->message;
                return false;
            }
            return true;
        }

        const TransformComponent *ActorTransformComponent(const Actor *actor)
        {
            if (!actor)
                return nullptr;
            if (static_cast<bool>(TypeInfoObj<TransformComponent>::Get()->RtInfo()->registeredId))
                return actor->GetComponent<TransformComponent>();
            return nullptr;
        }

        Vector3 ActorWorldOffset(const Actor *actor)
        {
            if (const auto *transform = ActorTransformComponent(actor))
                return transform->GetWorldTransform().translation;
            return {};
        }

        uint64_t HashActorTransform(const Actor *actor, uint64_t revision, uint64_t transformRevision)
        {
            uint64_t hash = Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&revision), sizeof(revision)));
            hash          = Fnv1a64(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&transformRevision), sizeof(transformRevision)), hash);
            if (const auto *transform = ActorTransformComponent(actor)) {
                const auto &t          = transform->GetWorldTransform();
                const float values[10] = {
                    t.translation.x == 0.f ? 0.f : t.translation.x,
                    t.translation.y == 0.f ? 0.f : t.translation.y,
                    t.translation.z == 0.f ? 0.f : t.translation.z,
                    t.scale.x == 0.f ? 0.f : t.scale.x,
                    t.scale.y == 0.f ? 0.f : t.scale.y,
                    t.scale.z == 0.f ? 0.f : t.scale.z,
                    t.rotation.v[0] == 0.f ? 0.f : t.rotation.v[0],
                    t.rotation.v[1] == 0.f ? 0.f : t.rotation.v[1],
                    t.rotation.v[2] == 0.f ? 0.f : t.rotation.v[2],
                    t.rotation.v[3] == 0.f ? 0.f : t.rotation.v[3],
                };
                hash = Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(values), sizeof(values)), hash);
            }
            return hash;
        }

        template <typename ComponentT, typename ValidatorFn>
        bool AttachTypedSource(ComponentT &comp, Uuid &attachedWorld, ValidatorFn &&validator, std::string &error)
        {
            if (const auto invalid = validator(comp.GetSettings())) {
                error = invalid->message;
                return false;
            }
            const auto *world = comp.GetActor() ? comp.GetActor()->GetWorld() : nullptr;
            if (!world) {
                error = "Water component requires an attached World";
                return false;
            }
            const auto id = world->GetRuntimeId();
            if (attachedWorld == id)
                return true;
            if (!WaterBodyRegistry::Get()->Attach(id, comp)) {
                error = "Failed to attach water component to World";
                return false;
            }
            attachedWorld = id;
            return true;
        }
    } // namespace

    bool WaterBodyRegistry::Attach(const Uuid &world, const IWaterBodySource &source)
    {
        if (!world)
            return false;
        auto      &list   = sourcesByWorld[world];
        const bool exists = std::any_of(list.begin(), list.end(), [&](const Entry &e) { return e.source == &source; });
        if (exists || list.size() >= WaterStateLimits::MAX_WATER_BODIES)
            return false;
        list.push_back(Entry{&source, Uuid::Create()});
        return true;
    }

    void WaterBodyRegistry::Detach(const Uuid &world, const IWaterBodySource &source)
    {
        const auto found = sourcesByWorld.find(world);
        if (found == sourcesByWorld.end())
            return;
        auto &list = found->second;
        list.erase(std::remove_if(list.begin(), list.end(), [&](const Entry &e) { return e.source == &source; }), list.end());
        if (list.empty())
            sourcesByWorld.erase(found);
    }

    void WaterBodyRegistry::CollectSources(const Uuid &world, std::vector<CollectedWaterBodySource> &out) const
    {
        out.clear();
        const auto found = sourcesByWorld.find(world);
        if (found == sourcesByWorld.end())
            return;
        out.reserve(found->second.size());
        for (const auto &entry : found->second) {
            if (!entry.source)
                continue;
            CollectedWaterBodySource item;
            item.attachment = entry.attachment;
            item.revision   = entry.source->GetConfigRevision();
            item.weather    = entry.source->GetWeatherBinding();
            item.body       = entry.source->CreateBody(entry.attachment);
            out.push_back(std::move(item));
        }
    }

    void WaterBodyRegistry::CollectSourceMeta(const Uuid &world, std::vector<WaterBodySourceMeta> &out) const
    {
        out.clear();
        const auto found = sourcesByWorld.find(world);
        if (found == sourcesByWorld.end())
            return;
        out.reserve(found->second.size());
        for (const auto &entry : found->second) {
            if (!entry.source)
                continue;
            out.push_back(WaterBodySourceMeta{
                entry.attachment,
                entry.source->GetConfigRevision(),
                entry.source->GetWeatherBinding(),
                entry.source,
            });
        }
    }

    WaterStatus WaterBodyRegistry::BuildAuthoredRenderFrame(const Uuid       &world,
                                                            double            presentationSeconds,
                                                            const Vector3    *externalWind,
                                                            WaterRenderFrame &out) const
    {
        if (!world)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid World"};
        const auto found = sourcesByWorld.find(world);
        if (found == sourcesByWorld.end() || found->second.empty()) {
            out         = WaterRenderFrame{};
            out.enabled = false;
            return {};
        }

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = presentationSeconds;
        for (const auto &entry : found->second) {
            if (!entry.source)
                continue;
            auto body = entry.source->CreateBody(entry.attachment);
            if (!body || !body->IsEnabled())
                continue;
            body->Step(0.0, presentationSeconds);
            snapshot.bodies.push_back(body->CaptureSurface());
        }
        if (snapshot.bodies.empty()) {
            out         = WaterRenderFrame{};
            out.enabled = false;
            return {};
        }
        snapshot.stamp.world      = world;
        snapshot.stamp.generation = 1;
        snapshot.stamp.revision   = 1;
        return snapshot.BuildRenderFrame(externalWind, out);
    }

    WaterStatus WaterBodyRegistry::QueryWeatherBinding(const Uuid &world, WaterWeatherBinding &out) const
    {
        out = WaterWeatherBinding{};
        const auto found = sourcesByWorld.find(world);
        if (found == sourcesByWorld.end())
            return {};
        bool anyDrive   = false;
        bool anyRequire = false;
        for (const auto &entry : found->second) {
            if (!entry.source)
                continue;
            const auto b = entry.source->GetWeatherBinding();
            anyDrive     = anyDrive || b.driveWind;
            anyRequire   = anyRequire || b.requireWeather;
        }
        out.driveWind      = anyDrive;
        out.requireWeather = anyRequire;
        return {};
    }

    OceanWaterComponent::~OceanWaterComponent() { OnDetachFromWorld(); }

    void OceanWaterComponent::Reflect(SerializationContext *context)
    {
        context->Register<OceanWaterComponent>(kOceanWaterComponentName);
        ComponentFactory::Get()->RegisterComponent<OceanWaterComponent>(
            "Water", {},
            &ComponentFactory::ValidatePersistentData<OceanWaterComponentData,
                                                      &ValidateComponentData<OceanWaterComponentData, &ValidateOceanWaterComponentData>>);
    }

    void OceanWaterComponent::LoadJson(JsonInputArchive &archive)
    {
        OceanWaterComponentData loaded;
        archive.LoadValueObject(loaded);
        if (!archive.GetError().empty())
            return;
        if (const auto invalid = ValidateOceanWaterComponentData(loaded)) {
            archive.SetError(invalid->message);
            return;
        }
        data = loaded;
        ++revision;
    }

    void OceanWaterComponent::OnDataChanged(std::string_view)
    {
        ++revision;
    }

    bool OceanWaterComponent::SetSettings(const OceanWaterComponentData &value)
    {
        if (ValidateOceanWaterComponentData(value))
            return false;
        data = value;
        ++revision;
        return true;
    }

    bool OceanWaterComponent::TryAttachToWorld(std::string &error)
    {
        if (!AttachTypedSource(*this, attachedWorld, ValidateOceanWaterComponentData, error))
            return false;
        if (auto *owner = GetActor())
            transformBinder.Bind(this, owner);
        return true;
    }

    void OceanWaterComponent::OnDetachFromWorld()
    {
        transformBinder.Reset();
        if (attachedWorld)
            WaterBodyRegistry::Get()->Detach(attachedWorld, *this);
        attachedWorld = {};
    }

    void OceanWaterComponent::OnTransformChanged(const Transform &, const Transform &)
    {
        ++transformRevision;
    }

    uint64_t OceanWaterComponent::GetConfigRevision() const
    {
        return HashActorTransform(GetActor(), revision, transformRevision);
    }

    std::unique_ptr<IWaterBody> OceanWaterComponent::CreateBody(const Uuid &id) const
    {
        OceanBodyParams params = data.params;
        const Vector3   offset = ActorWorldOffset(GetActor());
        params.boundsMin += offset;
        params.boundsMax += offset;
        const Vector2 offsetXZ{offset.x, offset.z};
        params.procedural.whirlpool.centerXZ += offsetXZ;
        for (auto &wp : params.whirlpools)
            wp.centerXZ += offsetXZ;
        for (auto &bw : params.breakingWaves)
            bw.centerXZ += offsetXZ;
        std::unique_ptr<IWaterWaveSimulator> sim;
        if (data.enableWaveParticles) {
            auto comp = std::make_unique<CompositeWaveSimulator>();
            comp->AddSimulator(std::make_unique<GerstnerWaveSimulator>(data.gerstner));
            comp->AddSimulator(std::make_unique<WaveParticleSimulator>(data.waveParticle));
            sim = std::move(comp);
        } else {
            sim = std::make_unique<GerstnerWaveSimulator>(data.gerstner);
        }
        return std::make_unique<OceanWaterBody>(id, params, std::move(sim),
                                                std::make_unique<InfiniteOceanGeometry>(data.geometry), data.shading);
    }

    RiverWaterComponent::~RiverWaterComponent() { OnDetachFromWorld(); }

    void RiverWaterComponent::Reflect(SerializationContext *context)
    {
        context->Register<RiverWaterComponent>(kRiverWaterComponentName);
        ComponentFactory::Get()->RegisterComponent<RiverWaterComponent>(
            "Water", {},
            &ComponentFactory::ValidatePersistentData<RiverWaterComponentData,
                                                      &ValidateComponentData<RiverWaterComponentData, &ValidateRiverWaterComponentData>>);
    }

    void RiverWaterComponent::LoadJson(JsonInputArchive &archive)
    {
        RiverWaterComponentData loaded;
        archive.LoadValueObject(loaded);
        if (!archive.GetError().empty())
            return;
        if (const auto invalid = ValidateRiverWaterComponentData(loaded)) {
            archive.SetError(invalid->message);
            return;
        }
        data = loaded;
        ++revision;
    }

    void RiverWaterComponent::OnDataChanged(std::string_view)
    {
        ++revision;
    }

    bool RiverWaterComponent::SetSettings(const RiverWaterComponentData &value)
    {
        if (ValidateRiverWaterComponentData(value))
            return false;
        data = value;
        ++revision;
        return true;
    }

    bool RiverWaterComponent::TryAttachToWorld(std::string &error)
    {
        if (!AttachTypedSource(*this, attachedWorld, ValidateRiverWaterComponentData, error))
            return false;
        if (auto *owner = GetActor())
            transformBinder.Bind(this, owner);
        return true;
    }

    void RiverWaterComponent::OnDetachFromWorld()
    {
        transformBinder.Reset();
        if (attachedWorld)
            WaterBodyRegistry::Get()->Detach(attachedWorld, *this);
        attachedWorld = {};
    }

    void RiverWaterComponent::OnTransformChanged(const Transform &, const Transform &)
    {
        ++transformRevision;
    }

    uint64_t RiverWaterComponent::GetConfigRevision() const
    {
        return HashActorTransform(GetActor(), revision, transformRevision);
    }

    std::unique_ptr<IWaterBody> RiverWaterComponent::CreateBody(const Uuid &id) const
    {
        RiverBodyParams params = data.params;
        params.flowMapAsset    = data.flowMapAsset.GetId();
        params.customMeshAsset = data.customMeshAsset.GetId();
        if (const auto *transform = ActorTransformComponent(GetActor()))
            params.modelMatrix = transform->GetWorldMatrix();
        auto sim = std::make_unique<WaveParticleSimulator>(data.waveParticle);
        std::unique_ptr<IWaterGeometry> geom;
        if (params.customMeshAsset)
            geom = std::make_unique<CustomMeshGeometry>(CustomMeshSettings{params.customMeshAsset, data.geometry});
        else
            geom = std::make_unique<SimpleMeshGeometry>(data.geometry);
        return std::make_unique<RiverWaterBody>(id, params, std::move(sim), std::move(geom), data.shading);
    }

    LakeWaterComponent::~LakeWaterComponent() { OnDetachFromWorld(); }

    void LakeWaterComponent::Reflect(SerializationContext *context)
    {
        context->Register<LakeWaterComponent>(kLakeWaterComponentName);
        ComponentFactory::Get()->RegisterComponent<LakeWaterComponent>(
            "Water", {},
            &ComponentFactory::ValidatePersistentData<LakeWaterComponentData,
                                                      &ValidateComponentData<LakeWaterComponentData, &ValidateLakeWaterComponentData>>);
    }

    void LakeWaterComponent::LoadJson(JsonInputArchive &archive)
    {
        LakeWaterComponentData loaded;
        archive.LoadValueObject(loaded);
        if (!archive.GetError().empty())
            return;
        if (const auto invalid = ValidateLakeWaterComponentData(loaded)) {
            archive.SetError(invalid->message);
            return;
        }
        data = loaded;
        ++revision;
    }

    void LakeWaterComponent::OnDataChanged(std::string_view)
    {
        ++revision;
    }

    bool LakeWaterComponent::SetSettings(const LakeWaterComponentData &value)
    {
        if (ValidateLakeWaterComponentData(value))
            return false;
        data = value;
        ++revision;
        return true;
    }

    bool LakeWaterComponent::TryAttachToWorld(std::string &error)
    {
        if (!AttachTypedSource(*this, attachedWorld, ValidateLakeWaterComponentData, error))
            return false;
        if (auto *owner = GetActor())
            transformBinder.Bind(this, owner);
        return true;
    }

    void LakeWaterComponent::OnDetachFromWorld()
    {
        transformBinder.Reset();
        if (attachedWorld)
            WaterBodyRegistry::Get()->Detach(attachedWorld, *this);
        attachedWorld = {};
    }

    void LakeWaterComponent::OnTransformChanged(const Transform &, const Transform &)
    {
        ++transformRevision;
    }

    uint64_t LakeWaterComponent::GetConfigRevision() const
    {
        return HashActorTransform(GetActor(), revision, transformRevision);
    }

    std::unique_ptr<IWaterBody> LakeWaterComponent::CreateBody(const Uuid &id) const
    {
        LakeBodyParams params = data.params;
        const Vector3  offset = ActorWorldOffset(GetActor());
        params.boundsMin += offset;
        params.boundsMax += offset;
        auto sim = std::make_unique<WaveParticleSimulator>(data.waveParticle);
        return std::make_unique<LakeWaterBody>(id, params, std::move(sim),
                                               std::make_unique<SimpleMeshGeometry>(data.geometry), data.shading);
    }

    WaterfallWaterComponent::~WaterfallWaterComponent() { OnDetachFromWorld(); }

    void WaterfallWaterComponent::Reflect(SerializationContext *context)
    {
        context->Register<WaterfallWaterComponent>(kWaterfallWaterComponentName);
        ComponentFactory::Get()->RegisterComponent<WaterfallWaterComponent>(
            "Water", {},
            &ComponentFactory::ValidatePersistentData<
                WaterfallWaterComponentData, &ValidateComponentData<WaterfallWaterComponentData, &ValidateWaterfallWaterComponentData>>);
    }

    void WaterfallWaterComponent::LoadJson(JsonInputArchive &archive)
    {
        WaterfallWaterComponentData loaded;
        archive.LoadValueObject(loaded);
        if (!archive.GetError().empty())
            return;
        if (const auto invalid = ValidateWaterfallWaterComponentData(loaded)) {
            archive.SetError(invalid->message);
            return;
        }
        data = loaded;
        ++revision;
    }

    void WaterfallWaterComponent::OnDataChanged(std::string_view)
    {
        ++revision;
    }

    bool WaterfallWaterComponent::SetSettings(const WaterfallWaterComponentData &value)
    {
        if (ValidateWaterfallWaterComponentData(value))
            return false;
        data = value;
        ++revision;
        return true;
    }

    bool WaterfallWaterComponent::TryAttachToWorld(std::string &error)
    {
        if (!AttachTypedSource(*this, attachedWorld, ValidateWaterfallWaterComponentData, error))
            return false;
        if (auto *owner = GetActor())
            transformBinder.Bind(this, owner);
        return true;
    }

    void WaterfallWaterComponent::OnDetachFromWorld()
    {
        transformBinder.Reset();
        if (attachedWorld)
            WaterBodyRegistry::Get()->Detach(attachedWorld, *this);
        attachedWorld = {};
    }

    void WaterfallWaterComponent::OnTransformChanged(const Transform &, const Transform &)
    {
        ++transformRevision;
    }

    uint64_t WaterfallWaterComponent::GetConfigRevision() const
    {
        return HashActorTransform(GetActor(), revision, transformRevision);
    }

    std::unique_ptr<IWaterBody> WaterfallWaterComponent::CreateBody(const Uuid &id) const
    {
        WaterfallBodyParams params = data.params;
        params.flowMapAsset        = data.flowMapAsset.GetId();
        params.customMeshAsset     = data.customMeshAsset.GetId();
        if (const auto *transform = ActorTransformComponent(GetActor()))
            params.modelMatrix = transform->GetWorldMatrix();
        std::unique_ptr<IWaterGeometry> geom;
        if (params.customMeshAsset)
            geom = std::make_unique<CustomMeshGeometry>(CustomMeshSettings{params.customMeshAsset, data.geometry});
        else
            geom = std::make_unique<SimpleMeshGeometry>(data.geometry);
        return std::make_unique<WaterfallWaterBody>(id, params, std::make_unique<WaveParticleSimulator>(), std::move(geom),
                                                    data.shading);
    }

    void ReflectWaterBodyComponents(SerializationContext *context)
    {
        OceanWaterComponent::Reflect(context);
        RiverWaterComponent::Reflect(context);
        LakeWaterComponent::Reflect(context);
        WaterfallWaterComponent::Reflect(context);
        WaterSurfaceDrifterComponent::Reflect(context);
        WaterBuoyancyComponent::Reflect(context);
    }

    bool WaterDrifterRegistry::Attach(const Uuid &world, WaterSurfaceDrifterComponent &component)
    {
        if (!world)
            return false;
        auto      &list   = driftersByWorld[world];
        const bool exists = std::any_of(list.begin(), list.end(), [&](const auto *p) { return p == &component; });
        if (exists || list.size() >= 1024u)
            return false;
        list.push_back(&component);
        return true;
    }

    void WaterDrifterRegistry::Detach(const Uuid &world, const WaterSurfaceDrifterComponent &component)
    {
        const auto found = driftersByWorld.find(world);
        if (found == driftersByWorld.end())
            return;
        auto &list = found->second;
        list.erase(std::remove_if(list.begin(), list.end(), [&](const auto *p) { return p == &component; }), list.end());
        if (list.empty())
            driftersByWorld.erase(found);
    }

    void WaterDrifterRegistry::CollectDrifters(const Uuid &world, std::vector<WaterSurfaceDrifterComponent *> &out) const
    {
        out.clear();
        const auto found = driftersByWorld.find(world);
        if (found == driftersByWorld.end())
            return;
        out = found->second;
    }

    WaterSurfaceDrifterComponent::~WaterSurfaceDrifterComponent() { OnDetachFromWorld(); }

    void WaterSurfaceDrifterComponent::Reflect(SerializationContext *context)
    {
        if (context == nullptr)
            return;
        context->Register<WaterSurfaceDrifterComponent>(kWaterSurfaceDrifterComponentName);
        ComponentFactory::Get()->RegisterComponent<WaterSurfaceDrifterComponent>(
            "Water", {},
            &ComponentFactory::ValidatePersistentData<
                WaterSurfaceDrifterComponentData,
                &ValidateComponentData<WaterSurfaceDrifterComponentData, &ValidateWaterSurfaceDrifterComponentData>>);
    }

    void WaterSurfaceDrifterComponent::LoadJson(JsonInputArchive &archive)
    {
        WaterSurfaceDrifterComponentData loaded;
        archive.LoadValueObject(loaded);
        if (!archive.GetError().empty())
            return;
        if (const auto invalid = ValidateWaterSurfaceDrifterComponentData(loaded)) {
            archive.SetError(invalid->message);
            return;
        }
        data = loaded;
    }

    bool WaterSurfaceDrifterComponent::TryAttachToWorld(std::string &error)
    {
        if (const auto invalid = ValidateWaterSurfaceDrifterComponentData(data)) {
            error = invalid->message;
            return false;
        }
        const auto *world = GetActor() ? GetActor()->GetWorld() : nullptr;
        if (!world) {
            error = "WaterSurfaceDrifterComponent requires an attached World";
            return false;
        }
        const auto id = world->GetRuntimeId();
        if (attachedWorld == id)
            return true;
        if (!WaterDrifterRegistry::Get()->Attach(id, *this)) {
            error = "Failed to attach WaterSurfaceDrifterComponent to World";
            return false;
        }
        attachedWorld = id;
        return true;
    }

    void WaterSurfaceDrifterComponent::OnDetachFromWorld()
    {
        if (attachedWorld)
            WaterDrifterRegistry::Get()->Detach(attachedWorld, *this);
        attachedWorld = {};
    }

    bool WaterSurfaceDrifterComponent::SetSettings(const WaterSurfaceDrifterComponentData &value)
    {
        if (ValidateWaterSurfaceDrifterComponentData(value))
            return false;
        data = value;
        return true;
    }
} // namespace sky::water
