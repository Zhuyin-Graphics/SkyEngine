#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/SceneExtensionRetirementQueue.h>

#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

namespace sky::aurora {

    // Enforces atomic session validation, shader-context consistency, and retirement for WorldBridge render sources.
    template <class FeatureType>
    class SceneExtensionSessionHelper {
    public:
        static_assert(std::is_base_of_v<IRenderStageContributor, FeatureType>,
                      "FeatureType must derive from IRenderStageContributor");

        struct Session {
            std::shared_ptr<FeatureType> feature;
            bool                         isNewSession = false;
        };

        explicit SceneExtensionSessionHelper(RenderFeatureId featureIdIn) noexcept : featureId(featureIdIn) {}

        template <class FactoryFn>
        std::variant<RendererError, Session> BeginAppend(const SceneExtensionSourceContext &context, FactoryFn &&factory) const
        {
            if (!featureId.IsValid() || !context.scene.IsValid() || context.hostEpoch == 0u) {
                return RendererError{RendererErrorCode::NOT_READY, "Scene extension source requires an active renderer"};
            }
            if (context.shaders.mode >= ShaderResourceMode::END) {
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene extension shader resource mode is invalid"};
            }

            const bool isNewSession = (registeredScene != context.scene || hostEpoch != context.hostEpoch || !feature);
            if (!isNewSession && (shaders.mode != context.shaders.mode || shaders.sources != context.shaders.sources ||
                                  shaders.products.Get() != context.shaders.products.Get())) {
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene extension shader context changed within the host session"};
            }
            const bool shadersReady = (context.shaders.mode == ShaderResourceMode::DEVELOPMENT)
                                          ? (context.shaders.sources != nullptr)
                                          : (context.shaders.products.Get() != nullptr);
            if (!shadersReady) {
                return RendererError{RendererErrorCode::NOT_READY, "Scene extension host shader resources are unavailable"};
            }

            Session session{};
            session.isNewSession = isNewSession;
            if (isNewSession) {
                if constexpr (std::is_invocable_r_v<std::shared_ptr<FeatureType>, FactoryFn>) {
                    session.feature = factory();
                } else if constexpr (std::is_invocable_r_v<std::shared_ptr<FeatureType>, FactoryFn,
                                                           const SceneExtensionSourceContext &>) {
                    session.feature = factory(context);
                } else if constexpr (std::is_invocable_r_v<std::shared_ptr<FeatureType>, FactoryFn, const ShaderResources &>) {
                    session.feature = factory(context.shaders);
                } else {
                    static_assert(std::is_invocable_r_v<std::shared_ptr<FeatureType>, FactoryFn>,
                                  "FactoryFn must accept (), (const SceneExtensionSourceContext &), or (const ShaderResources &)");
                }
                if (!session.feature) {
                    return RendererError{RendererErrorCode::INTERNAL_ERROR, "Scene extension factory returned null feature"};
                }
            } else {
                session.feature = feature;
            }
            return session;
        }

        void Commit(FramePacket &packet, const SceneExtensionSourceContext &context, const Session &session)
        {
            if (session.isNewSession) {
                packet.featureCommands.push_back(RegisterSceneExtension{featureId, context.scene, session.feature});
            }
            registeredScene = context.scene;
            hostEpoch       = context.hostEpoch;
            feature         = session.feature;
            shaders         = context.shaders;
        }

        void RequestRetire()
        {
            if (registeredScene.IsValid()) {
                SceneExtensionRetirementQueue::Get()->Request(featureId, registeredScene);
            }
            registeredScene = {};
            hostEpoch       = 0u;
            feature.reset();
            shaders = {};
        }

        RenderFeatureId GetFeatureId() const noexcept
        {
            return featureId;
        }
        RenderFeatureId GetRegisteredScene() const noexcept
        {
            return registeredScene;
        }
        uint64_t GetHostEpoch() const noexcept
        {
            return hostEpoch;
        }
        std::shared_ptr<FeatureType> GetFeature() const noexcept
        {
            return feature;
        }
        const ShaderResources &GetShaders() const noexcept
        {
            return shaders;
        }

    private:
        RenderFeatureId              featureId;
        RenderFeatureId              registeredScene;
        uint64_t                     hostEpoch = 0u;
        std::shared_ptr<FeatureType> feature;
        ShaderResources              shaders;
    };

} // namespace sky::aurora
