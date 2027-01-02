#pragma once

#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/renderer/RendererTypes.h>
#include <core/util/Uuid.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace sky::aurora {

    // Tracks viewport-to-world bindings across prepared views, explicit unbinds, and view/scene destruction.
    class ViewportWorldBindingTracker {
    public:
        using ViewportKey = std::pair<uint32_t, uint32_t>;
        using ViewKey     = std::pair<uint32_t, uint32_t>;
        using SceneKey    = std::pair<uint32_t, uint32_t>;

        static constexpr ViewportKey MakeKey(ViewportId id) noexcept
        {
            return {id.index, id.generation};
        }
        static constexpr ViewKey MakeKey(ViewId id) noexcept
        {
            return {id.index, id.generation};
        }
        static constexpr SceneKey MakeKey(SceneId id) noexcept
        {
            return {id.index, id.generation};
        }

        template <class HasResidentWorldFn>
        void SyncPreparedViews(std::span<const PreparedViewData> views,
                               std::span<const ViewportId>       explicitUnbinds,
                               HasResidentWorldFn              &&hasResidentWorld)
        {
            std::set<ViewKey>     activeViews;
            std::set<ViewportKey> activeOutputs;
            for (const auto &view : views) {
                if (view.id.IsValid() && view.view.output.IsValid()) {
                    activeViews.insert(MakeKey(view.id));
                    activeOutputs.insert(MakeKey(view.view.output));
                }
            }

            if (!views.empty()) {
                hasObservedPreparedViews = true;
            }
            if (hasObservedPreparedViews) {
                std::erase_if(viewBindings, [&](const auto &entry) { return !activeViews.contains(entry.first); });
                for (const auto &view : views) {
                    if (view.id.IsValid() && view.view.output.IsValid()) {
                        viewBindings[MakeKey(view.id)] = {
                            MakeKey(view.view.output),
                            MakeKey(view.view.scene),
                        };
                    }
                }
                std::erase_if(viewportWorlds, [&](const auto &vp) { return !activeOutputs.contains(vp.first); });
            }

            for (const auto &output : explicitUnbinds) {
                if (output.IsValid()) {
                    const ViewportKey vpKey = MakeKey(output);
                    viewportWorlds.erase(vpKey);
                    retiredViewportWorlds.erase(vpKey);
                }
            }

            // Recover retired viewports once active views exist; keep them across 0-view transitional frames.
            if (!activeOutputs.empty()) {
                for (auto it = retiredViewportWorlds.begin(); it != retiredViewportWorlds.end();) {
                    if (activeOutputs.contains(it->first)) {
                        if (hasResidentWorld(it->second) && !viewportWorlds.contains(it->first)) {
                            viewportWorlds[it->first] = it->second;
                        }
                    }
                    it = retiredViewportWorlds.erase(it);
                }
            }
        }

        void ObserveView(ViewId view, ViewportId output, SceneId scene)
        {
            if (view.IsValid() && output.IsValid()) {
                viewBindings[MakeKey(view)] = {MakeKey(output), MakeKey(scene)};
            }
        }

        void BindViewport(ViewportId output, const Uuid &worldId)
        {
            if (!output.IsValid()) {
                return;
            }
            const ViewportKey vpKey = MakeKey(output);
            viewportWorlds[vpKey]   = worldId;
            retiredViewportWorlds.erase(vpKey);
        }

        void UnbindViewport(ViewportId output)
        {
            if (!output.IsValid()) {
                return;
            }
            const ViewportKey vpKey = MakeKey(output);
            viewportWorlds.erase(vpKey);
            retiredViewportWorlds.erase(vpKey);
        }

        void UnbindWorld(const Uuid &worldId)
        {
            std::erase_if(viewportWorlds, [&](const auto &vp) { return vp.second == worldId; });
            std::erase_if(retiredViewportWorlds, [&](const auto &vp) { return vp.second == worldId; });
        }

        std::optional<Uuid> FindWorld(ViewportId output) const noexcept
        {
            if (!output.IsValid()) {
                return std::nullopt;
            }
            const auto it = viewportWorlds.find(MakeKey(output));
            if (it == viewportWorlds.end()) {
                return std::nullopt;
            }
            return it->second;
        }

        bool IsRetired(ViewportId output) const noexcept
        {
            if (!output.IsValid()) {
                return false;
            }
            return retiredViewportWorlds.contains(MakeKey(output));
        }

        void OnViewDestroyed(ViewId view)
        {
            if (!view.IsValid()) {
                return;
            }
            const ViewKey key = MakeKey(view);
            if (const auto it = viewBindings.find(key); it != viewBindings.end()) {
                const ViewportKey vpKey = it->second.output;
                viewBindings.erase(it);
                const bool stillReferenced = std::any_of(viewBindings.begin(), viewBindings.end(),
                                                         [&](const auto &entry) { return entry.second.output == vpKey; });
                if (!stillReferenced) {
                    if (const auto vpIt = viewportWorlds.find(vpKey); vpIt != viewportWorlds.end()) {
                        retiredViewportWorlds[vpKey] = vpIt->second;
                        viewportWorlds.erase(vpIt);
                    }
                }
            }
        }

        void OnSceneDestroyed(SceneId scene)
        {
            if (!scene.IsValid()) {
                return;
            }
            const SceneKey           sKey = MakeKey(scene);
            std::vector<ViewportKey> removedOutputs;
            for (auto it = viewBindings.begin(); it != viewBindings.end();) {
                if (it->second.scene == sKey) {
                    removedOutputs.push_back(it->second.output);
                    it = viewBindings.erase(it);
                } else {
                    ++it;
                }
            }
            for (const auto &vpKey : removedOutputs) {
                const bool stillReferenced = std::any_of(viewBindings.begin(), viewBindings.end(),
                                                         [&](const auto &entry) { return entry.second.output == vpKey; });
                if (!stillReferenced) {
                    if (const auto vpIt = viewportWorlds.find(vpKey); vpIt != viewportWorlds.end()) {
                        retiredViewportWorlds[vpKey] = vpIt->second;
                        viewportWorlds.erase(vpIt);
                    }
                }
            }
        }

        void Reset() noexcept
        {
            viewportWorlds.clear();
            retiredViewportWorlds.clear();
            viewBindings.clear();
            hasObservedPreparedViews = false;
        }

    private:
        struct ViewBinding {
            ViewportKey output{};
            SceneKey    scene{};
        };

        std::map<ViewportKey, Uuid>    viewportWorlds;
        std::map<ViewportKey, Uuid>    retiredViewportWorlds;
        std::map<ViewKey, ViewBinding> viewBindings;
        bool                           hasObservedPreparedViews = false;
    };

} // namespace sky::aurora
