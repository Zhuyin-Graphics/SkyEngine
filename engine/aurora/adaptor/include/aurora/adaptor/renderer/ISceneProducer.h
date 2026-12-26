#pragma once

#include <aurora/renderer/RenderCommands.h>
#include <memory>
#include <optional>
#include <variant>

namespace sky::aurora {

    struct SceneProducerContext {
        SceneId      scene;
        ViewId       mainView;
        ViewportId   output;
        Extent2D     extent;
        RendererInfo renderer;
    };

    // Main-thread only; packets must own their data and must not retain the producer.
    // Can be registered via ISceneProducerHost::RegisterSceneProducer or Interface<ISceneProducer>.
    class ISceneProducer {
    public:
        virtual ~ISceneProducer()                                                                      = default;
        virtual std::optional<RendererError> Append(FramePacket &packet, const SceneProducerContext &) = 0;
        virtual void                         OnRendererEvent(const RendererEvent &)
        {
        }
    };

    struct SceneProducerRegistration {
        Uuid     host;
        uint64_t generation                                          = 0;
        bool     operator==(const SceneProducerRegistration &) const = default;
    };

    class ISceneProducerHost {
    public:
        virtual ~ISceneProducerHost() = default;

        // Main-thread only. The host retains the producer through every in-progress call.
        // Replacement starts a new scene after the previous registration's exact retirement.
        virtual std::variant<RendererError, SceneProducerRegistration> RegisterSceneProducer(std::shared_ptr<ISceneProducer> producer) = 0;
        virtual std::optional<RendererError>                           UnregisterSceneProducer(SceneProducerRegistration registration)   = 0;
    };

} // namespace sky::aurora
