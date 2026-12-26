//
// Created on 2026/12/17.
//

#pragma once

#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

namespace sky::water {
    struct WaterStateLimits {
        static constexpr float    MAX_ELEVATION           = 100000.f;
        static constexpr float    MAX_WAVE_AMPLITUDE      = 500.f;
        static constexpr float    MIN_WAVELENGTH          = 0.05f;
        static constexpr float    MAX_WAVELENGTH          = 10000.f;
        static constexpr float    MAX_STEEPNESS           = 1.f;
        static constexpr float    MAX_SPEED               = 1000.f;
        static constexpr float    MAX_DEPTH               = 20000.f;
        static constexpr float    MAX_WHIRLPOOL_RADIUS    = 10000.f;
        static constexpr float    MAX_PARTICLE_RADIUS     = 2000.f;
        static constexpr float    MAX_PARTICLE_LIFETIME   = 300.f;
        static constexpr uint32_t MAX_GERSTNER_WAVES      = 4;
        static constexpr uint32_t MAX_WAVE_PARTICLES      = 64;
        static constexpr uint32_t MAX_GPU_WAVE_IMPULSES   = 4;
        static constexpr uint32_t MAX_WATER_BODIES         = 64;
        static constexpr uint32_t MAX_RENDER_WATER_BODIES  = 8;
        static constexpr uint32_t MAX_OCEAN_WHIRLPOOLS     = 4;
        static constexpr uint32_t MAX_OCEAN_BREAKING_WAVES = 8;
        static constexpr uint32_t MAX_BODY_COMPOSITE_DEPTH = 4u;
        static constexpr uint32_t MAX_SYNC_COMPOSITE_DEPTH = 8u;
        static constexpr uint32_t MAX_COMPOSITE_CHILDREN   = 8u;
        static constexpr uint32_t MAX_COMPOSITE_NODES      = 64u;
    };

    enum class WaterErrorCode : uint32_t {
        INVALID_ARGUMENT,
        NOT_READY,
        STOPPED,
        CAPACITY,
        BUSY,
        INCOMPATIBLE,
        END
    };

    struct WaterError {
        WaterErrorCode code = WaterErrorCode::INVALID_ARGUMENT;
        std::string    message;
    };

    using WaterStatus = std::optional<WaterError>;
    template <typename T>
    using WaterResult = std::variant<WaterError, T>;

    enum class WaterBodyType : uint32_t {
        OCEAN,
        RIVER,
        LAKE,
        WATERFALL,
        END
    };

    struct WaterStamp {
        Uuid     world;
        uint64_t generation    = 0;
        uint64_t revision      = 0;
        uint64_t tick          = 0;
        uint64_t clockRevision = 0;
    };

    struct WaterWaveSyncCapability {
        bool syncable           = true;
        bool hasTimeIntegration = false;
    };

    inline constexpr WaterWaveSyncCapability CombineSyncCapability(WaterWaveSyncCapability a, WaterWaveSyncCapability b) noexcept
    {
        return {a.syncable && b.syncable, a.hasTimeIntegration || b.hasTimeIntegration};
    }

    struct WaterWaveSyncState {
        double   serverWaveSeconds  = 0.0;
        double   phaseOffsetSeconds = 0.0;
        uint64_t authorityTick      = 0;
        bool     synchronized       = false;
    };

    struct WaterGlobalState {
        Vector3 wind{};
        Vector2 ambientCurrent{};
        float   waterLevelOffset = 0.f;
        float   foamScale        = 1.f;
    };

    struct WaterSurfaceSample {
        float         surfaceHeight   = 0.f;
        float         waterDepth      = 0.f;
        Vector3       displacement{};
        Vector3       normal{0.f, 1.f, 0.f};
        Vector3       velocity{};
        float         foamFactor      = 0.f;
        WaterBodyType bodyType        = WaterBodyType::OCEAN;
        bool          insideWaterBody = false;
        bool          lipBounded      = false;
    };

    WaterStatus ValidateWaterGlobalState(const WaterGlobalState &value);
    WaterStatus ValidateWaterWaveSync(const WaterWaveSyncState &value);
} // namespace sky::water
