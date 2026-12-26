//
// Created on 2026/11/10.
//
#include <weather/adaptor/EnvironmentRenderSource.h>

#include <algorithm>
#include <aurora/renderer/SceneExtensionRetirementQueue.h>
#include <core/logger/Logger.h>
#include <iterator>
#include <utility>
#include <weather/adaptor/EnvironmentFrameEvaluator.h>
#include <weather/render/EnvironmentRenderFeature.h>

namespace sky::weather {
    EnvironmentRenderSource::EnvironmentRenderSource(aurora::RenderFeatureId featureId, std::shared_ptr<EnvironmentFrameEvaluator> evaluation)
        : evaluator(evaluation ? std::move(evaluation) : std::make_shared<EnvironmentFrameEvaluator>()), id(featureId)
    {
    }

    void EnvironmentRenderSource::ReportIssues(std::vector<EnvironmentBindingIssue> next)
    {
        for (const auto &issue : next) {
            const bool known = std::any_of(issues.begin(), issues.end(), [&](const auto &old) {
                return old.world == issue.world && old.error.code == issue.error.code && old.error.message == issue.error.message &&
                       old.authoredFallback == issue.authoredFallback;
            });
            if (!known)
                LOG_W("Weather.Render", "World %s: %s%s", std::string(issue.world.ToString()).c_str(), issue.error.message.c_str(),
                      issue.authoredFallback ? "; using authored environment" : "");
        }
        issues = std::move(next);
    }

    std::optional<aurora::RendererError> EnvironmentRenderSource::Append(aurora::FramePacket                       &packet,
                                                                         const aurora::SceneExtensionSourceContext &context)
    {
        if (!id.IsValid() || !context.scene.IsValid() || !context.hostEpoch)
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Environment source requires an active renderer"};
        if (context.shaders.mode >= aurora::ShaderResourceMode::END)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Environment shader resource mode is invalid"};
        const bool newSession = registeredScene != context.scene || hostEpoch != context.hostEpoch;
        if (!newSession && shaders.mode != context.shaders.mode)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Environment shader context changed within the host session"};
        const bool shadersReady = (context.shaders.mode == aurora::ShaderResourceMode::DEVELOPMENT)
                                      ? (context.shaders.sources != nullptr)
                                      : (context.shaders.products.Get() != nullptr);
        if (!shadersReady)
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Environment host shader resources are unavailable"};
        if (!newSession && (shaders.sources != context.shaders.sources || shaders.products.Get() != context.shaders.products.Get()))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Environment shader context changed within the host session"};

        struct ScopedExtraction {
            EnvironmentFrameEvaluator *owner  = nullptr;
            bool                       active = false;
            ~ScopedExtraction()
            {
                if (active && owner)
                    owner->EndExtraction();
            }
        } scope{evaluator.get(), false};
        if (!evaluator->IsExtracting()) {
            if (const auto status = evaluator->BeginExtraction(packet.timeSeconds)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, status->message};
            }
            scope.active = true;
        }

        const auto                                                     candidate = newSession ? std::make_shared<EnvironmentRenderFeature>(context.shaders) : feature;
        std::vector<aurora::FrameExtensionPayload>                     additions;
        std::vector<EnvironmentBindingIssue>                           nextIssues;
        std::unordered_map<Uuid, WorldFrame>                           nextWorldFrames;
        std::unordered_map<ViewFrameKey, WorldFrame, ViewFrameKeyHash> nextViewFrames;
        const auto                                                     fail = [&](const Uuid &world, const WeatherError &error) -> std::optional<aurora::RendererError> {
            nextIssues.push_back({world, error, false});
            ReportIssues(std::move(nextIssues));
            const auto code = error.code == WeatherErrorCode::NOT_READY || error.code == WeatherErrorCode::STOPPED
                                                                  ? aurora::RendererErrorCode::NOT_READY
                                                                  : aurora::RendererErrorCode::INVALID_ARGUMENT;
            return aurora::RendererError{code, error.message};
        };
        for (const auto &view : context.views) {
            if (!view.world || !view.output.IsValid())
                return fail(view.world, {WeatherErrorCode::INVALID_ARGUMENT, "Invalid environment source view"});
            auto evaluated = evaluator->EvaluateAt(view.world, packet.timeSeconds, view.cameraPosition);
            if (evaluated.authoredFallback) {
                const bool alreadyRecorded = std::any_of(nextIssues.begin(), nextIssues.end(), [&](const auto &item) {
                    return item.world == view.world && item.authoredFallback && item.error.code == evaluated.authoredFallback->code;
                });
                if (!alreadyRecorded)
                    nextIssues.push_back({view.world, *evaluated.authoredFallback, true});
            }
            if (evaluated.error)
                return fail(view.world, *evaluated.error);
            if (!evaluated.frame)
                continue;
            const auto duplicate = [&](const auto &payload) {
                return payload.feature == candidate->GetName() &&
                       std::find(payload.outputs.begin(), payload.outputs.end(), view.output) != payload.outputs.end();
            };
            if (std::any_of(packet.extensions.begin(), packet.extensions.end(), duplicate) ||
                std::any_of(additions.begin(), additions.end(), duplicate))
                return fail(view.world, {WeatherErrorCode::INVALID_ARGUMENT, "Duplicate environment output"});

            auto               frame    = std::move(*evaluated.frame);
            const ViewFrameKey frameKey = {view.world, view.output.index, view.output.generation};
            const WorldFrame  *previous = nullptr;
            if (const auto viewIt = viewFrames.find(frameKey); viewIt != viewFrames.end()) {
                previous = &viewIt->second;
            } else if (!evaluated.localized) {
                if (const auto worldIt = worldFrames.find(view.world); worldIt != worldFrames.end())
                    previous = &worldIt->second;
            }
            if (previous && previous->attachment == evaluated.attachment) {
                if (auto error = ContinueEnvironmentMotion(frame, previous->frame))
                    return fail(view.world, *error);
            }
            auto encoded = EncodeEnvironmentSnapshot(frame, view.output);
            if (const auto *error = std::get_if<aurora::RendererError>(&encoded))
                return fail(view.world, {WeatherErrorCode::INVALID_ARGUMENT, error->message});
            if (!evaluated.localized && nextWorldFrames.find(view.world) == nextWorldFrames.end())
                nextWorldFrames.emplace(view.world, WorldFrame{evaluated.attachment, frame});
            nextViewFrames.emplace(frameKey, WorldFrame{evaluated.attachment, std::move(frame)});
            additions.push_back(std::move(std::get<aurora::FrameExtensionPayload>(encoded)));
        }
        if (newSession)
            packet.featureCommands.push_back(aurora::RegisterSceneExtension{id, context.scene, candidate});
        packet.extensions.insert(packet.extensions.end(), std::make_move_iterator(additions.begin()), std::make_move_iterator(additions.end()));
        worldFrames = std::move(nextWorldFrames);
        viewFrames  = std::move(nextViewFrames);
        ReportIssues(std::move(nextIssues));
        if (newSession) {
            feature = candidate;
            shaders = context.shaders;
        }
        registeredScene = context.scene;
        hostEpoch       = context.hostEpoch;
        return {};
    }
    void EnvironmentRenderSource::RequestRetire()
    {
        if (registeredScene.IsValid())
            aurora::SceneExtensionRetirementQueue::Get()->Request(id, registeredScene);
        registeredScene = {};
        hostEpoch       = 0;
        feature.reset();
        shaders = {};
    }
} // namespace sky::weather
