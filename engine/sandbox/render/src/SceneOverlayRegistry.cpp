//
// Created on 2026/10/30.
//

#include <editor/render/SceneOverlayRegistry.h>

#include <algorithm>

namespace sky::editor {

    SceneOverlayRegistry::Entry *SceneOverlayRegistry::FindEntry(uint64_t token)
    {
        for (auto &entry : entries) {
            if (entry.token == token) {
                return &entry;
            }
        }
        return nullptr;
    }

    void SceneOverlayRegistry::ReleaseEntry(Entry &entry, bool deferIfCreated)
    {
        if (entry.entity.IsValid() && entry.allocator) {
            if (deferIfCreated && entry.entityCreated) {
                pendingReleases.push_back({entry.scene, entry.entity, entry.allocator});
            } else {
                entry.allocator->Release(entry.entity);
            }
        }
        entry.scene         = {};
        entry.entity        = {};
        entry.allocator     = {};
        entry.entityCreated = false;
    }

    bool SceneOverlayRegistry::Add(std::string id, std::shared_ptr<ISceneOverlay> overlay)
    {
        if (id.empty() || !overlay ||
            std::ranges::any_of(entries, [&](const auto &entry) { return entry.id == id && !entry.retiring; })) {
            return false;
        }
        entries.push_back({nextToken++, std::move(overlay), std::move(id), {}, {}, {}, false, false});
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
        const auto alloc = entityIds ? entityIds : fallbackAllocator;
        // Snapshot tokens and overlay pointers so re-entrant Add/Remove never invalidates iterators.
        std::vector<std::pair<uint64_t, std::shared_ptr<ISceneOverlay>>> work;
        work.reserve(entries.size());
        for (const auto &entry : entries) {
            work.emplace_back(entry.token, entry.overlay);
        }
        std::vector<uint64_t> retiredTokens;
        const auto            markDestroyEmitted = [&](Entry &entry, aurora::SceneId oldScene, aurora::RenderEntityId oldEntity, size_t cmdBefore) {
            if (entry.scene != oldScene || entry.entity != oldEntity) {
                return;
            }
            for (size_t i = cmdBefore; i < packet.commands.size(); ++i) {
                if (const auto *destroy = std::get_if<aurora::DestroyRenderEntity>(&packet.commands[i]);
                    destroy && destroy->id.scene == oldScene && destroy->id.entity == oldEntity) {
                    entry.entityCreated = true;
                }
            }
        };

        for (const auto &[token, overlay] : work) {
            Entry *entry = FindEntry(token);
            if (!entry) {
                continue;
            }
            if (entry->retiring) {
                const aurora::SceneId        oldScene  = entry->scene;
                const aurora::RenderEntityId oldEntity = entry->entity;
                const size_t                 cmdBefore = packet.commands.size();
                overlay->Retire(packet);
                entry = FindEntry(token);
                if (entry) {
                    markDestroyEmitted(*entry, oldScene, oldEntity, cmdBefore);
                    ReleaseEntry(*entry, true);
                }
                retiredTokens.push_back(token);
                continue;
            }

            if ((entry->scene.IsValid() && entry->scene != scene) || (entry->entity.IsValid() && entry->allocator != alloc)) {
                const aurora::SceneId        oldScene  = entry->scene;
                const aurora::RenderEntityId oldEntity = entry->entity;
                const size_t                 cmdBefore = packet.commands.size();
                overlay->Retire(packet);
                entry = FindEntry(token);
                if (!entry) {
                    continue;
                }
                markDestroyEmitted(*entry, oldScene, oldEntity, cmdBefore);
                ReleaseEntry(*entry, true);
                if (entry->retiring) {
                    retiredTokens.push_back(token);
                    continue;
                }
            }

            if (entry->scene != scene || !entry->entity.IsValid() || entry->allocator != alloc) {
                ReleaseEntry(*entry, true);
                const auto allocated = alloc->Allocate();
                if (!allocated) {
                    continue;
                }
                entry->scene         = scene;
                entry->entity        = *allocated;
                entry->allocator     = alloc;
                entry->entityCreated = false;
            }
            const aurora::SceneId        curScene  = entry->scene;
            const aurora::RenderEntityId curEntity = entry->entity;
            const size_t                 cmdBefore = packet.commands.size();
            overlay->Append(packet, {world, info, {curScene, curEntity}, resources});
            entry = FindEntry(token);
            if (entry && entry->scene == curScene && entry->entity == curEntity) {
                for (size_t i = cmdBefore; i < packet.commands.size(); ++i) {
                    if (const auto *create = std::get_if<aurora::CreateRenderEntity>(&packet.commands[i]);
                        create && create->id.scene == curScene && create->id.entity == curEntity) {
                        entry->entityCreated = true;
                    }
                }
            }
        }
        std::erase_if(entries, [&](const Entry &entry) {
            return std::ranges::find(retiredTokens, entry.token) != retiredTokens.end();
        });
    }

