//
// Created on 2026/12/02.
//

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace sky {
    using SpatialPoint = std::array<double, 3>;
    enum class SpatialSegmentKind : uint8_t { LINEAR, BEZIER, END };
    struct SpatialSegment {
        SpatialSegmentKind          kind = SpatialSegmentKind::LINEAR;
        std::array<SpatialPoint, 4> control{};
    };
    struct SpatialPath {
        std::vector<SpatialSegment> segments;
        bool                        closed = false;
    };
    struct SpatialPathSamplingOptions {
        double   absoluteLengthError = .001;
        double   relativeLengthError = .00001;
        double   chordError          = .005;
        double   maxTangentAngle     = .05235987755982989;
        double   maxStep             = 2.;
        uint32_t maxSamples          = 8192;
        uint32_t maxDepth            = 20;
    };
    struct SpatialPathSample {
        SpatialPoint position{}, tangent{};
        double       distance = 0, parameter = 0;
        uint32_t     segment = 0;
    };
    struct SpatialPathFrame {
        SpatialPoint position{}, tangent{}, normal{}, binormal{};
        double       distance = 0, parameter = 0;
        uint32_t     segment = 0;
    };
    bool ValidateSpatialPath(const SpatialPath &path, std::string &error);
    bool EvaluateSpatialSegment(const SpatialSegment &segment, double parameter, SpatialPathSample &output, std::string &error);
    bool SpatialSegmentCurvature(const SpatialSegment &segment, double parameter, double &output, std::string &error);

    class SpatialPathSampler {
    public:
        // Failed rebuilds preserve the previous sampler. Successful samples never extrapolate.
        bool                                  Build(const SpatialPath &path, const SpatialPathSamplingOptions &options, std::string &error);
        bool                                  Sample(double distance, SpatialPathSample &output, std::string &error) const;
        bool                                  SampleFrame(double distance, SpatialPathFrame &output, std::string &error) const;
        double                                Length() const;
        double                                MaxCurvature() const;
        const std::vector<SpatialPathSample> &Knots() const;

    private:
        SpatialPath                    path;
        std::vector<SpatialPathSample> knots;
        std::vector<SpatialPoint>      knotNormals;
        double                         maxCurvature = 0;
    };
} // namespace sky
