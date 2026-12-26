//
// ShaderVariant tests: bitmask key, schema validation, and unified hash.
//

#include <aurora/rhi/Shader.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderVariant.h>
#include <core/platform/Platform.h>

#include <gtest/gtest.h>

using namespace sky;
using namespace sky::aurora;

namespace {

    ShaderVariantSchema MakeSchema()
    {
        ShaderVariantSchema s;
        s.sources.push_back({Name("vertex"), 16, 8});
        s.sources.push_back({Name("batch"), 24, 40});
        s.entries.push_back({Name("HAS_SKIN"), Name("vertex"), 0, 1, 0});
        s.entries.push_back({Name("HAS_VERTEX_COLOR"), Name("vertex"), 1, 1, 0});
        s.entries.push_back({Name("HAS_EMISSIVE"), Name("batch"), 0, 1, 0});
        s.entries.push_back({Name("NUM_LIGHTS"), Name("batch"), 1, 4, 4});
        s.totalBits = 64;
        return s;
    }

} // namespace

TEST(ShaderVariantTest, ContentHashOrderInsensitive)
{
    ShaderVariant a;
    a.entries.push_back({Name("A"), 1});
    a.entries.push_back({Name("B"), 2});

    ShaderVariant b;
    b.entries.push_back({Name("B"), 2});
    b.entries.push_back({Name("A"), 1});

    EXPECT_EQ(a.ContentHash(), b.ContentHash());
}

TEST(ShaderVariantTest, ContentHashDiffersByValue)
{
    ShaderVariant a;
    a.entries.push_back({Name("A"), 1});

    ShaderVariant b;
    b.entries.push_back({Name("A"), 2});

    EXPECT_NE(a.ContentHash(), b.ContentHash());
}

TEST(ShaderVariantTest, SchemaOverlapRejected)
{
    ShaderVariantSchema s;
    s.sources.push_back({Name("vertex"), 16, 8});
    s.entries.push_back({Name("A"), Name("vertex"), 0, 1, 0});
    s.entries.push_back({Name("B"), Name("vertex"), 0, 1, 0}); // overlaps A
    s.totalBits = 24;

    std::string error;
    EXPECT_FALSE(s.Validate(&error));
}

TEST(ShaderVariantTest, SchemaTooManyBitsRejected)
{
    ShaderVariantSchema s;
    s.totalBits = ShaderVariantSchema::kMaxLogicalBits + 1;

    std::string error;
    EXPECT_FALSE(s.Validate(&error));
}

TEST(ShaderVariantTest, SchemaValid)
{
    auto schema = MakeSchema();
    EXPECT_TRUE(schema.Validate());
}

TEST(ShaderVariantTest, MacroVariantCompilesDifferentPermutation)
{
    const char *source = R"(
[shader("fragment")]
float4 mainFS() : SV_Target
{
#if USE_SHADOWS
    return float4(1.0, 0.0, 0.0, 1.0);
#else
    return float4(0.0, 0.0, 1.0, 1.0);
#endif
}
)";

    ShaderCompilerSlang compiler;

    ShaderVariant on;
    on.entries.push_back({Name("USE_SHADOWS"), 1});
    ShaderCompileDesc descOn{};
    descOn.source  = source;
    descOn.entry   = "mainFS";
    descOn.stage   = ShaderStageFlagBit::FS;
    descOn.target  = ShaderTarget::SPIRV;
    descOn.variant = &on;
    ShaderCompileResult resultOn{};
    ASSERT_TRUE(compiler.Compile(descOn, resultOn)) << resultOn.errorInfo;

    ShaderVariant off;
    off.entries.push_back({Name("USE_SHADOWS"), 0});
    ShaderCompileDesc descOff{};
    descOff.source  = source;
    descOff.entry   = "mainFS";
    descOff.stage   = ShaderStageFlagBit::FS;
    descOff.target  = ShaderTarget::SPIRV;
    descOff.variant = &off;
    ShaderCompileResult resultOff{};
    ASSERT_TRUE(compiler.Compile(descOff, resultOff)) << resultOff.errorInfo;

    EXPECT_NE(resultOn.data, resultOff.data);
}

