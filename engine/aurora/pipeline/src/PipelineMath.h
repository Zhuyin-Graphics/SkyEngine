#pragma once

#include <algorithm>
#include <aurora/rhi/Core.h>
#include <cmath>
#include <core/math/Matrix4.h>
#include <cstdint>
#include <limits>

namespace sky::aurora {

    inline bool InvertMatrix4(const Matrix4 &m, Matrix4 &out) noexcept
    {
        const float *a = m.v;
        double       inv[16];

        inv[0] = double(a[5]) * a[10] * a[15] - double(a[5]) * a[11] * a[14] - double(a[9]) * a[6] * a[15] +
                 double(a[9]) * a[7] * a[14] + double(a[13]) * a[6] * a[11] - double(a[13]) * a[7] * a[10];
        inv[4] = -double(a[4]) * a[10] * a[15] + double(a[4]) * a[11] * a[14] + double(a[8]) * a[6] * a[15] -
                 double(a[8]) * a[7] * a[14] - double(a[12]) * a[6] * a[11] + double(a[12]) * a[7] * a[10];
        inv[8] = double(a[4]) * a[9] * a[15] - double(a[4]) * a[11] * a[13] - double(a[8]) * a[5] * a[15] +
                 double(a[8]) * a[7] * a[13] + double(a[12]) * a[5] * a[11] - double(a[12]) * a[7] * a[9];
        inv[12] = -double(a[4]) * a[9] * a[14] + double(a[4]) * a[10] * a[13] + double(a[8]) * a[5] * a[14] -
                  double(a[8]) * a[6] * a[13] - double(a[12]) * a[5] * a[10] + double(a[12]) * a[6] * a[9];

        inv[1] = -double(a[1]) * a[10] * a[15] + double(a[1]) * a[11] * a[14] + double(a[9]) * a[2] * a[15] -
                 double(a[9]) * a[3] * a[14] - double(a[13]) * a[2] * a[11] + double(a[13]) * a[3] * a[10];
        inv[5] = double(a[0]) * a[10] * a[15] - double(a[0]) * a[11] * a[14] - double(a[8]) * a[2] * a[15] +
                 double(a[8]) * a[3] * a[14] + double(a[12]) * a[2] * a[11] - double(a[12]) * a[3] * a[10];
        inv[9] = -double(a[0]) * a[9] * a[15] + double(a[0]) * a[11] * a[13] + double(a[8]) * a[1] * a[15] -
                 double(a[8]) * a[3] * a[13] - double(a[12]) * a[1] * a[11] + double(a[12]) * a[3] * a[9];
        inv[13] = double(a[0]) * a[9] * a[14] - double(a[0]) * a[10] * a[13] - double(a[8]) * a[1] * a[14] +
                  double(a[8]) * a[2] * a[13] + double(a[12]) * a[1] * a[10] - double(a[12]) * a[2] * a[9];

        inv[2] = double(a[1]) * a[6] * a[15] - double(a[1]) * a[7] * a[14] - double(a[5]) * a[2] * a[15] +
                 double(a[5]) * a[3] * a[14] + double(a[13]) * a[2] * a[7] - double(a[13]) * a[3] * a[6];
        inv[6] = -double(a[0]) * a[6] * a[15] + double(a[0]) * a[7] * a[14] + double(a[4]) * a[2] * a[15] -
                 double(a[4]) * a[3] * a[14] - double(a[12]) * a[2] * a[7] + double(a[12]) * a[3] * a[6];
        inv[10] = double(a[0]) * a[5] * a[15] - double(a[0]) * a[7] * a[13] - double(a[4]) * a[1] * a[15] +
                  double(a[4]) * a[3] * a[13] + double(a[12]) * a[1] * a[7] - double(a[12]) * a[3] * a[5];
        inv[14] = -double(a[0]) * a[5] * a[14] + double(a[0]) * a[6] * a[13] + double(a[4]) * a[1] * a[14] -
                  double(a[4]) * a[2] * a[13] - double(a[12]) * a[1] * a[6] + double(a[12]) * a[2] * a[5];

        inv[3] = -double(a[1]) * a[6] * a[11] + double(a[1]) * a[7] * a[10] + double(a[5]) * a[2] * a[11] -
                 double(a[5]) * a[3] * a[10] - double(a[9]) * a[2] * a[7] + double(a[9]) * a[3] * a[6];
        inv[7] = double(a[0]) * a[6] * a[11] - double(a[0]) * a[7] * a[10] - double(a[4]) * a[2] * a[11] +
                 double(a[4]) * a[3] * a[10] + double(a[8]) * a[2] * a[7] - double(a[8]) * a[3] * a[6];
        inv[11] = -double(a[0]) * a[5] * a[11] + double(a[0]) * a[7] * a[9] + double(a[4]) * a[1] * a[11] -
                  double(a[4]) * a[3] * a[9] - double(a[8]) * a[1] * a[7] + double(a[8]) * a[3] * a[5];
        inv[15] = double(a[0]) * a[5] * a[10] - double(a[0]) * a[6] * a[9] - double(a[4]) * a[1] * a[10] +
                  double(a[4]) * a[2] * a[9] + double(a[8]) * a[1] * a[6] - double(a[8]) * a[2] * a[5];

        const double det = double(a[0]) * inv[0] + double(a[1]) * inv[4] + double(a[2]) * inv[8] + double(a[3]) * inv[12];
        if (!std::isfinite(det) || std::abs(det) <= 1e-12) {
            return false;
        }
        const double invDet = 1.0 / det;
        for (int i = 0; i < 16; ++i) {
            const float v = static_cast<float>(inv[i] * invDet);
            if (!std::isfinite(v)) {
                return false;
            }
            out.v[i] = v;
        }
        return true;
    }

