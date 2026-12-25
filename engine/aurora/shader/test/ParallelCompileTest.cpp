//
// Multi-threaded concurrent Slang compilation stress, determinism, and baseline-cache tests.
//

#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderVariant.h>

#include <core/platform/Platform.h>

#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    const char *kCommonHeader = R"(
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraResourceAttribute { int logicalSet; int logicalBinding; string owner; };
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraFieldAttribute { string path; };

struct SharedPassParams {
    [AuroraField("tint")] float4 tint;
    [AuroraField("scale")] float scale;
};
)";

    const char *kParallelShader = R"(
#include <common_parallel.slangh>

#ifndef USE_BOOST
#define USE_BOOST 0
#endif

#ifndef SHIFT_VAL
#define SHIFT_VAL 0
#endif

[AuroraResource(2,0,"test/material")] [[vk::binding(0,2)]] ConstantBuffer<SharedPassParams> gMaterial;
[AuroraResource(0,0,"test/albedo")] [[vk::binding(0,0)]] Texture2D<float4> gAlbedo;
[AuroraResource(0,1,"test/sampler")] [[vk::binding(1,0)]] SamplerState gSampler;

struct FSOutput { float4 color : SV_Target; };

[shader("fragment")]
FSOutput mainFS(float2 uv : TEXCOORD0)
{
    FSOutput o;
    float4 c = gAlbedo.Sample(gSampler, uv) * gMaterial.tint;
#if USE_BOOST
    c.rgb *= (1.0 + gMaterial.scale);
#endif
    c.a += float(SHIFT_VAL) * 0.01;
    o.color = c;
    return o;
}
)";

    const char *kUnstableGroup2Shader = R"(
#include <common_parallel.slangh>

#ifndef BREAK_G2
#define BREAK_G2 0
#endif

struct AltPassParams {
    [AuroraField("tint")] float4 tint;
#if BREAK_G2
    [AuroraField("extra")] float4 extra;
#endif
};

[AuroraResource(2,0,"test/material")] [[vk::binding(0,2)]] ConstantBuffer<AltPassParams> gMaterial;

struct FSOutput { float4 color : SV_Target; };

[shader("fragment")]
FSOutput mainFS()
{
    FSOutput o;
    o.color = gMaterial.tint;
    return o;
}
)";

    ShaderVariantSchema MakeParallelSchema()
    {
        ShaderVariantSchema schema;
        schema.sources.push_back({Name("shader"), 0, 4});
        schema.entries.push_back({Name("USE_BOOST"), Name("shader"), 0, 1, 0, ShaderVariantDomain::SHADER, 0, ShaderVariantType::BOOL});
        schema.entries.push_back({Name("SHIFT_VAL"), Name("shader"), 1, 2, 0, ShaderVariantDomain::SHADER, 0, ShaderVariantType::UINT32});
        schema.totalBits = 4;
        return schema;
    }

} // namespace

