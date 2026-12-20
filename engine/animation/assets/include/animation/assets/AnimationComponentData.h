#pragma once

#include <animation/IAnimationInstanceControl.h>
#include <animation/core/AnimationTypes.h>
#include <framework/asset/AssetRef.h>
#include <core/math/Transform.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sky {
    class SerializationContext;
}

namespace sky::animation {

    inline constexpr const char *kAnimationComponentName        = "AnimationComponent";
    inline constexpr const char *kSocketAttachmentComponentName = "SocketAttachmentComponent";

    enum class AnimationParamOverrideKind : uint8_t {
        Bool = 0,
        Int,
        Float,
        Vec3,
        END
    };

    constexpr bool IsValidAnimationParamOverrideKind(uint32_t raw) noexcept
    {
        return raw < static_cast<uint32_t>(AnimationParamOverrideKind::END);
    }

    struct AnimationParameterOverride {
        Uuid                       parameter;
        AnimationParamOverrideKind kind         = AnimationParamOverrideKind::Float;
        bool                       booleanValue = false;
        int32_t                    intValue     = 0;
        float                      floatValue   = 0.f;
        Vector3                    vec3Value    = VEC3_ZERO;

        bool operator==(const AnimationParameterOverride &) const = default;
    };

    struct AnimationComponentData {
        std::vector<AnimationParameterOverride> parameters;
        AnimationMode                           mode       = AnimationMode::Clip;
        TaggedAssetRef<"AuroraSkeleton">        skeleton;
        TaggedAssetRef<"AnimationClip">         clip;
        TaggedAssetRef<"AnimationGraph">        graph;
        bool                                    autoplay   = true;
        bool                                    loop       = true;
        float                                   playRate   = 1.f;
        AnimationRootPolicy                     rootPolicy = AnimationRootPolicy::KeepInPose;
        AnimLodTier                             lodTier    = AnimLodTier::Full;

        bool operator==(const AnimationComponentData &) const = default;
    };

    struct AttachmentSignalBinding {
        std::string          signalTag;
        AttachmentTargetKind targetKind          = AttachmentTargetKind::Socket;
        std::string          targetName;
        bool                 overrideLocalOffset = false;
        Transform            localOffset;
        float                blendDuration       = 0.f;
        bool                 detachOnSignal      = false;
        bool                 keepWorldOnDetach   = true;

        bool operator==(const AttachmentSignalBinding &rhs) const noexcept
        {
            return signalTag == rhs.signalTag && targetKind == rhs.targetKind && targetName == rhs.targetName &&
                   overrideLocalOffset == rhs.overrideLocalOffset &&
                   localOffset.translation == rhs.localOffset.translation &&
                   localOffset.scale == rhs.localOffset.scale &&
                   localOffset.rotation.x == rhs.localOffset.rotation.x &&
                   localOffset.rotation.y == rhs.localOffset.rotation.y &&
                   localOffset.rotation.z == rhs.localOffset.rotation.z &&
                   localOffset.rotation.w == rhs.localOffset.rotation.w &&
                   blendDuration == rhs.blendDuration && detachOnSignal == rhs.detachOnSignal &&
                   keepWorldOnDetach == rhs.keepWorldOnDetach;
        }
    };

    struct SocketAttachmentComponentData {
        // Empty UUID resolves dynamically to the actor's parent TransformComponent actor.
        Uuid                                 targetActor;
        AttachmentTargetKind                 targetKind     = AttachmentTargetKind::Socket;
        std::string                          targetName;
        Transform                            localOffset;
        SocketScaleRule                      scaleRule      = SocketScaleRule::InheritBone;
        AttachmentMissingPolicy              missingPolicy  = AttachmentMissingPolicy::KeepLocal;
        bool                                 enabled        = true;
        std::string                          slotName;
        bool                                 followPosition = true;
        bool                                 followRotation = true;
        float                                blendDuration  = 0.f;
        std::vector<AttachmentSignalBinding> signalBindings;

        bool operator==(const SocketAttachmentComponentData &rhs) const noexcept
        {
            return targetActor == rhs.targetActor && targetKind == rhs.targetKind && targetName == rhs.targetName &&
                   localOffset.translation == rhs.localOffset.translation &&
                   localOffset.scale == rhs.localOffset.scale &&
                   localOffset.rotation.x == rhs.localOffset.rotation.x &&
                   localOffset.rotation.y == rhs.localOffset.rotation.y &&
                   localOffset.rotation.z == rhs.localOffset.rotation.z &&
                   localOffset.rotation.w == rhs.localOffset.rotation.w &&
                   scaleRule == rhs.scaleRule && missingPolicy == rhs.missingPolicy && enabled == rhs.enabled &&
                   slotName == rhs.slotName && followPosition == rhs.followPosition &&
                   followRotation == rhs.followRotation && blendDuration == rhs.blendDuration &&
                   signalBindings == rhs.signalBindings;
        }
    };

    struct AnimationWorldConfig {
        bool     parallelEval    = true;
        uint32_t serialThreshold = 4u;
        uint32_t itemsPerChunk   = 4u;

        bool operator==(const AnimationWorldConfig &) const = default;
    };

    bool ValidateAnimationWorldConfig(const AnimationWorldConfig &value, std::string &error);

    void RegisterAnimationComponentData(SerializationContext *context);

} // namespace sky::animation
