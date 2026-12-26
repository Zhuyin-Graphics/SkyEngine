#include "AnimationWorldInternal.h"

#include <animation/assets/AnimationAsset.h>
#include <animation/assets/SkeletonAsset.h>
#include <animation/world/AnimationComponent.h>
#include <animation/world/SocketAttachmentComponent.h>
#include <framework/asset/AssetManager.h>
#include <framework/interface/Interface.h>
#include <framework/world/Actor.h>
#include <framework/world/World.h>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace sky::animation {

    namespace {
        constexpr size_t kMaxRecentEvents = 32u;

        void FailPending(ActorInstance &inst, AnimationStatus diag)
        {
            inst.pending.active  = false;
            inst.diagnostic      = std::move(diag);
            inst.retainedVersion = (inst.bound != nullptr);
            inst.state           = inst.bound ? AnimationSourceState::Ready : AnimationSourceState::Error;
        }

        Name ToSignalPhaseName(AnimEventPhase phase) noexcept
        {
            switch (phase) {
            case AnimEventPhase::Instant:    return Name("Instant");
            case AnimEventPhase::StateBegin: return Name("StateBegin");
            case AnimEventPhase::StateTick:  return Name("StateTick");
            case AnimEventPhase::StateEnd:   return Name("StateEnd");
            case AnimEventPhase::END:        break;
            }
            return Name("Instant");
        }

        Name ToSignalEndReasonName(AnimEventEndReason reason) noexcept
        {
            switch (reason) {
            case AnimEventEndReason::Completed:   return Name("Completed");
            case AnimEventEndReason::Interrupted: return Name("Interrupted");
            case AnimEventEndReason::Reset:       return Name("Reset");
            case AnimEventEndReason::Detached:    return Name("Detached");
            case AnimEventEndReason::END:         break;
            }
            return Name("Completed");
        }

        Uuid ResolveAttachmentTargetActorId(const Actor &actor, const SocketAttachmentComponent &att) noexcept
        {
            if (att.GetTargetActor()) {
                return att.GetTargetActor();
            }
            const auto *tr     = actor.GetComponent<TransformComponent>();
            const auto *parent = tr ? tr->GetParent() : nullptr;
            const auto *pActor = parent ? parent->GetActor() : nullptr;
            return pActor ? pActor->GetUuid() : Uuid{};
        }
    } // namespace

    BindingSpec ReadSpec(const AnimationComponent &comp)
    {
        const auto &d = comp.GetData();
        BindingSpec s;
        s.mode       = d.mode;
        s.skeleton   = d.skeleton.GetId();
        s.clip       = d.clip.GetId();
        s.graph      = d.graph.GetId();
        s.rootPolicy = d.rootPolicy;
        s.lodTier    = d.lodTier;
        s.autoplay   = d.autoplay;
        s.loop       = d.loop;
        s.playRate   = d.playRate;
        s.parameters = d.parameters;
        return s;
    }

    AnimationParam OverrideToParam(const AnimationParameterOverride &ov)
    {
        switch (ov.kind) {
        case AnimationParamOverrideKind::Bool: return ov.booleanValue;
        case AnimationParamOverrideKind::Int:  return ov.intValue;
        case AnimationParamOverrideKind::Vec3: return ov.vec3Value;
        case AnimationParamOverrideKind::Float:
        default:                               return ov.floatValue;
        }
    }

    bool EvaluateClipBound(BoundRuntime           &b,
                           float                   deltaTime,
                           bool                    advanceClock,
                           bool                    lockRoots,
                           const Uuid             &actorId,
                           AnimationWorkerScratch &scratch,
                           AnimationStatus        &outStatus)
    {
        b.clipEvents.Clear();
        b.lastRootDelta = Transform::GetIdentity();
        if (!b.skeleton || !b.clip) {
            outStatus = AnimationStatus::Error(AnimationError::MissingClip, "clip or skeleton missing");
            return false;
        }
        if (advanceClock && deltaTime > 0.f) {
            const auto adv = b.player.Advance(deltaTime, 1.f, actorId, &b.clipEvents);
            if (!b.skeleton->GetRoots().empty()) {
                b.lastRootDelta =
                    b.clip->ExtractRootDelta(*b.skeleton, b.skeleton->GetRoots().front()->index, adv.prevTime, adv.currTime, adv.loopedWrap);
            }
        }
        b.localPose.resize(b.skeleton->GetNumBones());
        outStatus = b.clip->SampleBound(*b.skeleton, b.clipLayout, b.player.GetCurrentTime(), b.localPose, nullptr, &scratch.aclScratch);
        if (!outStatus) {
            return false;
        }
        if (lockRoots) {
            const auto &refPos = b.skeleton->GetRefPos()->transforms;
            for (const Bone *root : b.skeleton->GetRoots()) {
                b.localPose[root->index] = refPos[root->index];
            }
        }
        outStatus = AnimPose::ComputeModelMatrices(*b.skeleton, b.localPose, Transform::GetIdentity(), b.baseModels);
        return static_cast<bool>(outStatus);
    }

    bool ApplyContributorChainRange(ActorInstance        &inst,
                                    const World          *world,
                                    const Uuid           &worldEpoch,
                                    size_t                beginStage,
                                    size_t                endStage,
                                    std::vector<Matrix4> &inOutModels,
                                    std::vector<Matrix4> &inOutNormals,
                                    AnimationStatus      &outDiag)
    {
        if (!inst.bound || !inst.bound->skeleton) {
            return true;
        }
        AnimationPoseBinding binding;
        binding.instance = AnimationInstanceHandle{world, worldEpoch, inst.actorId, inst.generation};
        binding.skeleton = inst.bound->skeletonVersion;

        const size_t limit = std::min(endStage, inst.contributors.size());
        for (size_t s = beginStage; s < limit; ++s) {
            const auto &slot = inst.contributors[s];
            if (!slot.contributor) {
                continue;
            }
            AnimationPoseBase base{binding, inst.poseRevision + 1, inOutModels};
            const auto        contrib = slot.contributor->Evaluate(base);
            if (!contrib.status) {
                outDiag = contrib.status;
                return false;
            }
            if (!contrib.models.empty()) {
                if (contrib.models.size() != inOutModels.size()) {
                    outDiag = AnimationStatus::Error(AnimationError::InvalidSkeleton, "pose contributor returned mismatched bone matrix count");
                    return false;
                }
                inOutModels = contrib.models;
                if (contrib.modelNormals.size() == inOutModels.size()) {
                    inOutNormals = contrib.modelNormals;
                } else {
                    inOutNormals.clear();
                }
            }
        }
        return true;
    }

    void RefreshContributorFlags(ActorInstance &inst) noexcept
    {
        inst.hasWorkerContributors     = false;
        inst.hasMainThreadContributors = false;
        inst.firstMainThreadStage      = inst.contributors.size();
        for (size_t s = 0; s < inst.contributors.size(); ++s) {
            const auto &slot = inst.contributors[s];
            if (slot.contributor && slot.contributor->GetThreading() == PoseContributorThreading::MainThreadOnly) {
                inst.firstMainThreadStage = s;
                break;
            }
        }
        // Only the prefix before firstMainThreadStage can execute in Phase B; remaining stages run in strict order in Phase C.
        for (size_t s = 0; s < inst.firstMainThreadStage; ++s) {
            if (inst.contributors[s].contributor) { inst.hasWorkerContributors = true; break; }
        }
        for (size_t s = inst.firstMainThreadStage; s < inst.contributors.size(); ++s) {
            if (inst.contributors[s].contributor) { inst.hasMainThreadContributors = true; break; }
        }
    }

    AnimationWorldSystemImpl::AnimationWorldSystemImpl(std::shared_ptr<HostSharedState> inShared, const AnimationWorldConfig &inConfig)
        : shared(std::move(inShared)), worldConfig(inConfig)
    {
    }

    AnimationWorldSystemImpl::~AnimationWorldSystemImpl()
    {
        signalBinder.Reset();
        worldEventBinder.Reset();
        if (shared) {
            shared->scheduler.Drain();
        }
        ClearInstances(AnimEventEndReason::Detached);
        if (world != nullptr && shared) {
            shared->systems.erase(world);
        }
    }

    void AnimationWorldSystemImpl::OnAttachToWorld(World &inWorld)
    {
        world                  = &inWorld;
        worldEpoch             = inWorld.GetRuntimeId();
        shared->systems[world] = this;
        signalBinder.Bind(this, &inWorld);
        worldEventBinder.Bind(this, &inWorld);
    }

    void AnimationWorldSystemImpl::OnDetachFromWorld(World &inWorld)
    {
        shared->scheduler.Drain();
        ClearInstances(AnimEventEndReason::Detached);
        signalBinder.Reset();
        worldEventBinder.Reset();
        if (world == &inWorld) {
            shared->systems.erase(world);
            world = nullptr;
        }
    }

    void AnimationWorldSystemImpl::OnWorldReset(World &inWorld)
    {
        shared->scheduler.Drain();
        ClearInstances(AnimEventEndReason::Reset);
        worldEpoch = inWorld.GetRuntimeId();
    }

    void AnimationWorldSystemImpl::StartSimulation()
    {
        simulating = true;
        for (auto &[id, inst] : instances) {
            inst->dirtyEval = true;
        }
    }

    void AnimationWorldSystemImpl::StopSimulation()
    {
        shared->scheduler.Drain();
        simulating = false;
        ClearInstances(AnimEventEndReason::Reset);
    }

    void AnimationWorldSystemImpl::OnActorAttached(Actor *)
    {
    }

    void AnimationWorldSystemImpl::OnActorDetached(Actor *actor)
    {
        if (actor == nullptr) {
            return;
        }
        const auto it = instances.find(actor->GetUuid());
        if (it != instances.end()) {
            FlushInstanceNotifyStates(*it->second, AnimEventEndReason::Detached);
        }
    }

    void AnimationWorldSystemImpl::OnWorldSignal(const WorldSignal &signal)
    {
        if (world == nullptr || !signal.actor || signal.name.Empty()) {
            return;
        }
        const Name phase = signal.Get<Name>(Name("phase"));
        if (!phase.Empty() && phase != Name("Instant") && phase != Name("StateBegin")) {
            return;
        }

        const std::string_view tagStr = signal.name.GetStr();
        for (const auto &actorPtr : world->GetActors()) {
            Actor *actor = actorPtr.get();
            if (actor == nullptr) {
                continue;
            }
            auto *att = actor->GetComponent<SocketAttachmentComponent>();
            if (att == nullptr || att->GetSignalBindings().empty()) {
                continue;
            }
            const Uuid targetId = ResolveAttachmentTargetActorId(*actor, *att);
            if (targetId != signal.actor) {
                continue;
            }
            for (const auto &binding : att->GetSignalBindings()) {
                if (binding.signalTag != tagStr) {
                    continue;
                }
                auto *tr = actor->GetComponent<TransformComponent>();
                if (binding.detachOnSignal) {
                    const Transform savedWorld = tr ? tr->GetWorldTransform() : Transform::GetIdentity();
                    att->SetEnabled(false);
                    att->ClearTransitionBlend();
                    if (binding.keepWorldOnDetach && tr != nullptr) {
                        if (tr->GetParent() != nullptr) {
                            tr->SetParent(nullptr);
                        }
                        tr->SetWorldTransform(savedWorld);
                    }
                } else {
                    const Transform curWorld = tr ? tr->GetWorldTransform() : Transform::GetIdentity();
                    att->SetTargetKind(binding.targetKind);
                    att->SetTargetName(binding.targetName);
                    if (binding.overrideLocalOffset) {
                        att->SetLocalOffset(binding.localOffset);
                    }
                    att->SetEnabled(true);
                    const float effBlend = binding.blendDuration > 0.f ? binding.blendDuration : att->GetBlendDuration();
                    if (effBlend > 0.f && tr != nullptr) {
                        att->BeginTransitionBlend(curWorld, effBlend);
                    } else {
                        att->ClearTransitionBlend();
                    }
                }
                attachmentsDirtyFromSignal = true;
                break;
            }
        }
    }

    void AnimationWorldSystemImpl::ResolveEventWorldTransform(const Uuid &actorId, AnimFiredEvent &ev) const
    {
        Matrix4 baseWorld = Matrix4::Identity();
        if (world != nullptr) {
            if (auto *actor = world->GetActorByUuid(actorId)) {
                if (auto *tr = actor->GetComponent<TransformComponent>()) {
                    baseWorld = tr->GetWorldMatrix();
                }
            }
        }
        if (hostQuery != nullptr && ev.targetKind != AnimNotifyTargetKind::ActorRoot && !ev.targetName.GetStr().empty()) {
            const auto res = (ev.targetKind == AnimNotifyTargetKind::Socket)
                                 ? hostQuery->QuerySocketTransform(world, actorId, ev.targetName)
                                 : hostQuery->QueryBoneTransform(world, actorId, ev.targetName);
            if (res.status) {
                baseWorld = res.worldMatrix;
            }
        }
        const Matrix4 composed = baseWorld * ev.localOffset.ToMatrix();
        Transform     outTr;
        if (DecomposeModelMatrix(composed, outTr)) {
            ev.worldTransform = outTr;
        } else {
            ev.worldTransform = Transform::GetIdentity();
            ev.worldTransform.translation = {composed[3][0], composed[3][1], composed[3][2]};
        }
    }

    void AnimationWorldSystemImpl::DispatchActorEvents(ActorInstance &inst, std::vector<AnimFiredEvent> &events)
    {
        for (auto &ev : events) {
            ResolveEventWorldTransform(inst.actorId, ev);
            inst.recentEvents.push_back(ev);
            if (inst.recentEvents.size() > kMaxRecentEvents) {
                inst.recentEvents.erase(inst.recentEvents.begin(),
                                        inst.recentEvents.begin() + static_cast<ptrdiff_t>(inst.recentEvents.size() - kMaxRecentEvents));
            }
            if (world != nullptr && !ev.name.Empty()) {
                WorldSignal sig;
                sig.actor  = inst.actorId;
                sig.source = Name(ANIMATION_WORLD_SYSTEM);
                sig.name   = ev.name;
                sig.params.reserve(7u);
                if (ev.phase != AnimEventPhase::Instant) {
                    sig.Set(Name("phase"), ToSignalPhaseName(ev.phase));
                    if (ev.stateInstanceId) {
                        sig.Set(Name("stateId"), ev.stateInstanceId);
                    }
                    if (ev.phase == AnimEventPhase::StateEnd) {
                        sig.Set(Name("endReason"), ToSignalEndReasonName(ev.endReason));
                    }
                    sig.Set(Name("normalizedTime"), ev.normalizedTime);
                }
                sig.Set(Name("transform"), ev.worldTransform);
                sig.Set(Name("intensity"), ev.weight);
                if (!ev.payloadJson.empty()) {
                    sig.Set(Name("payload"), ev.payloadJson);
                }
                world->DispatchSignal(sig);
            }
        }
    }

    void AnimationWorldSystemImpl::FlushInstanceNotifyStates(ActorInstance &inst, AnimEventEndReason reason)
    {
        if (!inst.bound) {
            return;
        }
        AnimEventQueue flushQueue;
        if (inst.spec.mode == AnimationMode::Clip) {
            inst.bound->player.FlushNotifyStates(reason, &flushQueue);
        } else if (inst.spec.mode == AnimationMode::Graph && inst.bound->workspace.IsInitialized()) {
            inst.bound->workspace.FlushActiveNotifyStates(reason, flushQueue);
        }
        if (!flushQueue.Empty()) {
            DispatchActorEvents(inst, flushQueue.events);
        }
    }

    void AnimationWorldSystemImpl::ClearInstances(AnimEventEndReason endReason)
    {
        if (world != nullptr && !instances.empty()) {
            std::vector<ActorInstance *> ordered;
            ordered.reserve(instances.size());
            for (const auto &[id, inst] : instances) {
                if (inst) {
                    ordered.push_back(inst.get());
                }
            }
            std::sort(ordered.begin(), ordered.end(), [](const ActorInstance *a, const ActorInstance *b) { return a->actorId < b->actorId; });
            for (ActorInstance *inst : ordered) {
                FlushInstanceNotifyStates(*inst, endReason);
            }
        }
        for (const auto &[id, inst] : instances) {
            for (const auto &slot : inst->contributors) {
                if (slot.tokenId) {
                    shared->tokenOwners.erase(slot.tokenId);
                }
            }
        }
        instances.clear();
        workList.clear();
        attachedActors.clear();
        attachmentResolver.Reset();
    }

    void AnimationWorldSystemImpl::StartRequests(ActorInstance &inst)
    {
        inst.pending  = {};
        auto *skelSrc = Interface<IAnimationSkeletonSource>::Get()->GetApi();
        auto *clipSrc = Interface<IAnimationClipSource>::Get()->GetApi();

        if (!inst.spec.skeleton) {
            inst.state      = AnimationSourceState::Error;
            inst.diagnostic = AnimationStatus::Error(AnimationError::InvalidSkeleton, "AnimationComponent has no skeleton UUID");
            return;
        }
        if (skelSrc == nullptr) {
            inst.state      = AnimationSourceState::Error;
            inst.diagnostic = AnimationStatus::Error(AnimationError::MissingProvider, "IAnimationSkeletonSource unavailable");
            return;
        }
        inst.pending.skeletonReq = skelSrc->Request(inst.spec.skeleton);
        inst.pending.active      = true;

        if (inst.spec.mode == AnimationMode::Clip) {
            if (!inst.spec.clip) {
                inst.pending.active = false;
                inst.state          = AnimationSourceState::Error;
                inst.diagnostic     = AnimationStatus::Error(AnimationError::MissingClip, "Clip mode requires a clip UUID");
                return;
            }
            if (clipSrc == nullptr) {
                inst.pending.active = false;
                inst.state          = AnimationSourceState::Error;
                inst.diagnostic     = AnimationStatus::Error(AnimationError::MissingProvider, "IAnimationClipSource unavailable");
                return;
            }
            inst.pending.clipReq = clipSrc->Request(inst.spec.clip);
        } else if (inst.spec.mode == AnimationMode::Graph) {
            if (!inst.spec.graph) {
                inst.pending.active = false;
                inst.state          = AnimationSourceState::Error;
                inst.diagnostic     = AnimationStatus::Error(AnimationError::InvalidGraph, "Graph mode requires a graph UUID");
                return;
            }
            if (auto *mgr = AssetManager::Get()) {
                inst.pending.graphAsset = mgr->LoadAsset<GraphAsset>(inst.spec.graph, AssetLoadPolicy::ProductsOnly);
            }
        }

        if (auto *mgr = AssetManager::Get()) {
            inst.observedSkelGen = mgr->GetAssetGeneration(inst.spec.skeleton);
            inst.observedAnimGen = inst.spec.mode == AnimationMode::Graph ? mgr->GetAssetGeneration(inst.spec.graph)
                                 : inst.spec.mode == AnimationMode::Clip  ? mgr->GetAssetGeneration(inst.spec.clip)
                                                                          : 0u;
        }
        inst.observedGraphClipGens.clear();
        if (!inst.bound) {
            inst.state = AnimationSourceState::Pending;
        }
    }

    void AnimationWorldSystemImpl::PollPending(ActorInstance &inst)
    {
        if (!inst.pending.active) {
            return;
        }
        const auto skelRes = inst.pending.skeletonReq.Poll();
        if (skelRes.state == AnimationSourceState::Pending) {
            return;
        }
        if (skelRes.state == AnimationSourceState::Error || !skelRes.resource) {
            FailPending(inst, skelRes.status);
            return;
        }

        auto candidate             = std::make_unique<BoundRuntime>();
        candidate->skeletonLease   = skelRes.assetLease;
        candidate->skeletonVersion = skelRes.version;
        candidate->skeleton        = skelRes.resource;

        if (inst.spec.mode == AnimationMode::ReferencePose) {
            candidate->localPose = candidate->skeleton->GetRefPos()->transforms;
            AnimPose::ComputeModelMatrices(*candidate->skeleton, candidate->localPose, Transform::GetIdentity(), candidate->baseModels);
            FinalizeCandidate(inst, std::move(candidate));
            return;
        }

        if (inst.spec.mode == AnimationMode::Clip) {
            const auto clipRes = inst.pending.clipReq.Poll();
            if (clipRes.state == AnimationSourceState::Pending) {
                return;
            }
            if (clipRes.state == AnimationSourceState::Error || !clipRes.resource) {
                FailPending(inst, clipRes.status);
                return;
            }
            if (const auto s = clipRes.resource->BindToSkeleton(*candidate->skeleton, candidate->clipLayout); !s) {
                FailPending(inst, s);
                return;
            }
            candidate->clipLease        = clipRes.assetLease;
            candidate->animationVersion = clipRes.version;
            candidate->clip             = clipRes.resource;
            candidate->player.SetClip(candidate->clip);
            candidate->player.SetLoop(inst.spec.loop);
            candidate->player.SetPlayRate(inst.rateOverride);
            candidate->player.SetPlaying(inst.playingOverride);
            if (inst.bound && inst.bound->clip) {
                candidate->player.Seek(inst.bound->player.GetCurrentTime());
            }
            FinalizeCandidate(inst, std::move(candidate));
            return;
        }

        if (inst.spec.mode == AnimationMode::Graph) {
            auto &ga = inst.pending.graphAsset;
            if (!ga) {
                FailPending(inst, AnimationStatus::Error(AnimationError::InvalidGraph, "GraphAsset request failed"));
                return;
            }
            if (ga->GetStatus() == AssetBase::Status::FAILED) {
                FailPending(inst, AnimationStatus::Error(AnimationError::InvalidGraph, "GraphAsset failed to load"));
                return;
            }
            if (!ga->IsLoaded()) {
                return;
            }
            if (!ga->Data().IsLoadValid()) {
                FailPending(inst, AnimationStatus::Error(AnimationError::InvalidGraph, "GraphAsset data invalid"));
                return;
            }
            const auto &cooked  = ga->Data().graph;
            auto       *clipSrc = Interface<IAnimationClipSource>::Get()->GetApi();
            if (!inst.pending.graphClipsRequested) {
                inst.pending.graphClipsRequested = true;
                auto requestClip                 = [&](const Uuid &clipId) -> bool {
                    if (!clipId || inst.pending.graphClipReqs.contains(clipId)) {
                        return true;
                    }
                    if (clipSrc == nullptr) {
                        FailPending(inst, AnimationStatus::Error(AnimationError::MissingProvider, "IAnimationClipSource unavailable"));
                        return false;
                    }
                    inst.pending.graphClipReqs.emplace(clipId, clipSrc->Request(clipId));
                    return true;
                };
                for (const auto &node : cooked.definition.nodes) {
                    if (node.kind == GraphNodeKind::Clip && !requestClip(node.clip)) {
                        return;
                    }
                    if (node.kind == GraphNodeKind::BlendSpace1D || node.kind == GraphNodeKind::BlendSpace2D) {
                        for (const auto &s : node.samples) {
                            if (!requestClip(s.clip)) {
                                return;
                            }
                        }
                    }
                }
            }

            std::unordered_map<Uuid, AnimClipPtr> resolvedClips;
            std::vector<AnimationAssetVersion>    clipVersions;
            clipVersions.reserve(inst.pending.graphClipReqs.size());
            for (const auto &[clipId, req] : inst.pending.graphClipReqs) {
                const auto res = req.Poll();
                if (res.state == AnimationSourceState::Pending) {
                    return;
                }
                if (res.state == AnimationSourceState::Error || !res.resource) {
                    FailPending(inst, res.status);
                    return;
                }
                resolvedClips[clipId] = res.resource;
                candidate->graphClipLeases.push_back(res.assetLease);
                clipVersions.push_back(res.version);
            }
            std::sort(clipVersions.begin(), clipVersions.end(), [](const auto &a, const auto &b) { return a.asset < b.asset; });
            uint64_t clipVersionsHash = HashInit();
            for (const auto &cv : clipVersions) {
                clipVersionsHash = HashBytes(clipVersionsHash, &cv.asset, sizeof(cv.asset));
                clipVersionsHash = HashBytes(clipVersionsHash, &cv.generation, sizeof(cv.generation));
                clipVersionsHash = HashBytes(clipVersionsHash, &cv.revision, sizeof(cv.revision));
            }
            candidate->graphClipVersions = std::move(clipVersions);

            const ProgramCacheKey cacheKey{ga->GetInstanceId(), ga->GetRevision(), candidate->skeletonVersion.generation,
                                           candidate->skeletonVersion.revision, candidate->skeleton->GetLayoutSignature(),
                                           clipVersionsHash};
            std::shared_ptr<const CompiledAnimationProgram> program;
            if (const auto it = shared->programCache.find(cacheKey); it != shared->programCache.end()) {
                program = it->second.lock();
            }
            AnimationStatus compStatus;
            if (!program) {
                program = CompiledAnimationProgram::Compile(
                    cooked, candidate->skeleton,
                    [&](const Uuid &id) -> AnimClipPtr {
                        const auto it = resolvedClips.find(id);
                        return it != resolvedClips.end() ? it->second : AnimClipPtr{};
                    },
                    &compStatus);
                if (!program) {
                    FailPending(inst, compStatus);
                    return;
                }
                shared->programCache[cacheKey] = program;
            }

            candidate->graphLease                  = ga;
            candidate->animationVersion.asset      = inst.spec.graph;
            candidate->animationVersion.generation = ga->GetInstanceId();
            candidate->animationVersion.revision   = ga->GetRevision();
            candidate->program                     = std::move(program);
            if (const auto initS = candidate->workspace.Initialize(candidate->program); !initS) {
                FailPending(inst, initS);
                return;
            }
            candidate->workspace.SetPlaying(inst.playingOverride);
            candidate->workspace.SetPlayRate(inst.rateOverride);
            for (const auto &ov : inst.spec.parameters) {
                candidate->workspace.SetParameter(ov.parameter, OverrideToParam(ov));
            }
            if (inst.bound && inst.bound->workspace.IsInitialized()) {
                const auto prevDbg = inst.bound->workspace.BuildDebugState();
                for (const auto &[pid, pval] : prevDbg.parameters) {
                    candidate->workspace.SetParameter(pid, pval);
                }
            }
            FinalizeCandidate(inst, std::move(candidate));
        }
    }

    void AnimationWorldSystemImpl::PollPendingMontages(ActorInstance &inst)
    {
        if (inst.pendingMontages.empty() || !inst.bound || !inst.bound->workspace.IsInitialized()) {
            return;
        }
        for (auto it = inst.pendingMontages.begin(); it != inst.pendingMontages.end();) {
            const auto res = it->clipReq.Poll();
            if (res.state == AnimationSourceState::Pending) {
                ++it;
                continue;
            }
            if (res.state == AnimationSourceState::Ready && res.resource) {
                if (const auto s = inst.bound->workspace.PlayMontageSlot(it->slotName, res.resource, it->blendIn, it->blendOut, it->playRate);
                    s) {
                    inst.bound->graphClipLeases.push_back(res.assetLease);
                    inst.dirtyEval = true;
                }
            }
            it = inst.pendingMontages.erase(it);
        }
    }

    void AnimationWorldSystemImpl::FinalizeCandidate(ActorInstance &inst, std::unique_ptr<BoundRuntime> candidate)
    {
        if (inst.bound) {
            FlushInstanceNotifyStates(inst, AnimEventEndReason::Interrupted);
        }
        inst.bound           = std::move(candidate);
        inst.pending.active  = false;
        inst.state           = AnimationSourceState::Ready;
        inst.diagnostic      = AnimationStatus::Ok();
        inst.retainedVersion = false;
        inst.dirtyEval       = true;
        inst.observedGraphClipGens.clear();
        if (auto *mgr = AssetManager::Get(); mgr != nullptr && inst.bound) {
            inst.observedSkelGen = mgr->GetAssetGeneration(inst.spec.skeleton);
            inst.observedAnimGen = inst.spec.mode == AnimationMode::Graph ? mgr->GetAssetGeneration(inst.spec.graph)
                                 : inst.spec.mode == AnimationMode::Clip  ? mgr->GetAssetGeneration(inst.spec.clip)
                                                                          : 0u;
            inst.observedGraphClipGens.reserve(inst.bound->graphClipVersions.size());
            for (const auto &cv : inst.bound->graphClipVersions) {
                if (cv.asset) {
                    inst.observedGraphClipGens.emplace_back(cv.asset, mgr->GetAssetGeneration(cv.asset));
                }
            }
        }
        if (inst.bound && inst.bound->skeleton && !inst.dynamicSockets.empty()) {
            for (auto &ds : inst.dynamicSockets) {
                ds.boneIndex = inst.bound->skeleton->FindBoneIndex(Name(ds.boneName.c_str()));
            }
            ++inst.dynamicSocketVersion;
        }
    }

    void AnimationWorldSystemImpl::Tick(float deltaTime)
    {
        if (world == nullptr) {
            return;
        }
        const float clampedDt = (std::isfinite(deltaTime) && deltaTime > 0.f) ? deltaTime : 0.f;

        const auto    *skelSrc    = Interface<IAnimationSkeletonSource>::Get()->GetApi();
        const auto    *clipSrc    = Interface<IAnimationClipSource>::Get()->GetApi();
        const uint64_t skelSerial = skelSrc ? skelSrc->GetChangeSerial() : 0u;
        const uint64_t clipSerial = clipSrc ? clipSrc->GetChangeSerial() : 0u;
        const uint64_t mgrSerial  = AssetManager::Get() ? AssetManager::Get()->GetProductChangeSerial() : 0u;

        // Phase A: Main-thread reconcile & snapshot.
        ++tickStamp;
        attachedActors.clear();

        for (const auto &actorPtr : world->GetActors()) {
            Actor *actor = actorPtr.get();
            if (actor == nullptr) {
                continue;
            }
            if (auto *att = actor->GetComponent<SocketAttachmentComponent>(); att != nullptr && att->IsEnabled()) {
                attachedActors.push_back(actor);
            }
            auto *comp = actor->GetComponent<AnimationComponent>();
            if (comp == nullptr || !comp->GetAttachmentId()) {
                continue;
            }
            const Uuid  actorId  = actor->GetUuid();
            const auto &compData = comp->GetData();

            auto it = instances.find(actorId);
            if (it == instances.end() || it->second->attachmentId != comp->GetAttachmentId() ||
                !it->second->spec.SameAssetBinding(compData)) {
                if (it != instances.end()) {
                    FlushInstanceNotifyStates(*it->second, AnimEventEndReason::Interrupted);
                    for (const auto &slot : it->second->contributors) {
                        if (slot.tokenId) { shared->tokenOwners.erase(slot.tokenId); }
                    }
                }
                const auto spec           = ReadSpec(*comp);
                auto       fresh          = std::make_unique<ActorInstance>();
                fresh->actorId            = actorId;
                fresh->attachmentId       = comp->GetAttachmentId();
                fresh->generation         = Uuid::Create();
                fresh->spec               = spec;
                fresh->playingOverride    = spec.autoplay;
                fresh->rateOverride       = spec.playRate;
                fresh->seenTick           = tickStamp;
                fresh->observedSkelSerial = skelSerial;
                fresh->observedClipSerial = clipSerial;
                fresh->observedMgrSerial  = mgrSerial;
                StartRequests(*fresh);
                instances[actorId] = std::move(fresh);
            } else {
                auto &inst    = *it->second;
                inst.seenTick = tickStamp;
                if (!inst.spec.SameRuntimeConfig(compData)) {
                    const bool rateChanged = (compData.playRate != inst.spec.playRate);
                    inst.spec              = ReadSpec(*comp);
                    if (rateChanged) { inst.rateOverride = inst.spec.playRate; }
                    if (inst.bound) {
                        inst.bound->player.SetLoop(inst.spec.loop);
                        if (rateChanged) {
                            inst.bound->player.SetPlayRate(inst.rateOverride);
                            inst.bound->workspace.SetPlayRate(inst.rateOverride);
                        }
                        if (inst.spec.mode == AnimationMode::Graph && inst.bound->workspace.IsInitialized()) {
                            for (const auto &ov : inst.spec.parameters) {
                                inst.bound->workspace.SetParameter(ov.parameter, OverrideToParam(ov));
                            }
                        }
                    }
                    inst.dirtyEval = true;
                }
                if (!inst.pending.active) {
                    const bool skelBumped = (skelSerial != inst.observedSkelSerial);
                    const bool clipBumped = (clipSerial != inst.observedClipSerial);
                    const bool mgrBumped  = (mgrSerial != inst.observedMgrSerial);
                    if (skelBumped || clipBumped || mgrBumped) {
                        inst.observedSkelSerial = skelSerial;
                        inst.observedClipSerial = clipSerial;
                        inst.observedMgrSerial  = mgrSerial;

                        bool assetChanged = false;
                        if (auto *mgr = AssetManager::Get(); mgr != nullptr && mgrBumped) {
                            if (inst.spec.skeleton && mgr->GetAssetGeneration(inst.spec.skeleton) != inst.observedSkelGen) {
                                assetChanged = true;
                            }
                            if (!assetChanged && inst.spec.mode == AnimationMode::Clip && inst.spec.clip &&
                                mgr->GetAssetGeneration(inst.spec.clip) != inst.observedAnimGen) {
                                assetChanged = true;
                            }
                            if (!assetChanged && inst.spec.mode == AnimationMode::Graph) {
                                if (inst.spec.graph && mgr->GetAssetGeneration(inst.spec.graph) != inst.observedAnimGen) {
                                    assetChanged = true;
                                }
                                for (const auto &[cid, cgen] : inst.observedGraphClipGens) {
                                    if (!assetChanged && cid && mgr->GetAssetGeneration(cid) != cgen) {
                                        assetChanged = true;
                                    }
                                }
                            }
                        }
                        if (!assetChanged && !mgrBumped && (skelBumped || clipBumped)) {
                            assetChanged = true;
                        }
                        if (assetChanged) {
                            StartRequests(inst);
                        }
                    }
                }
            }
        }

        for (auto it = instances.begin(); it != instances.end();) {
            if (it->second->seenTick != tickStamp) {
                FlushInstanceNotifyStates(*it->second, AnimEventEndReason::Detached);
                for (const auto &slot : it->second->contributors) {
                    if (slot.tokenId) { shared->tokenOwners.erase(slot.tokenId); }
                }
                it = instances.erase(it);
            } else {
                ++it;
            }
        }

        workList.clear();
        workList.reserve(instances.size());

        for (auto &[id, instPtr] : instances) {
            auto &inst = *instPtr;
            if (inst.pending.active) { PollPending(inst); }
            if (!inst.pendingMontages.empty()) { PollPendingMontages(inst); }
            if (!inst.bound || !inst.bound->skeleton) { continue; }

            bool isAdvancing = false;
            if (simulating && clampedDt > 0.f) {
                if (inst.spec.mode == AnimationMode::Clip) {
                    isAdvancing = inst.bound->player.IsPlaying() && inst.bound->player.GetPlayRate() > 0.f;
                } else if (inst.spec.mode == AnimationMode::Graph) {
                    isAdvancing = inst.bound->workspace.IsPlaying() && inst.bound->workspace.GetPlayRate() > 0.f;
                }
            }
            const bool hasContributors = inst.hasWorkerContributors || inst.hasMainThreadContributors;
            if (!isAdvancing && !inst.dirtyEval && !hasContributors && inst.poseRevision > 0) {
                continue;
            }

            bool skipPoseEval = false;
            if (!inst.dirtyEval && inst.poseRevision > 0) {
                if (inst.spec.lodTier == AnimLodTier::ClockOnly) {
                    skipPoseEval = true;
                } else if (inst.spec.lodTier == AnimLodTier::ReducedRate && (inst.lodTickCounter++ & 1u) != 0u) {
                    skipPoseEval = true;
                }
            }

            EvalWork w;
            w.inst                      = &inst;
            w.advanceClock              = simulating && clampedDt > 0.f;
            w.skipPoseEval              = skipPoseEval;
            w.lockRoots                 = (inst.spec.rootPolicy == AnimationRootPolicy::LockToReference ||
                                           inst.spec.rootPolicy == AnimationRootPolicy::ExtractDelta);
            w.hasWorkerContributors     = inst.hasWorkerContributors;
            w.hasMainThreadContributors = inst.hasMainThreadContributors;
            workList.push_back(w);
        }

        // Phase B: Parallel worker evaluation.
        const float               evalDt = simulating ? clampedDt : 0.f;
        const EvalDispatchOptions dispatchOpts{!worldConfig.parallelEval, worldConfig.serialThreshold, worldConfig.itemsPerChunk};
        const auto                stats = shared->scheduler.Execute(
            static_cast<uint32_t>(workList.size()), dispatchOpts, [&](uint32_t idx, AnimationWorkerScratch &scratch) {
                auto &w    = workList[idx];
                auto &inst = *w.inst;
                auto &b    = *inst.bound;

                if (inst.spec.mode == AnimationMode::ReferencePose) {
                    b.localPose = b.skeleton->GetRefPos()->transforms;
                    w.status    = AnimPose::ComputeModelMatrices(*b.skeleton, b.localPose, Transform::GetIdentity(), b.baseModels);
                } else if (inst.spec.mode == AnimationMode::Clip) {
                    if (w.skipPoseEval) {
                        b.clipEvents.Clear();
                        b.lastRootDelta = Transform::GetIdentity();
                        if (w.advanceClock) {
                            const auto adv = b.player.Advance(evalDt, 1.f, inst.actorId, &b.clipEvents);
                            if (b.clip && !b.skeleton->GetRoots().empty()) {
                                b.lastRootDelta = b.clip->ExtractRootDelta(
                                    *b.skeleton, b.skeleton->GetRoots().front()->index, adv.prevTime, adv.currTime, adv.loopedWrap);
                            }
                        }
                        w.status = AnimationStatus::Ok();
                        return;
                    }
                    EvaluateClipBound(b, evalDt, w.advanceClock, w.lockRoots, inst.actorId, scratch, w.status);
                } else if (inst.spec.mode == AnimationMode::Graph) {
                    w.status = b.workspace.TickControl(w.advanceClock ? evalDt : 0.f);
                    if (!w.status) { return; }
                    if (w.skipPoseEval) {
                        b.lastRootDelta = b.workspace.GetLastRootDelta();
                        return;
                    }
                    w.status = b.workspace.EvaluateData(scratch, b.baseModels, &b.lastRootDelta, w.lockRoots);
                }

                if (!w.status) { return; }
                if (!w.hasWorkerContributors) {
                    b.workerModels.swap(b.baseModels);
                    b.workerNormals.clear();
                    w.hasWorkerNormals = false;
                    return;
                }
                b.workerModels.assign(b.baseModels.begin(), b.baseModels.end());
                b.workerNormals.clear();
                AnimationStatus contribStatus;
                if (ApplyContributorChainRange(inst, world, worldEpoch, 0, inst.firstMainThreadStage, b.workerModels, b.workerNormals,
                                               contribStatus)) {
                    w.hasWorkerNormals = !b.workerNormals.empty();
                } else {
                    w.status = contribStatus;
                }
            });

        // Phase C: Deterministic main-thread commit & topological socket attachments.
        const auto c0 = std::chrono::steady_clock::now();
        std::sort(workList.begin(), workList.end(), [](const EvalWork &a, const EvalWork &b) { return a.inst->actorId < b.inst->actorId; });

        for (auto &w : workList) {
            auto &inst     = *w.inst;
            auto &b        = *inst.bound;
            inst.dirtyEval = false;

            if (!w.status) {
                inst.diagnostic      = w.status;
                inst.retainedVersion = !inst.frozenModels.empty();
                continue;
            }
            if (!w.skipPoseEval) {
                if (!w.hasMainThreadContributors) {
                    inst.frozenModels.swap(b.workerModels);
                    if (w.hasWorkerNormals) { inst.frozenNormals.swap(b.workerNormals); }
                    else                    { inst.frozenNormals.clear(); }
                    ++inst.poseRevision;
                    inst.diagnostic      = AnimationStatus::Ok();
                    inst.retainedVersion = false;
                } else {
                    b.commitModels.assign(b.workerModels.begin(), b.workerModels.end());
                    if (w.hasWorkerNormals) { b.commitNormals.assign(b.workerNormals.begin(), b.workerNormals.end()); }
                    else                    { b.commitNormals.clear(); }
                    AnimationStatus mtStatus;
                    if (ApplyContributorChainRange(inst, world, worldEpoch, inst.firstMainThreadStage, inst.contributors.size(), b.commitModels,
                                                   b.commitNormals, mtStatus)) {
                        inst.frozenModels.swap(b.commitModels);
                        inst.frozenNormals.swap(b.commitNormals);
                        ++inst.poseRevision;
                        inst.diagnostic      = AnimationStatus::Ok();
                        inst.retainedVersion = false;
                    } else {
                        inst.diagnostic      = mtStatus;
                        inst.retainedVersion = !inst.frozenModels.empty();
                    }
                }
            }

            if (inst.spec.mode == AnimationMode::Clip) {
                if (!b.clipEvents.events.empty()) { inst.lastEvents = b.clipEvents.events; }
                else                              { inst.lastEvents.clear(); }
            } else if (inst.spec.mode == AnimationMode::Graph) {
                const auto &ev = b.workspace.GetEventQueue().events;
                if (!ev.empty()) { inst.lastEvents = ev; }
                else             { inst.lastEvents.clear(); }
            } else {
                inst.lastEvents.clear();
            }
        }

        auto lookupPose = [this](const Uuid &targetActor, AttachmentTargetPoseView &out) -> bool {
            const auto it = instances.find(targetActor);
            if (it == instances.end() || !it->second->bound || !it->second->bound->skeleton) {
                return false;
            }
            const auto &targetInst     = *it->second;
            out.skeleton               = targetInst.bound->skeleton.Get();
            out.models                 = &targetInst.frozenModels;
            out.skeletonLayout         = targetInst.bound->skeleton->GetLayoutSignature();
            out.skeletonSocketRevision = targetInst.bound->skeleton->GetSocketRevision();
            out.dynamicSocketVersion   = targetInst.dynamicSocketVersion;
            out.hasDynamicSockets      = !targetInst.dynamicSockets.empty();
            return true;
        };

        lastAttachmentCount = 0;
        if (!attachedActors.empty() && hostQuery != nullptr) {
            lastAttachmentCount = attachmentResolver.Resolve(*world, attachedActors, clampedDt, lookupPose, *hostQuery);
        }

        // Dispatch resolved animation notifies deterministically by Actor UUID onto WorldSignalEvent.
        attachmentsDirtyFromSignal = false;
        for (auto &w : workList) {
            auto &inst = *w.inst;
            if (!inst.lastEvents.empty()) {
                DispatchActorEvents(inst, inst.lastEvents);
            }
        }

        // If any attachment signalBinding fired during Phase C dispatch, re-resolve immediately on the same frame.
        if (attachmentsDirtyFromSignal && hostQuery != nullptr) {
            attachmentsDirtyFromSignal = false;
            attachedActors.clear();
            for (const auto &actorPtr : world->GetActors()) {
                Actor *actor = actorPtr.get();
                if (actor == nullptr) {
                    continue;
                }
                if (auto *att = actor->GetComponent<SocketAttachmentComponent>(); att != nullptr && att->IsEnabled()) {
                    attachedActors.push_back(actor);
                }
            }
            if (!attachedActors.empty()) {
                lastAttachmentCount = attachmentResolver.Resolve(*world, attachedActors, 0.f, lookupPose, *hostQuery);
            }
        }

        const auto c1   = std::chrono::steady_clock::now();
        lastEvalStats   = stats;
        lastCommitCpuMs = std::chrono::duration<double, std::milli>(c1 - c0).count();
    }

} // namespace sky::animation
