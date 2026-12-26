//
// Created on 2026/12/17.
//

#include <water/WaterSnapshot.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>

namespace sky::water {
    WaterWaveSyncCapability WaterSnapshot::GetSyncCapability() const
    {
        WaterWaveSyncCapability combined;
        for (const auto &body : bodies) {
            if (body && body->IsEnabled())
                combined = CombineSyncCapability(combined, body->GetSyncCapability());
        }
        return combined;
    }

    WaterStatus WaterSnapshot::SampleSurface(const Vector3 &position, WaterSurfaceSample &out) const
    {
        if (!detail::FiniteVec3(position))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water sample position must be finite"};

        const IWaterBodySurface *best = nullptr;
        for (const auto &body : bodies) {
            if (!body || !body->IsEnabled() || !body->ContainsXZ(position))
                continue;
            if (!best || body->GetPriority() > best->GetPriority())
                best = body.get();
        }

        if (!best) {
            WaterSurfaceSample empty;
            empty.surfaceHeight   = state.waterLevelOffset;
            empty.waterDepth      = 0.f;
            empty.normal          = {0.f, 1.f, 0.f};
            empty.insideWaterBody = false;
            out                   = empty;
            return {};
        }

        if (const auto error = best->SampleSurface(position, state, out))
            return error;
        if (out.insideWaterBody && bedHeightProvider && out.bodyType != WaterBodyType::WATERFALL) {
            float bedHeight = 0.f;
            if (bedHeightProvider->QueryBedHeight(position, bedHeight) && std::isfinite(bedHeight)) {
                if (bedHeight >= out.surfaceHeight) {
                    out.waterDepth      = 0.f;
                    out.insideWaterBody = false;
                } else {
                    const float seabedDepth = out.surfaceHeight - bedHeight;
                    out.waterDepth          = out.lipBounded ? std::min(out.waterDepth, seabedDepth) : seabedDepth;
                }
            }
        }
        return {};
    }

    WaterStatus WaterSnapshot::SampleSurfaceBatch(std::span<const Vector3> positions, std::span<WaterSurfaceSample> out) const
    {
        if (positions.size() != out.size())
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water sample batch requires matching input and output sizes"};

        std::vector<WaterSurfaceSample> staging(positions.size());
        for (size_t i = 0; i < positions.size(); ++i) {
            if (const auto error = SampleSurface(positions[i], staging[i]))
                return error;
        }
        std::copy(staging.begin(), staging.end(), out.begin());
        return {};
    }

    WaterStatus WaterSnapshot::BuildRenderFrame(const Vector3 *externalWind, WaterRenderFrame &out) const
    {
        if (stopped)
            return WaterError{WaterErrorCode::STOPPED, "Water snapshot is stopped"};
        if (externalWind && !detail::FiniteVec3(*externalWind))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "External wind velocity must be finite"};

        WaterRenderFrame frame;
        frame.enabled           = !bodies.empty();
        frame.wind              = externalWind ? *externalWind : state.wind;
        frame.wavePhaseSeconds  = wavePhaseSeconds;
        if (stamp.world)
            frame.source = stamp;
        frame.synchronizedClock = sync.synchronized;

        std::vector<const IWaterBodySurface *> ordered;
        ordered.reserve(bodies.size());
        for (const auto &body : bodies) {
            if (body && body->IsEnabled())
                ordered.push_back(body.get());
        }
        std::stable_sort(ordered.begin(), ordered.end(), [](const IWaterBodySurface *a, const IWaterBodySurface *b) {
            return a->GetPriority() > b->GetPriority();
        });

        uint32_t count = 0;
        for (const auto *body : ordered) {
            if (count >= WaterStateLimits::MAX_RENDER_WATER_BODIES)
                break;
            frame.draws[count] = body->BuildRenderDraw(state);
            frame.allBodiesSyncable  = frame.allBodiesSyncable && frame.draws[count].syncable;
            frame.hasTimeIntegration = frame.hasTimeIntegration || frame.draws[count].hasTimeIntegration;
            if (count == 0)
                frame.compositeShading = frame.draws[0].shading;
            else if (frame.compositeShading.debugView == WaterDebugView::NONE &&
                     frame.draws[count].shading.debugView != WaterDebugView::NONE)
                frame.compositeShading.debugView = frame.draws[count].shading.debugView;
            ++count;
        }
        frame.drawCount = count;
        frame.enabled   = count > 0;

        if (const auto error = ValidateWaterRenderFrame(frame))
            return error;
        out = std::move(frame);
        return {};
    }
} // namespace sky::water
