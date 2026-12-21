//
// Created by Zach Lee on 2021/11/13.
//

#pragma once

#include <core/event/Event.h>
#include <core/math/Transform.h>
#include <framework/interface/ITransformEvent.h>
#include <framework/world/Component.h>

#include <memory>
#include <span>
#include <string>

namespace sky {

    class TransformComponent;

    struct TransformUpdate {
        TransformComponent *target = nullptr;
        Transform           local;
    };

    class PreparedTransformUpdates {
    public:
        PreparedTransformUpdates()                                                = default;
        PreparedTransformUpdates(PreparedTransformUpdates &&) noexcept            = default;
        PreparedTransformUpdates &operator=(PreparedTransformUpdates &&) noexcept = default;
        PreparedTransformUpdates(const PreparedTransformUpdates &)                = delete;
        PreparedTransformUpdates &operator=(const PreparedTransformUpdates &)     = delete;

        static bool Prepare(std::span<const TransformUpdate> updates, PreparedTransformUpdates &out, std::string &error);
        bool        Check(std::string &error) const;
        // Check, source acceptance and Commit run consecutively on the owner without callbacks or hierarchy mutation.
        void Commit();
        // The caller publishes source/CPU/history before notification; callbacks may remove subsequent targets.
        void Notify();

    private:
        struct Impl;
        std::shared_ptr<Impl> impl;
    };

    struct TransformData {
        Transform local;
        Transform global;
        Uuid      parent;
    };

    class TransformComponent : public ComponentAdaptor<TransformData> {
    public:
        TransformComponent() = default;
        ~TransformComponent() override;

        static void Reflect(SerializationContext *context);

        COMPONENT_RUNTIME_INFO(TransformComponent)

        void                SetParent(TransformComponent *parent);
        void                SetParentPreserveLocal(TransformComponent *parent);
        TransformComponent *GetParent() const
        {
            return parent;
        }
        void OnTransformChanged();

        // Pure read-only accessors (no internal mutation): safe for concurrent multi-threaded reads
        // outside writes or after World::FlushDirtyTransforms(). GetWorldMatrix() preserves exact
        // affine shear under non-uniform parent scale; GetWorldTransform() is a TRS approximation.
        const Matrix4   &GetWorldMatrix() const noexcept;
        const Transform &GetWorldTransform() const noexcept;

        bool     IsWorldDirty() const noexcept
        {
            return worldDirty;
        }
        bool     HasShearedWorldMatrix() const noexcept
        {
            return worldMatrixSheared;
        }
        uint64_t GetRecomputeCount() const noexcept
        {
            return recomputeCount;
        }

        void SetWorldTransform(const Transform &trans);
        void SetWorldTranslation(const Vector3 &translation);
        void SetWorldRotation(const Quaternion &rotation);
        void SetWorldScale(const Vector3 &scale);

        void SetLocalTransform(const Transform &trans);
        void SetLocalTranslation(const Vector3 &translation);
        void SetLocalRotationEuler(const Vector3 &euler);
        void SetLocalRotation(const Quaternion &rotation);
        void SetLocalScale(const Vector3 &scale);

        const Transform &GetLocalTransform() const
        {
            return data.local;
        }

        Vector3           GetLocalRotationEuler() const;
        const Quaternion &GetLocalRotation() const;
        const Vector3    &GetLocalTranslation() const;
        const Vector3    &GetLocalScale() const;

    private:
        friend class PreparedTransformUpdates;
        friend class World;

        struct PendingNotification {
            World    *world         = nullptr;
            Actor    *detachedActor = nullptr;
            Uuid      actorId;
            Uuid      actorIncarnation;
            Uuid      componentIncarnation;
            Transform global;
            Transform local;
        };

        bool   LinkParent(TransformComponent *newParent);
        bool   HasAncestor(const TransformComponent *target) const;
        World *GetAttachedWorld() const noexcept;

        void UpdateLocal();
        void UpdateGlobal();
        void ComputeWorldValues();
        void ResolveChainForWrite();
        void ResolveSelfOnly(bool preservePendingNotify);
        void MarkSubtreeDirty(bool notify);
        void UpdateSubtreeImmediate(bool notify);
        void HandleLocalMutation(bool notify);
        void CollectSubtreeResolveAndNotify(std::vector<PendingNotification> &notifications, bool forceResolve, bool forceNotify);
        void UnregisterFromDirtyQueue(bool enqueueDirtyChildren);

        static void DispatchNotifications(const std::vector<PendingNotification> &notifications);

        void OnDetachFromWorld() override;
        void OnSerialized() override;

        TransformComponent               *parent = nullptr;
        std::vector<TransformComponent *> children;
        Matrix4                           worldMatrix        = Matrix4::Identity();
        World                            *dirtyWorld         = nullptr;
        size_t                            dirtyQueueIdx      = 0u;
        uint64_t                          recomputeCount     = 0u;
        bool                              worldMatrixSheared = false;
        bool                              worldDirty         = false;
        bool                              notifyPending      = false;
        bool                              inDirtyQueue       = false;
    };

} // namespace sky
