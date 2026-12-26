//
// Created on 2026/09/23.
//

#include <cmath>
#include <core/logger/Logger.h>
#include <framework/serialization/PropertyCommon.h>
#include <jolt/components/PhysicsBodyComponent.h>
#include <physics/IPhysicsSystem.h>

#include <physics/IPhysicsBackend.h>
#include <physics/PhysicsMesh.h>

#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>

namespace sky::phy {

    void PhysicsBodyComponent::Reflect(SerializationContext *context)
    {
        context->Register<PhysicsBodyComponent>(kPhysicsBodyComponentName);
        ComponentFactory::Get()->RegisterComponent<PhysicsBodyComponent>("PhysicsBody", {Name(PHYSICS_SYSTEM_NAME.data())});
    }

    bool PhysicsBodyComponent::ValidatePersistentData(const void *candidate, std::string &error) const
    {
        if (!candidate) {
            error = "Physics body data is null";
            return false;
        }
        return ValidatePhysicsBodyData(*static_cast<const PhysicsBodyData *>(candidate), error);
    }

    bool PhysicsBodyComponent::ApplyPersistentData(const void *candidate, std::string &error, std::string_view fieldName)
    {
        if (!ValidatePersistentData(candidate, error)) {
            return false;
        }
        if (!Apply(*static_cast<const PhysicsBodyData *>(candidate))) {
            error = status.message;
            return false;
        }
        NotifyDataChanged(fieldName);
        return true;
    }

    IPhysicsWorld *PhysicsBodyComponent::GetPhysicsWorld() const
    {
        if (actor == nullptr || actor->GetWorld() == nullptr) {
            return nullptr;
        }
        auto *system = static_cast<IPhysicsSystem *>(actor->GetWorld()->GetSubSystem(Name(PHYSICS_SYSTEM_NAME.data())));
        return system != nullptr ? system->GetWorld() : nullptr;
    }

    bool PhysicsBodyComponent::Apply(const PhysicsBodyData &candidate)
    {
        std::string validationError;
        if (!ValidatePhysicsBodyData(candidate, validationError)) {
            status = {PhysicsError::InvalidArgument, std::move(validationError)};
            return false;
        }
        if (candidate.shapeSource == PhysicsShapeSource::Asset || candidate.materialAsset) {
            CancelPreparation();
            data           = candidate;
            pendingBinding = true;
            status         = {};
            return true;
        }
        auto            next = candidate;
        PhysicsBodyDesc desc;
        desc.kind           = next.kind;
        desc.shape          = next.shape;
        desc.mass           = next.mass;
        desc.linearDamping  = Vector3(next.linearDamping, next.linearDamping, next.linearDamping);
        desc.angularDamping = Vector3(next.angularDamping, next.angularDamping, next.angularDamping);
        desc.filter         = next.filter;
        desc.enableCCD      = next.enableCCD;
        desc.gravityEnabled = next.gravityEnabled;
        desc.allowSleep     = next.allowSleep;
        desc.isTrigger      = next.isTrigger;
        if (actor) {
            if (auto *transform = actor->GetComponent<TransformComponent>())
                desc.transform = transform->GetWorldTransform();
        }
        std::string error;
        if (!ValidateBodyDesc(desc, &error)) {
            status = {PhysicsError::InvalidArgument, std::move(error)};
            return false;
        }
        auto *world = GetPhysicsWorld();
        if (world) {
            std::vector<ShapeDesc *> pending{&next.shape};
            while (!pending.empty()) {
                auto *shape = pending.back();
                pending.pop_back();
                if (shape->type == ShapeType::TriangleMesh && shape->mesh) {
                    shape->meshData = CreatePhysicsMesh(shape->mesh.GetId());
                    if (!shape->meshData) {
                        status = {PhysicsError::InvalidArgument, "Collision mesh product is unavailable or invalid"};
                        return false;
                    }
                }
                if (shape->type == ShapeType::Compound)
                    for (auto &child : shape->children)
                        pending.push_back(&child);
            }
            desc.shape = next.shape;
            if (IsValid(objectId)) {
                status = world->UpdateBody(objectId, next.kind, next.mass, next.shape);
                if (!status)
                    return false;
                if (!world->SetBodyMaterial(objectId, INVALID_PHYSICS_OBJECT_ID)) {
                    status = world->GetLastStatus();
                    return false;
                }
                if (IsValid(materialId))
                    world->DestroyMaterial(materialId);
                materialId = INVALID_PHYSICS_OBJECT_ID;
            } else {
                const auto created = world->CreateBody(desc);
                status             = world->GetLastStatus();
                if (!IsValid(created))
                    return false;
                objectId = created;
            }
        }
        CancelPreparation();
        pendingBinding = false;
        installedShape.reset();
        data   = std::move(next);
        status = {};
        return true;
    }

