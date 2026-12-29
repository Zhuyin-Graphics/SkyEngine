//
// Created on 2026/12/17.
//

#include <water/adaptor/WaterFrameEvaluator.h>

#include <cmath>
#include <framework/interface/Interface.h>
#include <water/IWaterSession.h>
#include <weather/IWeatherSession.h>

namespace sky::water {
    namespace {
        WaterResult<std::shared_ptr<const WaterSnapshot>> AcquireWorldWaterSnapshot(const Uuid &world)
        {
            auto *provider = Interface<IWaterWorldProvider>::Get()->GetApi();
            if (!provider)
                return WaterError{WaterErrorCode::NOT_READY, "Water World provider is unavailable"};
            auto resolved = provider->Resolve(world);
            if (const auto *error = std::get_if<WaterError>(&resolved))
                return *error;
            const auto &session  = std::get<std::shared_ptr<IWaterSession>>(resolved);
            auto        snapshot = session ? session->AcquireSnapshot() : nullptr;
            if (!snapshot)
                return WaterError{WaterErrorCode::NOT_READY, "Water snapshot is unavailable"};
            if (snapshot->stamp.world != world)
                return WaterError{WaterErrorCode::INCOMPATIBLE, "Water snapshot belongs to another World"};
            if (snapshot->stopped)
                return WaterError{WaterErrorCode::STOPPED, "Water snapshot is stopped"};
            return snapshot;
        }

        std::optional<Vector3> AcquireExternalWind(const Uuid &world, bool requireWeather, WaterStatus &outIssue)
        {
            auto *weatherProvider = Interface<weather::IWeatherWorldProvider>::Get()->GetApi();
            if (!weatherProvider) {
                if (requireWeather)
                    outIssue = WaterError{WaterErrorCode::NOT_READY, "Weather provider is required for Water wind"};
                return {};
            }
            const auto resolved = weatherProvider->Resolve(world);
            if (const auto *error = std::get_if<weather::WeatherError>(&resolved)) {
                if (requireWeather)
                    outIssue = WaterError{WaterErrorCode::NOT_READY, error->message};
                return {};
            }
            const auto &session  = std::get<std::shared_ptr<weather::IWeatherSession>>(resolved);
            const auto  snapshot = session ? session->AcquireSnapshot() : nullptr;
            if (!snapshot || snapshot->stopped || snapshot->stamp.world != world) {
                if (requireWeather)
                    outIssue = WaterError{WaterErrorCode::NOT_READY, "Weather snapshot is unavailable for Water"};
                return {};
            }
            return snapshot->state.wind;
        }

        void ApplyDebugViewOverride(WaterRenderFrame &frame)
        {
            const auto overrideView = WaterDebugViewOverride::Get()->GetOverride();
            if (!overrideView.has_value())
                return;
            frame.compositeShading.debugView = *overrideView;
            for (uint32_t i = 0u; i < frame.drawCount; ++i)
                frame.draws[i].shading.debugView = *overrideView;
        }

        WaterFrameEvaluation EvaluateWorld(const Uuid &world, double timeSeconds)
        {
            WaterFrameEvaluation result;
            auto                *provider = Interface<IWaterWorldProvider>::Get()->GetApi();
            if (!provider)
                return result;

            WaterWeatherBinding weatherBinding;
            if (const auto queryErr = provider->QueryWeatherBinding(world, weatherBinding)) {
                if (queryErr->code != WaterErrorCode::NOT_READY)
                    result.error = queryErr;
                return result;
            }

            std::optional<Vector3> externalWind;
            if (weatherBinding.driveWind) {
                WaterStatus weatherIssue;
                externalWind = AcquireExternalWind(world, weatherBinding.requireWeather, weatherIssue);
                if (weatherIssue) {
                    result.error = *weatherIssue;
                    return result;
                }
            }

            auto acquired = AcquireWorldWaterSnapshot(world);
            if (const auto *error = std::get_if<WaterError>(&acquired)) {
                if (error->code != WaterErrorCode::NOT_READY && error->code != WaterErrorCode::STOPPED) {
                    result.error = *error;
                    return result;
                }
                WaterRenderFrame authoredFrame;
                if (const auto authErr = provider->BuildAuthoredRenderFrame(
                        world, timeSeconds, externalWind ? &*externalWind : nullptr, authoredFrame)) {
                    result.error = authErr;
                    return result;
                }
                if (authoredFrame.enabled && authoredFrame.drawCount > 0) {
                    ApplyDebugViewOverride(authoredFrame);
                    result.authoredFallback = *error;
                    result.frame            = std::move(authoredFrame);
                }
                return result;
            }

            const auto &snapshot = std::get<std::shared_ptr<const WaterSnapshot>>(acquired);
            WaterRenderFrame frame;
            if (const auto buildErr = snapshot->BuildRenderFrame(externalWind ? &*externalWind : nullptr, frame)) {
                result.error = buildErr;
                return result;
            }
            if (frame.enabled && frame.drawCount > 0) {
                ApplyDebugViewOverride(frame);
                result.frame = std::move(frame);
            }
            return result;
        }
    } // namespace

    WaterStatus WaterFrameEvaluator::BeginExtraction(double timeSeconds)
    {
        if (extracting)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water extraction is already active"};
        if (!std::isfinite(timeSeconds) || timeSeconds < 0.0)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water extraction time must be finite and non-negative"};
        extractionTime = timeSeconds;
        extracting     = true;
        return {};
    }

    void WaterFrameEvaluator::EndExtraction()
    {
        worlds.clear();
        extracting = false;
    }

    WaterFrameEvaluation WaterFrameEvaluator::Evaluate(const Uuid &world, double timeSeconds)
    {
        if (!extracting)
            return EvaluateWorld(world, timeSeconds);
        const auto found = worlds.find(world);
        if (found != worlds.end())
            return found->second;
        return worlds.emplace(world, EvaluateWorld(world, extractionTime)).first->second;
    }
} // namespace sky::water
