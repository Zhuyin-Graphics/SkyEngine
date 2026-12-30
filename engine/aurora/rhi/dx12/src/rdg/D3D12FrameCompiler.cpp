#include "D3D12FrameCompiler.h"

#include "D3D12GraphInternal.h"

namespace sky::aurora {
    static_assert(sizeof(CmdDrawLinear) == sizeof(D3D12_DRAW_ARGUMENTS));
    static_assert(sizeof(CmdDrawIndexed) == sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    static_assert(sizeof(CmdDispatch) == sizeof(D3D12_DISPATCH_ARGUMENTS));

    D3D12CompileResult D3D12FrameCompiler::Compile(std::shared_ptr<const FrozenFrameGraph> graph, const FrameGraphAnalysis &analysis)
    {
        if (analysis.livePasses.empty() && analysis.usedBuffers.empty() && analysis.usedImages.empty())
            return FrameNoWork{};

        d3d12_rdg::D3D12CompileState state(device, context, slot, resolved, graph->GetData(), analysis);
        return state.Compile(std::move(graph));
    }
} // namespace sky::aurora
