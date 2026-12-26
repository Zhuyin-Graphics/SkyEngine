//
// Created on 2026/12/23.
//

#include <jolt/PhysicsMetadata.h>

#include <core/logger/Logger.h>
#include <framework/serialization/Any.h>
#include <framework/serialization/ArrayVisitor.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <jolt/PhysicsAssets.h>
#include <jolt/PhysicsBodyData.h>
#include <jolt/PhysicsSubSystemConfig.h>
#include <physics/IPhysicsSystem.h>
#include <physics/PhysicsMesh.h>

#include <cmath>

namespace sky::phy {
    namespace {
        bool ValidatePhysicsBodyPersistentData(const void *candidate, std::string &error)
        {
            if (candidate == nullptr) {
                error = "Physics body data is null";
                return false;
            }
            return ValidatePhysicsBodyData(*static_cast<const PhysicsBodyData *>(candidate), error);
        }
    } // namespace

    bool ValidatePhysicsBodyData(const PhysicsBodyData &candidate, std::string &error)
    {
        if (!std::isfinite(candidate.mass) || candidate.mass <= 0 || candidate.kind >= BodyKind::Count ||
            candidate.shapeSource >= PhysicsShapeSource::END || !std::isfinite(candidate.linearDamping) || candidate.linearDamping < 0 ||
            !std::isfinite(candidate.angularDamping) || candidate.angularDamping < 0) {
            error = "Invalid body authoring properties";
            return false;
        }
        if (candidate.shapeSource == PhysicsShapeSource::Inline && candidate.shape.type >= ShapeType::END) {
            error = "Invalid inline physics shape type";
            return false;
        }
        error.clear();
        return true;
    }

    void RegisterPhysicsMetadata(SerializationContext *context)
    {
        RegisterPhysicsAssets();

        context->Register<PhysicsShapeSource>("PhysicsShapeSource")
            .EnumRange(PhysicsShapeSource::Inline, PhysicsShapeSource::END)
            .Enum(PhysicsShapeSource::Inline, "Inline")
            .Enum(PhysicsShapeSource::Asset, "Asset");
        context->Register<BodyKind>("PhysicsBodyKind")
            .EnumRange(BodyKind::Static, BodyKind::Count)
            .Enum(BodyKind::Static, "Static")
            .Enum(BodyKind::Dynamic, "Dynamic")
            .Enum(BodyKind::Kinematic, "Kinematic");

        context->Register<ShapeType>("PhysicsShapeType")
            .EnumRange(ShapeType::Box, ShapeType::END)
            .Enum(ShapeType::Box, "Box")
            .Enum(ShapeType::Sphere, "Sphere")
            .Enum(ShapeType::Capsule, "Capsule")
            .Enum(ShapeType::HeightField, "HeightField")
            .Enum(ShapeType::TriangleMesh, "TriangleMesh")
            .Enum(ShapeType::ConvexHull, "ConvexHull")
            .Enum(ShapeType::Compound, "Compound");

        context->Register<CollisionFilter>("PhysicsCollisionFilter")
            .Member<&CollisionFilter::group>("group")
            .Member<&CollisionFilter::mask>("mask");

        context->Register<ShapeDesc>("PhysicsShapeDesc")
            .Member<&ShapeDesc::type>("type")
            .Member<&ShapeDesc::pivot>("pivot")
            .Member<&ShapeDesc::rotation>("rotation")
            .Member<&ShapeDesc::halfExt>("halfExt")
            .Member<&ShapeDesc::radius>("radius")
            .Member<&ShapeDesc::height>("height")
            .Member<&ShapeDesc::cols>("cols")
            .Member<&ShapeDesc::rows>("rows")
            .Member<&ShapeDesc::scaleX>("scaleX")
            .Member<&ShapeDesc::scaleZ>("scaleZ")
            .Member<&ShapeDesc::heightScale>("heightScale")
            .Member<&ShapeDesc::heightOffset>("heightOffset")
            .Member<&ShapeDesc::minHeight>("minHeight")
            .Member<&ShapeDesc::maxHeight>("maxHeight")
            .Member<&ShapeDesc::upAxis>("upAxis")
            .Member<&ShapeDesc::mesh>("mesh")
            .Member<&ShapeDesc::samples>("samples")
            .Member<&ShapeDesc::points>("points")
            .Member<&ShapeDesc::children>("children");

        context->Register<PhysicsBodyData>("PhysicsBodyData")
            .Member<&PhysicsBodyData::shapeSource>("shapeSource")
            .Member<&PhysicsBodyData::collisionAsset>("collisionAsset")
            .Member<&PhysicsBodyData::materialAsset>("materialAsset")
            .Member<&PhysicsBodyData::linearDamping>("linearDamping")
            .Member<&PhysicsBodyData::angularDamping>("angularDamping")
            .Member<&PhysicsBodyData::mass>("mass")
            .Member<&PhysicsBodyData::kind>("kind")
            .Member<&PhysicsBodyData::enableCCD>("enableCCD")
            .Member<&PhysicsBodyData::gravityEnabled>("gravityEnabled")
            .Member<&PhysicsBodyData::allowSleep>("allowSleep")
            .Member<&PhysicsBodyData::isTrigger>("isTrigger")
            .Member<&PhysicsBodyData::shape>("shape")
            .Member<&PhysicsBodyData::filter>("filter");

        const bool bodySchemaRegistered =
            ComponentFactory::Get()->RegisterPersistentDataType<PhysicsBodyData>(kPhysicsBodyComponentName, &ValidatePhysicsBodyPersistentData);
        SKY_ASSERT(bodySchemaRegistered);
        (void)bodySchemaRegistered;

        PhysicsSubSystemConfig::Reflect(context);

        const bool schemaRegistered = WorldSubSystemRegistry::Get().RegisterPersistentSchema<PhysicsSubSystemConfig>(
            Name(PHYSICS_SYSTEM_NAME.data()),
            [](const PhysicsSubSystemConfig &config, std::string &error) {
                PhysicsWorldDesc  desc;
                PhysicsStepConfig step;
                const auto        status = config.MakeSettings(desc, step);
                error                    = status.message;
                return static_cast<bool>(status);
            },
            true);
        if (!schemaRegistered) {
            LOG_E("Jolt", "Physics persistent schema registration failed");
        }
    }

} // namespace sky::phy