namespace {

    const char *kSpecShader = R"(
#ifndef NUM_LIGHTS
#define NUM_LIGHTS 4
#endif

#if AURORA_TARGET_DXIL
    static const uint kNumLights = NUM_LIGHTS;
#else
    [SpecializationConstant]
    [[vk::constant_id(0)]]
    const uint kNumLights = NUM_LIGHTS;
#endif

[shader("fragment")]
float4 mainFS() : SV_Target
{
    return float4(float(kNumLights), 0.0, 0.0, 1.0);
}
)";

    ShaderVariantSchema MakeSpecSchema()
    {
        ShaderVariantSchema s;
        s.sources.push_back({Name("batch"), 16, 40});
        s.entries.push_back({Name("NUM_LIGHTS"), Name("batch"), 0, 4, 4});
        s.entries.back().symbol = Name("kNumLights");
        s.totalBits             = 56;
        return s;
    }

} // namespace

TEST(ShaderVariantTest, SpecConstantNotFoldedOnSpirv)
{
    auto                schema = MakeSpecSchema();
    ShaderCompilerSlang compiler;

    ShaderVariant v8;
    v8.entries.push_back({Name("NUM_LIGHTS"), 8});
    ShaderCompileDesc d8{};
    d8.source  = kSpecShader;
    d8.entry   = "mainFS";
    d8.stage   = ShaderStageFlagBit::FS;
    d8.target  = ShaderTarget::SPIRV;
    d8.variant = &v8;
    d8.schema  = &schema;
    ShaderCompileResult r8{};
    ASSERT_TRUE(compiler.Compile(d8, r8)) << r8.errorInfo;

    ShaderVariant v4;
    v4.entries.push_back({Name("NUM_LIGHTS"), 4});
    ShaderCompileDesc d4{};
    d4.source  = kSpecShader;
    d4.entry   = "mainFS";
    d4.stage   = ShaderStageFlagBit::FS;
    d4.target  = ShaderTarget::SPIRV;
    d4.variant = &v4;
    d4.schema  = &schema;
    ShaderCompileResult r4{};
    ASSERT_TRUE(compiler.Compile(d4, r4)) << r4.errorInfo;

    // spec value is NOT folded into SPIRV -> identical binary for value 8 vs 4
    EXPECT_EQ(r8.data, r4.data);
}

// DXIL requires the dxcompiler package (Win32-only in thirdparty.json)
#if defined(SKY_PLATFORM_WINDOWS)
TEST(ShaderVariantTest, SpecConstantFoldedOnDxil)
{
    auto                schema = MakeSpecSchema();
    ShaderCompilerSlang compiler;

    ShaderVariant v8;
    v8.entries.push_back({Name("NUM_LIGHTS"), 8});
    ShaderCompileDesc d8{};
    d8.source  = kSpecShader;
    d8.entry   = "mainFS";
    d8.stage   = ShaderStageFlagBit::FS;
    d8.target  = ShaderTarget::DXIL;
    d8.variant = &v8;
    d8.schema  = &schema;
    ShaderCompileResult r8{};
    ASSERT_TRUE(compiler.Compile(d8, r8)) << r8.errorInfo;

    ShaderVariant v4;
    v4.entries.push_back({Name("NUM_LIGHTS"), 4});
    ShaderCompileDesc d4{};
    d4.source  = kSpecShader;
    d4.entry   = "mainFS";
    d4.stage   = ShaderStageFlagBit::FS;
    d4.target  = ShaderTarget::DXIL;
    d4.variant = &v4;
    d4.schema  = &schema;
    ShaderCompileResult r4{};
    ASSERT_TRUE(compiler.Compile(d4, r4)) << r4.errorInfo;

    // spec value folds on DXIL (no native specialization) -> different binary
    EXPECT_NE(r8.data, r4.data);
}
#endif // SKY_PLATFORM_WINDOWS

