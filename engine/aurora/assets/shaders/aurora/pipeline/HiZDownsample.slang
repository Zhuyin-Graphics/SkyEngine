#include <aurora/pipeline/HiZPass.slangh>

// Depth pyramid reduction: FARTHEST (nearestMode=false) for occlusion culling, NEAREST (nearestMode=true) for SSR.
float ReduceDepth(float a, float b, bool reverseZ, bool nearestMode)
{
    return (reverseZ != nearestMode) ? min(a, b) : max(a, b);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint dstW = max((uint)gHiZ.sourceExtent.z, 1u);
    uint dstH = max((uint)gHiZ.sourceExtent.w, 1u);
    if (dispatchThreadId.x >= dstW || dispatchThreadId.y >= dstH)
        return;

    uint srcW = max((uint)gHiZ.sourceExtent.x, 1u);
    uint srcH = max((uint)gHiZ.sourceExtent.y, 1u);
    bool reverseZ    = gHiZ.control.x > 0.5;
    bool copyPass    = gHiZ.control.y < 0.5;
    bool nearestMode = gHiZ.control.z > 0.5;

    if (copyPass) {
        int2 srcCoord = int2(min(dispatchThreadId.x, srcW - 1u), min(dispatchThreadId.y, srcH - 1u));
        gHiZDest[dispatchThreadId.xy] = gHiZSource.Load(int3(srcCoord, 0));
        return;
    }

    int2 baseCoord = int2(dispatchThreadId.xy * 2u);
    int2 maxCoord = int2(srcW - 1u, srcH - 1u);

    float d00 = gHiZSource.Load(int3(min(baseCoord + int2(0, 0), maxCoord), 0));
    float d10 = gHiZSource.Load(int3(min(baseCoord + int2(1, 0), maxCoord), 0));
    float d01 = gHiZSource.Load(int3(min(baseCoord + int2(0, 1), maxCoord), 0));
    float d11 = gHiZSource.Load(int3(min(baseCoord + int2(1, 1), maxCoord), 0));
    float reduced = ReduceDepth(ReduceDepth(d00, d10, reverseZ, nearestMode),
                                ReduceDepth(d01, d11, reverseZ, nearestMode), reverseZ, nearestMode);

    // Handle odd source dimensions conservatively by sampling the trailing border texels.
    bool extraX = (srcW & 1u) != 0u && (srcW > 1u);
    bool extraY = (srcH & 1u) != 0u && (srcH > 1u);
    if (extraX) {
        float d20 = gHiZSource.Load(int3(min(baseCoord + int2(2, 0), maxCoord), 0));
        float d21 = gHiZSource.Load(int3(min(baseCoord + int2(2, 1), maxCoord), 0));
        reduced = ReduceDepth(reduced, ReduceDepth(d20, d21, reverseZ, nearestMode), reverseZ, nearestMode);
    }
    if (extraY) {
        float d02 = gHiZSource.Load(int3(min(baseCoord + int2(0, 2), maxCoord), 0));
        float d12 = gHiZSource.Load(int3(min(baseCoord + int2(1, 2), maxCoord), 0));
        reduced = ReduceDepth(reduced, ReduceDepth(d02, d12, reverseZ, nearestMode), reverseZ, nearestMode);
    }
    if (extraX && extraY) {
        float d22 = gHiZSource.Load(int3(min(baseCoord + int2(2, 2), maxCoord), 0));
        reduced = ReduceDepth(reduced, d22, reverseZ, nearestMode);
    }

    gHiZDest[dispatchThreadId.xy] = reduced;
}
