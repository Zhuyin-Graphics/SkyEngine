#pragma once

#include <core/math/Matrix4.h>
#include <core/util/Uuid.h>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sky::aurora {
    enum class SkeletalPoseState : uint8_t { Pending, Ready, Error };
    struct SkeletalPoseIdentity {
        const void *world = nullptr;
        Uuid        worldEpoch;
        Uuid        actor;
        Uuid        generation;
    };
    struct SkeletalRigVersion {
        Uuid     asset;
        Uuid     generation;
        uint64_t revision                                     = 0;
        uint64_t layout                                       = 0;
        bool     operator==(const SkeletalRigVersion &) const = default;
    };
    struct SkeletalPoseResult {
        SkeletalPoseState    state = SkeletalPoseState::Pending;
        std::string          diagnostic;
        SkeletalPoseIdentity instance;
        SkeletalRigVersion   skeleton;
        uint64_t             revision        = 0;
        bool                 retainedVersion = false;
        std::vector<Matrix4> models;
        // Empty uses the inverse transpose of each model; otherwise one matrix per bone.
        std::vector<Matrix4> modelNormals;
    };
    struct SkeletalPoseView {
        SkeletalPoseState        state = SkeletalPoseState::Pending;
        std::string_view         diagnostic;
        SkeletalPoseIdentity     instance;
        SkeletalRigVersion       skeleton;
        uint64_t                 revision        = 0;
        bool                     retainedVersion = false;
        std::span<const Matrix4> models;
        std::span<const Matrix4> modelNormals;
    };
    class ISkeletalPoseSource {
    public:
        virtual ~ISkeletalPoseSource() = default;
        // Main-thread discovery borrows world identity; returned matrices own their storage.
        virtual SkeletalPoseResult Describe(const void *world, const Uuid &actor) const                                  = 0;
        virtual SkeletalPoseResult Query(const SkeletalPoseIdentity &instance, const SkeletalRigVersion &skeleton) const = 0;
        // Main-thread zero-copy view over frozen pose storage; spans remain valid only during visitor invocation.
        virtual void InspectPose(const void               *world,
                                 const Uuid               &actor,
                                 const SkeletalRigVersion &expectedSkeleton,
                                 void (*visitor)(const SkeletalPoseView &, void *),
                                 void *user) const
        {
            const auto       found = Describe(world, actor);
            const auto       pose  = Query(found.instance, expectedSkeleton);
            SkeletalPoseView view;
            view.state           = pose.state;
            view.diagnostic      = pose.diagnostic;
            view.instance        = pose.instance;
            view.skeleton        = pose.skeleton;
            view.revision        = pose.revision;
            view.retainedVersion = pose.retainedVersion;
            view.models          = pose.models;
            view.modelNormals    = pose.modelNormals;
            visitor(view, user);
        }
    };
} // namespace sky::aurora
