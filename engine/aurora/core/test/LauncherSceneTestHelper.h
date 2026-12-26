#pragma once

#include <aurora/adaptor/renderer/ISceneProducer.h>
#include <functional>
#include <utility>

namespace sky::aurora::test {
    class LauncherSceneSession final : public ISceneProducer {
    public:
        using AppendFunction = std::function<void(FramePacket &, const SceneProducerContext &)>;
        using EventFunction  = std::function<void(const RendererEvent &)>;

        explicit LauncherSceneSession(AppendFunction append, EventFunction event = {}) : append(std::move(append)), event(std::move(event))
        {
        }
        std::optional<RendererError> Append(FramePacket &packet, const SceneProducerContext &context) override
        {
            if (append)
                append(packet, context);
            return {};
        }
        void OnRendererEvent(const RendererEvent &value) override
        {
            if (event)
                event(value);
        }

    private:
        AppendFunction append;
        EventFunction  event;
    };
} // namespace sky::aurora::test
