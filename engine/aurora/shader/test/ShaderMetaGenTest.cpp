//
// ShaderMetaGen unit tests: Slang reflection header generation, GPU ABI whitelist, and determinism.
//

#include <aurora/rhi/ShaderParameters.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderMetaGen.h>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

using namespace sky;
using namespace sky::aurora;

namespace {

    const char *kValidPassShader = R"(
struct ScenePassParams {
    float4x4 viewProj;
    float4   cameraPos;
    float2   viewportInv;
    float    exposure;
    uint     frameIndex;
    int      debugMode;
    int4     clusterDims;
    uint4    tileMask;
    float4   shCoeffs[4];
    float4x4 cascadeMats[2];
};

[[vk::binding(0, 1)]] ConstantBuffer<ScenePassParams> gPass;
[[vk::binding(1, 1)]] Texture2D<float4>               gSceneColor;
[[vk::binding(2, 1)]] SamplerState                    gLinearSampler;
[[vk::binding(3, 1)]] RWTexture2D<float4>             gOutputImage;
[[vk::binding(4, 1)]] StructuredBuffer<float4>        gLightBuffer;

[shader("compute")]
[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID)
{
    gOutputImage[tid.xy] = gSceneColor.Load(int3(tid.xy, 0)) * gPass.cameraPos + gLightBuffer[0];
}
)";

} // namespace

