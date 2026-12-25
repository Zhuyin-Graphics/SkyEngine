// Blind CPU unit tests for Stage 3 MaterialSet2Layout, POD invariants, and MaterialBinder.

#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/rhi/ShaderReflection.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <vector>

using namespace sky;
using namespace sky::aurora;

static_assert(sizeof(PreparedDrawItem) == 48u);
static_assert(alignof(PreparedDrawItem) >= 8u);
static_assert(std::is_trivially_copyable_v<PreparedDrawItem>);
static_assert(std::is_trivially_destructible_v<PreparedDrawItem>);
static_assert(sizeof(SceneDrawPushConstants) == 16u);
static_assert(std::is_trivially_copyable_v<SceneDrawPushConstants>);
static_assert(kMaterialParamSliceAlignment == 256u);
static_assert(static_cast<uint8_t>(MaterialKeyKind::END) > static_cast<uint8_t>(MaterialKeyKind::OPTION));
static_assert(static_cast<uint8_t>(SceneSurfaceCoverage::END) > static_cast<uint8_t>(SceneSurfaceCoverage::TRANSPARENT));
static_assert(static_cast<uint8_t>(SceneSurfaceCull::END) > static_cast<uint8_t>(SceneSurfaceCull::FRONT));

namespace {

    ShaderTextureType Float4Tex2D() noexcept
    {
        return ShaderTextureType{
            .dimension    = ShaderTextureDimension::D2,
            .scalarType   = ShaderScalarType::FLOAT,
            .components   = 4u,
            .arrayed      = false,
            .multisampled = false,
        };
    }

    ShaderBlockMember MakeScalarMember(std::string name, uint32_t offset, ShaderScalarType scalar)
    {
        ShaderBlockMember m;
        m.name        = std::move(name);
        m.offset      = offset;
        m.size        = 4u;
        m.scalarType  = scalar;
        m.kind        = ShaderTypeKind::SCALAR;
        m.rows        = 1u;
        m.cols        = 1u;
        m.alignment   = 4u;
        m.scalarBytes = 4u;
        return m;
    }

    ShaderBlockMember MakeVecMember(std::string name, uint32_t offset, uint32_t cols)
    {
        ShaderBlockMember m;
        m.name        = std::move(name);
        m.offset      = offset;
        m.size        = cols * 4u;
        m.scalarType  = ShaderScalarType::FLOAT;
        m.kind        = ShaderTypeKind::VECTOR;
        m.rows        = 1u;
        m.cols        = cols;
        m.alignment   = cols == 2u ? 8u : 16u;
        m.scalarBytes = 4u;
        return m;
    }

    ShaderBlockMember MakeMat4Member(std::string name, uint32_t offset)
    {
        ShaderBlockMember m;
        m.name         = std::move(name);
        m.offset       = offset;
        m.size         = 64u;
        m.scalarType   = ShaderScalarType::FLOAT;
        m.kind         = ShaderTypeKind::MATRIX;
        m.rows         = 4u;
        m.cols         = 4u;
        m.alignment    = 16u;
        m.scalarBytes  = 4u;
        m.matrixStride = 16u;
        m.matrixLayout = ShaderMatrixLayout::COLUMN_MAJOR;
        return m;
    }

    ShaderResource MakeSet2UboDecl(std::string name, uint32_t binding, ShaderResourceType type = ShaderResourceType::UNIFORM_BUFFER)
    {
        ShaderResource r;
        r.name             = std::move(name);
        r.type             = type;
        r.set              = 2u;
        r.binding          = binding;
        r.count            = 1u;
        r.stages           = ShaderStageFlagBit::FS;
        r.declarationOwner = "test/material";
        return r;
    }

    ShaderResource MakeSet2TexDecl(std::string name, uint32_t binding, ShaderTextureType tex = Float4Tex2D())
    {
        ShaderResource r;
        r.name             = std::move(name);
        r.type             = ShaderResourceType::SAMPLED_IMAGE;
        r.set              = 2u;
        r.binding          = binding;
        r.count            = 1u;
        r.texture          = tex;
        r.stages           = ShaderStageFlagBit::FS;
        r.declarationOwner = "test/material";
        return r;
    }

    ShaderResource MakeSet2SamplerDecl(std::string name, uint32_t binding, ShaderSamplerType sampler = ShaderSamplerType::REGULAR)
    {
        ShaderResource r;
        r.name             = std::move(name);
        r.type             = ShaderResourceType::SAMPLER;
        r.set              = 2u;
        r.binding          = binding;
        r.count            = 1u;
        r.sampler          = sampler;
        r.stages           = ShaderStageFlagBit::FS;
        r.declarationOwner = "test/material";
        return r;
    }

    // Builds an intentionally unsorted Set-2 reflection alongside Set 0/1/3 noise resources.
    ShaderReflection MakeFullUnsortedPbrReflection()
    {
        ShaderReflection refl;
        refl.kind         = ShaderReflectionKind::PROGRAM;
        refl.complete     = true;
        refl.stages       = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;

        // Non-Set-2 declarations must be ignored by MaterialSet2Layout.
        refl.declarations.push_back({.name = "gGlobal", .type = ShaderResourceType::UNIFORM_BUFFER, .set = 0u, .binding = 0u, .stages = ShaderStageFlagBit::FS});
        refl.declarations.push_back({.name = "gOpaquePass", .type = ShaderResourceType::UNIFORM_BUFFER, .set = 1u, .binding = 0u, .stages = ShaderStageFlagBit::FS});
        refl.declarations.push_back({.name = "gSceneObjects", .type = ShaderResourceType::STORAGE_BUFFER, .set = 3u, .binding = 0u, .stages = ShaderStageFlagBit::VS});

        // Set-2 declarations in unsorted binding order.
        refl.declarations.push_back(MakeSet2SamplerDecl("gDetailSampler", 7u));
        refl.declarations.push_back(MakeSet2TexDecl("gEmissiveMap", 4u));
        refl.declarations.push_back(MakeSet2UboDecl("gPbrMaterial", 0u));
        refl.declarations.push_back(MakeSet2TexDecl("gBaseColorMap", 1u));
        refl.declarations.push_back(MakeSet2TexDecl("gOrmMap", 3u));
        refl.declarations.push_back(MakeSet2SamplerDecl("gPbrSampler", 5u));
        refl.declarations.push_back(MakeSet2TexDecl("gNormalMap", 2u));

        // UBO members in unsorted byteOffset order covering all scalar/vector/matrix types.
        ShaderBlockLayout block;
        block.name       = "gPbrMaterial";
        block.structName = "PbrMaterialParams";
        block.set        = 2u;
        block.binding    = 0u;
        block.size       = 144u;
        block.alignment  = 16u;
        block.members    = {
            MakeMat4Member("uvMatrix", 64u),
            MakeVecMember("emissiveFactor", 32u, 4u),
            MakeScalarMember("layerIndex", 52u, ShaderScalarType::INT),
            MakeVecMember("baseColorFactor", 0u, 4u),
            MakeScalarMember("alphaCutoff", 48u, ShaderScalarType::FLOAT),
            MakeVecMember("uvScale", 128u, 2u),
            MakeScalarMember("flags", 56u, ShaderScalarType::UINT),
            MakeVecMember("surfaceFactors", 16u, 4u),
        };
        refl.declaredBlocks.push_back(std::move(block));
        return refl;
    }

