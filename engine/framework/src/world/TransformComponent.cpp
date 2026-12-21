//
// Created by Zach Lee on 2021/11/13.
//

#include <framework/world/TransformComponent.h>

#include <core/logger/Logger.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/World.h>

#include <algorithm>
#include <cmath>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace sky {

    static const char *TAG = "TransformComponent";

    namespace {
        bool FiniteTransform(const Transform &value)
        {
            for (uint32_t i = 0; i < 3; ++i)
                if (!std::isfinite(value.translation[i]) || !std::isfinite(value.scale[i]))
                    return false;
            for (const auto component : value.rotation.v)
                if (!std::isfinite(component))
                    return false;
            return true;
        }

        bool EqualTransform(const Transform &a, const Transform &b)
        {
            for (uint32_t i = 0; i < 3; ++i)
                if (a.translation[i] != b.translation[i] || a.scale[i] != b.scale[i])
                    return false;
            for (uint32_t i = 0; i < 4; ++i)
                if (a.rotation.v[i] != b.rotation.v[i])
                    return false;
            return true;
        }
    } // namespace

    struct PreparedTransformUpdates::Impl {
        struct Entry {
            Uuid                actor, actorIncarnation, componentIncarnation, parent;
            Transform           beforeLocal, beforeGlobal, afterLocal, afterGlobal;
            Matrix4             afterWorldMatrix = Matrix4::Identity();
            std::vector<Uuid>   children;
            TransformComponent *checkedTarget = nullptr;
            bool                apply         = false;
            bool                afterSheared  = false;
        };
        WorldPtr           world;
        Uuid               worldId;
        std::thread::id    owner = std::this_thread::get_id();
        std::vector<Entry> entries;
        bool               checked = false, committed = false, notified = false;
    };

    bool PreparedTransformUpdates::Prepare(std::span<const TransformUpdate> updates, PreparedTransformUpdates &out, std::string &error)
    {
        const auto fail = [&](const char *message) {
            error = message;
            return false;
        };
        if (updates.empty() || updates.size() > 65536)
            return fail("Transform batch must contain between 1 and 65536 targets");
        auto                                                state = std::make_shared<Impl>();
        std::unordered_map<TransformComponent *, Transform> requested;
        std::unordered_map<TransformComponent *, size_t>    indices;
        std::vector<TransformComponent *>                   affected;
        const auto                                          append = [&](TransformComponent *component) -> bool {
            auto *actor = component ? component->GetActor() : nullptr;
            if (!actor || !actor->GetWorld() || actor->GetWorld()->GetActorByUuid(actor->GetUuid()) != actor ||
                actor->GetComponent<TransformComponent>() != component)
                return false;
            if (!state->world) {
                state->world   = actor->GetWorld();
                state->worldId = state->world->GetRuntimeId();
            }
            if (actor->GetWorld() != state->world.Get() || component->worldDirty || !FiniteTransform(component->data.local) ||
                !FiniteTransform(component->data.global))
                return false;
            if (indices.contains(component))
                return true;
            if (state->entries.size() >= 65536)
                return false;
            Impl::Entry entry;
            entry.actor                = actor->GetUuid();
            entry.actorIncarnation     = actor->GetIncarnation();
            entry.componentIncarnation = component->GetIncarnation();
            if (component->parent) {
                const auto *parentActor = component->parent->GetActor();
                if (!parentActor)
                    return false;
                entry.parent = parentActor->GetUuid();
            }
            entry.beforeLocal = entry.afterLocal = component->data.local;
            entry.beforeGlobal = entry.afterGlobal = component->data.global;
            entry.afterWorldMatrix                 = component->worldMatrix;
            entry.afterSheared                     = component->worldMatrixSheared;
            indices.emplace(component, state->entries.size());
            state->entries.push_back(std::move(entry));
            return true;
        };
        for (const auto &update : updates) {
            if (!update.target || !FiniteTransform(update.local) || !requested.emplace(update.target, update.local).second)
                return fail("Transform batch contains invalid or duplicate targets");
            std::unordered_set<TransformComponent *> ancestors;
            for (auto *node = update.target; node; node = node->parent)
                if (!ancestors.insert(node).second || !append(node))
                    return fail("Transform batch has invalid ownership, hierarchy or capacity");
            affected.push_back(update.target);
        }
        std::unordered_set<TransformComponent *> visited;
        for (size_t i = 0; i < affected.size(); ++i) {
            auto *component = affected[i];
            if (!visited.insert(component).second)
                continue;
            if (!append(component))
                return fail("Transform descendant ownership or capacity is invalid");
            const auto index            = indices.at(component);
            state->entries[index].apply = true;
            if (const auto value = requested.find(component); value != requested.end())
                state->entries[index].afterLocal = value->second;
            for (auto *child : component->children) {
                if (!child || child->parent != component || !append(child))
                    return fail("Transform descendant hierarchy is inconsistent");
                state->entries[index].children.push_back(child->GetActor()->GetUuid());
                affected.push_back(child);
            }
        }
        std::unordered_map<Uuid, size_t> actors;
        std::vector<std::vector<size_t>> children(state->entries.size());
        std::vector<size_t>              order;
        for (size_t i = 0; i < state->entries.size(); ++i)
            if (!actors.emplace(state->entries[i].actor, i).second)
                return fail("Transform batch actor identity is duplicated");
        for (size_t i = 0; i < state->entries.size(); ++i) {
            const auto parent = state->entries[i].parent;
            if (!parent)
                order.push_back(i);
            else if (const auto found = actors.find(parent); found != actors.end())
                children[found->second].push_back(i);
            else
                return fail("Transform batch ancestor is unavailable");
        }
        for (size_t i = 0; i < order.size(); ++i) {
            const auto index = order[i];
            auto      &entry = state->entries[index];
            if (entry.apply) {
                if (entry.parent) {
                    const auto &parentEntry = state->entries[actors.at(entry.parent)];
                    entry.afterGlobal       = parentEntry.afterGlobal * entry.afterLocal;
                    entry.afterWorldMatrix  = parentEntry.afterWorldMatrix * entry.afterLocal.ToMatrix();
                    entry.afterSheared      = parentEntry.afterSheared || Transform::WouldShear(parentEntry.afterGlobal, entry.afterLocal);
                } else {
                    entry.afterGlobal      = entry.afterLocal;
                    entry.afterWorldMatrix = entry.afterLocal.ToMatrix();
                    entry.afterSheared     = false;
                }
                if (!FiniteTransform(entry.afterGlobal))
                    return fail("Transform batch produces a non-finite world transform");
            }
            order.insert(order.end(), children[index].begin(), children[index].end());
        }
        if (order.size() != state->entries.size())
            return fail("Transform batch hierarchy contains a cycle");
        PreparedTransformUpdates candidate;
        candidate.impl = std::move(state);
        if (!candidate.Check(error))
            return false;
        out = std::move(candidate);
        error.clear();
        return true;
    }

    bool PreparedTransformUpdates::Check(std::string &error) const
    {
        const auto state = impl;
        if (!state || state->owner != std::this_thread::get_id() || state->committed || !state->world ||
            state->world->GetRuntimeId() != state->worldId) {
            error = "Transform batch owner or state is invalid";
            return false;
        }
        state->checked = false;
        for (auto &entry : state->entries) {
            auto       *actor     = state->world->GetActorByUuid(entry.actor);
            auto       *component = actor && actor->GetIncarnation() == entry.actorIncarnation ? actor->GetComponent<TransformComponent>() : nullptr;
            const auto *parentActor = component && component->parent ? component->parent->GetActor() : nullptr;
            if (!component || component->GetIncarnation() != entry.componentIncarnation || component->worldDirty || (component->parent && !parentActor) ||
                (parentActor ? parentActor->GetUuid() : Uuid{}) != entry.parent || !EqualTransform(component->data.local, entry.beforeLocal) ||
                !EqualTransform(component->data.global, entry.beforeGlobal)) {
                error = "Transform batch target, hierarchy or baseline changed";
                return false;
            }
            if (entry.apply) {
                if (entry.children.size() != component->children.size()) {
                    error = "Transform batch descendants changed";
                    return false;
                }
                for (size_t i = 0; i < entry.children.size(); ++i) {
                    auto *child = component->children[i];
                    if (!child || child->parent != component || !child->GetActor() || child->GetActor()->GetUuid() != entry.children[i]) {
                        error = "Transform batch descendants changed";
                        return false;
                    }
                }
            }
            entry.checkedTarget = component;
        }
        state->checked = true;
        error.clear();
        return true;
    }

    void PreparedTransformUpdates::Commit()
    {
        const auto state = impl;
        SKY_ASSERT(state && state->owner == std::this_thread::get_id() && state->checked && !state->committed)
        for (const auto &entry : state->entries) {
            if (entry.apply) {
                auto *target        = entry.checkedTarget;
                target->data.local  = entry.afterLocal;
                target->data.global = entry.afterGlobal;
                target->worldMatrix = entry.afterWorldMatrix;
                if (entry.afterSheared && !target->worldMatrixSheared) {
                    const auto *actor     = target->GetActor();
                    const char *actorName = (actor != nullptr && !actor->GetName().empty()) ? actor->GetName().c_str() : "<unnamed>";
                    LOG_W(TAG,
                          "Actor '%s' inherits non-uniform parent scale under rotation; GetWorldMatrix() preserves exact affine shear while "
                          "GetWorldTransform() remains a TRS approximation.",
                          actorName);
                }
                target->worldMatrixSheared = entry.afterSheared;
                target->worldDirty         = false;
                target->notifyPending      = false;
                ++target->recomputeCount;
                if (state->world) {
                    ++state->world->transformRecomputeCount;
                }
            }
        }
        state->committed = true;
        state->checked   = false;
    }

    void PreparedTransformUpdates::Notify()
    {
        const auto state = impl;
        SKY_ASSERT(state && state->owner == std::this_thread::get_id() && state->committed && !state->notified)
        state->notified = true;
        for (const auto &entry : state->entries) {
            if (!entry.apply)
                continue;
            auto *actor     = state->world->GetActorByUuid(entry.actor);
            auto *component = actor && actor->GetIncarnation() == entry.actorIncarnation ? actor->GetComponent<TransformComponent>() : nullptr;
            if (!component || component->GetIncarnation() != entry.componentIncarnation || !EqualTransform(component->data.local, entry.afterLocal) ||
                !EqualTransform(component->data.global, entry.afterGlobal))
                continue;
            const auto global = entry.afterGlobal;
            const auto local  = entry.afterLocal;
            TransformEvent::BroadCast(actor, &ITransformEvent::OnTransformChanged, global, local);
        }
    }

    void TransformComponent::Reflect(SerializationContext *context)
    {
        context->Register<TransformData>("TransformData").Member<&TransformData::local>("data").Member<&TransformData::parent>("parent");

        REGISTER_BEGIN(TransformComponent, context)
        REGISTER_MEMBER(translation, SetLocalTranslation, GetLocalTranslation)
        SET_REPLICATED()
        REGISTER_MEMBER(rotation, SetLocalRotationEuler, GetLocalRotationEuler)
        SET_REPLICATED()
        REGISTER_MEMBER(scale, SetLocalScale, GetLocalScale)
        SET_REPLICATED();

        ComponentFactory::Get()->RegisterComponent<TransformComponent>(*context, "Base");
        const bool references = ComponentFactory::Get()->RegisterPersistentDataType(
            TypeInfo<TransformComponent>::RegisteredId(), TypeInfoObj<TransformData>::Get()->RtInfo(),
            [](const void *, std::vector<ComponentAssetReference> &, std::string &) { return true; });
        SKY_ASSERT(references)
    }

    TransformComponent::~TransformComponent()
    {
        UnregisterFromDirtyQueue(/*enqueueDirtyChildren=*/true);

        if (parent != nullptr) {
            auto &siblings = parent->children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), this), siblings.end());
            parent = nullptr;
        }

        // Reparent children to the root before this component dies, so they neither keep a dangling
        // parent pointer nor a stale serialized parent id.
        auto childCopy = children;
        children.clear();
        for (auto *child : childCopy) {
            if (child != nullptr) {
                child->LinkParent(nullptr);
                child->HandleLocalMutation(/*notify=*/false);
            }
        }
    }

    const Matrix4 &TransformComponent::GetWorldMatrix() const noexcept
    {
        return worldMatrix;
    }

    const Transform &TransformComponent::GetWorldTransform() const noexcept
    {
        return data.global;
    }

    World *TransformComponent::GetAttachedWorld() const noexcept
    {
        return actor != nullptr ? actor->GetWorld() : nullptr;
    }

    bool TransformComponent::HasAncestor(const TransformComponent *target) const
    {
        for (auto *node = parent; node != nullptr; node = node->parent) {
            if (node == target) {
                return true;
            }
        }
        return false;
    }

    bool TransformComponent::LinkParent(TransformComponent *newParent)
    {
        if (newParent == parent || newParent == this) {
            return false;
        }
        // Reject links that would create a cycle (newParent is already a descendant of this).
        if (newParent != nullptr && newParent->HasAncestor(this)) {
            return false;
        }

        if (parent != nullptr) {
            auto &siblings = parent->children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), this), siblings.end());
        }

        parent      = newParent;
        data.parent = (newParent != nullptr && newParent->actor != nullptr) ? newParent->actor->GetUuid() : Uuid::GetEmpty();

        if (newParent != nullptr) {
            newParent->children.emplace_back(this);
        }
        return true;
    }

    void TransformComponent::SetParent(TransformComponent *newParent)
    {
        if (newParent == parent || newParent == this) {
            return;
        }
        if (newParent != nullptr && newParent->HasAncestor(this)) {
            return;
        }
        // Resolve pending batch writes before deriving local from world.
        ResolveChainForWrite();
        if (newParent != nullptr) {
            newParent->ResolveChainForWrite();
        }
        if (LinkParent(newParent)) {
            UpdateLocal();
            HandleLocalMutation(/*notify=*/false);
        }
    }

    void TransformComponent::SetParentPreserveLocal(TransformComponent *newParent)
    {
        // Preserve the authored/serialized local transform and derive the world transform.
        if (LinkParent(newParent)) {
            HandleLocalMutation(/*notify=*/true);
        }
    }

    void TransformComponent::ComputeWorldValues()
    {
        bool nextSheared = false;
        if (parent != nullptr) {
            data.global = parent->data.global * data.local;
            worldMatrix = parent->worldMatrix * data.local.ToMatrix();
            nextSheared = parent->worldMatrixSheared || Transform::WouldShear(parent->data.global, data.local);
        } else {
            data.global = data.local;
            worldMatrix = data.local.ToMatrix();
            nextSheared = false;
        }

        if (nextSheared && !worldMatrixSheared) {
            const char *actorName = (actor != nullptr && !actor->GetName().empty()) ? actor->GetName().c_str() : "<unnamed>";
            LOG_W(TAG,
                  "Actor '%s' inherits non-uniform parent scale under rotation; GetWorldMatrix() preserves exact affine shear while "
                  "GetWorldTransform() remains a TRS approximation.",
                  actorName);
        }
        worldMatrixSheared = nextSheared;
        ++recomputeCount;
        if (auto *world = GetAttachedWorld(); world != nullptr) {
            ++world->transformRecomputeCount;
        }
    }

    void TransformComponent::ResolveSelfOnly(bool preservePendingNotify)
    {
        ComputeWorldValues();
        worldDirty = false;

        if (auto *world = GetAttachedWorld(); world != nullptr && !world->IsTearingDown()) {
            // Preserve the dirty-queue root invariant once this ancestor becomes clean.
            for (auto *child : children) {
                if (child != nullptr && child->worldDirty && child->GetAttachedWorld() == world) {
                    world->EnqueueDirtyTransform(child);
                }
            }
            if (preservePendingNotify && notifyPending) {
                world->EnqueueDirtyTransform(this);
            }
        }
    }

    void TransformComponent::ResolveChainForWrite()
    {
        if (!worldDirty) {
            return;
        }
        std::vector<TransformComponent *> chain;
        for (auto *node = this; node != nullptr && node->worldDirty; node = node->parent) {
            chain.push_back(node);
        }
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            (*it)->ResolveSelfOnly(/*preservePendingNotify=*/true);
        }
    }

    void TransformComponent::MarkSubtreeDirty(bool notify)
    {
        if (auto *world = GetAttachedWorld(); world != nullptr) {
            world->EnqueueDirtyTransform(this);
        }

        const bool alreadyCovered = worldDirty && (!notify || notifyPending);
        if (alreadyCovered) {
            return;
        }

        worldDirty = true;
        if (notify) {
            notifyPending = true;
        }
        if (children.empty()) {
            return;
        }

        // Inline stack avoids heap allocation for typical hierarchy fan-out while preventing recursion overflow.
        constexpr size_t    kInlineCap = 64u;
        TransformComponent *inlineStack[kInlineCap];
        size_t              inlineCount = 0u;
        std::vector<TransformComponent *> overflowStack;

        const auto pushNode = [&](TransformComponent *node) {
            if (node == nullptr) {
                return;
            }
            if (inlineCount < kInlineCap) {
                inlineStack[inlineCount++] = node;
            } else {
                overflowStack.push_back(node);
            }
        };

        for (auto *child : children) {
            pushNode(child);
        }

        while (inlineCount > 0u || !overflowStack.empty()) {
            TransformComponent *node = nullptr;
            if (!overflowStack.empty()) {
                node = overflowStack.back();
                overflowStack.pop_back();
            } else {
                node = inlineStack[--inlineCount];
            }
            const bool nodeCovered = node->worldDirty && (!notify || node->notifyPending);
            if (nodeCovered) {
                continue;
            }
            node->worldDirty = true;
            if (notify) {
                node->notifyPending = true;
            }
            for (auto *child : node->children) {
                pushNode(child);
            }
        }
    }

    void TransformComponent::CollectSubtreeResolveAndNotify(std::vector<PendingNotification> &notifications, bool forceResolve, bool forceNotify)
    {
        if (!forceResolve && !worldDirty && !forceNotify && !notifyPending) {
            return;
        }

        const bool resolved = forceResolve || worldDirty;
        if (resolved) {
            ComputeWorldValues();
            worldDirty = false;
        }
        const bool shouldNotify = forceNotify || notifyPending;
        notifyPending           = false;

        if (inDirtyQueue && dirtyWorld != nullptr) {
            dirtyWorld->UnregisterDirtyTransform(this);
        }

        if (shouldNotify && actor != nullptr) {
            PendingNotification entry;
            entry.world                = GetAttachedWorld();
            entry.detachedActor        = entry.world == nullptr ? actor : nullptr;
            entry.actorId              = actor->GetUuid();
            entry.actorIncarnation     = actor->GetIncarnation();
            entry.componentIncarnation = GetIncarnation();
            entry.global               = data.global;
            entry.local                = data.local;
            notifications.push_back(entry);
        }

        for (auto *child : children) {
            if (child != nullptr && (resolved || child->worldDirty || child->notifyPending)) {
                child->CollectSubtreeResolveAndNotify(notifications, resolved, forceNotify);
            }
        }
    }

    void TransformComponent::DispatchNotifications(const std::vector<PendingNotification> &notifications)
    {
        for (const auto &entry : notifications) {
            if (entry.world != nullptr) {
                auto *liveActor = entry.world->GetActorByUuid(entry.actorId);
                auto *liveComp  = (liveActor != nullptr && liveActor->GetIncarnation() == entry.actorIncarnation)
                                      ? liveActor->GetComponent<TransformComponent>()
                                      : nullptr;
                if (liveComp == nullptr || liveComp->GetIncarnation() != entry.componentIncarnation) {
                    continue;
                }
                const auto global = liveComp->data.global;
                const auto local  = liveComp->data.local;
                TransformEvent::BroadCast(liveActor, &ITransformEvent::OnTransformChanged, global, local);
            } else if (entry.detachedActor != nullptr) {
                TransformEvent::BroadCast(entry.detachedActor, &ITransformEvent::OnTransformChanged, entry.global, entry.local);
            }
        }
    }

    void TransformComponent::UpdateSubtreeImmediate(bool notify)
    {
        if (children.empty()) {
            if (inDirtyQueue && dirtyWorld != nullptr) {
                dirtyWorld->UnregisterDirtyTransform(this);
            }
            ComputeWorldValues();
            worldDirty          = false;
            const bool fireEvt  = notify || notifyPending;
            notifyPending       = false;
            if (fireEvt && actor != nullptr) {
                const auto global = data.global;
                const auto local  = data.local;
                TransformEvent::BroadCast(actor, &ITransformEvent::OnTransformChanged, global, local);
            }
            return;
        }

        std::vector<PendingNotification> notifications;
        CollectSubtreeResolveAndNotify(notifications, /*forceResolve=*/true, notify);
        DispatchNotifications(notifications);
    }

    void TransformComponent::HandleLocalMutation(bool notify)
    {
        if (auto *world = GetAttachedWorld(); world != nullptr && world->IsTransformBatchActive()) {
            MarkSubtreeDirty(notify);
            return;
        }
        UpdateSubtreeImmediate(notify);
    }

    void TransformComponent::UnregisterFromDirtyQueue(bool enqueueDirtyChildren)
    {
        auto *ownerWorld = dirtyWorld;
        if (ownerWorld != nullptr) {
            if (enqueueDirtyChildren && worldDirty && !ownerWorld->IsTearingDown()) {
                for (auto *child : children) {
                    if (child != nullptr && child->worldDirty && child->GetAttachedWorld() == ownerWorld) {
                        ownerWorld->EnqueueDirtyTransform(child);
                    }
                }
            }
            ownerWorld->UnregisterDirtyTransform(this);
        }
    }

    void TransformComponent::OnDetachFromWorld()
    {
        notifyPending = false;
        auto *world   = GetAttachedWorld();
        if (world != nullptr && world->IsTearingDown()) {
            worldDirty = false;
            UnregisterFromDirtyQueue(/*enqueueDirtyChildren=*/false);
            return;
        }
        if (worldDirty) {
            if (parent != nullptr) {
                parent->ResolveChainForWrite();
            }
            ComputeWorldValues();
            worldDirty = false;
        }
        if (world != nullptr) {
            for (auto *child : children) {
                if (child != nullptr && child->worldDirty && child->GetAttachedWorld() == world) {
                    world->EnqueueDirtyTransform(child);
                }
            }
        }
        UnregisterFromDirtyQueue(/*enqueueDirtyChildren=*/false);
    }

    void TransformComponent::OnTransformChanged()
    {
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetWorldTransform(const Transform &trans)
    {
        if (parent != nullptr) {
            parent->ResolveChainForWrite();
        }
        data.global = trans;
        UpdateLocal();
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetWorldTranslation(const Vector3 &translation)
    {
        ResolveChainForWrite();
        data.global.translation = translation;
        UpdateLocal();
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetWorldRotation(const Quaternion &rotation)
    {
        ResolveChainForWrite();
        data.global.rotation = rotation;
        UpdateLocal();
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetWorldScale(const Vector3 &scale)
    {
        ResolveChainForWrite();
        data.global.scale = scale;
        UpdateLocal();
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetLocalTransform(const Transform &trans)
    {
        data.local = trans;
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetLocalTranslation(const Vector3 &translation)
    {
        data.local.translation = translation;
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetLocalRotationEuler(const Vector3 &euler)
    {
        data.local.rotation.FromEulerYZX(euler);
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetLocalRotation(const Quaternion &rotation)
    {
        data.local.rotation = rotation;
        HandleLocalMutation(/*notify=*/true);
    }

    void TransformComponent::SetLocalScale(const Vector3 &scale)
    {
        data.local.scale = scale;
        HandleLocalMutation(/*notify=*/true);
    }

    Vector3 TransformComponent::GetLocalRotationEuler() const
    {
        return data.local.rotation.ToEulerYZX();
    }

    const Quaternion &TransformComponent::GetLocalRotation() const
    {
        return data.local.rotation;
    }
    const Vector3 &TransformComponent::GetLocalTranslation() const
    {
        return data.local.translation;
    }
    const Vector3 &TransformComponent::GetLocalScale() const
    {
        return data.local.scale;
    }

    void TransformComponent::UpdateLocal()
    {
        data.local = parent != nullptr ? parent->data.global.GetInverse() * data.global : data.global;
    }

    void TransformComponent::UpdateGlobal()
    {
        ComputeWorldValues();
    }

    void TransformComponent::OnSerialized()
    {
        HandleLocalMutation(/*notify=*/false);
    }
} // namespace sky