    void PhysicsBodyComponent::DestroyBody()
    {
        if (objectId == INVALID_PHYSICS_OBJECT_ID) {
            return;
        }
        if (IPhysicsWorld *world = GetPhysicsWorld()) {
            if (world->HasObject(objectId))
                world->DestroyObject(objectId);
            if (IsValid(materialId))
                world->DestroyMaterial(materialId);
            materialId = INVALID_PHYSICS_OBJECT_ID;
        }
        objectId = INVALID_PHYSICS_OBJECT_ID;
    }

    bool PhysicsBodyComponent::TryAttachToWorld(std::string &error)
    {
        TransformEvent::Connect(actor, this);
        if (resources || data.shapeSource == PhysicsShapeSource::Asset || data.materialAsset) {
            const auto prepared = PrepareForWorld(*actor->GetWorld(), error);
            pendingBinding      = prepared != ComponentPreparation::Failed;
            if (prepared == ComponentPreparation::Preparing)
                return true;
            if (prepared == ComponentPreparation::Ready && BindPrepared())
                return true;
            error = status.message;
            return false;
        }
        if (!Apply(data)) {
            error = status.message;
            return false;
        }
        return true;
    }

    void PhysicsBodyComponent::OnDetachFromWorld()
    {
        TransformEvent::DisConnect(actor, this);
        DestroyBody();
        installedShape.reset();
        CancelPreparation();
        pendingBinding = false;
    }

    void PhysicsBodyComponent::PostTick(float time)
    {
        if (objectId == INVALID_PHYSICS_OBJECT_ID || data.kind != BodyKind::Dynamic) {
            return;
        }
        IPhysicsWorld *world = GetPhysicsWorld();
        if (world == nullptr) {
            return;
        }
        Transform transform;
        if (world->GetInterpolatedTransform(objectId, transform)) {
            if (auto *transformComponent = actor->GetComponent<TransformComponent>()) {
                writingTransform = true;
                transformComponent->SetWorldTransform(transform);
                writingTransform = false;
            }
        }
    }

    bool PhysicsBodyComponent::SetMass(float mass)
    {
        auto next = data;
        next.mass = mass;
        return Apply(next);
    }

    bool PhysicsBodyComponent::SetKind(BodyKind kind)
    {
        auto next = data;
        next.kind = kind;
        return Apply(next);
    }

    bool PhysicsBodyComponent::SetShape(const ShapeDesc &shape)
    {
        auto next        = data;
        next.shape       = shape;
        next.shapeSource = PhysicsShapeSource::Inline;
        next.collisionAsset.Reset();
        return Apply(next);
    }

    void PhysicsBodyComponent::OnTransformChanged(const Transform &global, const Transform &local)
    {
        if (writingTransform || !IsValid(objectId))
            return;
        auto *world = GetPhysicsWorld();
        if (!world)
            return;
        const bool updated =
            data.kind == BodyKind::Kinematic ? world->SetKinematicTarget(objectId, global) : world->SetBodyTransform(objectId, global);
        status = updated ? PhysicsStatus{} : world->GetLastStatus();
        if (!updated) {
            LOG_E("Jolt", "%s", status.message.c_str());
            Transform previous;
            if (world->GetBodyTransform(objectId, previous)) {
                writingTransform = true;
                actor->GetComponent<TransformComponent>()->SetWorldTransform(previous);
                writingTransform = false;
            }
        }
    }

} // namespace sky::phy
