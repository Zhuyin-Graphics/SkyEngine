#pragma once

#include <aurora/renderer/RenderCommands.h>
#include <core/environment/Singleton.h>

#include <mutex>
#include <vector>

namespace sky::aurora {

    struct SceneExtensionRetirement {
        RenderFeatureId extension;
        RenderFeatureId scene;
    };

    // Modules request retirement; the host flush appends the command on its next packet.
    class SceneExtensionRetirementQueue : public Singleton<SceneExtensionRetirementQueue> {
        friend class Singleton<SceneExtensionRetirementQueue>;

    public:
        void Request(RenderFeatureId extension, RenderFeatureId scene)
        {
            if (!extension.IsValid() || !scene.IsValid()) {
                return;
            }
            std::lock_guard lock(mutex);
            pending.push_back({extension, scene});
        }

        void Drain(std::vector<SceneExtensionRetirement> &out)
        {
            std::lock_guard lock(mutex);
            out.insert(out.end(), pending.begin(), pending.end());
            pending.clear();
        }

        void Drain(RenderFeatureId scene, std::vector<SceneExtensionRetirement> &out)
        {
            if (!scene.IsValid()) {
                return;
            }
            std::lock_guard lock(mutex);
            auto            write = pending.begin();
            for (auto it = pending.begin(); it != pending.end(); ++it) {
                if (it->scene == scene) {
                    out.push_back(*it);
                } else {
                    *write++ = *it;
                }
            }
            pending.erase(write, pending.end());
        }

    private:
        SceneExtensionRetirementQueue() = default;
        std::mutex                            mutex;
        std::vector<SceneExtensionRetirement> pending;
    };

} // namespace sky::aurora
