//
// Created on 2026/11/15.
//

#include <aurora/editor/AuroraEditorExtension.h>

#include <animation/IAnimationInstanceControl.h>
#include <aurora/adaptor/components/SkeletalMeshComponent.h>
#include <aurora/renderer/ImportedSkinBinding.h>
#include <editor/core/property/PropertyDescriptor.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/interface/Interface.h>
#include <framework/world/Actor.h>
#include <framework/world/World.h>
#include <map>

namespace sky::aurora::editor {
    namespace {
        class SkeletalEditCommand final : public sky::editor::UndoCommand {
        public:
            SkeletalEditCommand(sky::Actor &actor, SkeletalMeshComponent &component, SkeletalMeshComponentData after, bool poseOnly = false)
                : UndoCommand("Edit skeletal binding")
                , world(actor.GetWorld())
                , actor(actor.GetUuid())
                , actorIncarnation(actor.GetIncarnation())
                , expected(component.GetIncarnation())
                , worldRuntime(actor.GetWorld() ? actor.GetWorld()->GetRuntimeId() : Uuid{})
                , before(component.GetData())
                , after(std::move(after))
                , poseOnly(poseOnly)
            {
            }
            void Do() override
            {
                TryDo();
            }
            void Undo() override
            {
                TryUndo();
            }
            bool TryDo() override
            {
                return Apply(after);
            }
            bool TryUndo() override
            {
                return Apply(before);
            }

        private:
            bool Apply(const SkeletalMeshComponentData &value)
            {
                auto *owner     = world && world->GetRuntimeId() == worldRuntime ? world->GetActorByUuid(actor) : nullptr;
                auto *component = owner ? owner->GetComponent<SkeletalMeshComponent>() : nullptr;
                if (!component || owner->GetIncarnation() != actorIncarnation || component->GetIncarnation() != expected)
                    return false;
                if (poseOnly) {
                    auto next = component->GetData();
                    next.pose = value.pose;
                    std::string err;
                    return component->ApplyPersistentData(&next, err, "pose");
                }
                std::string err;
                return component->ApplyPersistentData(&value, err);
            }
            WorldPtr                     world;
            Uuid                         actor, actorIncarnation, expected, worldRuntime;
            SkeletalMeshComponentData    before, after;
            bool                         poseOnly;
        };
    } // namespace

    sky::editor::EditorEditResult
    AuroraEditorExtension::MakePropertyEdit(sky::Actor &actor, const sky::editor::PropertyDescriptor &property, const sky::Any &value)
    {
        using sky::editor::EditorEditState;
        auto       *component = actor.GetComponent<SkeletalMeshComponent>();
        const auto *dataNode  = component && component->GetPersistentDataType()
                                    ? GetTypeNode(component->GetPersistentDataType()->registeredId)
                                    : nullptr;
        const auto *compNode  = component ? GetTypeNode(component->GetTypeId()) : nullptr;
        const bool  matchesData = dataNode && property.IsBoundTo(component->GetPersistentData()) && dataNode->members.contains("mesh") &&
                                  property.GetMember() == &dataNode->members.at("mesh");
        const bool  matchesComp = compNode && property.IsBoundTo(component->GetReflectedObject()) && compNode->members.contains("mesh") &&
                                  property.GetMember() == &compNode->members.at("mesh");
        if (!component || (!matchesData && !matchesComp))
            return {};
        Uuid meshId{};
        if (const auto *refInfo = GetAssetRefInfo(value.Info()); refInfo != nullptr && refInfo->readUuid != nullptr) {
            meshId = refInfo->readUuid(value.Data());
        } else if (const auto *raw = value.GetAsConst<Uuid>()) {
            meshId = *raw;
        } else {
            return {EditorEditState::Error, {}, "Skeletal mesh editing requires a writable mesh asset reference on a live actor"};
        }
        if (!property.CanEdit() || !actor.GetWorld())
            return {EditorEditState::Error, {}, "Skeletal mesh editing requires a writable mesh asset reference on a live actor"};
        auto after = component->GetData();
        after.mesh = TaggedAssetRef<"AuroraMesh">(meshId);
        if (!after.skin && !after.skeleton) {
            Uuid                        source;
            std::map<std::string, Uuid> defaults;
            ImportedSkinBinding         binding;
            auto                       *database = AssetDataBase::Get();
            if (database->GetOwner(meshId, source) && database->GetGeneratedDefaults(source, defaults) &&
                ResolveImportedSkinBinding(meshId, defaults, binding) == ImportedSkinBindingStatus::Ready) {
                after.skin     = TaggedAssetRef<"AuroraSkin">(binding.skin);
                after.skeleton = TaggedAssetRef<"AuroraSkeleton">(binding.skeleton);
            }
        }
        return {EditorEditState::Ready, std::make_unique<SkeletalEditCommand>(actor, *component, std::move(after)), {}};
    }

    sky::editor::EditorEditResult AuroraEditorExtension::PrepareComponentAddition(sky::Actor &actor, sky::ComponentBase &component)
    {
        using sky::editor::EditorEditState;
        auto *control  = Interface<IAnimationInstanceControl>::Get()->GetApi();
        auto *skeletal = control && control->GetComponentType() == component.GetTypeId() ? actor.GetComponent<SkeletalMeshComponent>() : nullptr;
        if (!skeletal)
            return {};
        const auto *type   = GetTypeNode(component.GetTypeId());
        void       *target = component.GetReflectedObject();
        if (!type || !type->members.contains("skeleton")) {
            const auto *dataType = component.GetPersistentDataType();
            type                 = dataType ? GetTypeNode(dataType->registeredId) : nullptr;
            target               = component.GetPersistentData();
        }
        if (component.GetActor() || !actor.GetWorld() || !type || !target || !type->members.contains("skeleton"))
            return {EditorEditState::Error, {}, "Animation authoring requires a detached component with a Skeleton UUID"};
        const auto                     &member = type->members.at("skeleton");
        sky::editor::PropertyDescriptor skeleton(target, &member, "skeleton", "");
        const auto *skelType    = skeleton.GetType();
        const auto *skelRefInfo = GetAssetRefInfo(skelType);
        const bool  isTypedSkel = skelRefInfo != nullptr && skelRefInfo->assetType == "AuroraSkeleton";
        const Any skelValue = isTypedSkel ? Any(TaggedAssetRef<"AuroraSkeleton">(skeletal->GetSkeletonUuid())) : Any(skeletal->GetSkeletonUuid());
        if (!skelType || (!isTypedSkel && skelType->registeredId != TypeInfo<Uuid>::RegisteredId()) || !skeleton.CanEdit() ||
            !skeleton.SetValue(skelValue))
            return {EditorEditState::Error, {}, "Animation authoring component has no writable Skeleton reference"};
        auto after = skeletal->GetData();
        after.pose = SkeletalPoseMode::SameActorAnimation;
        return {EditorEditState::Ready, std::make_unique<SkeletalEditCommand>(actor, *skeletal, std::move(after), true), {}};
    }
} // namespace sky::aurora::editor
