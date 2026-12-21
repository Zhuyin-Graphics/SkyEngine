#pragma once

#include <core/math/Color.h>
#include <core/math/Curve.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>

#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace sky::particle {

    inline constexpr uint32_t MAX_PARTICLE_CAPACITY         = 16u * 1024u * 1024u;
    inline constexpr uint32_t MAX_PARTICLE_EMITTERS         = 64u;
    inline constexpr uint32_t MAX_PARTICLE_OPS_PER_STAGE    = 128u;
    inline constexpr uint32_t MAX_PARTICLE_OPS_PER_EMITTER  = 256u;
    inline constexpr uint32_t MAX_PARTICLE_RENDERERS        = 16u;
    inline constexpr uint32_t MAX_PARTICLE_USER_PARAMETERS  = 128u;
    inline constexpr uint32_t MAX_PARTICLE_SUB_EMITTERS     = 8u;
    inline constexpr uint32_t MAX_PARTICLE_SIGNAL_RULES     = 16u;
    inline constexpr uint32_t MAX_PARTICLE_EVENTS_PER_FRAME = 4096u;
    inline constexpr uint32_t MAX_PARTICLE_KEYS             = curve::MAX_CURVE_KEYS;
    inline constexpr uint32_t MAX_PARTICLE_SUB_UV_DIMENSION = 65535u;
    inline constexpr float    MAX_PARTICLE_WARMUP_SECONDS   = 60.f;
    inline constexpr uint32_t PARTICLE_LUT_WIDTH            = 64u;
    inline constexpr uint32_t INVALID_PARTICLE_SLOT         = 0xffffffffu;

    enum class ParticleSimTarget : uint8_t { CPU, GPU, END };
    enum class ParticleSimSpace : uint8_t { WORLD, LOCAL, END };
    enum class ParticleStage : uint8_t { EMITTER_INIT, EMITTER_UPDATE, PARTICLE_SPAWN, SOLVER_UPDATE, RENDER, END };
    enum class ParticleLoopMode : uint8_t { INFINITE, ONCE, COUNT, END };
    enum class ParticleCompletionMode : uint8_t { COMPLETE_WHEN_EMPTY, KILL_IMMEDIATELY, END };
    enum class ParticleSeedMode : uint8_t { AUTO, FIXED, END };
    enum class ParticleParamMode : uint8_t { CONSTANT, RANGE, CURVE, USER_PARAM, END };
    enum class ParticleColorParamMode : uint8_t { CONSTANT, RANDOM_BETWEEN, GRADIENT, USER_PARAM, END };
    enum class ParticleUserParamType : uint8_t { FLOAT, VEC3, COLOR, BOOL, END };
    enum class ParticleModifierMode : uint8_t { MULTIPLY_INITIAL, OVERRIDE, ADD, MULTIPLY_CURRENT, END };
    enum class ParticleSubUvMode : uint8_t { LINEAR_OVER_LIFE, CURVE, FPS_LOOP, RANDOM_STATIC, END };
    enum class ParticleRendererType : uint8_t { SPRITE, RIBBON, MESH, END };
    enum class ParticleSpriteAlignment : uint8_t { CAMERA_FACING, VELOCITY_STRETCHED, AXIS_LOCKED, CUSTOM_AXIS, END };
    enum class ParticleBlendMode : uint8_t { ALPHA, ADDITIVE, PREMULTIPLIED, END };
    enum class ParticleEmitterLifecycleState : uint8_t { DELAYED, ACTIVE, COMPLETING, COMPLETE, INACTIVE, END };
    enum class ParticlePresetKind : uint8_t { SPARKS, CAMPFIRE_FLAME, SOFT_SMOKE, RADIAL_BURST, PRECIPITATION, VORTEX_SWIRL, END };
    enum class ParticleRingDistribution : uint8_t { RANDOM, UNIFORM, SWEEP_OVER_LIFE, END };
    enum class ParticleEventTrigger : uint8_t { ON_BIRTH, ON_DEATH, ON_COLLIDE, END };
    enum class ParticleSignalTrigger : uint8_t {
        ON_EMITTER_START = 0,
        ON_EMITTER_LOOP,
        ON_EMITTER_COMPLETE,
        EMITTER_ACTIVE_STATE,
        ON_BURST,
        ON_PARTICLE_BIRTH,
        ON_PARTICLE_DEATH,
        ON_PARTICLE_COLLIDE,
        END
    };
    enum class ParticleSignalAggregation : uint8_t { FIRST = 0, CENTROID, MAX_SPEED, END };
    enum class ParticleRibbonUvMode : uint8_t { STRETCH, TILE_WORLD, TILE_SEGMENT, END };
    enum class ParticleMeshPrimitive : uint8_t { CUBE, SPHERE, PYRAMID, RING_DISC, ASSET, END };

    template <typename E>
    constexpr bool IsValidParticleEnum(E value) noexcept
    {
        return static_cast<uint64_t>(value) < static_cast<uint64_t>(E::END);
    }

    struct ParticleBounds {
        Vector3 min{0.f, 0.f, 0.f};
        Vector3 max{0.f, 0.f, 0.f};

        bool Valid() const noexcept;
        bool NonEmpty() const noexcept;
    };

    inline curve::Curve MakeScalarCurve(std::initializer_list<std::pair<float, float>> keys,
                                        curve::CurveInterpolation                      interpolation = curve::CurveInterpolation::LINEAR)
    {
        curve::Curve c;
        c.channels      = 1u;
        c.interpolation = interpolation;
        c.keys.reserve(keys.size());
        for (const auto &[t, v] : keys) {
            curve::CurveKey k;
            k.time    = t;
            k.value.x = v;
            c.keys.push_back(k);
        }
        return c;
    }

    inline curve::Curve MakeVec3Curve(std::initializer_list<std::pair<float, Vector3>> keys,
                                      curve::CurveInterpolation                        interpolation = curve::CurveInterpolation::LINEAR)
    {
        curve::Curve c;
        c.channels      = 3u;
        c.interpolation = interpolation;
        c.keys.reserve(keys.size());
        for (const auto &[t, v] : keys) {
            curve::CurveKey k;
            k.time  = t;
            k.value = {v.x, v.y, v.z, 0.f};
            c.keys.push_back(k);
        }
        return c;
    }

    inline curve::Curve MakeColorCurve(std::initializer_list<std::pair<float, Color>> keys,
                                       curve::CurveInterpolation                      interpolation = curve::CurveInterpolation::LINEAR)
    {
        curve::Curve c;
        c.channels      = 4u;
        c.interpolation = interpolation;
        c.keys.reserve(keys.size());
        for (const auto &[t, col] : keys) {
            curve::CurveKey k;
            k.time  = t;
            k.value = {col.r, col.g, col.b, col.a};
            c.keys.push_back(k);
        }
        return c;
    }

    float   EvaluateScalarCurve(const curve::Curve &curve, float time) noexcept;
    Vector3 EvaluateVec3Curve(const curve::Curve &curve, float time) noexcept;
    Color   EvaluateColorCurve(const curve::Curve &curve, float time) noexcept;

    struct FloatParam {
        ParticleParamMode mode     = ParticleParamMode::CONSTANT;
        float             constant = 0.f;
        float             min      = 0.f;
        float             max      = 0.f;
        curve::Curve      curve{};
        Uuid              curveAsset;
        Name              userParam;
        float             scale = 1.f;
        float             bias  = 0.f;
    };

    struct Vec3Param {
        ParticleParamMode mode = ParticleParamMode::CONSTANT;
        Vector3           constant{0.f, 0.f, 0.f};
        Vector3           min{0.f, 0.f, 0.f};
        Vector3           max{0.f, 0.f, 0.f};
        curve::Curve      curve{3u};
        Uuid              curveAsset;
        Name              userParam;
        float             scale = 1.f;
        Vector3           bias{0.f, 0.f, 0.f};
    };

    struct ColorParam {
        ParticleColorParamMode mode = ParticleColorParamMode::CONSTANT;
        Color                  constant{1.f, 1.f, 1.f, 1.f};
        Color                  min{1.f, 1.f, 1.f, 1.f};
        Color                  max{1.f, 1.f, 1.f, 1.f};
        curve::Curve           gradient{4u};
        Uuid                   curveAsset;
        Name                   userParam;
    };

    struct ParticleUserParamDesc {
        Name                  name;
        ParticleUserParamType type         = ParticleUserParamType::FLOAT;
        float                 floatDefault = 0.f;
        Vector3               vec3Default{0.f, 0.f, 0.f};
        Color                 colorDefault{1.f, 1.f, 1.f, 1.f};
        bool                  boolDefault = false;
    };

    struct ParticleUserParamValue {
        Name                  name;
        ParticleUserParamType type       = ParticleUserParamType::FLOAT;
        float                 floatValue = 0.f;
        Vector3               vec3Value{0.f, 0.f, 0.f};
        Color                 colorValue{1.f, 1.f, 1.f, 1.f};
        bool                  boolValue = false;

        bool operator==(const ParticleUserParamValue &rhs) const noexcept;
    };

    struct ParticleLodPolicy {
        float startDistance = 30.f;
        float endDistance   = 120.f;
        float minRateScale  = 0.1f;
        float cullDistance  = 250.f;
    };

    struct ParticleSystemSettings {
        ParticleBounds    fixedBounds;
        ParticleLodPolicy lod;
    };

    inline FloatParam MakeFloatConst(float value)
    {
        FloatParam p;
        p.mode     = ParticleParamMode::CONSTANT;
        p.constant = value;
        return p;
    }

    inline FloatParam MakeFloatRange(float minVal, float maxVal)
    {
        FloatParam p;
        p.mode = ParticleParamMode::RANGE;
        p.min  = minVal;
        p.max  = maxVal;
        return p;
    }

    inline FloatParam MakeFloatCurve(curve::Curve curve)
    {
        FloatParam p;
        p.mode           = ParticleParamMode::CURVE;
        p.curve          = std::move(curve);
        p.curve.channels = 1u;
        return p;
    }

    inline FloatParam MakeFloatCurve(std::initializer_list<std::pair<float, float>> keys,
                                     curve::CurveInterpolation                      interpolation = curve::CurveInterpolation::LINEAR)
    {
        return MakeFloatCurve(MakeScalarCurve(keys, interpolation));
    }

    inline FloatParam MakeFloatUserParam(const char *paramName, float scale = 1.f, float bias = 0.f)
    {
        FloatParam p;
        p.mode      = ParticleParamMode::USER_PARAM;
        p.userParam = Name(paramName);
        p.scale     = scale;
        p.bias      = bias;
        return p;
    }

    inline Vec3Param MakeVec3Const(const Vector3 &value)
    {
        Vec3Param p;
        p.mode     = ParticleParamMode::CONSTANT;
        p.constant = value;
        return p;
    }

    inline Vec3Param MakeVec3Range(const Vector3 &minVal, const Vector3 &maxVal)
    {
        Vec3Param p;
        p.mode = ParticleParamMode::RANGE;
        p.min  = minVal;
        p.max  = maxVal;
        return p;
    }

    inline Vec3Param MakeVec3UserParam(const char *paramName, float scale = 1.f, const Vector3 &bias = {})
    {
        Vec3Param p;
        p.mode      = ParticleParamMode::USER_PARAM;
        p.userParam = Name(paramName);
        p.scale     = scale;
        p.bias      = bias;
        return p;
    }

    inline ColorParam MakeColorConst(const Color &value)
    {
        ColorParam p;
        p.mode     = ParticleColorParamMode::CONSTANT;
        p.constant = value;
        return p;
    }

    inline ColorParam MakeColorRange(const Color &minVal, const Color &maxVal)
    {
        ColorParam p;
        p.mode = ParticleColorParamMode::RANDOM_BETWEEN;
        p.min  = minVal;
        p.max  = maxVal;
        return p;
    }

    inline ColorParam MakeColorGradient(curve::Curve gradient)
    {
        ColorParam p;
        p.mode              = ParticleColorParamMode::GRADIENT;
        p.gradient          = std::move(gradient);
        p.gradient.channels = 4u;
        return p;
    }

    inline ColorParam MakeColorGradient(std::initializer_list<std::pair<float, Color>> keys,
                                        curve::CurveInterpolation                      interpolation = curve::CurveInterpolation::LINEAR)
    {
        return MakeColorGradient(MakeColorCurve(keys, interpolation));
    }

    inline ColorParam MakeColorUserParam(const char *paramName)
    {
        ColorParam p;
        p.mode      = ParticleColorParamMode::USER_PARAM;
        p.userParam = Name(paramName);
        return p;
    }

    bool ValidateParticleCurve(const curve::Curve &curve, uint32_t expectedChannels, bool allowEmpty, std::string &error);
    bool ValidateFloatParam(const FloatParam &param, std::string &error);
    bool ValidateVec3Param(const Vec3Param &param, std::string &error);
    bool ValidateColorParam(const ColorParam &param, std::string &error);
    bool ValidateLodPolicy(const ParticleLodPolicy &lod, std::string &error);

} // namespace sky::particle