TEST(ShaderVariantTest, BuildSpecialization)
{
    ShaderVariantSchema schema = MakeSpecSchema(); // NUM_LIGHTS = spec id 0
    schema.entries.push_back({Name("HAS_EMISSIVE"), Name("batch"), 4, 1, 0});

    ShaderVariant variant;
    variant.entries.push_back({Name("NUM_LIGHTS"), 8});
    variant.entries.push_back({Name("HAS_EMISSIVE"), 1});

    ShaderSpecialization spec;
    ShaderStageArtifact  artifact;
    artifact.identity.stage  = ShaderStageFlagBit::FS;
    artifact.variantBindings = {{"NUM_LIGHTS", "kNumLights", ShaderVariantType::UINT32, ShaderVariantLowering::NATIVE, 0, 4}};
    std::string error;
    ASSERT_TRUE(BuildShaderSpecialization(&variant, artifact, spec, error));

    ASSERT_EQ(spec.entries.size(), 1u);
    EXPECT_EQ(spec.entries[0].id, 0u);
    EXPECT_EQ(spec.entries[0].value, 8u);
}

TEST(ShaderVariantTest, VariantToString)
{
    ShaderVariant variant;
    variant.entries.push_back({Name("A"), 1});
    variant.entries.push_back({Name("B"), 2});

    EXPECT_EQ(variant.ToString(), "A=1, B=2");
}

TEST(ShaderVariantTest, VertexSemanticMask)
{
    VertexSemanticMask mask;
    mask.Set(VertexSemantic::POSITION, true);
    mask.Set(VertexSemantic::COLOR, true);

    EXPECT_TRUE(mask.Test(VertexSemantic::POSITION));
    EXPECT_TRUE(mask.Test(VertexSemantic::COLOR));
    EXPECT_FALSE(mask.Test(VertexSemantic::NORMAL));
    EXPECT_EQ(mask.ToString(), "POSITION,COLOR");
}

TEST(ShaderVariantTest, BuildVertexVariant)
{
    std::vector<VertexVariantDef> defs;
    defs.push_back({Name("HAS_VERTEX_COLOR"), {VertexSemantic::COLOR}});
    defs.push_back({Name("HAS_SKIN"), {VertexSemantic::JOINTS, VertexSemantic::WEIGHTS}});

    VertexSemanticMask mask;
    mask.Set(VertexSemantic::COLOR, true);
    mask.Set(VertexSemantic::JOINTS, true); // WEIGHTS missing

    ShaderVariant variant;
    BuildVertexVariant(defs, mask, variant);

    ASSERT_EQ(variant.entries.size(), 2u);
    EXPECT_EQ(variant.entries[0].key, Name("HAS_VERTEX_COLOR"));
    EXPECT_EQ(variant.entries[0].value, 1u);
    EXPECT_EQ(variant.entries[1].key, Name("HAS_SKIN"));
    EXPECT_EQ(variant.entries[1].value, 0u);
}

TEST(ShaderVariantTest, TargetMappingsComeFromSourceDeclarations)
{
    auto                schema = MakeSpecSchema();
    ShaderCompilerSlang compiler;
    ShaderCompileDesc   desc{};
    desc.source = kSpecShader;
    desc.entry  = "mainFS";
    desc.stage  = ShaderStageFlagBit::FS;
    desc.schema = &schema;
    std::vector<ShaderTarget> targets{ShaderTarget::SPIRV, ShaderTarget::MSL};
#if defined(SKY_PLATFORM_WINDOWS)
    targets.push_back(ShaderTarget::DXIL);
#endif
    for (const auto target : targets) {
        SCOPED_TRACE(static_cast<int>(target));
        desc.target = target;
        ShaderCompileResult result;
        ASSERT_TRUE(compiler.Compile(desc, result)) << result.errorInfo;
        ASSERT_EQ(result.variantBindings.size(), 1u);
        const auto &binding = result.variantBindings[0];
        EXPECT_EQ(binding.key, "NUM_LIGHTS");
        EXPECT_EQ(binding.symbol, "kNumLights");
        EXPECT_EQ(binding.nativeId, 0u);
        EXPECT_EQ(binding.defaultValue, 4u);
        EXPECT_EQ(binding.type, ShaderVariantType::UINT32);
        EXPECT_EQ(binding.lowering, target == ShaderTarget::DXIL ? ShaderVariantLowering::COMPILE : ShaderVariantLowering::NATIVE);
    }
}

