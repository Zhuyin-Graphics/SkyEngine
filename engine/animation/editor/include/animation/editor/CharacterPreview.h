#pragma once

#include <animation/IAnimationClipSource.h>
#include <animation/IAnimationInstanceControl.h>
#include <animation/IAnimationSkeletonSource.h>
#include <animation/assets/GraphAsset.h>
#include <framework/asset/AssetRef.h>
#include <core/math/Transform.h>
#include <deque>
#include <editor/core/asset/AssetPreviewProvider.h>
#include <framework/world/WorldSignal.h>

namespace sky::animation::editor {
    struct PreviewSignalRecord {
        std::string tag;
        std::string phase;
        std::string payload;
        float       normalizedTime = 0.f;
    };

    struct CharacterPreviewSettings {
        TaggedAssetRef<"AuroraMesh">     mesh;
        TaggedAssetRef<"AuroraSkin">     skin;
        TaggedAssetRef<"AuroraSkeleton"> skeleton;
        TaggedAssetRef<"AuroraMaterial"> material;
        bool                             referencePose = false, loop = true, showBones = true, showBounds = true;
        float                            rate = 1.f, scrubSeconds = 0.f;
        TaggedAssetRef<"AuroraMesh">     previewAttachmentMesh;
        TaggedAssetRef<"AuroraMaterial"> previewAttachmentMaterial;
        std::string previewAttachmentSocket;
        Transform   previewAttachmentOffset;
        bool        operator==(const CharacterPreviewSettings &rhs) const noexcept
        {
            return mesh == rhs.mesh && skin == rhs.skin && skeleton == rhs.skeleton && material == rhs.material &&
                   referencePose == rhs.referencePose && loop == rhs.loop && showBones == rhs.showBones &&
                   showBounds == rhs.showBounds && rate == rhs.rate && scrubSeconds == rhs.scrubSeconds &&
                   previewAttachmentMesh == rhs.previewAttachmentMesh &&
                   previewAttachmentMaterial == rhs.previewAttachmentMaterial &&
                   previewAttachmentSocket == rhs.previewAttachmentSocket &&
                   previewAttachmentOffset.translation.x == rhs.previewAttachmentOffset.translation.x &&
                   previewAttachmentOffset.translation.y == rhs.previewAttachmentOffset.translation.y &&
                   previewAttachmentOffset.translation.z == rhs.previewAttachmentOffset.translation.z &&
                   previewAttachmentOffset.scale.x == rhs.previewAttachmentOffset.scale.x &&
                   previewAttachmentOffset.scale.y == rhs.previewAttachmentOffset.scale.y &&
                   previewAttachmentOffset.scale.z == rhs.previewAttachmentOffset.scale.z &&
                   previewAttachmentOffset.rotation.x == rhs.previewAttachmentOffset.rotation.x &&
                   previewAttachmentOffset.rotation.y == rhs.previewAttachmentOffset.rotation.y &&
                   previewAttachmentOffset.rotation.z == rhs.previewAttachmentOffset.rotation.z &&
                   previewAttachmentOffset.rotation.w == rhs.previewAttachmentOffset.rotation.w;
        }
    };
    void            RegisterCharacterPreviewSettings();
    AnimationStatus ApplyImportedCharacterDefaults(CharacterPreviewSettings &settings);

    class CharacterPreview {
    public:
        CharacterPreview(Uuid asset, std::string type);
        ~CharacterPreview();
        void                            Configure(CharacterPreviewSettings value);
        void                            Tick(float delta);
        void                            Resize(uint32_t width, uint32_t height);
        void                            Control(AnimationControlOp op, float value = 0.f);
        void                            SetParameter(const Uuid &id, AnimationParam value);
        AnimationStatus                 FocusCharacter();
        void                            Close();
        const CharacterPreviewSettings &Settings() const
        {
            return settings;
        }
        const AnimationInstanceStatus &Playback() const
        {
            return playback;
        }
        const AnimationSourceResult<Skeleton> &Rig() const
        {
            return rig;
        }
        const std::vector<Matrix4> &BoneModels() const
        {
            return boneModels;
        }
        const std::deque<PreviewSignalRecord> &RecentSignals() const
        {
            return recentSignals;
        }
        const std::string &Diagnostic() const
        {
            return inputDiagnostic.empty() ? diagnostic : inputDiagnostic;
        }
        const sky::editor::AssetPreviewStatus &Output() const
        {
            return output;
        }
        sky::editor::EditorCamera &Camera()
        {
            return camera;
        }
        bool IsGraph() const
        {
            return type == "AnimationGraph";
        }
        bool CanPlay() const
        {
            return !settings.referencePose && playback.state == AnimationSourceState::Ready;
        }
        uint32_t selectedBone = 0;
        void     ReportError(std::string message)
        {
            inputDiagnostic = std::move(message);
        }

    private:
        class SignalListener final : public IWorldSignalListener {
        public:
            explicit SignalListener(CharacterPreview &owner) : owner(owner) {}
            void OnWorldSignal(const WorldSignal &signal) override { owner.RecordSignal(signal); }

        private:
            CharacterPreview &owner;
        };

        bool                                             BuildWorld();
        void                                             ResolveRig();
        void                                             RecordSignal(const WorldSignal &signal);
        Uuid                                             asset;
        std::string                                      type;
        WorldPtr                                         world;
        Uuid                                             actor;
        SignalListener                                   signalListener{*this};
        EventBinder<IWorldSignalListener>                signalBinder;
        std::deque<PreviewSignalRecord>                  recentSignals;
        CharacterPreviewSettings                         settings;
        bool                                             rebuild      = true;
        bool                                             frameOnReady = true;
        uint32_t                                         width = 320, height = 240;
        sky::editor::AssetPreviewHandle                  session;
        sky::editor::AssetPreviewStatus                  output;
        sky::editor::EditorCamera                        camera = sky::editor::MakeAssetPreviewCamera();
        AnimationInstanceStatus                          playback;
        AnimationSourceRequest<Skeleton>                 rigRequest;
        AnimationSourceRequest<AnimationClip>            clipRequest;
        std::shared_ptr<Asset<GraphAsset>>               graphAsset;
        AnimationSourceResult<Skeleton>                  rig;
        Uuid                                             requestedRig;
        uint64_t                                         rigSerial = 0, graphSerial = 0;
        std::vector<Matrix4>                             boneModels;
        std::deque<std::pair<AnimationControlOp, float>> controls;
        std::vector<std::pair<Uuid, AnimationParam>>     parameters;
        std::string                                      diagnostic;
        std::string                                      inputDiagnostic;
    };
} // namespace sky::animation::editor
