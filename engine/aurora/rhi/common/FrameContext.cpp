#include <common/FrameContext.h>
#include <common/BackendValidationUtils.h>
#include <common/FrameTransientPool.h>

namespace sky::aurora {

    void PopulateCommonFrameGraphTelemetry(const FrozenFrameGraph        &graph,
                                           std::span<const uint32_t>      livePasses,
                                           const FrameResourceBindings   &bindings,
                                           const FrameTransientPoolStats &poolStats,
                                           FrameGraphTelemetry           &out) noexcept
    {
        const auto &passes = graph.GetData().passes;
        out.totalPasses    = static_cast<uint32_t>(passes.size());
        out.livePasses     = static_cast<uint32_t>(livePasses.size());
        out.culledPasses   = out.totalPasses >= out.livePasses ? out.totalPasses - out.livePasses : 0u;
        for (const auto index : livePasses) {
            if (index >= passes.size())
                continue;
            const auto &pass = passes[index];
            if (const auto *raster = std::get_if<FrameRasterPass>(&pass)) {
                ++out.rasterPasses;
                out.drawCalls += static_cast<uint32_t>(raster->draws.size());
            } else if (std::holds_alternative<FrameComputePass>(pass)) {
                ++out.computePasses;
                ++out.computeDispatches;
            } else if (std::holds_alternative<BufferCopyPass>(pass) || std::holds_alternative<BufferImageCopyPass>(pass)) {
                ++out.copyPasses;
            } else if (std::holds_alternative<ClearImagePass>(pass)) {
                ++out.clearPasses;
            }
        }
        out.aliasingMode           = bindings.aliasingMode;
        out.transientLogicalBytes  = bindings.transientLogicalBytes;
        out.transientPhysicalBytes = bindings.transientPhysicalBytes;
        out.transientHeapBlocks    = bindings.transientHeapBlocks;
        out.transientObjectAliases = bindings.transientObjectAliases;
        out.transientHeapAliases   = bindings.transientHeapAliases;
        out.transientEvictions     = poolStats.evictions;
    }

    FrameError *FindEncodingFailure(std::span<std::optional<FrameError>> errors) noexcept
    {
        FrameError *first = nullptr;
        // A later device loss must close the backend even when an earlier task failed recoverably.
        for (auto &error : errors) {
            if (!error)
                continue;
            if (IsDeviceLostError(*error))
                return &*error;
            if (!first)
                first = &*error;
        }
        return first;
    }

} // namespace sky::aurora