    MaterialRenderState MakeOpaqueState(CullingModeFlags cull = CullModeFlagBits::BACK)
    {
        MaterialRenderState state;
        state.blend.blendEn = false;
        state.depth.test    = true;
        state.depth.write   = true;
        state.depth.compare = CompareOp::LESS_OR_EQUAL;
        state.cullMode      = cull;
        return state;
    }

    template <class T>
    T ReadAt(const std::vector<uint8_t> &bytes, uint32_t offset)
    {
        T value{};
        EXPECT_LE(static_cast<size_t>(offset) + sizeof(T), bytes.size());
        if (static_cast<size_t>(offset) + sizeof(T) <= bytes.size()) {
            std::memcpy(&value, bytes.data() + offset, sizeof(T));
        }
        return value;
    }

    // Constructs a MaterialSet2Layout with explicit bindless uniform uint32 slots.
    MaterialSet2Layout MakeBindlessTestLayout()
    {
        MaterialSet2Layout layout;
        layout.layoutFingerprint = 0x123456789ABCDEF0ull;
        layout.uniformBinding    = 0u;
        layout.uniformByteSize   = 160u;
        layout.fields            = {
            {Name("gMat.baseColorFactor"), ShaderDataType::FLOAT4, 0u, 16u, 1u},
            {Name("gMat.surfaceFactors"), ShaderDataType::FLOAT4, 16u, 16u, 1u},
            {Name("gMat.emissiveFactor"), ShaderDataType::FLOAT4, 32u, 16u, 1u},
            {Name("gMat.roughnessScale"), ShaderDataType::FLOAT, 48u, 4u, 1u},
            {Name("gMat.layerId"), ShaderDataType::INT, 52u, 4u, 1u},
            {Name("gMat.flags"), ShaderDataType::UINT, 56u, 4u, 1u},
            {Name("gMat.uvScale"), ShaderDataType::FLOAT2, 64u, 8u, 1u},
            {Name("gMat.uvTransform"), ShaderDataType::MAT4, 80u, 64u, 1u},
            {Name("gMat.albedoTexIndex"), ShaderDataType::UINT, 144u, 4u, 1u},
            {Name("gMat.normalTexIndex"), ShaderDataType::UINT, 148u, 4u, 1u},
            {Name("gMat.detailTexIndex"), ShaderDataType::UINT, 152u, 4u, 1u},
            {Name("gMat.samplerIndex"), ShaderDataType::UINT, 156u, 4u, 1u},
        };
        layout.textures = {
            {Name("gBaseColorMap"), 1u, Float4Tex2D(), FallbackTextureKind::WHITE, 144u},
            {Name("gNormalMap"), 2u, Float4Tex2D(), FallbackTextureKind::FLAT_NORMAL, 148u},
            {Name("gDetailMap"), 3u, Float4Tex2D(), FallbackTextureKind::BLACK, 152u},
            {Name("gNonBindlessMap"), 4u, Float4Tex2D(), FallbackTextureKind::WHITE, UINT32_MAX},
        };
        layout.samplers = {
            {Name("gMainSampler"), 5u, ShaderSamplerType::REGULAR, 156u},
        };
        return layout;
    }

} // namespace

TEST(Stage3MaterialAndBinderCpuTest, PodLayoutAndHandleStateInvariants)
{
    MaterialParamSlice invalidSlice;
    EXPECT_FALSE(invalidSlice.IsValid());

    MaterialParamSlice zeroSizeSlice{BufferHandle{0u, 1u, 1u}, 0u, 0u, 0u};
    EXPECT_FALSE(zeroSizeSlice.IsValid());

    MaterialParamSlice validSlice{BufferHandle{0u, 1u, 1u}, 256u, 128u, 0u};
    EXPECT_TRUE(validSlice.IsValid());

    MaterialParamBlob blob;
    EXPECT_EQ(blob.layoutFingerprint, 0u);
    EXPECT_EQ(blob.contentHash, 0u);
    EXPECT_TRUE(blob.uniformBytes.empty());
    EXPECT_TRUE(blob.textures.empty());
    EXPECT_TRUE(blob.samplers.empty());

    MaterialParamTextureBinding texBind;
    EXPECT_EQ(texBind.fallback, FallbackTextureKind::WHITE);
    EXPECT_EQ(texBind.bindlessUniformOffset, UINT32_MAX);

    MaterialParamSamplerBinding smpBind;
    EXPECT_EQ(smpBind.bindlessUniformOffset, UINT32_MAX);

    const uint32_t allDrawFlags = PREPARED_DRAW_SKINNED | PREPARED_DRAW_INSTANCED | PREPARED_DRAW_CAST_SHADOW | PREPARED_DRAW_RECEIVE_SHADOW |
                                  PREPARED_DRAW_ALPHA_MASKED | PREPARED_DRAW_TRANSPARENT | PREPARED_DRAW_MOTION_VALID | PREPARED_DRAW_DEPTH_WRITE |
                                  PREPARED_DRAW_SELECTED;
    EXPECT_EQ(allDrawFlags, (1u << 9) - 1u);

    const uint32_t allPushFlags = kDrawPushFlagReceiveShadow | kDrawPushFlagMotionValid | kDrawPushFlagSkinned | kDrawPushFlagInstanced;
    EXPECT_EQ(allPushFlags, 0xFu);

    SceneDrawPushConstants push{3u, 512u, 24u, allPushFlags};
    EXPECT_EQ(push, (SceneDrawPushConstants{3u, 512u, 24u, allPushFlags}));
}

