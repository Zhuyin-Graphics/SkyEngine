#include <particle/ParticleTypes.h>

#include <core/math/MathUtil.h>
#include <algorithm>
#include <cmath>

namespace sky::particle {
    namespace {
        bool Fail(std::string &error, const char *message)
        {
            error = message;
            return false;
        }
    } // namespace

    bool ParticleBounds::Valid() const noexcept
    {
        return IsFinite(min) && IsFinite(max) && min.x <= max.x && min.y <= max.y && min.z <= max.z;
    }

    bool ParticleBounds::NonEmpty() const noexcept
    {
        return Valid() && (min.x < max.x || min.y < max.y || min.z < max.z);
    }

    float FloatCurve::Evaluate(float time) const noexcept
    {
        if (keys.empty())
            return 1.f;
        if (keys.size() == 1 || time <= keys.front().time)
            return keys.front().value;
        if (time >= keys.back().time)
            return keys.back().value;
        const auto upper = std::upper_bound(keys.begin(), keys.end(), time, [](float t, const FloatCurveKey &k) { return t < k.time; });
        const auto &b    = *upper;
        const auto &a    = *(upper - 1);
        const float span = b.time - a.time;
        const float u    = span > 0.f ? (time - a.time) / span : 0.f;
        return a.value + (b.value - a.value) * u;
    }

    Vector3 Vec3Curve::Evaluate(float time) const noexcept
    {
        if (keys.empty())
            return {0.f, 0.f, 0.f};
        if (keys.size() == 1 || time <= keys.front().time)
            return keys.front().value;
        if (time >= keys.back().time)
            return keys.back().value;
        const auto upper = std::upper_bound(keys.begin(), keys.end(), time, [](float t, const Vec3CurveKey &k) { return t < k.time; });
        const auto &b    = *upper;
        const auto &a    = *(upper - 1);
        const float span = b.time - a.time;
        const float u    = span > 0.f ? (time - a.time) / span : 0.f;
        return a.value + (b.value - a.value) * u;
    }

    Color ColorGradient::Evaluate(float time) const noexcept
    {
        if (keys.empty())
            return {1.f, 1.f, 1.f, 1.f};
        if (keys.size() == 1 || time <= keys.front().time)
            return keys.front().color;
        if (time >= keys.back().time)
            return keys.back().color;
        const auto upper = std::upper_bound(keys.begin(), keys.end(), time, [](float t, const ColorGradientKey &k) { return t < k.time; });
        const auto &b    = *upper;
        const auto &a    = *(upper - 1);
        const float span = b.time - a.time;
        const float u    = span > 0.f ? (time - a.time) / span : 0.f;
        return Color{
            a.color.r + (b.color.r - a.color.r) * u,
            a.color.g + (b.color.g - a.color.g) * u,
            a.color.b + (b.color.b - a.color.b) * u,
            a.color.a + (b.color.a - a.color.a) * u,
        };
    }

    bool ParticleUserParamValue::operator==(const ParticleUserParamValue &rhs) const noexcept
    {
        return name == rhs.name && type == rhs.type && floatValue == rhs.floatValue && vec3Value == rhs.vec3Value &&
               colorValue.r == rhs.colorValue.r && colorValue.g == rhs.colorValue.g && colorValue.b == rhs.colorValue.b &&
               colorValue.a == rhs.colorValue.a && boolValue == rhs.boolValue;
    }

    bool ValidateFloatCurve(const FloatCurve &curve, std::string &error)
    {
        if (curve.keys.size() > MAX_PARTICLE_KEYS)
            return Fail(error, "FloatCurve exceeds maximum key count");
        float prev = -1.f;
        for (const auto &key : curve.keys) {
            if (!IsFinite(key.time) || key.time < 0.f || key.time > 1.f || key.time <= prev || !IsFinite(key.value))
                return Fail(error, "FloatCurve keys must be finite and strictly ordered in [0, 1]");
            prev = key.time;
        }
        return true;
    }

