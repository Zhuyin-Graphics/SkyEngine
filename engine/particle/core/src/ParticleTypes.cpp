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

    float EvaluateScalarCurve(const curve::Curve &curve, float time) noexcept
    {
        if (curve.keys.empty())
            return 1.f;
        return curve.Evaluate(time).x;
    }

    Vector3 EvaluateVec3Curve(const curve::Curve &curve, float time) noexcept
    {
        if (curve.keys.empty())
            return {0.f, 0.f, 0.f};
        const Vector4 v = curve.Evaluate(time);
        return {v.x, v.y, v.z};
    }

    Color EvaluateColorCurve(const curve::Curve &curve, float time) noexcept
    {
        if (curve.keys.empty())
            return {1.f, 1.f, 1.f, 1.f};
        const Vector4 v = curve.Evaluate(time);
        return {v.x, v.y, v.z, v.w};
    }

    bool ParticleUserParamValue::operator==(const ParticleUserParamValue &rhs) const noexcept
    {
        return name == rhs.name && type == rhs.type && floatValue == rhs.floatValue && vec3Value == rhs.vec3Value &&
               colorValue.r == rhs.colorValue.r && colorValue.g == rhs.colorValue.g && colorValue.b == rhs.colorValue.b &&
               colorValue.a == rhs.colorValue.a && boolValue == rhs.boolValue;
    }

    bool ValidateParticleCurve(const curve::Curve &curve, uint32_t expectedChannels, bool allowEmpty, std::string &error)
    {
        if (curve.channels != expectedChannels)
            return Fail(error, "Particle curve channel count mismatch");
        if (curve.keys.empty()) {
            if (allowEmpty)
                return true;
            return Fail(error, "Particle curve requires at least one key");
        }
        return curve.Validate(error);
    }

    bool ValidateFloatParam(const FloatParam &param, std::string &error)
    {
        if (!IsValidParticleEnum(param.mode) || !IsFinite(param.constant) || !IsFinite(param.min) || !IsFinite(param.max) ||
            !IsFinite(param.scale) || !IsFinite(param.bias))
            return Fail(error, "FloatParam contains invalid mode or non-finite values");
        if (param.mode == ParticleParamMode::RANGE && param.min > param.max)
            return Fail(error, "FloatParam range min exceeds max");
        if (!ValidateParticleCurve(param.curve, 1u, true, error))
            return false;
        if (param.mode == ParticleParamMode::CURVE && param.curve.keys.empty() && !param.curveAsset)
            return Fail(error, "FloatParam CURVE mode requires at least one key or curveAsset");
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
        if (!ValidateParticleCurve(param.curve, 3u, true, error))
            return false;
        if (param.mode == ParticleParamMode::CURVE && param.curve.keys.empty() && !param.curveAsset)
            return Fail(error, "Vec3Param CURVE mode requires at least one key or curveAsset");
        if (param.mode == ParticleParamMode::USER_PARAM && param.userParam.GetStr().empty())
            return Fail(error, "Vec3Param USER_PARAM mode requires a user parameter name");
        return true;
    }

    bool ValidateColorParam(const ColorParam &param, std::string &error)
    {
        if (!IsValidParticleEnum(param.mode) || !IsFinite(param.constant) || !IsFinite(param.min) || !IsFinite(param.max))
            return Fail(error, "ColorParam contains invalid mode or non-finite values");
        if (!ValidateParticleCurve(param.gradient, 4u, true, error))
            return false;
        if (param.mode == ParticleColorParamMode::GRADIENT && param.gradient.keys.empty() && !param.curveAsset)
            return Fail(error, "ColorParam GRADIENT mode requires at least one key or curveAsset");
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
