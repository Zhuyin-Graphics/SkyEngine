#pragma once

#include <core/math/Transform.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sky::animation {

    enum class AnimEventKind : uint8_t {
        ClipMarker = 0,
        StateEnter,
        StateExit,
        TransitionStart,
        NotifyState,
        END
    };

    constexpr bool IsValidAnimEventKind(uint32_t raw) noexcept
    {
        return raw < static_cast<uint32_t>(AnimEventKind::END);
    }

    enum class AnimNotifyTargetKind : uint8_t {
        ActorRoot = 0,
        Socket,
        Bone,
        END
    };

    constexpr bool IsValidAnimNotifyTargetKind(uint32_t raw) noexcept
    {
        return raw < static_cast<uint32_t>(AnimNotifyTargetKind::END);
    }

    const char *AnimNotifyTargetKindToString(AnimNotifyTargetKind kind) noexcept;
    bool        ParseAnimNotifyTargetKind(std::string_view text, AnimNotifyTargetKind &out) noexcept;

    enum class AnimEventPhase : uint8_t {
        Instant = 0,
        StateBegin,
        StateTick,
        StateEnd,
        END
    };

    constexpr bool IsValidAnimEventPhase(uint32_t raw) noexcept
    {
        return raw < static_cast<uint32_t>(AnimEventPhase::END);
    }

    const char *AnimEventPhaseToString(AnimEventPhase phase) noexcept;

    enum class AnimEventEndReason : uint8_t {
        Completed = 0,
        Interrupted,
        Reset,
        Detached,
        END
    };

    constexpr bool IsValidAnimEventEndReason(uint32_t raw) noexcept
    {
        return raw < static_cast<uint32_t>(AnimEventEndReason::END);
    }

    // Authored time-keyed instant event marker on an AnimationClip.
    struct AnimEventMarker {
        float                time        = 0.f;
        Name                 name;
        std::string          payloadJson;
        AnimNotifyTargetKind targetKind  = AnimNotifyTargetKind::ActorRoot;
        Name                 targetName;
        Transform            localOffset;
        float                minWeight   = 0.f;
    };

    // Authored duration notify window [startTime, endTime] on an AnimationClip.
    struct AnimNotifyState {
        float                startTime    = 0.f;
        float                endTime      = 0.f;
        Name                 name;
        std::string          payloadJson;
        AnimNotifyTargetKind targetKind   = AnimNotifyTargetKind::ActorRoot;
        Name                 targetName;
        Transform            localOffset;
        bool                 followTarget = true;
        float                minWeight    = 0.f;
    };

    // Runtime fired animation event collected deterministically per instance.
    struct AnimFiredEvent {
        AnimEventKind        kind            = AnimEventKind::ClipMarker;
        Name                 name;
        float                time            = 0.f;
        float                weight          = 1.f;
        Uuid                 sourceId;
        std::string          payloadJson;
        AnimEventPhase       phase           = AnimEventPhase::Instant;
        AnimEventEndReason   endReason       = AnimEventEndReason::Completed;
        Uuid                 stateInstanceId;
        float                duration        = 0.f;
        float                normalizedTime  = 0.f;
        AnimNotifyTargetKind targetKind      = AnimNotifyTargetKind::ActorRoot;
        Name                 targetName;
        Transform            localOffset;
        bool                 followTarget    = false;
        Transform            worldTransform;
    };

    // Reusable per-instance event buffer (cleared each tick, zero reallocation in steady state).
    struct AnimEventQueue {
        std::vector<AnimFiredEvent> events;

        void Clear() noexcept
        {
            events.clear();
        }
        void Push(AnimFiredEvent ev)
        {
            events.push_back(std::move(ev));
        }
        bool Empty() const noexcept
        {
            return events.empty();
        }
    };

    // Collect markers crossed in (prevTime, currTime] handling loop wrap and minWeight filtering.
    void CollectCrossedClipMarkers(const std::vector<AnimEventMarker> &markers,
                                   float                               prevTime,
                                   float                               currTime,
                                   float                               duration,
                                   bool                                loopedWrap,
                                   bool                                includeStartAtZero,
                                   float                               weight,
                                   const Uuid                         &sourceId,
                                   AnimEventQueue                     &outQueue);

    // Tracks active AnimNotifyState lifetimes across ticks to guarantee balanced Begin/Tick/End events.
    class AnimNotifyStateTracker {
    public:
        void BeginFrame() noexcept;

        void CollectFromClip(const std::vector<AnimNotifyState> &states,
                             float                               prevTime,
                             float                               currTime,
                             float                               duration,
                             bool                                loopedWrap,
                             bool                                includeStartAtZero,
                             bool                                reachedEnd,
                             float                               weight,
                             const Uuid                         &sourceId,
                             AnimEventQueue                     &outQueue);

        void FinishFrame(AnimEventQueue &outQueue, AnimEventEndReason missingReason = AnimEventEndReason::Interrupted);
        void FlushAll(AnimEventQueue &outQueue, AnimEventEndReason reason);
        void ClearSilent() noexcept;
        bool HasActiveStates() const noexcept
        {
            return !activeStates.empty();
        }

    private:
        struct ActiveStateEntry {
            Uuid            sourceId;
            uint32_t        stateIndex = 0u;
            Uuid            stateInstanceId;
            AnimNotifyState state;
            float           lastTime           = 0.f;
            float           lastWeight         = 1.f;
            float           lastNormalizedTime = 0.f;
            uint64_t        seenStamp          = 0u;
        };

        ActiveStateEntry *FindActive(const Uuid &sourceId, uint32_t stateIndex) noexcept;
        void              EmitEnd(const ActiveStateEntry &entry, AnimEventEndReason reason, float normTime, AnimEventQueue &outQueue);

        std::vector<ActiveStateEntry> activeStates;
        uint64_t                      currentStamp = 0u;
    };

} // namespace sky::animation