    // Projects a unit cube [-0.5, 0.5]^3 transformed by `world` into a conservative pixel scissor rect; returns false if culled.
    inline bool ComputeUnitBoxScreenScissor(const Matrix4 &viewProjection, const Matrix4 &world, Extent2D extent, Rect2D &outScissor) noexcept
    {
        if (extent.width == 0u || extent.height == 0u) {
            return false;
        }
        const Matrix4 mvp         = viewProjection * world;
        float         minNdcX     = std::numeric_limits<float>::max();
        float         maxNdcX     = -std::numeric_limits<float>::max();
        float         minNdcY     = std::numeric_limits<float>::max();
        float         maxNdcY     = -std::numeric_limits<float>::max();
        float         minNdcZ     = std::numeric_limits<float>::max();
        float         maxNdcZ     = -std::numeric_limits<float>::max();
        uint32_t      behindCount = 0u;

        for (uint32_t corner = 0u; corner < 8u; ++corner) {
            const float lx = (corner & 1u) ? 0.5f : -0.5f;
            const float ly = (corner & 2u) ? 0.5f : -0.5f;
            const float lz = (corner & 4u) ? 0.5f : -0.5f;

            const float cx = mvp.v[0] * lx + mvp.v[4] * ly + mvp.v[8] * lz + mvp.v[12];
            const float cy = mvp.v[1] * lx + mvp.v[5] * ly + mvp.v[9] * lz + mvp.v[13];
            const float cz = mvp.v[2] * lx + mvp.v[6] * ly + mvp.v[10] * lz + mvp.v[14];
            const float cw = mvp.v[3] * lx + mvp.v[7] * ly + mvp.v[11] * lz + mvp.v[15];

            if (!std::isfinite(cw) || cw <= 1e-4f) {
                ++behindCount;
                continue;
            }
            const float invW = 1.f / cw;
            const float nx   = cx * invW;
            const float ny   = cy * invW;
            const float nz   = cz * invW;
            if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz)) {
                outScissor = {.offset = {0, 0}, .extent = extent};
                return true;
            }
            minNdcX = std::min(minNdcX, nx);
            maxNdcX = std::max(maxNdcX, nx);
            minNdcY = std::min(minNdcY, ny);
            maxNdcY = std::max(maxNdcY, ny);
            minNdcZ = std::min(minNdcZ, nz);
            maxNdcZ = std::max(maxNdcZ, nz);
        }

        if (behindCount == 8u) {
            return false;
        }
        if (behindCount > 0u) {
            outScissor = {.offset = {0, 0}, .extent = extent};
            return true;
        }
        if (maxNdcX < -1.f || minNdcX > 1.f || maxNdcY < -1.f || minNdcY > 1.f || maxNdcZ < 0.f || minNdcZ > 1.f) {
            return false;
        }

        const float u0 = std::clamp(minNdcX * 0.5f + 0.5f, 0.f, 1.f);
        const float u1 = std::clamp(maxNdcX * 0.5f + 0.5f, 0.f, 1.f);
        // Unified clip space is +Y up; SV_Position pixel Y increases downward (uv.y = 0.5 - ndcY * 0.5).
        const float v0 = std::clamp(0.5f - maxNdcY * 0.5f, 0.f, 1.f);
        const float v1 = std::clamp(0.5f - minNdcY * 0.5f, 0.f, 1.f);

        const int32_t w  = static_cast<int32_t>(extent.width);
        const int32_t h  = static_cast<int32_t>(extent.height);
        const int32_t x0 = std::clamp(static_cast<int32_t>(std::floor(u0 * static_cast<float>(w))) - 1, 0, w);
        const int32_t x1 = std::clamp(static_cast<int32_t>(std::ceil(u1 * static_cast<float>(w))) + 1, 0, w);
        const int32_t y0 = std::clamp(static_cast<int32_t>(std::floor(v0 * static_cast<float>(h))) - 1, 0, h);
        const int32_t y1 = std::clamp(static_cast<int32_t>(std::ceil(v1 * static_cast<float>(h))) + 1, 0, h);
        if (x1 <= x0 || y1 <= y0) {
            return false;
        }
        outScissor = {.offset = {.x = x0, .y = y0}, .extent = {.width = static_cast<uint32_t>(x1 - x0), .height = static_cast<uint32_t>(y1 - y0)}};
        return true;
    }

} // namespace sky::aurora
