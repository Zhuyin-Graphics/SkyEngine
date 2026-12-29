// Created on 2026/12/18.
#include <water/WaterSceneCopyPass.slangh>

float4 VSMain(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * 2.0 - 1.0, 0, 1);
}

float4 FSMain(float4 position : SV_Position) : SV_Target
{
    float2 uv  = clamp(position.xy * gCopyParams.dstInvExtent.xy, 0.0, 1.0);
    float3 rgb = gSourceColor.SampleLevel(gSourceSampler, uv, 0).rgb;

    float linZ = 65000.0;
    if (gCopyParams.depthPolicy.z > 0.5) {
        float d            = gSceneDepth.SampleLevel(gDepthSampler, uv, 0);
        bool  reverseDepth = gCopyParams.depthPolicy.x > 0.5;
        bool  background   = reverseDepth ? (d <= 0.0) : (d >= 1.0);
        if (!background) {
            float denom = d - gCopyParams.depthPolicy.y;
            if (abs(denom) > 1e-7)
                linZ = clamp(abs(gCopyParams.depthPolicy.w / denom), 0.0, 60000.0);
        }
    }
    return float4(rgb, linZ);
}