TEST(ShaderMetaGenTest, GeneratesDeterministicHeaderWithAlignedLayoutAndSlots)
{
    ShaderMetaGenRequest req;
    req.sourcePath    = "aurora/passes/example_pass.slang";
    req.source        = kValidPassShader;
    req.namespaceName = "sky::aurora::meta";
    req.passName      = "ExamplePass";

    ShaderMetaGenResult first;
    ASSERT_TRUE(GenerateShaderMetaHeader(req, first)) << first.error;
    EXPECT_NE(first.layoutFingerprint, 0u);
    EXPECT_NE(first.header.find("namespace sky::aurora::meta {"), std::string::npos);
    EXPECT_NE(first.header.find("struct alignas(16) ScenePassParams {"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(16) ::sky::Matrix4 viewProj{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(16) ::sky::Vector4 cameraPos{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(8) ::sky::Vector2 viewportInv{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(4) float exposure{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(4) uint32_t frameIndex{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(4) int32_t debugMode{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(16) std::array<int32_t, 4> clusterDims{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(16) std::array<uint32_t, 4> tileMask{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(16) ::sky::Vector4 shCoeffs[4]{};"), std::string::npos);
    EXPECT_NE(first.header.find("alignas(16) ::sky::Matrix4 cascadeMats[2]{};"), std::string::npos);
    EXPECT_NE(first.header.find("static_assert(std::is_standard_layout_v<ScenePassParams>);"), std::string::npos);
    EXPECT_NE(first.header.find("struct ExamplePassBindings {"), std::string::npos);
    EXPECT_NE(first.header.find("static constexpr uint64_t kLayoutFingerprint = 0x"), std::string::npos);
    EXPECT_NE(first.header.find("ShaderUniformSlot<ScenePassParams> gPass{{1u, 0u}};"), std::string::npos);
    EXPECT_NE(first.header.find("ShaderResourceSlot<::sky::aurora::ShaderResourceType::SAMPLED_IMAGE> gSceneColor{1u, 1u};"), std::string::npos);
    EXPECT_NE(first.header.find("ShaderResourceSlot<::sky::aurora::ShaderResourceType::SAMPLER> gLinearSampler{1u, 2u};"), std::string::npos);
    EXPECT_NE(first.header.find("ShaderResourceSlot<::sky::aurora::ShaderResourceType::STORAGE_IMAGE> gOutputImage{1u, 3u};"), std::string::npos);
    EXPECT_NE(first.header.find("ShaderResourceSlot<::sky::aurora::ShaderResourceType::STORAGE_BUFFER> gLightBuffer{1u, 4u};"), std::string::npos);

    // Every emitted byte must be plain ASCII.
    for (const unsigned char ch : first.header) {
        EXPECT_LT(ch, 128u);
    }

    // Repeat generation must be byte-for-byte identical.
    ShaderMetaGenResult second;
    ASSERT_TRUE(GenerateShaderMetaHeader(req, second)) << second.error;
    EXPECT_EQ(first.header, second.header);
    EXPECT_EQ(first.layoutFingerprint, second.layoutFingerprint);

    // Verify the mirrored C++ struct compiles with exact offsets matching Slang reflection.
    struct alignas(16) MirrorScenePassParams {
        alignas(16) ::sky::Matrix4           viewProj{};
        alignas(16) ::sky::Vector4           cameraPos{};
        alignas(8) ::sky::Vector2            viewportInv{};
        alignas(4) float                     exposure{};
        alignas(4) uint32_t                  frameIndex{};
        alignas(4) int32_t                   debugMode{};
        alignas(16) std::array<int32_t, 4>   clusterDims{};
        alignas(16) std::array<uint32_t, 4>  tileMask{};
        alignas(16) ::sky::Vector4           shCoeffs[4]{};
        alignas(16) ::sky::Matrix4           cascadeMats[2]{};
    };
    static_assert(std::is_standard_layout_v<MirrorScenePassParams>);
    ASSERT_EQ(first.reflection.declaredBlocks.size(), 1u);
    const auto &block = first.reflection.declaredBlocks[0];
    EXPECT_GE(sizeof(MirrorScenePassParams), block.size);
    const auto findOffset = [&](const char *name) -> uint32_t {
        for (const auto &m : block.members)
            if (m.name == name)
                return m.offset;
        return UINT32_MAX;
    };
    EXPECT_EQ(offsetof(MirrorScenePassParams, viewProj), findOffset("viewProj"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, cameraPos), findOffset("cameraPos"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, viewportInv), findOffset("viewportInv"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, exposure), findOffset("exposure"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, frameIndex), findOffset("frameIndex"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, debugMode), findOffset("debugMode"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, clusterDims), findOffset("clusterDims"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, tileMask), findOffset("tileMask"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, shCoeffs), findOffset("shCoeffs"));
    EXPECT_EQ(offsetof(MirrorScenePassParams, cascadeMats), findOffset("cascadeMats"));
}

TEST(ShaderMetaGenTest, RejectsForbiddenGpuStructAbiTypes)
{
    const auto expectRejected = [](const char *label, const char *slangSource) {
        SCOPED_TRACE(label);
        ShaderMetaGenRequest req;
        req.sourcePath    = "forbidden.slang";
        req.source        = slangSource;
        req.namespaceName = "sky::aurora::meta";
        req.passName      = "ForbiddenPass";
        ShaderMetaGenResult res;
        EXPECT_FALSE(GenerateShaderMetaHeader(req, res)) << "Expected rejection for " << label;
        EXPECT_FALSE(res.error.empty());
    };

    expectRejected("bool scalar", R"(
struct BadBool { bool enabled; };
[[vk::binding(0, 1)]] ConstantBuffer<BadBool> gBad;
[shader("compute")] [numthreads(1,1,1)] void mainCS() {}
)");

    expectRejected("float3 vector", R"(
struct BadFloat3 { float3 pos; };
[[vk::binding(0, 1)]] ConstantBuffer<BadFloat3> gBad;
[shader("compute")] [numthreads(1,1,1)] void mainCS() {}
)");

    expectRejected("scalar array", R"(
struct BadScalarArr { float weights[4]; };
[[vk::binding(0, 1)]] ConstantBuffer<BadScalarArr> gBad;
[shader("compute")] [numthreads(1,1,1)] void mainCS() {}
)");

    expectRejected("float2 array", R"(
struct BadFloat2Arr { float2 taps[4]; };
[[vk::binding(0, 1)]] ConstantBuffer<BadFloat2Arr> gBad;
[shader("compute")] [numthreads(1,1,1)] void mainCS() {}
)");

    expectRejected("nested struct", R"(
struct Inner { float4 v; };
struct BadNested { Inner inner; };
[[vk::binding(0, 1)]] ConstantBuffer<BadNested> gBad;
[shader("compute")] [numthreads(1,1,1)] void mainCS() {}
)");

    expectRejected("ParameterBlock container", R"(
struct Params { float4 v; };
ParameterBlock<Params> gBlock;
[shader("compute")] [numthreads(1,1,1)] void mainCS() {}
)");
}

TEST(ShaderMetaGenTest, ResolvesVirtualIncludesViaShaderFileSystem)
{
    ShaderFileSystem fs;
    fs.AddVirtualFile("shared_types.slangh", "struct IncludedParams { float4 color; float intensity; };\n");

    ShaderMetaGenRequest req;
    req.sourcePath    = "pass_with_include.slang";
    req.source        = R"(
#include <shared_types.slangh>
[[vk::binding(0, 0)]] ConstantBuffer<IncludedParams> gParams;
[shader("compute")] [numthreads(1,1,1)] void mainCS() {}
)";
    req.namespaceName = "sky::aurora::meta";
    req.passName      = "IncludedPass";
    req.fileSystem    = &fs;

    ShaderMetaGenResult res;
    ASSERT_TRUE(GenerateShaderMetaHeader(req, res)) << res.error;
    EXPECT_NE(res.header.find("struct alignas(16) IncludedParams {"), std::string::npos);
    EXPECT_NE(res.header.find("ShaderUniformSlot<IncludedParams> gParams{{0u, 0u}};"), std::string::npos);
}
