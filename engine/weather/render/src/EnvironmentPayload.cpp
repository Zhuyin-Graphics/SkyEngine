//
// Created on 2026/11/10.
//
#include "EnvironmentPayload.h"

#include <memory>
#include <utility>

namespace sky::weather {
    namespace {
        EnvironmentFrame ToFrame(const EnvironmentPayload &wire)
        {
            EnvironmentFrame frame;
            frame.values           = wire.values;
            frame.celestial        = wire.celestial;
            frame.cloudOffset      = wire.cloudOffset;
            frame.animationSeconds = wire.animationSeconds;
            frame.skyEnabled       = wire.skyEnabled != 0;
            frame.weatherClock     = wire.weatherClock != 0;
            if (wire.hasSource)
                frame.source = wire.source;
            return frame;
        }
    } // namespace

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeEnvironment(const EnvironmentSettings &settings, aurora::ViewportId output, double timeSeconds)
    {
        auto evaluated = EvaluateEnvironment(settings, nullptr, timeSeconds);
        if (const auto *error = std::get_if<WeatherError>(&evaluated))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, error->message};
        return EncodeEnvironmentSnapshot(std::get<EnvironmentFrame>(evaluated), output);
    }

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload> EncodeEnvironment(const EnvironmentFrame &frame, aurora::ViewportId output)
    {
        return EncodeEnvironmentSnapshot(frame, output);
    }

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload> EncodeEnvironmentSnapshot(const EnvironmentFrame &frame, aurora::ViewportId output)
    {
        if (auto error = ValidateEnvironmentFrame(frame))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, error->message};
        if (!frame.enabled || !output.IsValid())
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Environment output or enabled state is invalid"};
        auto snapshot                   = std::make_shared<EnvironmentFrameSnapshot>();
        snapshot->wire.values           = frame.values;
        snapshot->wire.celestial        = frame.celestial;
        snapshot->wire.skyEnabled       = frame.skyEnabled ? 1u : 0u;
        snapshot->wire.cloudOffset      = frame.cloudOffset;
        snapshot->wire.animationSeconds = frame.animationSeconds;
        snapshot->wire.hasSource        = frame.source ? 1u : 0u;
        snapshot->wire.weatherClock     = frame.weatherClock ? 1u : 0u;
        if (frame.source)
            snapshot->wire.source = *frame.source;
        aurora::FrameExtensionPayload payload;
        payload.feature  = Name("weather.environment");
        payload.outputs  = {output};
        payload.snapshot = std::move(snapshot);
        return payload;
    }

    std::variant<aurora::RendererError, EnvironmentPayload> DecodeEnvironment(const aurora::FrameExtensionPayload &payload)
    {
        if (payload.feature != Name("weather.environment") || payload.outputs.size() != 1 || !payload.outputs.front().IsValid() ||
            !payload.resources.empty())
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid environment payload envelope"};
        if (!payload.bytes.empty())
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Snapshot environment payload must not carry raw bytes"};
        const auto *snap = aurora::CastExtensionSnapshot<EnvironmentFrameSnapshot>(payload.snapshot);
        if (!snap)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid environment payload snapshot"};
        const auto &wire = snap->wire;
        if (wire.version != EnvironmentPayload::VERSION || wire.skyEnabled > 1 || wire.hasSource > 1 || wire.weatherClock > 1 ||
            (!wire.hasSource &&
             (wire.source.world || wire.source.generation || wire.source.revision || wire.source.tick || wire.source.clockRevision)))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid environment payload version, flags or source"};
        if (auto error = ValidateEnvironmentFrame(ToFrame(wire)))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, error->message};
        return wire;
    }

    std::variant<aurora::RendererError, EnvironmentFrame> DecodeEnvironmentFrame(const aurora::FrameExtensionPayload &payload)
    {
        auto decoded = DecodeEnvironment(payload);
        if (const auto *error = std::get_if<aurora::RendererError>(&decoded))
            return *error;
        return ToFrame(std::get<EnvironmentPayload>(decoded));
    }
} // namespace sky::weather
