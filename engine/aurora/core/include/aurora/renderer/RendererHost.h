#pragma once

#include <aurora/renderer/IRenderer.h>
#include <core/environment/Singleton.h>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace sky::aurora {

    class ActiveRendererRegistry : public Singleton<ActiveRendererRegistry> {
        friend class Singleton<ActiveRendererRegistry>;

    public:
        void Register(IRenderer *renderer) noexcept
        {
            std::lock_guard<std::mutex> lock(mutex);
            active = renderer;
        }

        void Unregister(IRenderer *expected = nullptr) noexcept
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (expected == nullptr || active == expected) {
                active = nullptr;
            }
        }

        IRenderer *GetActive() const noexcept
        {
            std::lock_guard<std::mutex> lock(mutex);
            return active;
        }

    private:
        ActiveRendererRegistry() = default;
        mutable std::mutex mutex;
        IRenderer         *active = nullptr;
    };

    void DrainRenderer(IRenderer &renderer, std::function<void()> pump = {});

    struct RendererHostHooks {
        std::function<void(IRenderer &)> onPublish;
        std::function<void(IRenderer &)> onUnpublish;
        std::function<void()>            pumpEvents;
    };

    // One main-thread producer owns the published renderer until shutdown has drained.
    class RendererHost {
    public:
        explicit RendererHost(RendererHostHooks hooks = {});
        ~RendererHost();
        RendererHost(const RendererHost &)            = delete;
        RendererHost &operator=(const RendererHost &) = delete;

        std::optional<RendererError> Init(IRendererProvider &provider, const RendererInitInfo &info);
        IRenderer                   *Get() const noexcept;
        void                         Shutdown();

    private:
        RendererHostHooks          hooks;
        std::unique_ptr<IRenderer> renderer;
    };

} // namespace sky::aurora
