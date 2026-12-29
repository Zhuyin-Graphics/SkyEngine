//
// Created on 2026/12/18.
//

#pragma once

#include <cmath>
#include <core/math/Matrix4.h>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>

namespace sky::water::detail {
    inline bool InRange(double value, double min, double max)
    {
        return std::isfinite(value) && value >= min && value <= max;
    }

    inline bool FiniteVec2(const Vector2 &v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y);
    }

    inline bool FiniteVec3(const Vector3 &v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    inline bool FiniteVec4(const Vector4 &v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
    }

    inline bool FiniteMat4(const Matrix4 &m)
    {
        for (uint32_t i = 0; i < 16; ++i) {
            if (!std::isfinite(m.v[i]))
                return false;
        }
        return true;
    }

    inline bool InvertibleMat4(const Matrix4 &m)
    {
        if (!FiniteMat4(m))
            return false;
        const float det = m.Determinant();
        if (!std::isfinite(det) || std::abs(det) <= 1e-12f)
            return false;
        return FiniteMat4(m.Inverse());
    }

    inline bool NonNegativeColor(const Vector3 &c)
    {
        return FiniteVec3(c) && c.x >= 0.f && c.y >= 0.f && c.z >= 0.f;
    }
} // namespace sky::water::detail
