//
// Created on 2026/12/15.
//

#include "ShaderSourcesFixture.h"
#include <aurora/pipeline/SceneDecal.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <gtest/gtest.h>

using namespace sky;
using namespace sky::aurora;

TEST(SceneDecalTest, ProjectionEvaluationAndValidation)
{
    SceneDecalDesc decal;
    decal.world       = RenderIdentityMatrix();
    decal.world.v[0]  = 4.f;  // width 4m
    decal.world.v[5]  = 2.f;  // height 2m
    decal.world.v[10] = 8.f;  // length 8m
    decal.world.v[12] = 10.f; // centered at x=10, y=0, z=0
    decal.baseColor   = {1.f, 0.9f, 0.2f, 0.8f};
    decal.surface     = {0.5f, 0.f, 0.f, 1.f};
    decal.pattern     = SceneDecalPattern::SOLID;

    Vector4 color{};
    EXPECT_TRUE(EvaluateSceneDecalCpu(decal, {10.f, 0.f, 0.f}, color));
    EXPECT_NEAR(color.x, 1.f, 1e-4f);
    EXPECT_NEAR(color.w, 0.8f, 1e-4f);
    EXPECT_FALSE(EvaluateSceneDecalCpu(decal, {13.f, 0.f, 0.f}, color)); // outside X half-extent 2m
    EXPECT_FALSE(EvaluateSceneDecalCpu(decal, {10.f, 1.5f, 0.f}, color)); // outside Y half-extent 1m

    decal.pattern = SceneDecalPattern::RADIAL_STAIN;
    Vector4 center{}, edge{};
    EXPECT_TRUE(EvaluateSceneDecalCpu(decal, {10.f, 0.f, 0.f}, center));
    EXPECT_FALSE(EvaluateSceneDecalCpu(decal, {11.99f, 0.f, 3.99f}, edge)); // corner outside radius 0.5

    auto       feature = CreateSceneRenderFeature(Name("scene"), TestShaderSources());
    const auto payload = SceneDecalInput(Name("scene"), {0, 1}, std::span{&decal, 1});
    EXPECT_FALSE(feature->Validate(payload).has_value());

    SceneDecalDesc badEnum = decal;
    badEnum.pattern        = SceneDecalPattern::END;
    EXPECT_TRUE(feature->Validate(SceneDecalInput(Name("scene"), {0, 1}, std::span{&badEnum, 1})).has_value());

    SceneDecalDesc singular = decal;
    singular.world.v[0]     = 0.f;
    EXPECT_TRUE(feature->Validate(SceneDecalInput(Name("scene"), {0, 1}, std::span{&singular, 1})).has_value());
}

TEST(SceneDecalTest, TransparentShaderCompilesAcrossTargets)
{
    const auto files = TestShaderSources();
    ASSERT_TRUE(files);
    ShaderCompilerSlang compiler;
#if defined(_WIN32)
    constexpr ShaderTarget kTargets[] = {ShaderTarget::SPIRV, ShaderTarget::DXIL, ShaderTarget::MSL};
#else
    constexpr ShaderTarget kTargets[] = {ShaderTarget::SPIRV, ShaderTarget::MSL};
#endif
    for (const ShaderTarget target : kTargets) {
        SCOPED_TRACE(static_cast<int>(target));
        ShaderCompileDesc desc;
        ASSERT_TRUE(files->ReadFile("aurora/materials/Transparent.slang", desc.source));
        desc.sourcePath = "aurora/materials/Transparent.slang";
        desc.entry      = "FSTransparent";
        desc.stage      = ShaderStageFlagBit::FS;
        desc.target     = target;
        desc.fileSystem = files.get();
        ShaderCompileResult result;
        ASSERT_TRUE(compiler.Compile(desc, result)) << result.errorInfo;
    }
}