TEST(Stage3MaterialAndBinderCpuTest, BuildMaterialSet2LayoutExactOffsetsSortingAndLookups)
{
    const auto         refl = MakeFullUnsortedPbrReflection();
    MaterialSet2Layout layout;
    std::string        error;
    ASSERT_TRUE(BuildMaterialSet2Layout(refl, layout, error)) << error;

    EXPECT_NE(layout.layoutFingerprint, 0u);
    EXPECT_EQ(layout.uniformBinding, 0u);
    EXPECT_EQ(layout.uniformByteSize, 144u);

    ASSERT_EQ(layout.fields.size(), 8u);
    const std::array<uint32_t, 8> expectedOffsets = {0u, 16u, 32u, 48u, 52u, 56u, 64u, 128u};
    const std::array<uint32_t, 8> expectedSizes   = {16u, 16u, 16u, 4u, 4u, 4u, 64u, 8u};
    const std::array<ShaderDataType, 8> expectedTypes = {
        ShaderDataType::FLOAT4, ShaderDataType::FLOAT4, ShaderDataType::FLOAT4, ShaderDataType::FLOAT,
        ShaderDataType::INT,    ShaderDataType::UINT,   ShaderDataType::MAT4,   ShaderDataType::FLOAT2,
    };
    const std::array<const char *, 8> expectedNames = {
        "gPbrMaterial.baseColorFactor", "gPbrMaterial.surfaceFactors", "gPbrMaterial.emissiveFactor", "gPbrMaterial.alphaCutoff",
        "gPbrMaterial.layerIndex",      "gPbrMaterial.flags",          "gPbrMaterial.uvMatrix",       "gPbrMaterial.uvScale",
    };
    for (size_t i = 0; i < expectedOffsets.size(); ++i) {
        EXPECT_EQ(layout.fields[i].name, Name(expectedNames[i])) << "index=" << i;
        EXPECT_EQ(layout.fields[i].byteOffset, expectedOffsets[i]) << "index=" << i;
        EXPECT_EQ(layout.fields[i].byteSize, expectedSizes[i]) << "index=" << i;
        EXPECT_EQ(layout.fields[i].dataType, expectedTypes[i]) << "index=" << i;
        EXPECT_EQ(layout.fields[i].arrayCount, 1u) << "index=" << i;
    }

    // Textures sorted by (binding, name).
    ASSERT_EQ(layout.textures.size(), 4u);
    EXPECT_EQ(layout.textures[0].binding, 1u);
    EXPECT_EQ(layout.textures[0].name, Name("gBaseColorMap"));
    EXPECT_EQ(layout.textures[0].expectedType, Float4Tex2D());
    EXPECT_EQ(layout.textures[1].binding, 2u);
    EXPECT_EQ(layout.textures[1].name, Name("gNormalMap"));
    EXPECT_EQ(layout.textures[2].binding, 3u);
    EXPECT_EQ(layout.textures[2].name, Name("gOrmMap"));
    EXPECT_EQ(layout.textures[3].binding, 4u);
    EXPECT_EQ(layout.textures[3].name, Name("gEmissiveMap"));

    // Samplers sorted by (binding, name).
    ASSERT_EQ(layout.samplers.size(), 2u);
    EXPECT_EQ(layout.samplers[0].binding, 5u);
    EXPECT_EQ(layout.samplers[0].name, Name("gPbrSampler"));
    EXPECT_EQ(layout.samplers[0].expectedType, ShaderSamplerType::REGULAR);
    EXPECT_EQ(layout.samplers[1].binding, 7u);
    EXPECT_EQ(layout.samplers[1].name, Name("gDetailSampler"));

    // FindField supports both canonical "<block>.<member>" and bare "<member>".
    const auto *canonBase = layout.FindField(Name("gPbrMaterial.baseColorFactor"));
    const auto *bareBase  = layout.FindField(Name("baseColorFactor"));
    ASSERT_NE(canonBase, nullptr);
    EXPECT_EQ(canonBase, bareBase);
    EXPECT_EQ(canonBase->byteOffset, 0u);

    const auto *canonMat = layout.FindField(Name("gPbrMaterial.uvMatrix"));
    const auto *bareMat  = layout.FindField(Name("uvMatrix"));
    ASSERT_NE(canonMat, nullptr);
    EXPECT_EQ(canonMat, bareMat);
    EXPECT_EQ(canonMat->byteOffset, 64u);

    // Wrong block qualifier must NOT fall back to bare member name.
    EXPECT_EQ(layout.FindField(Name("otherBlock.baseColorFactor")), nullptr);
    EXPECT_EQ(layout.FindField(Name("nonexistent")), nullptr);
    EXPECT_EQ(layout.FindField(Name()), nullptr);

    // Exact texture and sampler lookups.
    ASSERT_NE(layout.FindTexture(Name("gOrmMap")), nullptr);
    EXPECT_EQ(layout.FindTexture(Name("gOrmMap"))->binding, 3u);
    EXPECT_EQ(layout.FindTexture(Name("gMissingMap")), nullptr);

    ASSERT_NE(layout.FindSampler(Name("gPbrSampler")), nullptr);
    EXPECT_EQ(layout.FindSampler(Name("gPbrSampler"))->binding, 5u);
    EXPECT_EQ(layout.FindSampler(Name("gMissingSampler")), nullptr);
}

TEST(Stage3MaterialAndBinderCpuTest, BuildMaterialSet2LayoutEmptySet2Succeeds)
{
    ShaderReflection refl;
    refl.kind         = ShaderReflectionKind::PROGRAM;
    refl.complete     = true;
    refl.stages       = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
    refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
    refl.declarations = {
        {.name = "gGlobal", .type = ShaderResourceType::UNIFORM_BUFFER, .set = 0u, .binding = 0u, .stages = ShaderStageFlagBit::VS},
        {.name = "gShadowPass", .type = ShaderResourceType::UNIFORM_BUFFER, .set = 1u, .binding = 0u, .stages = ShaderStageFlagBit::VS},
        {.name = "gSceneObjects", .type = ShaderResourceType::STORAGE_BUFFER, .set = 3u, .binding = 0u, .stages = ShaderStageFlagBit::VS},
    };

    MaterialSet2Layout layout;
    std::string        error;
    ASSERT_TRUE(BuildMaterialSet2Layout(refl, layout, error)) << error;
    EXPECT_EQ(layout.uniformBinding, UINT32_MAX);
    EXPECT_EQ(layout.uniformByteSize, 0u);
    EXPECT_TRUE(layout.fields.empty());
    EXPECT_TRUE(layout.textures.empty());
    EXPECT_TRUE(layout.samplers.empty());
}

TEST(Stage3MaterialAndBinderCpuTest, BuildMaterialSet2LayoutFingerprintDeterminismAndSensitivity)
{
    const auto reflA = MakeFullUnsortedPbrReflection();
    auto       reflB = reflA;
    std::reverse(reflB.declarations.begin(), reflB.declarations.end());
    std::reverse(reflB.declaredBlocks[0].members.begin(), reflB.declaredBlocks[0].members.end());

    MaterialSet2Layout layoutA;
    MaterialSet2Layout layoutB;
    std::string        error;
    ASSERT_TRUE(BuildMaterialSet2Layout(reflA, layoutA, error)) << error;
    ASSERT_TRUE(BuildMaterialSet2Layout(reflB, layoutB, error)) << error;
    EXPECT_EQ(layoutA, layoutB);
    EXPECT_EQ(layoutA.layoutFingerprint, layoutB.layoutFingerprint);

    const auto expectDistinctFingerprint = [&](const auto &mutate, const char *label) {
        auto               mutated = reflA;
        MaterialSet2Layout mutatedLayout;
        std::string        err;
        mutate(mutated);
        ASSERT_TRUE(BuildMaterialSet2Layout(mutated, mutatedLayout, err)) << label << ": " << err;
        EXPECT_NE(mutatedLayout.layoutFingerprint, layoutA.layoutFingerprint) << label;
    };

    expectDistinctFingerprint([](ShaderReflection &r) { r.declaredBlocks[0].members[4].offset = 60u; }, "field offset changed");
    expectDistinctFingerprint([](ShaderReflection &r) { r.declaredBlocks[0].members[2].scalarType = ShaderScalarType::UINT; }, "field type changed");
    expectDistinctFingerprint([](ShaderReflection &r) { r.declaredBlocks[0].members[4].name = "cutoffRenamed"; }, "field name changed");
    expectDistinctFingerprint([](ShaderReflection &r) { r.declaredBlocks[0].size = 160u; }, "ubo size changed");
    expectDistinctFingerprint(
        [](ShaderReflection &r) {
            r.declaredBlocks[0].binding = 9u;
            for (auto &d : r.declarations) {
                if (d.set == 2u && d.name == "gPbrMaterial") {
                    d.binding = 9u;
                }
            }
        },
        "ubo binding changed");
    expectDistinctFingerprint(
        [](ShaderReflection &r) {
            for (auto &d : r.declarations) {
                if (d.name == "gOrmMap") {
                    d.binding = 8u;
                }
            }
        },
        "texture binding changed");
    expectDistinctFingerprint(
        [](ShaderReflection &r) {
            for (auto &d : r.declarations) {
                if (d.name == "gPbrSampler") {
                    d.binding = 10u;
                }
            }
        },
        "sampler binding changed");
}

