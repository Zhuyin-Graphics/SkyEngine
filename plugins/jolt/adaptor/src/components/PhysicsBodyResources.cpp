#include <jolt/PhysicsAssets.h>
#include <jolt/components/PhysicsBodyComponent.h>

#include <cmath>
#include <framework/asset/AssetManager.h>
#include <framework/world/Actor.h>
#include <framework/world/AsyncAssetSlot.h>
#include <framework/world/TransformComponent.h>
#include <physics/IPhysicsSystem.h>

namespace sky::phy {
    struct PhysicsBodyComponent::Resources {
        AsyncAssetSlot<CollisionAsset>        collision;
        AsyncAssetSlot<MaterialAsset>         material;
        Uuid                                  world;
        Vector3                               scale = VEC3_ONE;
        std::shared_ptr<const ShapeDesc>      source;
        std::shared_ptr<IPhysicsShapeRequest> request;
    };

    PhysicsBodyComponent::PhysicsBodyComponent()  = default;
    PhysicsBodyComponent::~PhysicsBodyComponent() = default;

    void PhysicsBodyComponent::CancelPreparation()
    {
        resources.reset();
    }

    const ShapeDesc &PhysicsBodyComponent::GetResolvedShape() const
    {
        return installedShape ? *installedShape : data.shape;
    }

    ComponentPreparation PhysicsBodyComponent::PrepareForWorld(World &destination, std::string &error)
    {
        const auto fail = [&](PhysicsStatus reason) {
            status = std::move(reason);
            error  = status.message;
            return ComponentPreparation::Failed;
        };
        auto *system = static_cast<IPhysicsSystem *>(destination.GetSubSystem(Name(PHYSICS_SYSTEM_NAME.data())));
        auto *world  = system ? system->GetWorld() : nullptr;
        if (!world) {
            return fail({PhysicsError::InvalidState, "Physics subsystem is unavailable"});
        }
        if (data.shapeSource >= PhysicsShapeSource::END) {
            return fail({PhysicsError::InvalidArgument, "Unknown shape source"});
        }
        if (data.shapeSource == PhysicsShapeSource::Asset && !data.collisionAsset) {
            return fail({PhysicsError::InvalidArgument, "Asset shape requires a Collision asset UUID"});
        }

        const auto   *transform = actor ? actor->GetComponent<TransformComponent>() : nullptr;
        const Vector3 scale     = transform ? transform->GetWorldTransform().scale : VEC3_ONE;
        if (resources && (resources->world != destination.GetRuntimeId() || resources->scale.x != scale.x || resources->scale.y != scale.y ||
                          resources->scale.z != scale.z)) {
            resources.reset();
        }
        if (!resources) {
            resources        = std::make_unique<Resources>();
            resources->world = destination.GetRuntimeId();
            resources->scale = scale;
        }

        const auto formatAssetError = [](const std::string &slotError) {
            constexpr std::string_view prefix = "Physics asset product is unavailable or has the wrong type";
            return slotError.empty() ? std::string(prefix) : (std::string(prefix) + ": " + slotError);
        };

        ComponentPreparation collisionPrep = ComponentPreparation::Ready;
        if (data.shapeSource == PhysicsShapeSource::Asset) {
            std::string    slotError;
            const uint64_t prevGen    = resources->collision.GetBoundGeneration();
            const auto     prevLoaded = resources->collision.GetLoaded();
            collisionPrep             = resources->collision.Prepare(data.collisionAsset, slotError);
            if (resources->collision.GetBoundGeneration() != prevGen || resources->collision.GetLoaded() != prevLoaded) {
                resources->source.reset();
                resources->request.reset();
            }
            if (collisionPrep == ComponentPreparation::Failed) {
                return fail({PhysicsError::InvalidArgument, formatAssetError(slotError)});
            }
        } else {
            resources->collision.Reset();
        }

        ComponentPreparation materialPrep = ComponentPreparation::Ready;
        if (data.materialAsset) {
            std::string slotError;
            materialPrep = resources->material.Prepare(data.materialAsset, slotError);
            if (materialPrep == ComponentPreparation::Failed) {
                return fail({PhysicsError::InvalidArgument, formatAssetError(slotError)});
            }
        } else {
            resources->material.Reset();
        }

        if (collisionPrep == ComponentPreparation::Preparing || materialPrep == ComponentPreparation::Preparing) {
            return ComponentPreparation::Preparing;
        }

        if (!resources->source) {
            if (const auto collision = resources->collision.GetLoaded()) {
                resources->source = std::shared_ptr<const ShapeDesc>(collision, &collision->Data().shape);
            } else {
                std::vector<const ShapeDesc *> pending{&data.shape};
                while (!pending.empty()) {
                    const auto *shape = pending.back();
                    pending.pop_back();
                    if (shape->type == ShapeType::TriangleMesh && shape->mesh && !shape->meshData) {
                        return fail({PhysicsError::Unsupported, "Streaming requires an independent Collision product for legacy render meshes"});
                    }
                    for (const auto &child : shape->children) {
                        pending.push_back(&child);
                    }
                }
                resources->source = std::make_shared<const ShapeDesc>(data.shape);
            }
        }
        if (!resources->request) {
            resources->request = world->PrepareShape(resources->source, scale);
            if (!resources->request) {
                return fail(world->GetLastStatus());
            }
        }
        const auto state = resources->request->GetState();
        if (state == ShapePreparationState::Failed) {
            return fail(resources->request->GetStatus());
        }
        if (state == ShapePreparationState::Preparing) {
            return ComponentPreparation::Preparing;
        }
        PhysicsBodyDesc desc;
        desc.kind            = data.kind;
        desc.mass            = data.mass;
        desc.shape           = *resources->source;
        desc.transform.scale = scale;
        desc.linearDamping   = Vector3(data.linearDamping, data.linearDamping, data.linearDamping);
        desc.angularDamping  = Vector3(data.angularDamping, data.angularDamping, data.angularDamping);
        if (!ValidateBodyDesc(desc, &error)) {
            return fail({PhysicsError::InvalidArgument, error});
        }
        status = {};
        return ComponentPreparation::Ready;
    }