    bool ValidateVec3Curve(const Vec3Curve &curve, std::string &error)
    {
        if (curve.keys.size() > MAX_PARTICLE_KEYS)
            return Fail(error, "Vec3Curve exceeds maximum key count");
        float prev = -1.f;
        for (const auto &key : curve.keys) {
            if (!IsFinite(key.time) || key.time < 0.f || key.time > 1.f || key.time <= prev || !IsFinite(key.value))
                return Fail(error, "Vec3Curve keys must be finite and strictly ordered in [0, 1]");
            prev = key.time;
        }
        return true;
    }

    bool ValidateColorGradient(const ColorGradient &gradient, std::string &error)
    {
        if (gradient.keys.size() > MAX_PARTICLE_KEYS)
            return Fail(error, "ColorGradient exceeds maximum key count");
        float prev = -1.f;
        for (const auto &key : gradient.keys) {
            if (!IsFinite(key.time) || key.time < 0.f || key.time > 1.f || key.time <= prev || !IsFinite(key.color))
                return Fail(error, "ColorGradient keys must be finite and strictly ordered in [0, 1]");
            prev = key.time;
        }
        return true;
    }

    bool ValidateFloatParam(const FloatParam &param, std::string &error)
    {
        if (!IsValidParticleEnum(param.mode) || !IsFinite(param.constant) || !IsFinite(param.min) || !IsFinite(param.max) ||
            !IsFinite(param.scale) || !IsFinite(param.bias))
            return Fail(error, "FloatParam contains invalid mode or non-finite values");
        if (param.mode == ParticleParamMode::RANGE && param.min > param.max)
            return Fail(error, "FloatParam range min exceeds max");
        if (!ValidateFloatCurve(param.curve, error))
            return false;
        if (param.mode == ParticleParamMode::CURVE && param.curve.keys.empty())
            return Fail(error, "FloatParam CURVE mode requires at least one key");
        if (param.mode == ParticleParamMode::USER_PARAM && param.userParam.GetStr().empty())
            return Fail(error, "FloatParam USER_PARAM mode requires a user parameter name");
        return true;
    }

    bool ValidateVec3Param(const Vec3Param &param, std::string &error)
    {
        if (!IsValidParticleEnum(param.mode) || !IsFinite(param.constant) || !IsFinite(param.min) || !IsFinite(param.max) ||
            !IsFinite(param.scale) || !IsFinite(param.bias))
            return Fail(error, "Vec3Param contains invalid mode or non-finite values");
        if (param.mode == ParticleParamMode::RANGE &&
            (param.min.x > param.max.x || param.min.y > param.max.y || param.min.z > param.max.z))
            return Fail(error, "Vec3Param range min exceeds max");
        if (!ValidateVec3Curve(param.curve, error))
            return false;
        if (param.mode == ParticleParamMode::CURVE && param.curve.keys.empty())
            return Fail(error, "Vec3Param CURVE mode requires at least one key");
        if (param.mode == ParticleParamMode::USER_PARAM && param.userParam.GetStr().empty())
            return Fail(error, "Vec3Param USER_PARAM mode requires a user parameter name");
        return true;
    }

    bool ValidateColorParam(const ColorParam &param, std::string &error)
    {
        if (!IsValidParticleEnum(param.mode) || !IsFinite(param.constant) || !IsFinite(param.min) || !IsFinite(param.max))
            return Fail(error, "ColorParam contains invalid mode or non-finite values");
        if (!ValidateColorGradient(param.gradient, error))
            return false;
        if (param.mode == ParticleColorParamMode::GRADIENT && param.gradient.keys.empty())
            return Fail(error, "ColorParam GRADIENT mode requires at least one key");
        if (param.mode == ParticleColorParamMode::USER_PARAM && param.userParam.GetStr().empty())
            return Fail(error, "ColorParam USER_PARAM mode requires a user parameter name");
        return true;
    }

    bool ValidateLodPolicy(const ParticleLodPolicy &lod, std::string &error)
    {
        if (!IsFinite(lod.startDistance) || !IsFinite(lod.endDistance) || !IsFinite(lod.minRateScale) || !IsFinite(lod.cullDistance) ||
            lod.startDistance < 0.f || lod.endDistance < lod.startDistance || lod.cullDistance < lod.endDistance ||
            lod.minRateScale < 0.f || lod.minRateScale > 1.f)
            return Fail(error, "ParticleLodPolicy distances or rate scale are invalid");
        return true;
    }

} // namespace sky::particle