TEST(ShaderVariantTest, InvalidSourceAssociationsFailTransactionally)
{
    auto                schema = MakeSpecSchema();
    ShaderCompilerSlang compiler;
    ShaderCompileDesc   desc{};
    desc.source = kSpecShader;
    desc.entry  = "mainFS";
    desc.stage  = ShaderStageFlagBit::FS;
    desc.schema = &schema;
    std::vector<ShaderVariantBinding> bindings{{"sentinel"}};
    std::string                       error;
    schema.entries[0].symbol = Name("missing");
    EXPECT_FALSE(compiler.InspectVariants(desc, bindings, error));
    EXPECT_NE(error.find("NUM_LIGHTS"), std::string::npos);
    EXPECT_EQ(bindings[0].key, "sentinel");
    schema.entries[0].symbol = Name("kNumLights");
    schema.entries[0].type   = ShaderVariantType::BOOL;
    EXPECT_FALSE(compiler.InspectVariants(desc, bindings, error));
    schema.entries[0].type = ShaderVariantType::UINT32;
    desc.source            = "[SpecializationConstant] [[vk::constant_id(0)]] const uint kNumLights = 7u; [shader(\"fragment\")] float4 "
                             "mainFS():SV_Target{return kNumLights;}";
    EXPECT_FALSE(compiler.InspectVariants(desc, bindings, error));
    EXPECT_NE(error.find("default"), std::string::npos);
}

TEST(ShaderVariantTest, MaterialDeclarationsCannotDisappearBehindCompileSwitches)
{
    ShaderVariantSchema schema;
    schema.sources   = {{Name("shader"), 0, 1}};
    schema.entries   = {{Name("ENABLED"), Name("shader"), 0, 1, 0}};
    schema.totalBits = 1;
    ShaderVariant     variant{{{Name("ENABLED"), 1}}};
    ShaderCompileDesc desc{};
    desc.schema  = &schema;
    desc.variant = &variant;
    desc.stage   = ShaderStageFlagBit::FS;
    desc.entry   = "Main";
    desc.source  = R"(
#ifndef ENABLED
#define ENABLED 0
#endif
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraResourceAttribute { int logicalSet; int logicalBinding; string owner; };
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraFieldAttribute { string path; };
#if ENABLED
struct Values { [AuroraField("tint")] float4 tint; };
[AuroraResource(2,0,"fixture/material")] ConstantBuffer<Values> values;
#endif
[shader("fragment")] float4 Main() : SV_Target {
#if ENABLED
return values.tint;
#else
return 1;
#endif
})";
    ShaderCompilerSlang compiler;
    ShaderCompileResult result;
    EXPECT_FALSE(compiler.Compile(desc, result));
    EXPECT_NE(result.errorInfo.find("stable"), std::string::npos) << result.errorInfo;
    EXPECT_TRUE(result.data.empty());
}

TEST(ShaderVariantTest, NativeThreadGroupShapeCannotBePublishedAsFixedMetadata)
{
    auto              schema = MakeSpecSchema();
    ShaderCompileDesc desc{};
    desc.schema = &schema;
    desc.stage  = ShaderStageFlagBit::CS;
    desc.entry  = "Main";
    desc.source = R"(
#ifndef NUM_LIGHTS
#define NUM_LIGHTS 4
#endif
[SpecializationConstant] [[vk::constant_id(0)]] const uint kNumLights = NUM_LIGHTS;
[shader("compute")] [numthreads(kNumLights,1,1)] void Main(uint3 id : SV_DispatchThreadID) {}
)";
    ShaderCompilerSlang compiler;
    ShaderCompileResult result;
    EXPECT_FALSE(compiler.Compile(desc, result));
    EXPECT_TRUE(result.data.empty());
    EXPECT_FALSE(result.errorInfo.empty());
}