    bool PhysicsBodyComponent::BindPrepared()
    {
        auto *world = GetPhysicsWorld();
        if (!world || !resources || !resources->request || resources->request->GetState() != ShapePreparationState::Ready) {
            return false;
        }
        PhysicsBodyDesc desc;
        desc.preparedShape  = resources->request->GetShape();
        desc.shape          = *resources->source;
        desc.kind           = data.kind;
        desc.mass           = data.mass;
        desc.filter         = data.filter;
        desc.enableCCD      = data.enableCCD;
        desc.allowSleep     = data.allowSleep;
        desc.gravityEnabled = data.gravityEnabled;
        desc.isTrigger      = data.isTrigger;
        desc.linearDamping  = Vector3(data.linearDamping, data.linearDamping, data.linearDamping);
        desc.angularDamping = Vector3(data.angularDamping, data.angularDamping, data.angularDamping);
        if (const auto *transform = actor->GetComponent<TransformComponent>()) {
            desc.transform = transform->GetWorldTransform();
        }
        if (const auto material = resources->material.GetLoaded()) {
            desc.material = world->CreateMaterial(material->Data());
            if (!IsValid(desc.material)) {
                status = world->GetLastStatus();
                return false;
            }
        }
        bool success = false;
        if (IsValid(objectId)) {
            status = world->UpdateBody(objectId, desc.kind, desc.mass, desc.shape, desc.preparedShape);
            success =
                status && world->SetBodyMaterial(objectId, desc.material) && world->SetBodyDamping(objectId, data.linearDamping, data.angularDamping);
        } else {
            objectId = world->CreateBody(desc);
            success  = IsValid(objectId);
        }
        if (!success) {
            status = world->GetLastStatus();
            if (IsValid(desc.material)) {
                world->DestroyMaterial(desc.material);
            }
            return false;
        }
        if (IsValid(materialId)) {
            world->DestroyMaterial(materialId);
        }
        materialId     = desc.material;
        installedShape = resources->source;
        pendingBinding = false;
        status         = {};
        return true;
    }

