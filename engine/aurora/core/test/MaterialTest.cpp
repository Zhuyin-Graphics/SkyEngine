// Pure-CPU AssetTags and MaterialSchema unit tests.

#include <aurora/resource/AssetTags.h>
#include <aurora/resource/MaterialSchema.h>
#include <core/math/Vector4.h>

#include <gtest/gtest.h>

using namespace sky::aurora;

TEST(AssetTagsTest, PropertyTypesAndSamplerValidation)
{
    EXPECT_EQ(MaterialPropertyTypeOf<float>(), MaterialPropertyType::FLOAT);
    EXPECT_EQ(MaterialPropertyTypeOf<sky::Vector2>(), MaterialPropertyType::FLOAT2);
    EXPECT_EQ(MaterialPropertyTypeOf<sky::Vector3>(), MaterialPropertyType::FLOAT3);
    EXPECT_EQ(MaterialPropertyTypeOf<sky::Vector4>(), MaterialPropertyType::FLOAT4);
    EXPECT_EQ(MaterialPropertyTypeOf<sky::Matrix4>(), MaterialPropertyType::MAT4);
    EXPECT_EQ(MaterialPropertyTypeOf<int32_t>(), MaterialPropertyType::INT);
    EXPECT_EQ(MaterialPropertyTypeOf<uint32_t>(), MaterialPropertyType::UINT);
    EXPECT_EQ(MaterialPropertyTypeOf<bool>(), MaterialPropertyType::BOOL);

    EXPECT_EQ(SizeOfPropertyType(MaterialPropertyType::FLOAT4), 16u);
    EXPECT_EQ(SizeOfPropertyType(MaterialPropertyType::MAT4), 64u);
    EXPECT_TRUE(IsTextureProperty(MaterialPropertyType::TEXTURE2D));
    EXPECT_TRUE(IsTextureProperty(MaterialPropertyType::TEXTURE_CUBE));
    EXPECT_FALSE(IsTextureProperty(MaterialPropertyType::FLOAT));

    Sampler::Descriptor validSampler;
    EXPECT_TRUE(IsValidMaterialSampler(validSampler));

    auto invalidSampler         = validSampler;
    invalidSampler.addressModeU = static_cast<WrapMode>(UINT32_MAX);
    EXPECT_FALSE(IsValidMaterialSampler(invalidSampler));

    sky::AABB bounds{sky::Vector3(-1.f, -2.f, -3.f), sky::Vector3(1.f, 2.f, 3.f)};
    Mesh      mesh(bounds);
    EXPECT_FLOAT_EQ(mesh.GetLocalBounds().min.x, -1.f);
    EXPECT_FLOAT_EQ(mesh.GetLocalBounds().max.z, 3.f);
}

TEST(MaterialSchema, IncludesInactiveFieldsAndOptionsWithoutOffsets)
{
    ShaderReflection reflection;
    reflection.kind           = ShaderReflectionKind::PROGRAM;
    reflection.complete       = true;
    reflection.stages         = ShaderStageFlagBit::FS;
    reflection.bindingModel   = ShaderBindingModel::VULKAN_DESCRIPTORS;
    reflection.declarations   = {{.name             = "values",
                                  .type             = ShaderResourceType::UNIFORM_BUFFER,
                                  .set              = 2,
                                  .binding          = 1,
                                  .stages           = ShaderStageFlagBit::FS,
                                  .declarationOwner = "fixture/material"}};
    reflection.declaredBlocks = {
        {"values",
         "Values",
         2,
         1,
         16,
         {{.name = "tint", .size = 16, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::VECTOR, .cols = 4, .alignment = 16}},
         16}};
    ShaderVariantSchema options;
    options.sources         = {{sky::Name("s"), 0, 1}};
    options.entries         = {{sky::Name("TEXTURED"), sky::Name("s"), 0, 1, 1}};
    options.entries[0].type = ShaderVariantType::BOOL;
    options.totalBits       = 1;
    MaterialSchema schema;
    std::string    error;
    ASSERT_TRUE(BuildMaterialSchema(reflection, options, schema, error)) << error;
    ASSERT_EQ(schema.keys.size(), 2u);
    EXPECT_EQ(schema.keys[0].name, "TEXTURED");
    EXPECT_EQ(schema.keys[0].kind, MaterialKeyKind::OPTION);
    EXPECT_EQ(schema.keys[1].name, "values.tint");
    EXPECT_EQ(schema.keys[1].dataType, ShaderDataType::FLOAT4);
    auto incompatible             = schema;
    incompatible.keys[1].dataType = ShaderDataType::UINT;
    EXPECT_FALSE(MergeMaterialSchemas(incompatible, schema, error));
    EXPECT_EQ(schema.keys[1].dataType, ShaderDataType::FLOAT4);
    auto second    = reflection.declarations[0];
    second.name    = "second";
    second.binding = 2;
    reflection.declarations.push_back(second);
    auto block    = reflection.declaredBlocks[0];
    block.name    = "second";
    block.binding = 2;
    reflection.declaredBlocks.push_back(block);
    EXPECT_FALSE(BuildMaterialSchema(reflection, options, schema, error));
    EXPECT_EQ(schema.keys.size(), 2u);
}
