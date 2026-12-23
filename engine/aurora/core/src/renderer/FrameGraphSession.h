#pragma once

#include "RenderDeviceSession.h"
#include "resource/ResourceUploader.h"

#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace sky::aurora {

    // Builds and dispatches one FrozenFrameGraph from a prepared snapshot using RenderDeviceSession.
    class FrameGraphSession final {
    public:
        using DiscardCallback = std::function<void(const EncodingFrame &, const FrameError &)>;

        FrameGraphSession(RenderDeviceSession &deviceSession, ResourceCatalog &catalog, ResourceUploader &uploader,
                          const std::map<ResourceKey, ResourceTicket> &tickets);

        void BuildAndDispatch(PreparedRenderFrame           frame,
                              std::vector<EncodingFrame>   &encoding,
                              std::optional<RendererError> &terminal,
                              const DiscardCallback        &onDiscard);

    private:
        std::optional<FrameError> PrepareFrameFeatures(PreparedRenderFrame &frame);
        std::optional<FrameError> PrepareGraphResources(PreparedRenderFrame &frame, FrameGraphWork &graph);
        bool                      NeedsOutput(const PreparedRenderFrame &frame, ViewportId id) const;
        std::optional<FrameError> AcquireFrameOutputs(PreparedRenderFrame &frame, FrameGraphWork &graph, std::optional<RendererError> &terminal);
        std::optional<FrameError> ImportResourceImages(const PreparedRenderFrame &frame, FrameGraphWork &graph, FrameComposer &composer);
        std::optional<FrameError> ImportFrameOutputs(PreparedRenderFrame &frame, FrameGraphWork &graph, FrameComposer &composer);
        std::optional<FrameError> BuildFeaturePasses(const PreparedRenderFrame &frame, FrameGraphWork &graph, FrameComposer &composer);
        void                      FinalizeFrameOutputs(PreparedRenderFrame &frame, FrameGraphWork &graph, FrameComposer &composer);
        std::optional<FrameError> AppendReadbacks(const PreparedRenderFrame &frame, FrameGraphWork &graph);
        std::optional<FrameError> DispatchFrame(PreparedRenderFrame         &frame,
                                                FrameGraphWork              &graph,
                                                std::vector<EncodingFrame>  &encoding,
                                                std::optional<RendererError> &terminal);

        RenderDeviceSession                         &deviceSession;
        ResourceCatalog                             &catalog;
        ResourceUploader                            &uploader;
        const std::map<ResourceKey, ResourceTicket> &tickets;
    };

} // namespace sky::aurora