TEST(Stage3MaterialAndBinderCpuTest, BuildMaterialSet2LayoutRejectsInvalidInputsWithoutMutatingOut)
{
    const auto         validRefl = MakeFullUnsortedPbrReflection();
    MaterialSet2Layout sentinel;
    std::string        error;
    ASSERT_TRUE(BuildMaterialSet2Layout(validRefl, sentinel, error)) << error;

    const auto expectRejected = [&](ShaderReflection badRefl, const char *label) {
        MaterialSet2Layout out = sentinel;
        std::string        err;
        EXPECT_FALSE(BuildMaterialSet2Layout(badRefl, out, err)) << label;
        EXPECT_FALSE(err.empty()) << label;
        EXPECT_EQ(out, sentinel) << label << " mutated caller out on error";
    };

    // 1. More than one Set-2 UBO.
    {
        auto bad = validRefl;
        bad.declarations.push_back(MakeSet2UboDecl("gSecondUbo", 10u));
        auto secondBlock    = bad.declaredBlocks[0];
        secondBlock.name    = "gSecondUbo";
        secondBlock.binding = 10u;
        bad.declaredBlocks.push_back(std::move(secondBlock));
        expectRejected(std::move(bad), "second set-2 UBO");
    }
    {
        auto bad = validRefl;
        bad.declarations.push_back(MakeSet2UboDecl("gSecondDynUbo", 11u, ShaderResourceType::UNIFORM_BUFFER_DYNAMIC));
        auto secondBlock    = bad.declaredBlocks[0];
        secondBlock.name    = "gSecondDynUbo";
        secondBlock.binding = 11u;
        bad.declaredBlocks.push_back(std::move(secondBlock));
        expectRejected(std::move(bad), "second dynamic set-2 UBO");
    }

    // 2. Descriptor arrays (descriptorArray = true or count != 1).
    {
        auto bad = validRefl;
        for (auto &d : bad.declarations) {
            if (d.name == "gBaseColorMap") {
                d.descriptorArray = true;
            }
        }
        expectRejected(std::move(bad), "descriptorArray flag on texture");
    }
    {
        auto bad = validRefl;
        for (auto &d : bad.declarations) {
            if (d.name == "gBaseColorMap") {
                d.count = 4u;
            }
        }
        expectRejected(std::move(bad), "texture array count=4");
    }
    {
        auto bad = validRefl;
        for (auto &d : bad.declarations) {
            if (d.name == "gPbrSampler") {
                d.count = 0u;
            }
        }
        expectRejected(std::move(bad), "unbounded sampler count=0");
    }

    // 3. Non-2D / arrayed / multisampled / non-float4 textures.
    {
        auto bad = validRefl;
        auto tex = Float4Tex2D();
        tex.dimension = ShaderTextureDimension::CUBE;
        bad.declarations.push_back(MakeSet2TexDecl("gCubeMap", 12u, tex));
        expectRejected(std::move(bad), "cube texture");
    }
    {
        auto bad = validRefl;
        auto tex = Float4Tex2D();
        tex.dimension = ShaderTextureDimension::D3;
        bad.declarations.push_back(MakeSet2TexDecl("gVolumeMap", 12u, tex));
        expectRejected(std::move(bad), "3D texture");
    }
    {
        auto bad = validRefl;
        auto tex = Float4Tex2D();
        tex.arrayed = true;
        bad.declarations.push_back(MakeSet2TexDecl("gArrayMap", 12u, tex));
        expectRejected(std::move(bad), "arrayed 2D texture");
    }
    {
        auto bad = validRefl;
        auto tex = Float4Tex2D();
        tex.multisampled = true;
        bad.declarations.push_back(MakeSet2TexDecl("gMsaaMap", 12u, tex));
        expectRejected(std::move(bad), "multisampled 2D texture");
    }
    {
        auto bad = validRefl;
        auto tex = Float4Tex2D();
        tex.scalarType = ShaderScalarType::UINT;
        bad.declarations.push_back(MakeSet2TexDecl("gUintMap", 12u, tex));
        expectRejected(std::move(bad), "uint texture");
    }
    {
        auto bad = validRefl;
        auto tex = Float4Tex2D();
        tex.components = 1u;
        bad.declarations.push_back(MakeSet2TexDecl("gR32Map", 12u, tex));
        expectRejected(std::move(bad), "single-component texture");
    }

    // 4. Unsupported Set-2 resource kinds.
    {
        auto bad = validRefl;
        bad.declarations.push_back({.name             = "gBadSsbo",
                                    .type             = ShaderResourceType::STORAGE_BUFFER,
                                    .set              = 2u,
                                    .binding          = 12u,
                                    .count            = 1u,
                                    .stages           = ShaderStageFlagBit::FS,
                                    .declarationOwner = "test/material"});
        expectRejected(std::move(bad), "storage buffer on set 2");
    }
    {
        auto bad = validRefl;
        bad.declarations.push_back({.name             = "gBadRwImg",
                                    .type             = ShaderResourceType::STORAGE_IMAGE,
                                    .set              = 2u,
                                    .binding          = 12u,
                                    .count            = 1u,
                                    .texture          = Float4Tex2D(),
                                    .stages           = ShaderStageFlagBit::FS,
                                    .declarationOwner = "test/material"});
        expectRejected(std::move(bad), "storage image on set 2");
    }
    {
        auto bad = validRefl;
        bad.declarations.push_back(MakeSet2SamplerDecl("gShadowCmp", 12u, ShaderSamplerType::COMPARISON));
        expectRejected(std::move(bad), "comparison sampler on set 2");
    }

    // 5. Colliding resource names on Set 2.
    {
        auto bad = validRefl;
        bad.declarations.push_back(MakeSet2TexDecl("gBaseColorMap", 12u));
        expectRejected(std::move(bad), "colliding texture names");
    }
    {
        auto bad = validRefl;
        bad.declarations.push_back(MakeSet2SamplerDecl("gBaseColorMap", 12u));
        expectRejected(std::move(bad), "sampler colliding with texture name");
    }
}

TEST(Stage3MaterialAndBinderCpuTest, BuildMaterialSchemaPopulatesSet2LayoutAutomatically)
{
    const auto          refl = MakeFullUnsortedPbrReflection();
    ShaderVariantSchema options;
    options.sources         = {{Name("mat"), 0u, 1u}};
    options.entries         = {{Name("USE_DETAIL"), Name("mat"), 0u, 1u, 0u}};
    options.entries[0].type = ShaderVariantType::BOOL;
    options.totalBits       = 1u;

    MaterialSchema     schema;
    MaterialSet2Layout standalone;
    std::string        error;
    ASSERT_TRUE(BuildMaterialSchema(refl, options, schema, error)) << error;
    ASSERT_TRUE(BuildMaterialSet2Layout(refl, standalone, error)) << error;
    EXPECT_EQ(schema.set2Layout, standalone);
    EXPECT_EQ(schema.set2Layout.fields.size(), 8u);
    EXPECT_EQ(schema.set2Layout.textures.size(), 4u);
    EXPECT_EQ(schema.set2Layout.samplers.size(), 2u);

    // Colliding shader option key vs Set-2 resource name must fail without mutating schema.
    const auto          sentinelSchema = schema;
    ShaderVariantSchema badOptions     = options;
    badOptions.entries[0].key          = Name("gBaseColorMap");
    EXPECT_FALSE(BuildMaterialSchema(refl, badOptions, schema, error));
    EXPECT_EQ(schema.keys, sentinelSchema.keys);
    EXPECT_EQ(schema.set2Layout, sentinelSchema.set2Layout);
}

