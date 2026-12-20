#include <animation/core/AnimationEvent.h>

#include <animation/core/AnimationTypes.h>

#include <algorithm>
#include <cmath>

namespace sky::animation {

    namespace {
        float ComputeNormalizedTime(float time, float startTime, float endTime) noexcept
        {
            const float span = endTime - startTime;
            if (span <= 1e-6f) {
                return time >= endTime ? 1.f : 0.f;
            }
            return std::clamp((time - startTime) / span, 0.f, 1.f);
        }

        AnimFiredEvent MakeStateEvent(const AnimNotifyState &st,
                                      const Uuid            &sourceId,
                                      const Uuid            &stateInstanceId,
                                      AnimEventPhase         phase,
                                      AnimEventEndReason     endReason,
                                      float                  time,
                                      float                  normTime,
                                      float                  weight)
        {
            AnimFiredEvent ev;
            ev.kind            = AnimEventKind::NotifyState;
            ev.name            = st.name;
            ev.time            = time;
            ev.weight          = weight;
            ev.sourceId        = sourceId;
            ev.payloadJson     = st.payloadJson;
            ev.phase           = phase;
            ev.endReason       = endReason;
            ev.stateInstanceId = stateInstanceId;
            ev.duration        = std::max(0.f, st.endTime - st.startTime);
            ev.normalizedTime  = std::clamp(normTime, 0.f, 1.f);
            ev.targetKind      = st.targetKind;
            ev.targetName      = st.targetName;
            ev.localOffset     = st.localOffset;
            ev.followTarget    = st.followTarget;
            return ev;
        }
    } // namespace

    const char *AnimNotifyTargetKindToString(AnimNotifyTargetKind kind) noexcept
    {
        switch (kind) {
        case AnimNotifyTargetKind::ActorRoot: return "ActorRoot";
        case AnimNotifyTargetKind::Socket:    return "Socket";
        case AnimNotifyTargetKind::Bone:      return "Bone";
        case AnimNotifyTargetKind::END:       break;
        }
        return "ActorRoot";
    }

    bool ParseAnimNotifyTargetKind(std::string_view text, AnimNotifyTargetKind &out) noexcept
    {
        if (text == "ActorRoot" || text == "actor_root") { out = AnimNotifyTargetKind::ActorRoot; return true; }
        if (text == "Socket" || text == "socket")        { out = AnimNotifyTargetKind::Socket;    return true; }
        if (text == "Bone" || text == "bone")            { out = AnimNotifyTargetKind::Bone;      return true; }
        return false;
    }

    const char *AnimEventPhaseToString(AnimEventPhase phase) noexcept
    {
        switch (phase) {
        case AnimEventPhase::Instant:    return "Instant";
        case AnimEventPhase::StateBegin: return "StateBegin";
        case AnimEventPhase::StateTick:  return "StateTick";
        case AnimEventPhase::StateEnd:   return "StateEnd";
        case AnimEventPhase::END:        break;
        }
        return "Instant";
    }

    void CollectCrossedClipMarkers(const std::vector<AnimEventMarker> &markers,
                                   float                               prevTime,
                                   float                               currTime,
                                   float                               duration,
                                   bool                                loopedWrap,
                                   bool                                includeStartAtZero,
                                   float                               weight,
                                   const Uuid                         &sourceId,
                                   AnimEventQueue                     &outQueue)
    {
        if (markers.empty() || duration <= 0.f || weight <= ANIM_BLEND_WEIGHT_THRESHOLD) {
            return;
        }
        auto emitRange = [&](float fromExclusive, float toInclusive, bool inclusiveLower) {
            for (const auto &m : markers) {
                if (weight < m.minWeight) {
                    continue;
                }
                const bool afterStart = inclusiveLower ? (m.time >= fromExclusive) : (m.time > fromExclusive);
                if (afterStart && m.time <= toInclusive) {
                    AnimFiredEvent ev;
                    ev.kind        = AnimEventKind::ClipMarker;
                    ev.name        = m.name;
                    ev.time        = m.time;
                    ev.weight      = weight;
                    ev.sourceId    = sourceId;
                    ev.payloadJson = m.payloadJson;
                    ev.phase       = AnimEventPhase::Instant;
                    ev.targetKind  = m.targetKind;
                    ev.targetName  = m.targetName;
                    ev.localOffset = m.localOffset;
                    outQueue.Push(std::move(ev));
                }
            }
        };

        if (loopedWrap) {
            emitRange(prevTime, duration, includeStartAtZero);
            emitRange(0.f, currTime, true);
        } else if (currTime > prevTime || (includeStartAtZero && currTime >= prevTime)) {
            emitRange(prevTime, currTime, includeStartAtZero);
        }
    }

