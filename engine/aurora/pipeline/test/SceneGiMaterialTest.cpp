//
// Created on 2026/11/28.
//

#include "MaterialBlock.h"
#include <aurora/pipeline/SceneMaterialContract.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/RenderRasterData.h>
#include <gtest/gtest.h>
#include <limits>

using namespace sky;
using namespace sky::aurora;

namespace {
    MaterialSchema BuildTestMaterialSchema()
    {
        ShaderReflection refl = shared::GetMaterialBlockReflection();
        refl.kind             = ShaderReflectionKind::PROGRAM;
        refl.bindingModel     = ShaderBindingModel::VULKAN_DESCRIPTORS;
        refl.stages           = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        refl.complete         = true;
        for (auto &resource : refl.resources) {
            resource.stages           = ShaderStageFlagBit::FS;
            resource.declarationOwner = "aurora/pipeline/MaterialBlock";
            refl.nativeBindings.push_back(
                {resource.set, resource.binding, ShaderStageFlagBit::FS, resource.binding, ShaderNativeCategory::DESCRIPTOR, resource.set, resource.count});
        }
        refl.declarations   = refl.resources;
        refl.declaredBlocks = refl.blocks;

        MaterialSchema schema;
        std::string    error;
        EXPECT_TRUE(BuildMaterialSchema(refl, {}, schema, error)) << error;
        return schema;
    }
} // namespace

TEST(SceneGiMaterial, ExtractsDiffuseWeightFromCanonicalFieldsAndRejectsInvalidContracts)
{
    const MaterialSchema      schema = BuildTestMaterialSchema();
    const MaterialRenderState opaqueState{.blend = {}, .depth = {.test = true, .write = true, .compare = CompareOp::LESS}, .cullMode = CullModeFlagBits::BACK};

    MaterialOverrideInput validDefaults;
    validDefaults.fields = {{Name("gMaterial.tint"), MakeShaderData(Vector4{2.f, 0.4f, -0.1f, 1.f})},
                            {Name("gMaterial.surface"), MakeShaderData(Vector4{0.5f, 0.25f, 0.f, 0.f})}};
    auto defaultPacked = MaterialBinder::PackDefaultBlob(schema.set2Layout, validDefaults);
    ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(defaultPacked));
    const auto &defaultBlob = std::get<MaterialParamBlob>(defaultPacked);

    const SceneSurfaceFacts facts = MaterialBinder::ExtractSurfaceFacts(schema.set2Layout, defaultBlob, opaqueState, 1u);
    EXPECT_TRUE(facts.giEligible);
    EXPECT_TRUE(facts.opaquePickable);
    EXPECT_EQ(facts.coverage, SceneSurfaceCoverage::OPAQUE);
    EXPECT_EQ(facts.giDiffuse, (Vector3{0.75f, 0.3f, 0.f}));

    // Render state disabling depth write or enabling blending must disqualify GI without hardcoded shader-path checks.
    MaterialRenderState noDepthWrite = opaqueState;
    noDepthWrite.depth.write         = false;
    EXPECT_FALSE(MaterialBinder::ExtractSurfaceFacts(schema.set2Layout, defaultBlob, noDepthWrite, 2u).giEligible);

    MaterialRenderState blended = opaqueState;
    blended.blend.blendEn       = true;
    const auto blendFacts       = MaterialBinder::ExtractSurfaceFacts(schema.set2Layout, defaultBlob, blended, 3u);
    EXPECT_FALSE(blendFacts.giEligible);
    EXPECT_EQ(blendFacts.coverage, SceneSurfaceCoverage::TRANSPARENT);

    // Invalid types, NaN values, unknown fields, and option overrides are rejected by MaterialBinder.
    {
        MaterialOverrideInput badType;
        badType.fields = {{Name("gMaterial.tint"), MakeShaderData(1.f)}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, defaultBlob, badType, opaqueState)));
    }
    {
        MaterialOverrideInput nanSurface;
        nanSurface.fields = {{Name("gMaterial.surface"), MakeShaderData(Vector4{0.5f, std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f})}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, defaultBlob, nanSurface, opaqueState)));
    }
    {
        MaterialOverrideInput unknownField;
        unknownField.fields = {{Name("gMaterial.nonexistent"), MakeShaderData(1.f)}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, defaultBlob, unknownField, opaqueState)));
    }
    {
        MaterialOverrideInput optionOverride;
        optionOverride.optionOverrides = {"USE_NORMAL_MAP"};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, defaultBlob, optionOverride, opaqueState)));
    }
}