TEST(ParallelCompileTest, ConcurrentMultiTargetCompilationIsBitExact)
{
    ShaderFileSystem fs;
    fs.AddVirtualFile("common_parallel.slangh", kCommonHeader);
    fs.AddVirtualFile("parallel.slang", kParallelShader);

    const auto                schema = MakeParallelSchema();
    ShaderCompilerSlang       compiler;
    std::vector<ShaderTarget> targets = {ShaderTarget::SPIRV, ShaderTarget::MSL};
#if defined(SKY_PLATFORM_WINDOWS)
    if (!compiler.GetProducerIdentity(ShaderTarget::DXIL).version.empty()) {
        targets.push_back(ShaderTarget::DXIL);
    }
#endif

    struct CaseSpec {
        ShaderTarget  target;
        ShaderVariant variant;
    };
    std::vector<CaseSpec> cases;
    for (ShaderTarget target : targets) {
        ShaderVariant defVar;
        cases.push_back({target, defVar});

        ShaderVariant boostVar;
        boostVar.entries.push_back({Name("USE_BOOST"), 1, ShaderVariantType::BOOL});
        cases.push_back({target, boostVar});

        ShaderVariant shiftVar;
        shiftVar.entries.push_back({Name("USE_BOOST"), 1, ShaderVariantType::BOOL});
        shiftVar.entries.push_back({Name("SHIFT_VAL"), 2, ShaderVariantType::UINT32});
        cases.push_back({target, shiftVar});
    }

    // Build deterministic single-threaded reference outputs.
    std::vector<ShaderCompileResult> references(cases.size());
    for (size_t i = 0; i < cases.size(); ++i) {
        ShaderCompileDesc desc;
        desc.source     = kParallelShader;
        desc.sourcePath = "parallel.slang";
        desc.entry      = "mainFS";
        desc.stage      = ShaderStageFlagBit::FS;
        desc.target     = cases[i].target;
        desc.schema     = &schema;
        desc.variant    = &cases[i].variant;
        desc.fileSystem = &fs;
        ASSERT_TRUE(compiler.Compile(desc, references[i])) << references[i].errorInfo;
        ASSERT_FALSE(references[i].data.empty());
        ASSERT_NE(references[i].artifactId, 0u);
    }

    constexpr int          kThreads    = 6;
    constexpr int          kIterations = 4;
    std::atomic<int>       failures{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            ShaderCompilerSlang localCompiler;
            for (int iter = 0; iter < kIterations; ++iter) {
                for (size_t c = 0; c < cases.size(); ++c) {
                    const size_t idx = (c + static_cast<size_t>(t + iter)) % cases.size();
                    ShaderCompileDesc desc;
                    desc.source     = kParallelShader;
                    desc.sourcePath = "parallel.slang";
                    desc.entry      = "mainFS";
                    desc.stage      = ShaderStageFlagBit::FS;
                    desc.target     = cases[idx].target;
                    desc.schema     = &schema;
                    desc.variant    = &cases[idx].variant;
                    desc.fileSystem = &fs;

                    ShaderCompileResult res;
                    if (!localCompiler.Compile(desc, res)) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (res.data != references[idx].data ||
                        res.artifactId != references[idx].artifactId ||
                        ShaderInterfaceFingerprint(res.reflection) != ShaderInterfaceFingerprint(references[idx].reflection) ||
                        res.depHashes != references[idx].depHashes) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto &w : workers) {
        w.join();
    }
    EXPECT_EQ(failures.load(), 0);
}

TEST(ParallelCompileTest, SeededBaselineCacheDetectsGroup2DriftAndHeaderChanges)
{
    ShaderFileSystem fs;
    fs.AddVirtualFile("common_parallel.slangh", kCommonHeader);
    fs.AddVirtualFile("unstable_g2.slang", kUnstableGroup2Shader);

    ShaderVariantSchema schema;
    schema.sources.push_back({Name("shader"), 0, 1});
    schema.entries.push_back({Name("BREAK_G2"), Name("shader"), 0, 1, 0, ShaderVariantDomain::SHADER, 0, ShaderVariantType::BOOL});
    schema.totalBits = 1;

    ShaderCompilerSlang compiler;

    // 1. Default variant succeeds and seeds baseline fingerprint cache.
    ShaderCompileDesc defaultDesc;
    defaultDesc.source     = kUnstableGroup2Shader;
    defaultDesc.sourcePath = "unstable_g2.slang";
    defaultDesc.entry      = "mainFS";
    defaultDesc.stage      = ShaderStageFlagBit::FS;
    defaultDesc.target     = ShaderTarget::SPIRV;
    defaultDesc.schema     = &schema;
    defaultDesc.fileSystem = &fs;

    ShaderCompileResult defaultRes;
    ASSERT_TRUE(compiler.Compile(defaultDesc, defaultRes)) << defaultRes.errorInfo;

    // 2. Non-default variant changing Group 2 layout must still be rejected via seeded baseline fp.
    ShaderVariant brokenVar;
    brokenVar.entries.push_back({Name("BREAK_G2"), 1, ShaderVariantType::BOOL});
    ShaderCompileDesc brokenDesc = defaultDesc;
    brokenDesc.variant           = &brokenVar;

    ShaderCompileResult brokenRes;
    EXPECT_FALSE(compiler.Compile(brokenDesc, brokenRes));
    EXPECT_NE(brokenRes.errorInfo.find("Material Group 2"), std::string::npos);

    // 3. Updating included header invalidates cached module/deps and recompiles cleanly.
    const std::string updatedHeader = std::string(kCommonHeader) + "\nstatic const float kHeaderMarker = 2.0;\n";
    fs.AddVirtualFile("common_parallel.slangh", updatedHeader);

    ShaderCompileResult updatedRes;
    ASSERT_TRUE(compiler.Compile(defaultDesc, updatedRes)) << updatedRes.errorInfo;
    EXPECT_NE(updatedRes.depHashes, defaultRes.depHashes);
}