TEST(Stage3MaterialAndBinderCpuTest, PackDefaultBlobPacksUniformsTexturesSamplersAndBindlessIndices)
{
    const auto layout = MakeBindlessTestLayout();

    const TextureResHandle texAlbedo{10u, 1u};
    const TextureResHandle texNormal{11u, 1u};
    const SamplerHandle    mainSampler{2u, 1u, 1u};

    Matrix4 customUv = RenderIdentityMatrix();
    customUv.v[0]    = 2.0f;
    customUv.v[5]    = 3.0f;
    customUv.v[12]   = 0.5f;

    MaterialOverrideInput defaults;
    defaults.fields = {
        {Name("gMat.baseColorFactor"), MakeShaderData(Vector4{0.8f, 0.6f, 0.4f, 1.0f})},
        {Name("surfaceFactors"), MakeShaderData(Vector4{0.5f, 0.25f, 1.0f, 0.0f})},
        {Name("roughnessScale"), MakeShaderData(0.75f)},
        {Name("layerId"), MakeShaderData(int32_t{-7})},
        {Name("flags"), MakeShaderData(uint32_t{0xA5A5u})},
        {Name("uvScale"), MakeShaderData(Vector2{4.0f, 8.0f})},
        {Name("uvTransform"), MakeShaderData(customUv)},
    };
    defaults.textures = {
        {Name("gBaseColorMap"), texAlbedo},
        {Name("gNormalMap"), texNormal},
    };
    defaults.samplers = {
        {Name("gMainSampler"), mainSampler},
    };

    const auto resolveTex = [&](TextureResHandle h) -> uint32_t {
        if (h == texAlbedo) {
            return 101u;
        }
        if (h == texNormal) {
            return 202u;
        }
        return 7u; // Fallback texture bindless index for unbound slots.
    };
    const auto resolveSmp = [&](SamplerHandle s) -> uint32_t {
        return s == mainSampler ? 33u : 1u;
    };

    const auto packedA = MaterialBinder::PackDefaultBlob(layout, defaults, resolveTex, resolveSmp);
    ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(packedA)) << std::get<FrameError>(packedA).message;
    const auto &blob = std::get<MaterialParamBlob>(packedA);

    EXPECT_EQ(blob.layoutFingerprint, layout.layoutFingerprint);
    EXPECT_EQ(blob.uniformBytes.size(), layout.uniformByteSize);
    EXPECT_EQ(blob.contentHash, MaterialBinder::ComputeContentHash(blob));
    EXPECT_NE(blob.contentHash, 0u);

    // Deterministic content hash across identical calls.
    const auto packedB = MaterialBinder::PackDefaultBlob(layout, defaults, resolveTex, resolveSmp);
    ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(packedB));
    EXPECT_EQ(std::get<MaterialParamBlob>(packedB), blob);

    // Verify exact byte packing for every field type.
    const auto baseColor = ReadAt<Vector4>(blob.uniformBytes, 0u);
    EXPECT_FLOAT_EQ(baseColor.x, 0.8f);
    EXPECT_FLOAT_EQ(baseColor.y, 0.6f);
    EXPECT_FLOAT_EQ(baseColor.z, 0.4f);
    EXPECT_FLOAT_EQ(baseColor.w, 1.0f);
    EXPECT_FLOAT_EQ(ReadAt<float>(blob.uniformBytes, 48u), 0.75f);
    EXPECT_EQ(ReadAt<int32_t>(blob.uniformBytes, 52u), -7);
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 56u), 0xA5A5u);
    const auto uvScale = ReadAt<Vector2>(blob.uniformBytes, 64u);
    EXPECT_FLOAT_EQ(uvScale.x, 4.0f);
    EXPECT_FLOAT_EQ(uvScale.y, 8.0f);
    const auto uvMat = ReadAt<Matrix4>(blob.uniformBytes, 80u);
    EXPECT_FLOAT_EQ(uvMat.v[0], 2.0f);
    EXPECT_FLOAT_EQ(uvMat.v[5], 3.0f);
    EXPECT_FLOAT_EQ(uvMat.v[12], 0.5f);

    // Verify resolved Bindless indices written into uniformBytes at bindlessUniformOffset.
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 144u), 101u);
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 148u), 202u);
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 152u), 7u);
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 156u), 33u);

    // Verify independent textures[] and samplers[] vectors retain metadata.
    ASSERT_EQ(blob.textures.size(), 4u);
    EXPECT_EQ(blob.textures[0].binding, 1u);
    EXPECT_EQ(blob.textures[0].texture, texAlbedo);
    EXPECT_EQ(blob.textures[0].fallback, FallbackTextureKind::WHITE);
    EXPECT_EQ(blob.textures[0].bindlessUniformOffset, 144u);
    EXPECT_EQ(blob.textures[1].binding, 2u);
    EXPECT_EQ(blob.textures[1].texture, texNormal);
    EXPECT_EQ(blob.textures[1].fallback, FallbackTextureKind::FLAT_NORMAL);
    EXPECT_EQ(blob.textures[2].binding, 3u);
    EXPECT_FALSE(blob.textures[2].texture.IsValid());
    EXPECT_EQ(blob.textures[2].fallback, FallbackTextureKind::BLACK);
    EXPECT_EQ(blob.textures[3].bindlessUniformOffset, UINT32_MAX);

    ASSERT_EQ(blob.samplers.size(), 1u);
    EXPECT_EQ(blob.samplers[0].binding, 5u);
    EXPECT_EQ(blob.samplers[0].sampler, mainSampler);
    EXPECT_EQ(blob.samplers[0].bindlessUniformOffset, 156u);

    // PackDefaultBlob rejects invalid option overrides, unknown names, wrong types, and NaN/Inf.
    {
        MaterialOverrideInput badOpts;
        badOpts.optionOverrides = {"SKINNED=1"};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackDefaultBlob(layout, badOpts)));
    }
    {
        MaterialOverrideInput badField;
        badField.fields = {{Name("unknownField"), MakeShaderData(1.0f)}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackDefaultBlob(layout, badField)));
    }
    {
        MaterialOverrideInput badNan;
        badNan.fields = {{Name("roughnessScale"), MakeShaderData(std::numeric_limits<float>::quiet_NaN())}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackDefaultBlob(layout, badNan)));
    }
}