    void AnimNotifyStateTracker::BeginFrame() noexcept
    {
        ++currentStamp;
    }

    AnimNotifyStateTracker::ActiveStateEntry *AnimNotifyStateTracker::FindActive(const Uuid &sourceId, uint32_t stateIndex) noexcept
    {
        for (auto &entry : activeStates) {
            if (entry.sourceId == sourceId && entry.stateIndex == stateIndex) {
                return &entry;
            }
        }
        return nullptr;
    }

    void AnimNotifyStateTracker::EmitEnd(const ActiveStateEntry &entry,
                                         AnimEventEndReason      reason,
                                         float                   normTime,
                                         AnimEventQueue         &outQueue)
    {
        outQueue.Push(MakeStateEvent(entry.state, entry.sourceId, entry.stateInstanceId, AnimEventPhase::StateEnd, reason,
                                     reason == AnimEventEndReason::Completed ? entry.state.endTime : entry.lastTime, normTime,
                                     entry.lastWeight));
    }

    void AnimNotifyStateTracker::CollectFromClip(const std::vector<AnimNotifyState> &states,
                                                 float                               prevTime,
                                                 float                               currTime,
                                                 float                               duration,
                                                 bool                                loopedWrap,
                                                 bool                                includeStartAtZero,
                                                 bool                                reachedEnd,
                                                 float                               weight,
                                                 const Uuid                         &sourceId,
                                                 AnimEventQueue                     &outQueue)
    {
        if (states.empty() || duration <= 0.f || weight <= ANIM_BLEND_WEIGHT_THRESHOLD) {
            return;
        }

        const auto eraseActive = [&](const Uuid &srcId, uint32_t idx) {
            std::erase_if(activeStates, [&](const ActiveStateEntry &e) { return e.sourceId == srcId && e.stateIndex == idx; });
        };

        const auto handleSkipOver = [&](const AnimNotifyState &st, float segStart, float segEnd, bool inclusiveStart) {
            const bool startsAfter = inclusiveStart ? (st.startTime >= segStart) : (st.startTime > segStart);
            if (startsAfter && st.endTime <= segEnd) {
                const Uuid sid = Uuid::Create();
                outQueue.Push(MakeStateEvent(st, sourceId, sid, AnimEventPhase::StateBegin, AnimEventEndReason::Completed, st.startTime, 0.f, weight));
                outQueue.Push(MakeStateEvent(st, sourceId, sid, AnimEventPhase::StateEnd, AnimEventEndReason::Completed, st.endTime, 1.f, weight));
                return true;
            }
            return false;
        };

        for (uint32_t i = 0u; i < static_cast<uint32_t>(states.size()); ++i) {
            const auto &st = states[i];
            if (weight < st.minWeight) {
                continue;
            }

            ActiveStateEntry *existing = FindActive(sourceId, i);
            const bool        inWindow = (currTime >= st.startTime) && (currTime < st.endTime || (st.endTime >= duration && currTime <= st.endTime && !reachedEnd));

            if (loopedWrap) {
                if (existing != nullptr) {
                    EmitEnd(*existing, AnimEventEndReason::Completed, 1.f, outQueue);
                    eraseActive(sourceId, i);
                    existing = nullptr;
                } else {
                    (void)handleSkipOver(st, prevTime, duration, includeStartAtZero);
                }
                if (!inWindow) {
                    (void)handleSkipOver(st, 0.f, currTime, true);
                    continue;
                }
            } else {
                if (existing != nullptr) {
                    if (!inWindow) {
                        const AnimEventEndReason reason = (currTime >= st.endTime || reachedEnd) ? AnimEventEndReason::Completed
                                                                                                 : AnimEventEndReason::Interrupted;
                        EmitEnd(*existing, reason, reason == AnimEventEndReason::Completed ? 1.f : existing->lastNormalizedTime, outQueue);
                        eraseActive(sourceId, i);
                        continue;
                    }
                    const float norm             = ComputeNormalizedTime(currTime, st.startTime, st.endTime);
                    existing->lastTime           = currTime;
                    existing->lastWeight         = weight;
                    existing->lastNormalizedTime = norm;
                    existing->seenStamp          = currentStamp;
                    outQueue.Push(MakeStateEvent(st, sourceId, existing->stateInstanceId, AnimEventPhase::StateTick,
                                                 AnimEventEndReason::Completed, currTime, norm, weight));
                    continue;
                }

                if (!inWindow) {
                    const bool crossedZeroSpan = (st.endTime <= st.startTime + 1e-6f) &&
                                                 ((includeStartAtZero ? st.startTime >= prevTime : st.startTime > prevTime) && st.startTime <= currTime);
                    const bool crossedEndAtStop = reachedEnd && st.endTime >= duration &&
                                                  ((includeStartAtZero ? st.startTime >= prevTime : st.startTime > prevTime) && st.startTime <= currTime);
                    if (crossedZeroSpan || crossedEndAtStop) {
                        const Uuid sid = Uuid::Create();
                        outQueue.Push(MakeStateEvent(st, sourceId, sid, AnimEventPhase::StateBegin, AnimEventEndReason::Completed, st.startTime, 0.f, weight));
                        outQueue.Push(MakeStateEvent(st, sourceId, sid, AnimEventPhase::StateEnd, AnimEventEndReason::Completed, st.endTime, 1.f, weight));
                    } else {
                        (void)handleSkipOver(st, prevTime, currTime, includeStartAtZero);
                    }
                    continue;
                }
            }

            // Enter active state window.
            ActiveStateEntry fresh;
            fresh.sourceId           = sourceId;
            fresh.stateIndex         = i;
            fresh.stateInstanceId    = Uuid::Create();
            fresh.state              = st;
            fresh.lastTime           = currTime;
            fresh.lastWeight         = weight;
            fresh.lastNormalizedTime = ComputeNormalizedTime(currTime, st.startTime, st.endTime);
            fresh.seenStamp          = currentStamp;
            outQueue.Push(MakeStateEvent(st, sourceId, fresh.stateInstanceId, AnimEventPhase::StateBegin,
                                         AnimEventEndReason::Completed, currTime, fresh.lastNormalizedTime, weight));
            activeStates.push_back(std::move(fresh));
        }
    }

