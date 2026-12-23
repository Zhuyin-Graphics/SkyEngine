//
// Created on 2026/10/30.
//

#include <editor/render/SceneOverlayRegistry.h>

#include <algorithm>

namespace sky::editor {

    bool SceneOverlayRegistry::Add(std::string id, std::shared_ptr<ISceneOverlay> overlay)
    {
        if (id.empty() || !overlay ||
            std::ranges::any_of(entries, [&](const auto &entry) { return entry.id == id && !entry.retiring; })) {
            return false;
        }
        entries.push_back({std::move(overlay), std::move(id), {}, {}, false});
        return true;
    }

    void SceneOverlayRegistry::Remove(const std::string &id)
    {
        for (auto &entry : entries) {
            if (entry.id == id)
                entry.retiring = true;
        }
    }

    void SceneOverlayRegistry::Append(aurora::FramePacket                                   &packet,
                                      aurora::SceneId                                        scene,
                                      World                                                 *world,
                                      aurora::RendererInfo                                   info,
                                      const std::shared_ptr<aurora::ISceneResourceSource>   &resources,
                                      const std::shared_ptr<aurora::SceneEntityIdAllocator> &entityIds)
    {
        auto &allocator = entityIds ? *entityIds : *fallbackAllocator;
        for (auto &entry : entries) {
            if (entry.retiring) {
                entry.overlay->Retire(packet);
            } else {
                if (entry.scene != scene || !entry.entity.IsValid()) {
                    const auto allocated = allocator.Allocate();
                    if (!allocated) {
                        continue;
                    }
                    entry.scene  = scene;
                    entry.entity = *allocated;
                }
                entry.overlay->Append(packet, {world, info, {scene, entry.entity}, resources});
            }
        }
        std::erase_if(entries, [](const auto &entry) { return entry.retiring; });
    }

    void SceneOverlayRegistry::OnEvent(const aurora::RendererEvent &event)
    {
        for (const auto &entry : entries)
            entry.overlay->OnEvent(event);
        if (const auto *destroyed = std::get_if<aurora::SceneDestroyed>(&event)) {
            for (auto &entry : entries) {
                if (entry.scene == destroyed->scene) {
                    entry.scene  = {};
                    entry.entity = {};
                }
            }
        }
        if (std::holds_alternative<aurora::RendererStopped>(event)) {
            for (auto &entry : entries) {
                entry.scene  = {};
                entry.entity = {};
            }
            fallbackAllocator->Reset();
        }
    }

    void SceneOverlayRegistry::OnRendererStopped()
    {
        for (auto &entry : entries) {
            entry.overlay->OnRendererStopped();
            entry.scene  = {};
            entry.entity = {};
        }
        std::erase_if(entries, [](const auto &entry) { return entry.retiring; });
        fallbackAllocator->Reset();
    }

} // namespace sky::editor
