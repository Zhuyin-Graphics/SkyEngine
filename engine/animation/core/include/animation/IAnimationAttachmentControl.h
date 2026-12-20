//
// Created on 2026/12/19.
//

#pragma once

#include <animation/core/AnimationStatus.h>
#include <animation/core/AnimationTypes.h>
#include <core/math/Transform.h>
#include <core/util/Uuid.h>

#include <string>
#include <string_view>
#include <vector>

namespace sky {

    class World;

    struct AnimationAttachmentSummary {
        Uuid                            attachedActor;
        Uuid                            targetActor;
        std::string                     slotName;
        animation::AttachmentTargetKind targetKind = animation::AttachmentTargetKind::Socket;
        std::string                     targetName;
        Transform                       localOffset;
        bool                            enabled    = true;
        bool                            blending   = false;
    };

    // Runtime socket/bone attachment control for equipping, switching slots, blending, and detaching actors.
    class IAnimationAttachmentControl {
    public:
        virtual ~IAnimationAttachmentControl() = default;

        virtual AnimationStatus Attach(World                          *world,
                                       const Uuid                     &attachedActor,
                                       const Uuid                     &targetActor,
                                       animation::AttachmentTargetKind targetKind,
                                       std::string_view                targetName,
                                       const Transform                &localOffset   = Transform::GetIdentity(),
                                       float                           blendDuration = 0.f,
                                       std::string_view                slotName      = {}) = 0;

        virtual AnimationStatus SwitchTarget(World                          *world,
                                             const Uuid                     &attachedActor,
                                             animation::AttachmentTargetKind targetKind,
                                             std::string_view                targetName,
                                             const Transform                *newLocalOffset = nullptr,
                                             float                           blendDuration  = 0.f) = 0;

        virtual AnimationStatus SwitchSlot(World                          *world,
                                           const Uuid                     &targetActor,
                                           std::string_view                slotName,
                                           animation::AttachmentTargetKind targetKind,
                                           std::string_view                targetName,
                                           const Transform                *newLocalOffset = nullptr,
                                           float                           blendDuration  = 0.f) = 0;

        virtual AnimationStatus Detach(World *world, const Uuid &attachedActor, bool keepWorldTransform = true) = 0;

        virtual std::vector<AnimationAttachmentSummary> FindAttachments(const World *world, const Uuid &targetActor) const = 0;
    };

} // namespace sky
