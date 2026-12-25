//
// Created on 2026/12/15.
//

#pragma once

#include <aurora/pipeline/SceneOcclusionCuller.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/ScenePostProcessSettings.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <cstdint>
#include <optional>
#include <span>

namespace sky::aurora {

    // Owned per-output post-process settings extension (GTAO, Hi-Z SSR).
    FrameExtensionPayload ScenePostProcessInput(Name feature, ViewportId output, const ScenePostProcessSettings &settings);

    // CPU reference evaluators matching Gtao.slang and Ssr.slang for deterministic testing.
    float EvaluateGtaoHorizonCpu(std::span<const float>  depthBuffer,
                                 Extent2D                extent,
                                 uint32_t                px,
                                 uint32_t                py,
                                 const Matrix4          &inverseProjection,
                                 bool                    reverseZ,
                                 const SceneGtaoSettings &settings) noexcept;

    bool TraceHiZSsrCpu(const HiZPyramidCpu   &hiZ,
                        const Vector3         &originWorld,
                        const Vector3         &reflectDirWorld,
                        const Matrix4         &viewProjection,
                        const SceneSsrSettings &settings,
                        float                 &outHitU,
                        float                 &outHitV,
                        float                 &outHitT) noexcept;

} // namespace sky::aurora