TEST(Stage3MaterialAndBinderCpuTest, PackInstanceOverridesAndRejectsEveryInvalidInputBranch)
{
    MaterialSchema schema;
    schema.set2Layout = MakeBindlessTestLayout();

    const TextureResHandle texDefault{1u, 1u};
    const TextureResHandle texOverride{2u, 1u};
    const SamplerHandle    smpDefault{1u, 1u, 1u};
    const SamplerHandle    smpOverride{2u, 1u, 1u};

    MaterialOverrideInput defaults;
    defaults.fields = {
        {Name("baseColorFactor"), MakeShaderData(Vector4{1.0f, 1.0f, 1.0f, 1.0f})},
        {Name("surfaceFactors"), MakeShaderData(Vector4{0.5f, 0.0f, 1.0f, 0.0f})},
        {Name("roughnessScale"), MakeShaderData(0.5f)},
        {Name("layerId"), MakeShaderData(int32_t{3})},
        {Name("uvScale"), MakeShaderData(Vector2{1.0f, 1.0f})},
        {Name("uvTransform"), MakeShaderData(RenderIdentityMatrix())},
    };
    defaults.textures = {{Name("gBaseColorMap"), texDefault}};
    defaults.samplers = {{Name("gMainSampler"), smpDefault}};

    const auto resolveTex = [&](TextureResHandle h) -> uint32_t {
        if (h == texDefault) {
            return 10u;
        }
        if (h == texOverride) {
            return 99u;
        }
        return 0u;
    };
    const auto resolveSmp = [&](SamplerHandle s) -> uint32_t {
        return s == smpOverride ? 44u : 11u;
    };

    const auto defRes = MaterialBinder::PackDefaultBlob(schema.set2Layout, defaults, resolveTex, resolveSmp);
    ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(defRes));
    const auto &templateBlob = std::get<MaterialParamBlob>(defRes);

    // Patch subset of fields/textures/samplers; untouched defaults must remain intact.
    Matrix4 overrideMat = RenderIdentityMatrix();
    overrideMat.v[13]   = -2.5f;

    MaterialOverrideInput overrides;
    overrides.fields = {
        {Name("baseColorFactor"), MakeShaderData(Vector4{0.2f, 0.8f, 0.4f, 1.0f})},
        {Name("gMat.layerId"), MakeShaderData(int32_t{42})},
        {Name("uvTransform"), MakeShaderData(overrideMat)},
    };
    overrides.textures = {{Name("gBaseColorMap"), texOverride}};
    overrides.samplers = {{Name("gMainSampler"), smpOverride}};

    const auto packedRes = MaterialBinder::PackInstance(schema, templateBlob, overrides, MakeOpaqueState(), resolveTex, resolveSmp);
    ASSERT_TRUE(std::holds_alternative<MaterialBindOutput>(packedRes)) << std::get<FrameError>(packedRes).message;
    const auto &out = std::get<MaterialBindOutput>(packedRes);

    EXPECT_EQ(out.blob.layoutFingerprint, templateBlob.layoutFingerprint);
    EXPECT_EQ(out.blob.contentHash, MaterialBinder::ComputeContentHash(out.blob));
    EXPECT_NE(out.blob.contentHash, templateBlob.contentHash);

    // Overridden values applied at exact offsets; untouched fields preserved.
    const auto patchedColor = ReadAt<Vector4>(out.blob.uniformBytes, 0u);
    EXPECT_FLOAT_EQ(patchedColor.x, 0.2f);
    EXPECT_FLOAT_EQ(patchedColor.y, 0.8f);
    EXPECT_FLOAT_EQ(patchedColor.z, 0.4f);
    EXPECT_FLOAT_EQ(ReadAt<float>(out.blob.uniformBytes, 48u), 0.5f);
    EXPECT_EQ(ReadAt<int32_t>(out.blob.uniformBytes, 52u), 42);
    EXPECT_FLOAT_EQ(ReadAt<Matrix4>(out.blob.uniformBytes, 80u).v[13], -2.5f);
    EXPECT_EQ(out.blob.textures[0].texture, texOverride);
    EXPECT_EQ(ReadAt<uint32_t>(out.blob.uniformBytes, 144u), 99u);
    EXPECT_EQ(out.blob.samplers[0].sampler, smpOverride);
    EXPECT_EQ(ReadAt<uint32_t>(out.blob.uniformBytes, 156u), 44u);

    // Surface facts pre-extracted from patched albedo.
    EXPECT_EQ(out.surfaceFacts.coverage, SceneSurfaceCoverage::OPAQUE);
    EXPECT_TRUE(out.surfaceFacts.opaquePickable);
    EXPECT_TRUE(out.surfaceFacts.giEligible);
    EXPECT_NEAR(out.surfaceFacts.giDiffuse.x, 0.2f, 1e-5f);
    EXPECT_NEAR(out.surfaceFacts.giDiffuse.y, 0.8f, 1e-5f);
    EXPECT_NEAR(out.surfaceFacts.giDiffuse.z, 0.4f, 1e-5f);

    // Reject unknown field, texture, and sampler names.
    {
        MaterialOverrideInput bad;
        bad.fields = {{Name("doesNotExist"), MakeShaderData(1.0f)}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
    }
    {
        MaterialOverrideInput bad;
        bad.textures = {{Name("gMissingTex"), texOverride}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
    }
    {
        MaterialOverrideInput bad;
        bad.samplers = {{Name("gMissingSampler"), smpOverride}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
    }

    // Reject ShaderDataType mismatches.
    {
        MaterialOverrideInput bad;
        bad.fields = {{Name("baseColorFactor"), MakeShaderData(int32_t{5})}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
    }
    {
        MaterialOverrideInput bad;
        bad.fields = {{Name("roughnessScale"), MakeShaderData(Vector4{1.f, 2.f, 3.f, 4.f})}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
    }
    {
        MaterialOverrideInput bad;
        bad.fields = {{Name("layerId"), MakeShaderData(uint32_t{5})}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
    }
    {
        MaterialOverrideInput bad;
        ShaderDataValue       truncated;
        truncated.type = ShaderDataType::FLOAT4;
        truncated.bytes.resize(4u);
        bad.fields = {{Name("baseColorFactor"), truncated}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
    }

    // Reject layoutFingerprint mismatch.
    {
        auto wrongFp = templateBlob;
        wrongFp.layoutFingerprint ^= 0xFFull;
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, wrongFp, {}, MakeOpaqueState())));
    }

    // Reject non-empty optionOverrides on instances.
    {
        MaterialOverrideInput bad;
        bad.optionOverrides = {"USE_ALPHA_TEST"};
        EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
    }

    // Reject non-finite (NaN, +Inf, -Inf) scalar/vector/matrix overrides.
    const float nanVal  = std::numeric_limits<float>::quiet_NaN();
    const float infVal  = std::numeric_limits<float>::infinity();
    const float ninfVal = -std::numeric_limits<float>::infinity();
    for (const float badFloat : {nanVal, infVal, ninfVal}) {
        {
            MaterialOverrideInput bad;
            bad.fields = {{Name("roughnessScale"), MakeShaderData(badFloat)}};
            EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
        }
        {
            MaterialOverrideInput bad;
            bad.fields = {{Name("uvScale"), MakeShaderData(Vector2{1.0f, badFloat})}};
            EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
        }
        {
            MaterialOverrideInput bad;
            bad.fields = {{Name("baseColorFactor"), MakeShaderData(Vector4{1.0f, badFloat, 1.0f, 1.0f})}};
            EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
        }
        {
            Matrix4 badMat = RenderIdentityMatrix();
            badMat.v[10]   = badFloat;
            MaterialOverrideInput bad;
            bad.fields = {{Name("uvTransform"), MakeShaderData(badMat)}};
            EXPECT_TRUE(std::holds_alternative<FrameError>(MaterialBinder::PackInstance(schema, templateBlob, bad, MakeOpaqueState())));
        }
    }
}

TEST(Stage3MaterialAndBinderCpuTest, PatchScalarTextureResetAndBindlessInPlaceMutations)
{
    const auto             layout = MakeBindlessTestLayout();
    const TextureResHandle texA{10u, 1u};
    const TextureResHandle texB{20u, 1u};
    const TextureResHandle texC{30u, 1u};
    const TextureResHandle texUnreferenced{99u, 1u};

    MaterialOverrideInput defaults;
    defaults.fields = {
        {Name("baseColorFactor"), MakeShaderData(Vector4{0.5f, 0.5f, 0.5f, 1.0f})},
        {Name("roughnessScale"), MakeShaderData(0.25f)},
    };
    defaults.textures = {
        {Name("gBaseColorMap"), texA},
        {Name("gNormalMap"), texB},
        {Name("gDetailMap"), texA},
        {Name("gNonBindlessMap"), texC},
    };
    const auto resolveInitial = [&](TextureResHandle h) -> uint32_t {
        if (h == texA) {
            return 100u;
        }
        if (h == texB) {
            return 200u;
        }
        return 300u;
    };

    const auto defRes = MaterialBinder::PackDefaultBlob(layout, defaults, resolveInitial);
    ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(defRes));
    const auto &templateBlob = std::get<MaterialParamBlob>(defRes);
    auto        blob         = templateBlob;

    // 1. PatchScalarOverride via bare and canonical names + rollback-free failure checks.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        MaterialBinder::PatchScalarOverride(layout, blob, Name("roughnessScale"), MakeShaderData(0.9f))));
    EXPECT_FLOAT_EQ(ReadAt<float>(blob.uniformBytes, 48u), 0.9f);
    EXPECT_EQ(blob.contentHash, MaterialBinder::ComputeContentHash(blob));
    EXPECT_NE(blob.contentHash, templateBlob.contentHash);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        MaterialBinder::PatchScalarOverride(layout, blob, Name("gMat.baseColorFactor"), MakeShaderData(Vector4{0.1f, 0.2f, 0.3f, 1.0f}))));
    EXPECT_FLOAT_EQ(ReadAt<Vector4>(blob.uniformBytes, 0u).y, 0.2f);

    const auto snapshotBeforeBadPatch = blob;
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        MaterialBinder::PatchScalarOverride(layout, blob, Name("missingField"), MakeShaderData(1.0f))));
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        MaterialBinder::PatchScalarOverride(layout, blob, Name("roughnessScale"), MakeShaderData(int32_t{4}))));
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        MaterialBinder::PatchScalarOverride(layout, blob, Name("roughnessScale"), MakeShaderData(std::numeric_limits<float>::infinity()))));
    EXPECT_EQ(blob, snapshotBeforeBadPatch);

    // 2. PatchTextureOverride updates texture binding + bindless uniform index + hash.
    const TextureResHandle texNew{40u, 2u};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        MaterialBinder::PatchTextureOverride(layout, blob, Name("gNormalMap"), texNew, 404u)));
    EXPECT_EQ(blob.textures[1].texture, texNew);
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 148u), 404u);
    EXPECT_EQ(blob.contentHash, MaterialBinder::ComputeContentHash(blob));

    const auto snapshotBeforeBadTex = blob;
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        MaterialBinder::PatchTextureOverride(layout, blob, Name("gNoSuchTexture"), texNew, 555u)));
    EXPECT_EQ(blob, snapshotBeforeBadTex);

    // 3. ResetOverride restores exact template default bytes, texture handle, and contentHash.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        MaterialBinder::ResetOverride(layout, templateBlob, blob, Name("roughnessScale"))));
    EXPECT_FLOAT_EQ(ReadAt<float>(blob.uniformBytes, 48u), 0.25f);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        MaterialBinder::ResetOverride(layout, templateBlob, blob, Name("gMat.baseColorFactor"))));
    EXPECT_FLOAT_EQ(ReadAt<Vector4>(blob.uniformBytes, 0u).y, 0.5f);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        MaterialBinder::ResetOverride(layout, templateBlob, blob, Name("gNormalMap"))));
    EXPECT_EQ(blob.textures[1].texture, texB);
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 148u), 200u);
    EXPECT_EQ(blob, templateBlob);
    EXPECT_EQ(blob.contentHash, templateBlob.contentHash);

    EXPECT_TRUE(std::holds_alternative<FrameError>(
        MaterialBinder::ResetOverride(layout, templateBlob, blob, Name("unknownParam"))));
    EXPECT_EQ(blob, templateBlob);

    // 4. PatchBindlessTextureIndex patches ALL slots referencing texA in-place and updates contentHash.
    const uint64_t hashBeforeBindlessPatch = blob.contentHash;
    EXPECT_TRUE(MaterialBinder::PatchBindlessTextureIndex(blob, texA, 777u));
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 144u), 777u);
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 152u), 777u);
    EXPECT_EQ(ReadAt<uint32_t>(blob.uniformBytes, 148u), 200u);
    EXPECT_EQ(blob.contentHash, MaterialBinder::ComputeContentHash(blob));
    EXPECT_NE(blob.contentHash, hashBeforeBindlessPatch);

    // Unreferenced handle and slot with bindlessUniformOffset == UINT32_MAX return false cleanly.
    const auto snapshotAfterPatch = blob;
    EXPECT_FALSE(MaterialBinder::PatchBindlessTextureIndex(blob, texUnreferenced, 999u));
    EXPECT_FALSE(MaterialBinder::PatchBindlessTextureIndex(blob, texC, 888u));
    EXPECT_EQ(blob, snapshotAfterPatch);
}

