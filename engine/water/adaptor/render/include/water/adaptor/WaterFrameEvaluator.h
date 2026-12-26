//
// Created on 2026/12/17.
//

#pragma once

#include <optional>
#include <unordered_map>
#include <water/WaterRendering.h>

namespace sky::water {
    struct WaterFrameEvaluation {
        std::optional<WaterRenderFrame> frame;
        WaterStatus                     error;
        WaterStatus                     authoredFallback;
    };

    // Main-thread packet scope freezes successes, failures, and missing bindings equally.
    class WaterFrameEvaluator final {
    public:
        WaterStatus          BeginExtraction(double timeSeconds);
        void                 EndExtraction();
        WaterFrameEvaluation Evaluate(const Uuid &world, double timeSeconds);

    private:
        std::unordered_map<Uuid, WaterFrameEvaluation> worlds;
        double                                         extractionTime = 0.0;
        bool                                           extracting     = false;
    };
} // namespace sky::water
