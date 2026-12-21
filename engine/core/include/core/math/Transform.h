//
// Created by Zach Lee on 2021/11/13.
//

#pragma once

#include <algorithm>
#include <cmath>
#include <core/math/Math.h>
#include <core/math/Matrix3.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <core/math/Quaternion.h>

namespace sky {

    struct Transform {
        Vector3    translation = {0, 0, 0};
        Vector3    scale       = {1, 1, 1};
        Quaternion rotation    = {1, 0, 0, 0};

        inline Vector3 Translate(const Vector3 &rhs) const
        {
            return rotation * (scale * rhs) + translation;
        }

        inline Transform GetInverse() const
        {
            Transform result;
            result.rotation    = rotation.Conjugate();
            result.scale       = Vector3(1.f) / scale;
            result.translation = -result.scale * (result.rotation * translation);
            return result;
        }

        // Pure TRS composition (component-wise scale); cannot represent shear under rotated non-uniform parent scale.
        // Use Matrix4 composition (e.g. TransformComponent::GetWorldMatrix()) when exact affine shear is required.
        inline Transform operator*(const Transform &rhs) const
        {
            Transform result;
            result.rotation    = rotation * rhs.rotation;
            result.scale       = scale * rhs.scale;
            result.translation = Translate(rhs.translation);
            return result;
        }

        inline bool HasNonUniformScale(float eps = 1e-4f) const
        {
            const float maxAbs = std::max({1.f, std::fabs(scale.x), std::fabs(scale.y), std::fabs(scale.z)});
            const float tol    = eps * maxAbs;
            return std::fabs(scale.x - scale.y) > tol || std::fabs(scale.y - scale.z) > tol || std::fabs(scale.x - scale.z) > tol;
        }

        // Returns true when parent.scale fails to commute with child.rotation (S_parent * R_child != R_child * S_parent).
        static inline bool WouldShear(const Transform &parent, const Transform &child, float eps = 1e-4f)
        {
            if (!parent.HasNonUniformScale(eps)) {
                return false;
            }
            Quaternion q = child.rotation;
            q.Normalize();
            const float qTol = eps * 0.25f;
            if (std::fabs(q.x) <= qTol && std::fabs(q.y) <= qTol && std::fabs(q.z) <= qTol) {
                return false;
            }
            const Matrix4 r      = q.ToMatrix();
            const float   maxAbs = std::max({1.f, std::fabs(parent.scale.x), std::fabs(parent.scale.y), std::fabs(parent.scale.z)});
            const float   tol    = eps * maxAbs;
            for (uint32_t row = 0; row < 3; ++row) {
                for (uint32_t col = 0; col < 3; ++col) {
                    if (row != col && std::fabs((parent.scale[row] - parent.scale[col]) * r.m[col][row]) > tol) {
                        return true;
                    }
                }
            }
            return false;
        }

        inline Vector3 GetRotationEuler() const { return rotation.ToEulerYZX(); }
        inline void SetRotationFromEuler(const Vector3 &euler) { rotation.FromEulerYZX(euler); }

        inline Matrix4 ToMatrix() const
        {
            auto matR = rotation.ToMatrix();
            matR[0] *= scale.x;
            matR[1] *= scale.y;
            matR[2] *= scale.z;

            matR[3][0] = translation.x;
            matR[3][1] = translation.y;
            matR[3][2] = translation.z;
            return matR;
        }

        static const Transform &GetIdentity()
        {
            static const Transform transform;
            return transform;
        }
    };

} // namespace sky