    void SceneOverlayRegistry::OnEvent(const aurora::RendererEvent &event)
    {
        std::vector<std::shared_ptr<ISceneOverlay>> overlays;
        overlays.reserve(entries.size());
        for (const auto &entry : entries) {
            overlays.push_back(entry.overlay);
        }
        for (const auto &overlay : overlays) {
            overlay->OnEvent(event);
        }
        if (const auto *destroyed = std::get_if<aurora::EntityDestroyed>(&event)) {
            std::erase_if(pendingReleases, [&](const PendingRelease &pr) {
                if (pr.scene == destroyed->entity.scene && pr.entity == destroyed->entity.entity) {
                    if (pr.allocator) {
                        pr.allocator->Release(pr.entity);
                    }
                    return true;
                }
                return false;
            });
            for (auto &entry : entries) {
                if (entry.entity.IsValid() && entry.scene == destroyed->entity.scene && entry.entity == destroyed->entity.entity) {
                    ReleaseEntry(entry, false);
                }
            }
        }
        if (const auto *destroyed = std::get_if<aurora::SceneDestroyed>(&event)) {
            std::erase_if(pendingReleases, [&](const PendingRelease &pr) {
                if (pr.scene == destroyed->scene) {
                    if (pr.allocator) {
                        pr.allocator->Release(pr.entity);
                    }
                    return true;
                }
                return false;
            });
            std::erase_if(entries, [&](Entry &entry) {
                if (entry.scene == destroyed->scene) {
                    ReleaseEntry(entry, false);
                    return entry.retiring;
                }
                return entry.retiring && !entry.scene.IsValid();
            });
        }
        if (std::holds_alternative<aurora::RendererStopped>(event)) {
            for (const auto &pr : pendingReleases) {
                if (pr.allocator) {
                    pr.allocator->Release(pr.entity);
                }
            }
            pendingReleases.clear();
            for (auto &entry : entries) {
                ReleaseEntry(entry, false);
            }
            std::erase_if(entries, [](const auto &entry) { return entry.retiring; });
            fallbackAllocator->Reset();
        }
    }

    void SceneOverlayRegistry::OnRendererStopped()
    {
        std::vector<std::shared_ptr<ISceneOverlay>> overlays;
        overlays.reserve(entries.size());
        for (const auto &entry : entries) {
            overlays.push_back(entry.overlay);
        }
        for (const auto &overlay : overlays) {
            overlay->OnRendererStopped();
        }
        for (const auto &pr : pendingReleases) {
            if (pr.allocator) {
                pr.allocator->Release(pr.entity);
            }
        }
        pendingReleases.clear();
        for (auto &entry : entries) {
            ReleaseEntry(entry, false);
        }
        std::erase_if(entries, [](const auto &entry) { return entry.retiring; });
        fallbackAllocator->Reset();
    }

} // namespace sky::editor
