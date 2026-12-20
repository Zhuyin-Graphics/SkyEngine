#pragma once

#include <animation/assets/AnimationComponentData.h>
#include <animation/core/AnimationMath.h>
#include <animation/core/AnimationStatus.h>
#include <framework/world/Component.h>

#include <cmath>
#include <string>

namespace sky::animation {

    // Drives an actor's TransformComponent from a target actor's Skeleton Socket or Bone each frame.
    class SocketAttachmentComponent final : public ComponentAdaptor<SocketAttachmentComponentData> {
    public:
        SocketAttachmentComponent()           = default;
        ~SocketAttachmentComponent() override = default;

        static void Reflect(SerializationContext *context);
        COMPONENT_RUNTIME_INFO(SocketAttachmentComponent)

        bool            ValidatePersistentData(const void *candidate, std::string &error) const override;
        void            LoadJson(JsonInputArchive &ar) override;
        AnimationStatus TryLoadJson(JsonInputArchive &ar);
        bool            TryAttachToWorld(std::string &error) override;
        void            OnAttachToWorld() override;
        void            OnDetachFromWorld() override;

        const Uuid &GetAttachmentId() const noexcept { return attachmentId; }

        bool SetConfig(const SocketAttachmentComponentData &next)
        {
            std::string error;
            return ApplyPersistentData(&next, error);
        }

        void SetTargetActor(const Uuid &id)
        {
            data.targetActor = id;
            NotifyDataChanged("targetActor");
        }
        bool SetTargetKind(AttachmentTargetKind kind) noexcept
        {
            if (!IsValidAttachmentTargetKind(static_cast<uint32_t>(kind))) {
                return false;
            }
            data.targetKind = kind;
            NotifyDataChanged("targetKind");
            return true;
        }
        void SetTargetName(std::string name)
        {
            data.targetName = std::move(name);
            NotifyDataChanged("targetName");
        }
        bool SetLocalOffset(const Transform &offset)
        {
            if (!IsFiniteTransform(offset)) {
                return false;
            }
            data.localOffset = offset;
            NotifyDataChanged("localOffset");
            return true;
        }
        bool SetScaleRule(SocketScaleRule rule) noexcept
        {
            if (!IsValidSocketScaleRule(static_cast<uint32_t>(rule))) {
                return false;
            }
            data.scaleRule = rule;
            NotifyDataChanged("scaleRule");
            return true;
        }
        bool SetMissingPolicy(AttachmentMissingPolicy policy) noexcept
        {
            if (!IsValidAttachmentMissingPolicy(static_cast<uint32_t>(policy))) {
                return false;
            }
            data.missingPolicy = policy;
            NotifyDataChanged("missingPolicy");
            return true;
        }
        void SetEnabled(bool v) noexcept
        {
            data.enabled = v;
            NotifyDataChanged("enabled");
        }
        void SetSlotName(std::string slot)
        {
            data.slotName = std::move(slot);
            NotifyDataChanged("slotName");
        }
        void SetFollowPosition(bool v) noexcept
        {
            data.followPosition = v;
            NotifyDataChanged("followPosition");
        }
        void SetFollowRotation(bool v) noexcept
        {
            data.followRotation = v;
            NotifyDataChanged("followRotation");
        }
        bool SetBlendDuration(float seconds) noexcept
        {
            if (!std::isfinite(seconds) || seconds < 0.f) {
                return false;
            }
            data.blendDuration = seconds;
            NotifyDataChanged("blendDuration");
            return true;
        }
        void SetSignalBindings(std::vector<AttachmentSignalBinding> bindings)
        {
            data.signalBindings = std::move(bindings);
            NotifyDataChanged("signalBindings");
        }

        const Uuid                                 &GetTargetActor() const noexcept { return data.targetActor; }
        AttachmentTargetKind                        GetTargetKind() const noexcept { return data.targetKind; }
        const std::string                          &GetTargetName() const noexcept { return data.targetName; }
        const Transform                            &GetLocalOffset() const noexcept { return data.localOffset; }
        SocketScaleRule                             GetScaleRule() const noexcept { return data.scaleRule; }
        AttachmentMissingPolicy                     GetMissingPolicy() const noexcept { return data.missingPolicy; }
        bool                                        IsEnabled() const noexcept { return data.enabled; }
        const std::string                          &GetSlotName() const noexcept { return data.slotName; }
        bool                                        GetFollowPosition() const noexcept { return data.followPosition; }
        bool                                        GetFollowRotation() const noexcept { return data.followRotation; }
        float                                       GetBlendDuration() const noexcept { return data.blendDuration; }
        const std::vector<AttachmentSignalBinding> &GetSignalBindings() const noexcept { return data.signalBindings; }

        // Non-serialized runtime smooth transition state used during socket/target switches.
        void BeginTransitionBlend(const Transform &fromWorld, float duration) noexcept;
        bool IsTransitionBlending() const noexcept { return transitionBlending; }
        bool SampleTransitionBlend(float dt, const Transform &targetWorld, Transform &outWorld) noexcept;
        void ClearTransitionBlend() noexcept { transitionBlending = false; transitionElapsed = 0.f; transitionDuration = 0.f; }

        bool IsHiddenByMissingTarget() const noexcept { return hiddenByMissingTarget; }
        void SetHiddenByMissingTarget(bool hidden) noexcept { hiddenByMissingTarget = hidden; }

        // Last resolution diagnostic published by SocketAttachmentResolver (non-serialized).
        const AnimationStatus &GetLastDiagnostic() const noexcept { return lastDiagnostic; }
        void                   SetLastDiagnostic(AnimationStatus s) { lastDiagnostic = std::move(s); }

    private:
        Uuid            attachmentId;
        AnimationStatus loadStatus;
        AnimationStatus lastDiagnostic;
        Transform       transitionStartWorld;
        float           transitionElapsed     = 0.f;
        float           transitionDuration    = 0.f;
        bool            transitionBlending    = false;
        bool            hiddenByMissingTarget = false;
    };

} // namespace sky::animation
