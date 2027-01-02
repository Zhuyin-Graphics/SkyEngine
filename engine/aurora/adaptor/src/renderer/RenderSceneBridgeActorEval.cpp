#include "RenderSceneBridgeImpl.h"

#include <aurora/adaptor/components/DirectLightComponent.h>
#include <aurora/adaptor/components/InstancedStaticMeshComponent.h>
#include <aurora/adaptor/components/LodGroupComponent.h>
#include <aurora/adaptor/components/PointLightComponent.h>
#include <aurora/adaptor/components/SpotLightComponent.h>
#include <aurora/adaptor/components/StaticMeshComponent.h>
#include <aurora/adaptor/renderer/ISceneLightInputProvider.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <framework/interface/Interface.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace sky::aurora {

    std::shared_ptr<const SceneMeshResources> RenderSceneBridge::Impl::ResolveSkeletal(Actor                           &actor,
                                                                                       const Uuid                      &type,
                                                                                       const SkeletalMeshComponentData &config,
                                                                                       const Matrix4                   &matrix,
                                                                                       CreateRenderEntity              &state)
    {
        auto &instance = skeletal[{actor.GetUuid(), type}];
        if (instance.config != config) {
            instance        = SkeletalInstance{};
            instance.config = config;
        }
        const auto resolved    = resources->ResolveSkeletal(config.mesh.GetId(), config.material.GetId(), config.skin.GetId(), config.skeleton.GetId(), info);
        bool       retained    = true;
        bool       posePending = false;
        if (const auto *error = std::get_if<RendererError>(&resolved)) {
            issues.push_back(*error);
        } else if (const auto *ready = std::get_if<std::shared_ptr<const SceneSkeletalResources>>(&resolved); ready && *ready) {
            const auto &candidate = **ready;
            const auto  applyPose = [&](std::span<const Matrix4> models, std::span<const Matrix4> modelNormals, const Uuid &poseGeneration,
                                        uint64_t poseRevision) -> bool {
                const bool needsRebuild = instance.resources != *ready || !instance.skinning ||
                                          instance.skinning->instanceGeneration != poseGeneration || instance.skinning->poseRevision != poseRevision;
                if (!modelNormals.empty() &&
                    (modelNormals.size() != candidate.binding->targetBoneCount ||
                     !std::all_of(modelNormals.begin(), modelNormals.end(), detail::ValidNormalMatrix))) {
                    issues.push_back(
                        {RendererErrorCode::INVALID_ARGUMENT, "Model normal transforms have invalid bone count or singular/nonfinite values"});
                    return false;
                }
                if (needsRebuild) {
                    auto next                = std::make_shared<RenderSkinningData>();
                    next->binding            = candidate.binding->key;
                    next->worldEpoch         = world->GetRuntimeId();
                    next->instanceGeneration = poseGeneration;
                    next->poseRevision       = poseRevision;
                    const auto status        = BuildSkinningPaletteWithNormalsAndBounds(*candidate.binding, candidate.slotBounds, models, modelNormals,
                                                                                        next->matrices, next->bounds);
                    if (!status) {
                        issues.push_back({RendererErrorCode::INVALID_ARGUMENT, status.message});
                        return false;
                    }
                    instance.resources = *ready;
                    instance.skinning  = std::move(next);
                }
                instance.world = matrix;
                retained       = false;
                return true;
            };
            const bool tupleValid = candidate.binding && candidate.geometry && candidate.skeleton.asset == config.skeleton.GetId() &&
                                    candidate.binding->key.mesh == config.mesh.GetId() && candidate.binding->key.skin == config.skin.GetId() &&
                                    candidate.binding->key.skeleton == config.skeleton.GetId() &&
                                    candidate.binding->key.skeletonGeneration == candidate.skeleton.generation &&
                                    candidate.binding->key.skeletonRevision == candidate.skeleton.revision &&
                                    candidate.binding->key.skeletonLayout == candidate.skeleton.layout;
            if (!tupleValid) {
                issues.push_back({RendererErrorCode::INVALID_ARGUMENT, "Skeletal source returned an incompatible resource tuple"});
            } else if (config.pose == SkeletalPoseMode::ReferencePose) {
                applyPose(candidate.referenceModels, {}, instance.generation, 1);
            } else if (config.pose == SkeletalPoseMode::SameActorAnimation || config.pose == SkeletalPoseMode::FollowActorPose) {
                const auto *source      = Interface<ISkeletalPoseSource>::Get()->GetApi();
                Uuid        poseActorId = actor.GetUuid();
                if (config.pose == SkeletalPoseMode::FollowActorPose) {
                    if (config.poseTargetActor) {
                        poseActorId = config.poseTargetActor;
                    } else if (auto *tr = actor.GetComponent<TransformComponent>(); tr && tr->GetParent() && tr->GetParent()->GetActor()) {
                        poseActorId = tr->GetParent()->GetActor()->GetUuid();
                    } else {
                        poseActorId = {};
                    }
                }
                if (!source) {
                    issues.push_back({RendererErrorCode::UNSUPPORTED, "Animated pose mode requires an animation pose provider"});
                } else if (!poseActorId) {
                    issues.push_back({RendererErrorCode::INVALID_ARGUMENT, "FollowActorPose has no poseTargetActor or parent actor"});
                } else {
                    struct PoseInspectContext {
                        World                      *world;
                        Uuid                        poseActorId;
                        const SkeletalRigVersion   *skeleton;
                        bool                       *posePending;
                        std::vector<RendererError> *issues;
                        decltype(applyPose)        *apply;
                    } ctx{world.Get(), poseActorId, &candidate.skeleton, &posePending, &issues, &applyPose};
                    source->InspectPose(
                        world.Get(), poseActorId, candidate.skeleton,
                        [](const SkeletalPoseView &pose, void *user) {
                            auto      &c       = *static_cast<PoseInspectContext *>(user);
                            const bool current = pose.instance.world == c.world && pose.instance.worldEpoch == c.world->GetRuntimeId() &&
                                                 pose.instance.actor == c.poseActorId && pose.instance.generation;
                            *c.posePending     = current && pose.state == SkeletalPoseState::Pending;
                            const bool valid   = current && pose.state == SkeletalPoseState::Ready && pose.skeleton == *c.skeleton && pose.revision;
                            if (valid) {
                                if (pose.retainedVersion) {
                                    c.issues->push_back({RendererErrorCode::INVALID_ARGUMENT,
                                                         "Animation retains an older complete version: " + std::string(pose.diagnostic)});
                                }
                                (*c.apply)(pose.models, pose.modelNormals, pose.instance.generation, pose.revision);
                            } else if (!*c.posePending) {
                                c.issues->push_back({RendererErrorCode::INVALID_ARGUMENT,
                                                     "Animation pose is unavailable or incompatible with the render rig: " +
                                                         std::string(pose.diagnostic)});
                            }
                        },
                        &ctx);
                }
            } else {
                issues.push_back({RendererErrorCode::INVALID_ARGUMENT, "Unknown skeletal pose mode"});
            }
        }
        if (!instance.resources || !instance.skinning) {
            return {};
        }
        if (retained && !posePending) {
            issues.push_back({RendererErrorCode::INVALID_ARGUMENT, "Skeletal instance retains its previous complete resource and pose tuple"});
        }
        state.world    = instance.world;
        state.skinning = instance.skinning;
        return instance.resources->geometry;
    }

    void RenderSceneBridge::Impl::EvaluateActor(Actor                      &actor,
                                                bool                        collectGeometry,
                                                FramePacket                &packet,
                                                SceneId                     scene,
                                                const ComponentResourceMap &prevResources,
                                                ActorEvalResult            &out)
    {
        const Uuid actorId = actor.GetUuid();
        const auto watch   = watches.find(actorId);
        const auto matrix  = watch != watches.end() ? watch->second->Read() : detail::ActorWorldMatrix(actor);
        const auto add     = [&](const Key &key, CreateRenderEntity next) {
            out.emittedKeys.push_back(key);
            if (const auto error = Upsert(packet, scene, key, std::move(next))) {
                issues.push_back(*error);
                out.keepDirty = true;
                return false;
            }
            return true;
        };
        const auto validateResources = [&](const SceneMeshResources &res) -> bool {
            if (res.parts.size() > 8192) {
                issues.push_back({.code = RendererErrorCode::OUT_OF_MEMORY, .message = "Scene mesh part budget exceeded"});
                out.keepDirty = true;
                return false;
            }
            const auto validKey = [](const RenderResourceBinding &binding) {
                return static_cast<bool>(binding.resource.product) && binding.resource.revision != 0u;
            };
            const bool partsValid =
                (res.parts.empty() || !res.meshes.empty()) &&
                std::all_of(res.parts.begin(), res.parts.end(), [&](const auto &part) {
                    return validKey(part.mesh) && validKey(part.material) && part.meshHandle.IsValid() && part.materialHandle.IsValid();
                });
            if (!partsValid) {
                issues.push_back(
                    {.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Scene source returned missing or stale resource versions"});
                out.keepDirty = true;
                return false;
            }
            return true;
        };
        for (const auto &[type, component] : actor.GetComponents()) {
            const bool isStatic    = type == TypeInfo<StaticMeshComponent>::RegisteredId();
            const bool isInstanced = type == TypeInfo<InstancedStaticMeshComponent>::RegisteredId();
            const bool isSkeletal  = type == TypeInfo<SkeletalMeshComponent>::RegisteredId();
            const bool isLodGroup  = type == TypeInfo<LodGroupComponent>::RegisteredId();
            if (isStatic || isSkeletal) {
                if (isSkeletal) {
                    skeletalActors.insert(actorId);
                }
                const bool                       skinned = isSkeletal;
                StaticMeshComponentData          data;
                const SkeletalMeshComponentData *skinConfig = nullptr;
                if (skinned) {
                    skinConfig = &static_cast<const SkeletalMeshComponent &>(*component).GetData();
                    data       = {skinConfig->mesh, skinConfig->material, skinConfig->castShadow, skinConfig->receiveShadow};
                } else {
                    data = static_cast<const StaticMeshComponent &>(*component).GetData();
                }
                if (!data.mesh) {
                    continue;
                }
                SceneActorGeometryRecord *instance = nullptr;
                if (collectGeometry) {
                    instance            = &out.emittedGeometry.emplace_back();
                    instance->actor     = actorId;
                    instance->component = type;
                    instance->mesh      = data.mesh.GetId();
                    instance->material  = data.material.GetId();
                    instance->world     = matrix;
                }
                CreateRenderEntity  skeletalState;
                SceneResourceResult result;
                if (skinned) {
                    result = ResolveSkeletal(actor, type, *skinConfig, matrix, skeletalState);
                } else {
                    result = resources->ResolveMesh(data.mesh.GetId(), data.material.GetId(), info);
                }
                if (instance) {
                    instance->bounds = skinned && skeletalState.skinning ? std::optional<AABB>{skeletalState.skinning->bounds}
                                                                         : resources->MeshBounds(data.mesh.GetId());
                    if (skinned) {
                        instance->state      = SceneActorGeometryState::UNSUPPORTED;
                        instance->message    = "Skeletal geometry supports bounds only; exact picking and highlight are unsupported";
                        instance->selectable = false;
                        instance->occluder   = false;
                        instance->world      = skeletalState.world;
                    }
                }
                if (const auto *error = std::get_if<RendererError>(&result)) {
                    issues.push_back(*error);
                    out.keepDirty = true;
                    if (instance) {
                        instance->state =
                            error->code == RendererErrorCode::UNSUPPORTED ? SceneActorGeometryState::UNSUPPORTED : SceneActorGeometryState::ERROR;
                        instance->message = error->message;
                    }
                    continue;
                }
                const auto *ready = std::get_if<std::shared_ptr<const SceneMeshResources>>(&result);
                if ((ready == nullptr) || !*ready) {
                    out.keepDirty = true;
                    if (!skinned) {
                        PreservePendingComponent(packet, scene, actorId, type, {data.mesh.GetId(), data.material.GetId()}, matrix, prevResources,
                                                 out);
                    }
                    continue;
                }
                if (instance) {
                    instance->state   = SceneActorGeometryState::ERROR;
                    instance->message = "Scene resources failed validation";
                }
                if (!validateResources(**ready)) {
                    continue;
                }
                if (instance) {
                    instance->state     = skinned ? SceneActorGeometryState::UNSUPPORTED : SceneActorGeometryState::READY;
                    instance->resources = *ready;
                    if (!skinned) {
                        instance->message.clear();
                    } else {
                        instance->message = "Skeletal geometry supports bounds only; exact picking and highlight are unsupported";
                    }
                }
                out.retainedResources.push_back(*ready);
                if (!skinned) {
                    out.componentResources[type] = {.binding = {data.mesh.GetId(), data.material.GetId()}, .resources = {*ready}};
                }
                for (const auto &part : (*ready)->parts) {
                    CreateRenderEntity next = skinned ? skeletalState : CreateRenderEntity{};
                    if (!skinned) {
                        next.world = matrix;
                    }
                    next.mesh = RenderMeshDesc{.mesh           = part.mesh,
                                               .material       = part.material,
                                               .subMesh        = part.part,
                                               .castShadow     = data.castShadow,
                                               .receiveShadow  = data.receiveShadow,
                                               .meshHandle     = part.meshHandle,
                                               .materialHandle = part.materialHandle};
                    if (!add({actorId, type, part.part, 0}, std::move(next)) && instance) {
                        instance->state   = SceneActorGeometryState::ERROR;
                        instance->message = issues.back().message;
                    }
                }
            } else if (isLodGroup) {
                lodGroupActors.insert(actorId);
                const auto &lodComp = static_cast<const LodGroupComponent &>(*component);
                const auto &lodData = lodComp.GetData();
                if (!lodData.lodGroup) {
                    (void)lodComp.PollLodGroupNonBlocking();
                    continue;
                }
                std::string lodError;
                const auto  prep = lodComp.PollLodGroupNonBlocking(&lodError);
                if (prep == ComponentPreparation::Failed) {
                    issues.push_back({.code    = RendererErrorCode::INVALID_ARGUMENT,
                                      .message = std::string("LodGroup asset failed to load: ") +
                                                 AssetLoadErrorToString(lodComp.GetLodGroupLoadErrorNonBlocking())});
                    continue;
                }
                const AssetBindingTuple lodBinding{lodData.lodGroup.GetId(), Uuid{}};
                if (prep == ComponentPreparation::Preparing) {
                    out.keepDirty = true;
                    PreservePendingComponent(packet, scene, actorId, type, lodBinding, matrix, prevResources, out);
                    continue;
                }
                const auto *asset = lodComp.TryGetLodGroupAssetNonBlocking();
                if (!asset || asset->Data().levels.empty()) {
                    continue;
                }
                struct CandidateLodLevel {
                    uint32_t levelIndex = 0;
                    float    screenSize = 1.f;
                    Uuid     meshId;
                };
                std::vector<CandidateLodLevel> sortedLevels;
                sortedLevels.reserve(asset->Data().levels.size());
                for (uint32_t levelIdx = 0; levelIdx < static_cast<uint32_t>(asset->Data().levels.size()); ++levelIdx) {
                    const auto &level = asset->Data().levels[levelIdx];
                    if (!level.mesh)
                        continue;
                    if (!std::isfinite(level.screenSize) || level.screenSize < 0.f) {
                        issues.push_back({.code = RendererErrorCode::INVALID_ARGUMENT, .message = "LodGroup level has invalid screenSize threshold"});
                        continue;
                    }
                    sortedLevels.push_back({levelIdx, level.screenSize, level.mesh});
                }
                std::stable_sort(sortedLevels.begin(), sortedLevels.end(),
                                 [](const CandidateLodLevel &a, const CandidateLodLevel &b) { return a.screenSize > b.screenSize; });

                struct ResolvedLodLevel {
                    uint32_t                                  levelIndex = 0;
                    float                                     screenSize = 1.f;
                    Uuid                                      meshId;
                    std::shared_ptr<const SceneMeshResources> resources;
                };
                std::vector<ResolvedLodLevel> resolvedLevels;
                resolvedLevels.reserve(sortedLevels.size());
                SceneActorGeometryRecord *instance = nullptr;
                if (collectGeometry && !sortedLevels.empty()) {
                    instance            = &out.emittedGeometry.emplace_back();
                    instance->actor     = actorId;
                    instance->component = type;
                    instance->mesh      = sortedLevels.front().meshId;
                    instance->world     = matrix;
                }
                bool anyLevelPending = false;
                bool anyLevelError   = false;
                for (size_t i = 0; i < sortedLevels.size(); ++i) {
                    const auto &level       = sortedLevels[i];
                    const bool  isBaseLevel = (i == 0u);
                    auto        result      = resources->ResolveMesh(level.meshId, {}, info);
                    if (isBaseLevel && instance) {
                        instance->bounds = resources->MeshBounds(level.meshId);
                    }
                    if (const auto *error = std::get_if<RendererError>(&result)) {
                        anyLevelError = true;
                        issues.push_back(*error);
                        out.keepDirty = true;
                        if (isBaseLevel && instance) {
                            instance->state =
                                error->code == RendererErrorCode::UNSUPPORTED ? SceneActorGeometryState::UNSUPPORTED : SceneActorGeometryState::ERROR;
                            instance->message = error->message;
                        }
                        continue;
                    }
                    const auto *ready = std::get_if<std::shared_ptr<const SceneMeshResources>>(&result);
                    if ((ready == nullptr) || !*ready) {
                        anyLevelPending = true;
                        out.keepDirty   = true;
                        continue;
                    }
                    if (!validateResources(**ready)) {
                        anyLevelError = true;
                        continue;
                    }
                    if (isBaseLevel && instance) {
                        instance->state     = SceneActorGeometryState::READY;
                        instance->resources = *ready;
                        instance->message.clear();
                    }
                    resolvedLevels.push_back({level.levelIndex, level.screenSize, level.meshId, *ready});
                }
                if (anyLevelPending && !anyLevelError && HasActiveComponentKeys(actorId, type)) {
                    PreservePendingComponent(packet, scene, actorId, type, lodBinding, matrix, prevResources, out);
                    continue;
                }
                if (!resolvedLevels.empty()) {
                    auto &compEntry   = out.componentResources[type];
                    compEntry.binding = lodBinding;
                    for (const auto &resolved : resolvedLevels) {
                        out.retainedResources.push_back(resolved.resources);
                        compEntry.resources.push_back(resolved.resources);
                    }
                }
                if (!resolvedLevels.empty()) {
                    const auto &baseLevel = resolvedLevels.front();
                    for (size_t partIdx = 0; partIdx < baseLevel.resources->parts.size(); ++partIdx) {
                        const auto     &basePart = baseLevel.resources->parts[partIdx];
                        RenderMeshDesc  meshDesc{
                             .mesh           = basePart.mesh,
                             .material       = basePart.material,
                             .subMesh        = basePart.part,
                             .castShadow     = lodData.castShadow,
                             .receiveShadow  = lodData.receiveShadow,
                             .meshHandle     = basePart.meshHandle,
                             .materialHandle = basePart.materialHandle,
                        };
                        meshDesc.lodChain.reserve(resolvedLevels.size());
                        for (const auto &level : resolvedLevels) {
                            const SceneResourcePart *matchedPart = nullptr;
                            for (const auto &candidate : level.resources->parts) {
                                if (candidate.part == basePart.part) {
                                    matchedPart = &candidate;
                                    break;
                                }
                            }
                            if (!matchedPart && partIdx < level.resources->parts.size()) {
                                matchedPart = &level.resources->parts[partIdx];
                            }
                            if (!matchedPart && !level.resources->parts.empty()) {
                                matchedPart = &level.resources->parts.front();
                            }
                            if (!matchedPart) {
                                continue;
                            }
                            meshDesc.lodChain.push_back(RenderMeshLodEntry{
                                .mesh                = matchedPart->mesh,
                                .material            = matchedPart->material,
                                .subMesh             = matchedPart->part,
                                .lodIndex            = 0u,
                                .screenSizeThreshold = level.screenSize,
                                .meshHandle          = matchedPart->meshHandle,
                                .materialHandle      = matchedPart->materialHandle,
                            });
                        }
                        CreateRenderEntity next;
                        next.world                      = matrix;
                        next.visibility.minDrawDistance = 0.f;
                        next.visibility.maxDrawDistance = 0.f;
                        next.mesh                       = std::move(meshDesc);
                        if (!add({actorId, type, basePart.part, 0}, std::move(next)) && instance) {
                            instance->state   = SceneActorGeometryState::ERROR;
                            instance->message = issues.back().message;
                        }
                    }
                }
            } else if (isInstanced) {
                const auto &instData = static_cast<const InstancedStaticMeshComponent &>(*component).GetData();
                if (!instData.mesh || instData.transforms.empty())
                    continue;
                auto result = resources->ResolveInstancedMesh(instData.mesh.GetId(), instData.material.GetId(), info);
                if (const auto *error = std::get_if<RendererError>(&result)) {
                    issues.push_back(*error);
                    out.keepDirty = true;
                    continue;
                }
                const AssetBindingTuple instBinding{instData.mesh.GetId(), instData.material.GetId()};
                const auto             *ready = std::get_if<std::shared_ptr<const SceneMeshResources>>(&result);
                if ((ready == nullptr) || !*ready) {
                    out.keepDirty = true;
                    PreservePendingComponent(packet, scene, actorId, type, instBinding, matrix, prevResources, out);
                    continue;
                }
                if (!validateResources(**ready)) {
                    continue;
                }
                const auto batchKey  = std::pair{actorId, type};
                auto      &cached    = instancedBatches[batchKey];
                const bool unchanged = cached && cached->transforms.size() == instData.transforms.size() &&
                                       std::equal(cached->transforms.begin(), cached->transforms.end(), instData.transforms.begin(),
                                                  [](const Matrix4 &a, const Matrix4 &b) {
                                                      return std::equal(std::begin(a.v), std::end(a.v), std::begin(b.v));
                                                  });
                if (!unchanged) {
                    auto nextBatch        = std::make_shared<RenderInstanceData>();
                    nextBatch->revision   = ++nextInstanceBatchRevision;
                    nextBatch->transforms = instData.transforms;
                    cached                = std::move(nextBatch);
                }
                out.retainedResources.push_back(*ready);
                out.componentResources[type] = {.binding = instBinding, .resources = {*ready}};
                for (const auto &part : (*ready)->parts) {
                    CreateRenderEntity next;
                    next.world                      = matrix;
                    next.visibility.minDrawDistance = instData.minDrawDistance;
                    next.visibility.maxDrawDistance = instData.maxDrawDistance;
                    next.mesh                       = RenderMeshDesc{.mesh           = part.mesh,
                                                                     .material       = part.material,
                                                                     .subMesh        = part.part,
                                                                     .castShadow     = instData.castShadow,
                                                                     .receiveShadow  = instData.receiveShadow,
                                                                     .meshHandle     = part.meshHandle,
                                                                     .materialHandle = part.materialHandle};
                    next.instances                  = cached;
                    add({actorId, type, part.part, 0}, std::move(next));
                }
            } else {
                CreateRenderEntity next;
                next.world           = matrix;
                next.visibility.tags = 0;
                RenderLightDesc light;
                if (type == TypeInfo<PointLightComponent>::RegisteredId()) {
                    const auto &data = static_cast<const PointLightComponent &>(*component).GetData();
                    light.color      = data.color;
                    light.intensity  = data.intensity;
                    light.unit       = data.unit;
                    light.range      = data.range;
                } else if (type == TypeInfo<DirectLightComponent>::RegisteredId()) {
                    directLightActors.insert(actorId);
                    const auto &data               = static_cast<const DirectLightComponent &>(*component).GetData();
                    light.color                    = data.color;
                    light.intensity                = data.intensity;
                    light.unit                     = data.unit;
                    light.kind                     = RenderLightKind::DIRECTIONAL;
                    light.castShadow               = data.castShadow;
                    light.shadowDistance           = data.shadowDistance;
                    light.shadowCascadeCount       = data.shadowCascadeCount;
                    light.shadowResolution         = data.shadowResolution;
                    light.shadowSplitLambda        = data.shadowSplitLambda;
                    light.shadowTransitionFraction = data.shadowTransitionFraction;
                    light.shadowFadeFraction       = data.shadowFadeFraction;
                    light.shadowDepthBias          = data.shadowDepthBias;
                    light.shadowSlopeBias          = data.shadowSlopeBias;
                    light.shadowNormalBias         = data.shadowNormalBias;
                } else if (type == TypeInfo<SpotLightComponent>::RegisteredId()) {
                    const auto &data     = static_cast<const SpotLightComponent &>(*component).GetData();
                    light.color          = data.color;
                    light.intensity      = data.intensity;
                    light.unit           = data.unit;
                    light.range          = data.range;
                    light.kind           = RenderLightKind::SPOT;
                    light.innerConeAngle = data.innerConeAngle;
                    light.outerConeAngle = data.outerConeAngle;
                } else {
                    if (type == TypeInfo<EnvironmentComponent>::RegisteredId()) {
                        environmentActors.insert(actorId);
                    }
                    continue;
                }
                light.direction = detail::LightDirection(matrix);
                if (light.kind == RenderLightKind::DIRECTIONAL) {
                    if (auto *provider = Interface<ISceneLightInputProvider>::Get()->GetApi()) {
                        auto input = provider->Evaluate(world->GetRuntimeId(), actorId, light);
                        if (const auto *error = std::get_if<RendererError>(&input)) {
                            issues.push_back(*error);
                            out.emittedKeys.push_back({actorId, type, 0, 0});
                            out.keepDirty = true;
                            continue;
                        }
                        if (const auto &overrideValue = std::get<std::optional<RenderLightDesc>>(input))
                            light = *overrideValue;
                    }
                }
                next.light = light;
                add({actorId, type, 0, 0}, std::move(next));
            }
        }
    }

    void RenderSceneBridge::Impl::EvaluateEnvironment(FramePacket &packet, ViewportId output)
    {
        std::vector<std::shared_ptr<const SceneImageResources>> nextEnvImages;
        if (world && output.IsValid()) {
            if (environmentWorld != world->GetRuntimeId()) {
                retainedEnvironment.reset();
                environmentWorld = world->GetRuntimeId();
                environmentActor = {};
            }
            const EnvironmentComponent *environment = nullptr;
            uint32_t                    count       = 0;
            Uuid                        actorId;
            bool                        retainedOwnerPresent = false;
            for (auto it = environmentActors.begin(); it != environmentActors.end();) {
                auto       *actor     = world->GetActorByUuid(*it);
                const auto *component = actor ? actor->GetComponent<EnvironmentComponent>() : nullptr;
                if (!component) {
                    it = environmentActors.erase(it);
                    continue;
                }
                environment = component;
                actorId     = actor->GetUuid();
                retainedOwnerPresent |= actorId == environmentActor;
                ++count;
                ++it;
            }
            if (!retainedOwnerPresent)
                retainedEnvironment.reset();
            const auto makeViewSettings = [](const EnvironmentData &data) {
                return SceneViewSettings{.hdr                          = data.hdr ? 1u : 0u,
                                         .exposure                     = data.exposure,
                                         .environmentIntensity         = data.enabled ? data.intensity : 0.f,
                                         .exposureMode                 = data.exposureMode,
                                         .lensTransmittance            = data.lensTransmittance,
                                         .toneMap                      = data.toneMap,
                                         .atmosphereMultipleScattering = data.atmosphereMultipleScattering ? 1u : 0u,
                                         .cloudMultipleScattering      = data.cloudMultipleScattering ? 1u : 0u,
                                         .groundAlbedo                 = data.groundAlbedo,
                                         .environmentEnabled           = data.enabled ? 1u : 0u,
                                         .gi                           = data.gi,
                                         .tsaa                         = data.tsaa,
                                         .bloom                        = data.bloom};
            };
            if (count > 1) {
                issues.push_back({.code = RendererErrorCode::INVALID_ARGUMENT, .message = "World requires at most one environment component"});
            } else if (environment != nullptr) {
                const auto             &data         = environment->GetData();
                const SceneViewSettings viewSettings = makeViewSettings(data);
                if (const auto exposureIssue = ValidateSceneExposure(viewSettings)) {
                    issues.push_back(*exposureIssue);
                } else if (const auto giIssue = ValidateSceneGi(data.gi)) {
                    issues.push_back(*giIssue);
                } else if (const auto postIssue = ValidateScenePostProcessSettings(data.postProcess)) {
                    issues.push_back(*postIssue);
                } else if (!std::isfinite(data.intensity) || data.intensity < 0.f || data.intensity > 64.f) {
                    issues.push_back({.code    = RendererErrorCode::INVALID_ARGUMENT,
                                      .message = "Environment intensity must be finite and between 0 and 64"});
                } else {
                    retainedEnvironment = data;
                    environmentActor    = actorId;
                }
            }
            if (retainedEnvironment) {
                const auto             &data         = *retainedEnvironment;
                const SceneViewSettings viewSettings = makeViewSettings(data);
                const std::array        ids{data.diffuseIrradiance.GetId(), data.specularEnvironment.GetId(), data.brdfIntegration.GetId()};
                SceneEnvironmentInputs  images;
                for (size_t i = 0; i < ids.size(); ++i) {
                    if (!data.enabled || !ids[i]) {
                        continue;
                    }
                    const auto result = resources->ResolveImage(ids[i], info);
                    if (const auto *error = std::get_if<RendererError>(&result)) {
                        issues.push_back(*error);
                        continue;
                    }
                    const auto *ready = std::get_if<std::shared_ptr<const SceneImageResources>>(&result);
                    if ((ready == nullptr) || !*ready) {
                        continue;
                    }
                    const auto &img = **ready;
                    if (!img.resource.product || (img.resource.revision == 0u) || img.layout.arrayLayers != 1 || !RenderImageByteSize(img.layout)) {
                        issues.push_back({.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment source returned an invalid image version"});
                        continue;
                    }
                    images[i] = img.resource;
                    nextEnvImages.push_back(*ready);
                }
                packet.extensions.push_back(SceneViewInput(Name("aurora.scene"), output, viewSettings, images));
                if (data.hdr && data.postProcess.AnyEnabled()) {
                    packet.extensions.push_back(ScenePostProcessInput(Name("aurora.scene"), output, data.postProcess));
                }
            }
        }
        retainedEnvironmentImages = std::move(nextEnvImages);
    }

} // namespace sky::aurora
