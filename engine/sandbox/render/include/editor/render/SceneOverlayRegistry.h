//
// Created on 2026/10/30.
//

#pragma once

#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/SceneEntityIdAllocator.h>
#include <core/environment/Singleton.h>
#include <memory>
#include <string>
#include <vector>

namespace sky::editor {

    struct SceneOverlayContext {
        World                                        *world = nullptr;
        aurora::RendererInfo                          info;
        aurora::RenderEntityRef                       entity;
        std::shared_ptr<aurora::ISceneResourceSource> resources;
    };

    class ISceneOverlay {
    public:
        virtual ~ISceneOverlay()                                                             = default;
        virtual void Append(aurora::FramePacket &packet, const SceneOverlayContext &context) = 0;
        virtual void Retire(aurora::FramePacket &packet)                                     = 0;
        virtual void OnEvent(const aurora::RendererEvent &event)                             = 0;
        virtual void OnRendererStopped()                                                     = 0;
    };

    // Host-thread callbacks run once while recording a new packet; BUSY retries reuse that packet.
    // Shares SceneEntityIdAllocator with RenderSceneBridge so overlay and scene entities never collide.
    class SceneOverlayRegistry : public Singleton<SceneOverlayRegistry> {
        friend class Singleton<SceneOverlayRegistry>;

    public:
        bool Add(std::string id, std::shared_ptr<ISceneOverlay> overlay);
        void Remove(const std::string &id);
        void Append(aurora::FramePacket                                   &packet,
                    aurora::SceneId                                        scene,
                    World                                                 *world,
                    aurora::RendererInfo                                   info,
                    const std::shared_ptr<aurora::ISceneResourceSource>   &resources,
                    const std::shared_ptr<aurora::SceneEntityIdAllocator> &entityIds = {});
        void OnEvent(const aurora::RendererEvent &event);
        void OnRendererStopped();

    private:
        struct Entry {
            uint64_t                                        token = 0;
            std::shared_ptr<ISceneOverlay>                  overlay;
            std::string                                     id;
            aurora::SceneId                                 scene;
            aurora::RenderEntityId                          entity;
            std::shared_ptr<aurora::SceneEntityIdAllocator> allocator;
            bool                                            entityCreated = false;
            bool                                            retiring      = false;
        };
        struct PendingRelease {
            aurora::SceneId                                 scene;
            aurora::RenderEntityId                          entity;
            std::shared_ptr<aurora::SceneEntityIdAllocator> allocator;
        };
        Entry                                          *FindEntry(uint64_t token);
        void                                            ReleaseEntry(Entry &entry, bool deferIfCreated);
        uint64_t                                        nextToken = 1;
        std::vector<Entry>                              entries;
        std::vector<PendingRelease>                     pendingReleases;
        std::shared_ptr<aurora::SceneEntityIdAllocator> fallbackAllocator = std::make_shared<aurora::SceneEntityIdAllocator>();
    };

} // namespace sky::editor