    ComponentPreparation PhysicsBodyComponent::PollWorldPreparation(std::string &error)
    {
        if (!actor || !actor->GetWorld()) {
            error = "Physics body is not attached to a world";
            return ComponentPreparation::Failed;
        }
        if (!pendingBinding) {
            if (IsValid(objectId) && status) {
                error.clear();
                return ComponentPreparation::Ready;
            }
            error = status.message.empty() ? "Physics body attachment failed" : status.message;
            return ComponentPreparation::Failed;
        }
        const auto prepared = PrepareForWorld(*actor->GetWorld(), error);
        if (prepared == ComponentPreparation::Preparing) {
            return prepared;
        }
        if (prepared == ComponentPreparation::Failed || !BindPrepared()) {
            pendingBinding = false;
            if (error.empty()) {
                error = status.message.empty() ? "Physics body attachment failed" : status.message;
            }
            return ComponentPreparation::Failed;
        }
        error.clear();
        return ComponentPreparation::Ready;
    }

    void PhysicsBodyComponent::Tick(float)
    {
        if (!pendingBinding) {
            if (resources && actor && actor->GetWorld()) {
                if (const auto *manager = AssetManager::Get()) {
                    const bool collisionChanged = data.shapeSource == PhysicsShapeSource::Asset && data.collisionAsset &&
                                                  manager->GetAssetGeneration(data.collisionAsset.GetId()) !=
                                                      resources->collision.GetBoundGeneration();
                    const bool materialChanged = data.materialAsset &&
                                                 manager->GetAssetGeneration(data.materialAsset.GetId()) !=
                                                     resources->material.GetBoundGeneration();
                    if (collisionChanged || materialChanged) {
                        pendingBinding = true;
                    }
                }
            }
            if (!pendingBinding) {
                return;
            }
        }
        std::string error;
        PollWorldPreparation(error);
    }

    bool PhysicsBodyComponent::SetShapeSource(PhysicsShapeSource value)
    {
        auto next        = data;
        next.shapeSource = value;
        if (value == PhysicsShapeSource::Asset) {
            next.shape = ShapeDesc{};
        } else {
            next.collisionAsset.Reset();
        }
        return Apply(next);
    }
    bool PhysicsBodyComponent::SetCollisionAsset(const Uuid &value)
    {
        auto next           = data;
        next.collisionAsset = TaggedAssetRef<"PhysicsCollision">(value);
        if (next.shapeSource == PhysicsShapeSource::Asset) {
            next.shape = ShapeDesc{};
        }
        return Apply(next);
    }
    bool PhysicsBodyComponent::SetMaterialAsset(const Uuid &value)
    {
        auto next          = data;
        next.materialAsset = TaggedAssetRef<"PhysicsMaterial">(value);
        return Apply(next);
    }
    bool PhysicsBodyComponent::SetLinearDamping(float value)
    {
        if (!std::isfinite(value) || value < 0)
            return false;
        if (auto *world = GetPhysicsWorld(); world && IsValid(objectId) && !world->SetBodyDamping(objectId, value, data.angularDamping))
            return false;
        data.linearDamping = value;
        return true;
    }
    bool PhysicsBodyComponent::SetAngularDamping(float value)
    {
        if (!std::isfinite(value) || value < 0)
            return false;
        if (auto *world = GetPhysicsWorld(); world && IsValid(objectId) && !world->SetBodyDamping(objectId, data.linearDamping, value))
            return false;
        data.angularDamping = value;
        return true;
    }
} // namespace sky::phy