TEST(Stage3MaterialAndBinderCpuTest, ExtractSurfaceFactsPbrLitCustomBlocksCoverageDepthCullAndNonFinite)
{
    // 1. Opaque PBR with clamping on albedo, metallic, and emissive.
    {
        const auto layout = MakeBindlessTestLayout();
        MaterialOverrideInput vals;
        vals.fields = {
            {Name("baseColorFactor"), MakeShaderData(Vector4{1.5f, -0.25f, 0.8f, 1.0f})},
            {Name("surfaceFactors"), MakeShaderData(Vector4{0.4f, 0.25f, 1.0f, 0.0f})},
            {Name("emissiveFactor"), MakeShaderData(Vector4{2.5f, -1.0f, 0.5f, 0.0f})},
        };
        const auto blobRes = MaterialBinder::PackDefaultBlob(layout, vals);
        ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(blobRes));
        const auto &blob = std::get<MaterialParamBlob>(blobRes);

        const auto facts = MaterialBinder::ExtractSurfaceFacts(layout, blob, MakeOpaqueState(CullModeFlagBits::BACK), 7u);
        EXPECT_EQ(facts.revision, 7u);
        EXPECT_EQ(facts.coverage, SceneSurfaceCoverage::OPAQUE);
        EXPECT_EQ(facts.cull, SceneSurfaceCull::BACK);
        EXPECT_TRUE(facts.standardDepth);
        EXPECT_TRUE(facts.opaquePickable);
        EXPECT_TRUE(facts.giEligible);
        // clamp({1.5, -0.25, 0.8}, 0, 1) * (1 - 0.25) = {0.75, 0.0, 0.6}.
        EXPECT_NEAR(facts.giDiffuse.x, 0.75f, 1e-5f);
        EXPECT_NEAR(facts.giDiffuse.y, 0.0f, 1e-5f);
        EXPECT_NEAR(facts.giDiffuse.z, 0.6f, 1e-5f);
        // max({2.5, -1.0, 0.5}, 0) = {2.5, 0.0, 0.5}.
        EXPECT_NEAR(facts.giEmissive.x, 2.5f, 1e-5f);
        EXPECT_NEAR(facts.giEmissive.y, 0.0f, 1e-5f);
        EXPECT_NEAR(facts.giEmissive.z, 0.5f, 1e-5f);

        // Alpha-masked via surfaceFactors.w > 0.
        auto maskedBlob = blob;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            MaterialBinder::PatchScalarOverride(layout, maskedBlob, Name("surfaceFactors"), MakeShaderData(Vector4{0.4f, 0.25f, 1.0f, 0.5f}))));
        const auto maskedFacts = MaterialBinder::ExtractSurfaceFacts(layout, maskedBlob, MakeOpaqueState(CullModeFlagBits::NONE), 8u);
        EXPECT_EQ(maskedFacts.coverage, SceneSurfaceCoverage::MASKED);
        EXPECT_EQ(maskedFacts.cull, SceneSurfaceCull::NONE);
        EXPECT_TRUE(maskedFacts.standardDepth);
        EXPECT_TRUE(maskedFacts.opaquePickable);

        // Transparent blend state disables pickability and GI eligibility.
        auto transState         = MakeOpaqueState(CullModeFlagBits::FRONT);
        transState.blend.blendEn = true;
        const auto transFacts   = MaterialBinder::ExtractSurfaceFacts(layout, maskedBlob, transState, 9u);
        EXPECT_EQ(transFacts.coverage, SceneSurfaceCoverage::TRANSPARENT);
        EXPECT_EQ(transFacts.cull, SceneSurfaceCull::FRONT);
        EXPECT_FALSE(transFacts.opaquePickable);
        EXPECT_FALSE(transFacts.giEligible);

        // Non-depth-writing opaque disables standardDepth, opaquePickable, and giEligible.
        auto noDepthWrite        = MakeOpaqueState(CullModeFlagBits::BACK);
        noDepthWrite.depth.write = false;
        const auto noDepthFacts  = MaterialBinder::ExtractSurfaceFacts(layout, blob, noDepthWrite, 10u);
        EXPECT_FALSE(noDepthFacts.standardDepth);
        EXPECT_FALSE(noDepthFacts.opaquePickable);
        EXPECT_FALSE(noDepthFacts.giEligible);

        // Non-finite albedo or metallic injected into raw uniform bytes makes giEligible = false.
        auto        nanAlbedoBlob = blob;
        const float qnan          = std::numeric_limits<float>::quiet_NaN();
        std::memcpy(nanAlbedoBlob.uniformBytes.data(), &qnan, sizeof(float));
        const auto nanAlbedoFacts = MaterialBinder::ExtractSurfaceFacts(layout, nanAlbedoBlob, MakeOpaqueState(), 11u);
        EXPECT_FALSE(nanAlbedoFacts.giEligible);

        auto        infMetallicBlob = blob;
        const float pinf            = std::numeric_limits<float>::infinity();
        std::memcpy(infMetallicBlob.uniformBytes.data() + 20u, &pinf, sizeof(float));
        const auto infMetalFacts = MaterialBinder::ExtractSurfaceFacts(layout, infMetallicBlob, MakeOpaqueState(), 12u);
        EXPECT_FALSE(infMetalFacts.giEligible);
    }

    // 2. Opaque Lit (gMaterial.tint + gMaterial.surface) and custom block names (gCustomMat.*).
    for (const char *blockName : {"gMaterial", "gCustomMat"}) {
        SCOPED_TRACE(blockName);
        MaterialSet2Layout litLayout;
        litLayout.layoutFingerprint = 0x5555ull;
        litLayout.uniformBinding    = 0u;
        litLayout.uniformByteSize   = 48u;
        litLayout.fields            = {
            {Name((std::string(blockName) + ".tint").c_str()), ShaderDataType::FLOAT4, 0u, 16u, 1u},
            {Name((std::string(blockName) + ".surface").c_str()), ShaderDataType::FLOAT4, 16u, 16u, 1u},
            {Name((std::string(blockName) + ".alphaCutoff").c_str()), ShaderDataType::FLOAT, 32u, 4u, 1u},
        };
        MaterialOverrideInput vals;
        vals.fields = {
            {Name("tint"), MakeShaderData(Vector4{0.6f, 0.8f, 0.4f, 1.0f})},
            {Name("surface"), MakeShaderData(Vector4{0.5f, 0.5f, 0.0f, 0.0f})},
            {Name("alphaCutoff"), MakeShaderData(0.0f)},
        };
        const auto blobRes = MaterialBinder::PackDefaultBlob(litLayout, vals);
        ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(blobRes));
        const auto &blob = std::get<MaterialParamBlob>(blobRes);

        const auto facts = MaterialBinder::ExtractSurfaceFacts(litLayout, blob, MakeOpaqueState(), 2u);
        EXPECT_EQ(facts.coverage, SceneSurfaceCoverage::OPAQUE);
        EXPECT_TRUE(facts.standardDepth);
        EXPECT_TRUE(facts.opaquePickable);
        EXPECT_TRUE(facts.giEligible);
        EXPECT_NEAR(facts.giDiffuse.x, 0.3f, 1e-5f);
        EXPECT_NEAR(facts.giDiffuse.y, 0.4f, 1e-5f);
        EXPECT_NEAR(facts.giDiffuse.z, 0.2f, 1e-5f);

        // Alpha-masked via scalar alphaCutoff > 0 on custom block.
        auto masked = blob;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            MaterialBinder::PatchScalarOverride(litLayout, masked, Name("alphaCutoff"), MakeShaderData(0.35f))));
        const auto maskedFacts = MaterialBinder::ExtractSurfaceFacts(litLayout, masked, MakeOpaqueState(), 3u);
        EXPECT_EQ(maskedFacts.coverage, SceneSurfaceCoverage::MASKED);
        EXPECT_TRUE(maskedFacts.opaquePickable);
    }

    // 3. Custom PBR block name (gCustomPbr.baseColorFactor) proves zero shader-path hardcoding.
    {
        MaterialSet2Layout customPbr;
        customPbr.layoutFingerprint = 0x7777ull;
        customPbr.uniformBinding    = 0u;
        customPbr.uniformByteSize   = 48u;
        customPbr.fields            = {
            {Name("gCustomPbr.baseColorFactor"), ShaderDataType::FLOAT4, 0u, 16u, 1u},
            {Name("gCustomPbr.surfaceFactors"), ShaderDataType::FLOAT4, 16u, 16u, 1u},
            {Name("gCustomPbr.emissiveFactor"), ShaderDataType::FLOAT4, 32u, 16u, 1u},
        };
        MaterialOverrideInput vals;
        vals.fields = {
            {Name("baseColorFactor"), MakeShaderData(Vector4{0.9f, 0.3f, 0.6f, 1.0f})},
            {Name("surfaceFactors"), MakeShaderData(Vector4{0.2f, 1.0f, 1.0f, 0.0f})},
            {Name("emissiveFactor"), MakeShaderData(Vector4{0.5f, 1.0f, 0.25f, 0.0f})},
        };
        const auto blobRes = MaterialBinder::PackDefaultBlob(customPbr, vals);
        ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(blobRes));
        const auto facts = MaterialBinder::ExtractSurfaceFacts(customPbr, std::get<MaterialParamBlob>(blobRes), MakeOpaqueState(), 4u);
        EXPECT_EQ(facts.coverage, SceneSurfaceCoverage::OPAQUE);
        EXPECT_TRUE(facts.giEligible);
        // Full metallic zeroes diffuse reflectance while preserving emissive radiance.
        EXPECT_NEAR(facts.giDiffuse.x, 0.0f, 1e-5f);
        EXPECT_NEAR(facts.giDiffuse.y, 0.0f, 1e-5f);
        EXPECT_NEAR(facts.giDiffuse.z, 0.0f, 1e-5f);
        EXPECT_NEAR(facts.giEmissive.x, 0.5f, 1e-5f);
        EXPECT_NEAR(facts.giEmissive.y, 1.0f, 1e-5f);
        EXPECT_NEAR(facts.giEmissive.z, 0.25f, 1e-5f);
    }
}
