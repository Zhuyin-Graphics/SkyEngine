#include <aurora/renderer/RendererHost.h>

#include <array>
#include <chrono>
#include <core/logger/Logger.h>
#include <span>
#include <thread>
#include <utility>

namespace sky::aurora {

    void DrainRenderer(IRenderer &renderer, std::function<void()> pump)
    {
        const auto poll = [&renderer] {
            std::array<RendererEvent, 32> events;
            const auto                    count = renderer.PollEvents(events);
            for (const auto &event : std::span(events).first(count)) {
                if (const auto *failure = std::get_if<RendererFailure>(&event)) {
                    LOG_E("RendererHost", "shutdown frame %llu: %s", static_cast<unsigned long long>(failure->packetSequence),
                          failure->error.message.c_str());
                }
            }
            return count;
        };
        renderer.RequestShutdown();
        while (renderer.GetState() != RendererState::STOPPED) {
            poll();
            if (renderer.GetState() == RendererState::STOPPED) {
                break;
            }
            if (pump) {
                pump();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        while (poll() != 0) {
        }
    }

    RendererHost::RendererHost(RendererHostHooks hooksIn) : hooks(std::move(hooksIn))
    {
    }

    RendererHost::~RendererHost()
    {
        Shutdown();
    }

    std::optional<RendererError> RendererHost::Init(IRendererProvider &provider, const RendererInitInfo &info)
    {
        if (renderer || ActiveRendererRegistry::Get()->GetActive() != nullptr) {
            return RendererError{RendererErrorCode::NOT_READY, "A renderer host is already active"};
        }
        auto created = provider.Create(info);
        if (const auto *error = std::get_if<RendererError>(&created)) {
            return *error;
        }
        renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));
        if (!renderer) {
            return RendererError{RendererErrorCode::INTERNAL_ERROR, "Provider returned an empty renderer"};
        }
        ActiveRendererRegistry::Get()->Register(renderer.get());
        if (hooks.onPublish) {
            hooks.onPublish(*renderer);
        }
        return {};
    }

    IRenderer *RendererHost::Get() const noexcept
    {
        return renderer.get();
    }

    void RendererHost::Shutdown()
    {
        if (!renderer) {
            return;
        }
        DrainRenderer(*renderer, hooks.pumpEvents);
        if (hooks.onUnpublish) {
            hooks.onUnpublish(*renderer);
        }
        ActiveRendererRegistry::Get()->Unregister(renderer.get());
        renderer.reset();
    }

} // namespace sky::aurora
