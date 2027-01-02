#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <optional>
#include <variant>

namespace sky::aurora {
    struct SceneBloomSettings;
    struct ShaderResources;

    namespace shared {
        struct BloomParams;
    } // namespace shared

    class SceneBloomRenderer {
    public:
        FrameOperationResult                       Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders);
        std::variant<FrameError, GraphImageHandle> Apply(FrameGraphBuildContext   &context,
                                                         GraphImageHandle          hdrColor,
                                                         Extent2D                  extent,
                                                         const SceneBloomSettings &settings,
                                                         float                     residualExposureLog2);
        void                                       Reset();

    private:
        FrameOperationResult EnsureSampler(FrameGraphBuildContext &context);
        FrameOperationResult RunFullscreen(FrameGraphBuildContext    &context,
                                           ShaderHandle               shader,
                                           const shared::BloomParams &params,
                                           GraphImageHandle           source,
                                           GraphImageHandle           secondary,
                                           GraphImageHandle           destination,
                                           Extent2D                   destinationExtent,
                                           const char                *profileLabel);

        ShaderHandle                prefilter;
        ShaderHandle                downsample;
        ShaderHandle                anamorphicBlur;
        ShaderHandle                anamorphicCombine;
        ShaderHandle                upsample;
        SamplerHandle               linearSampler;
        std::optional<RendererInfo> preparedInfo;
    };
} // namespace sky::aurora