    void AnimNotifyStateTracker::FinishFrame(AnimEventQueue &outQueue, AnimEventEndReason missingReason)
    {
        std::vector<ActiveStateEntry> ended;
        std::erase_if(activeStates, [&](const ActiveStateEntry &entry) {
            if (entry.seenStamp != currentStamp) {
                ended.push_back(entry);
                return true;
            }
            return false;
        });
        std::sort(ended.begin(), ended.end(), [](const ActiveStateEntry &a, const ActiveStateEntry &b) {
            if (a.sourceId != b.sourceId) {
                return a.sourceId < b.sourceId;
            }
            return a.stateIndex < b.stateIndex;
        });
        for (const auto &entry : ended) {
            EmitEnd(entry, missingReason, missingReason == AnimEventEndReason::Completed ? 1.f : entry.lastNormalizedTime, outQueue);
        }
    }

    void AnimNotifyStateTracker::FlushAll(AnimEventQueue &outQueue, AnimEventEndReason reason)
    {
        if (activeStates.empty()) {
            return;
        }
        std::sort(activeStates.begin(), activeStates.end(), [](const ActiveStateEntry &a, const ActiveStateEntry &b) {
            if (a.sourceId != b.sourceId) {
                return a.sourceId < b.sourceId;
            }
            return a.stateIndex < b.stateIndex;
        });
        for (const auto &entry : activeStates) {
            EmitEnd(entry, reason, reason == AnimEventEndReason::Completed ? 1.f : entry.lastNormalizedTime, outQueue);
        }
        activeStates.clear();
    }

    void AnimNotifyStateTracker::ClearSilent() noexcept
    {
        activeStates.clear();
    }

} // namespace sky::animation
