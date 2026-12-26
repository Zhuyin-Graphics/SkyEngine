//
// GlobalVariantLayout tests: data-driven JSON pipeline variant layout load + validate.
//

#include <aurora/rhi/Device.h>
#include <aurora/shader/GlobalVariantLayout.h>
#include <aurora/shader/ShaderCacheStore.h>
#include <aurora/shader/ShaderCompanion.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderVariantAssembler.h>

#include <filesystem>

#include <gtest/gtest.h>

using namespace sky;
using namespace sky::aurora;

namespace {

    const char *kPipelineVariantSource = R"({
        "reservedBits": 16,
        "variants": [
            { "key": "SHADOWS", "type": "bool", "default": false },
            { "key": "IBL",     "type": "bool", "default": false }
        ]
    })";

    bool LoadLayout(const char *source, GlobalVariantLayout &layout, std::string &error)
    {
        ShaderFileSystem fs;
        fs.AddVirtualFile("pipeline_variants.json", source);
        return layout.Load(fs, "pipeline_variants.json", &error);
    }

} // namespace

TEST(GlobalVariantLayoutTest, LoadAndValidate)
{
    GlobalVariantLayout layout;
    std::string         error;
    ASSERT_TRUE(LoadLayout(kPipelineVariantSource, layout, error)) << error;

    EXPECT_EQ(layout.reservedBits, 16u);
    EXPECT_EQ(layout.schema.totalBits, 2u);
    ASSERT_NE(layout.Find(Name("SHADOWS")), nullptr);
    ASSERT_NE(layout.Find(Name("IBL")), nullptr);
    EXPECT_EQ(layout.Find(Name("SHADOWS"))->type, ShaderVariantType::BOOL);
    EXPECT_EQ(layout.Find(Name("IBL"))->type, ShaderVariantType::BOOL);
    EXPECT_NE(layout.fingerprint, 0u);
}

TEST(GlobalVariantLayoutTest, PublishedSelectionRetainsAllThreeOwnersWithoutSources)
{
    GlobalVariantLayout layout;
    std::string         error;
    ASSERT_TRUE(LoadLayout(kPipelineVariantSource, layout, error));
    ShaderCompanion companion;
    ASSERT_TRUE(ParseShaderCompanion(R"({
        "sources":[{"name":"local","width":3}],
        "variants":[{"key":"COLOR_ON","source":"local"},{"key":"INSTANCED","source":"local"},{"key":"TEXTURED","source":"local"}],
        "vertex":[{"name":"COLOR_ON","semantics":["COLOR"]},{"name":"INSTANCED","semantics":["INSTANCE"]}]
    })",
                                     companion, &error))
        << error;
    const auto       schema = MergeVariantSchemas(companion.schema, &layout.schema);
    ShaderCacheIndex index;
    index.paths.push_back({"test/Surface.slang", {HashSchema(schema), schema, {}}});
    const auto path = std::filesystem::temp_directory_path() / ("aurora-selection-" + std::to_string(::rand()));
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{path};
    std::filesystem::create_directories(path);
    NativeFileSystem products{FilePath(path.string())};
    ASSERT_TRUE(SaveIndex(products, ShaderTargetDirName(0), index));
    GlobalVariantLayout published;
    ASSERT_TRUE(published.LoadPublished(products, &error)) << error;
    ShaderCacheIndex decoded;
    ASSERT_TRUE(LoadIndex(products, ShaderTargetDirName(0), decoded));
    const auto         local = SelectVariantDomain(decoded.paths.front().second.schema, false);
    ShaderVariant      pipeline{{{Name("SHADOWS"), 1, ShaderVariantType::BOOL}}};
    ShaderVariant      material{{{Name("TEXTURED"), 1}}};
    VertexSemanticMask mask;
    mask.Set(VertexSemantic::COLOR);
    mask.Set(VertexSemantic::INSTANCE);
    ShaderVariantInputs inputs{&published, &local, nullptr, mask, &pipeline, &material};
    ShaderVariantInfo   resolved;
    ASSERT_TRUE(BuildShaderVariant(inputs, resolved, &error)) << error;
    EXPECT_NE(resolved.values.ToString().find("SHADOWS=1"), std::string::npos);
    EXPECT_NE(resolved.values.ToString().find("INSTANCED=1"), std::string::npos);
    EXPECT_NE(resolved.values.ToString().find("COLOR_ON=1"), std::string::npos);
    material.entries.push_back({Name("INSTANCED"), 0});
    EXPECT_FALSE(BuildShaderVariant(inputs, resolved, &error));
}

TEST(GlobalVariantLayoutTest, StrictJsonRejectsUnknownDuplicateAndBadTypes)
{
    GlobalVariantLayout layout;
    std::string         error;
    ASSERT_TRUE(LoadLayout(kPipelineVariantSource, layout, error)) << error;
    const uint64_t savedFp = layout.fingerprint;

    for (const char *badJson : {
             R"({ not json })",
             R"({"variants": []})",
             R"({"reservedBits": 16, "extra": 1})",
             R"({"reservedBits": 16, "reservedBits": 16})",
             R"({"reservedBits": 16, "variants": [{"key": "A", "type": "bool", "default": 1}]})",
             R"({"reservedBits": 16, "variants": [{"key": "A", "type": "bool", "unknown": true}]})",
             R"({"reservedBits": 16, "variants": [{"key": "A", "type": "bool"}, {"key": "A", "type": "bool"}]})",
             R"({"reservedBits": 16, "variants": [{"key": "A", "type": "float"}]})",
         }) {
        EXPECT_FALSE(LoadLayout(badJson, layout, error)) << badJson;
        EXPECT_EQ(layout.fingerprint, savedFp);
    }
}

TEST(GlobalVariantLayoutTest, ExceedsReservedBitsRejected)
{
    const char *source = R"({
        "reservedBits": 2,
        "variants": [
            { "key": "SHADOWS", "type": "bool", "default": false },
            { "key": "IBL",     "type": "bool", "default": false },
            { "key": "MSAA",    "type": "bool", "default": false }
        ]
    })";

    GlobalVariantLayout layout;
    std::string         error;
    EXPECT_FALSE(LoadLayout(source, layout, error));
}

TEST(GlobalVariantLayoutTest, AppendTileLocalReadVariantsMatchesDeviceCapabilities)
{
    const char *source = R"({
        "reservedBits": 16,
        "variants": [
            { "key": "SHADOWS",                      "type": "bool", "default": false },
            { "key": "IBL",                          "type": "bool", "default": false },
            { "key": "AURORA_TILE_LOCAL_READ",       "type": "bool", "default": false },
            { "key": "AURORA_TILE_DEPTH_LOCAL_READ", "type": "bool", "default": false }
        ]
    })";
    GlobalVariantLayout layout;
    std::string         error;
    ASSERT_TRUE(LoadLayout(source, layout, error)) << error;
    ASSERT_NE(layout.Find(Name("AURORA_TILE_LOCAL_READ")), nullptr);
    ASSERT_NE(layout.Find(Name("AURORA_TILE_DEPTH_LOCAL_READ")), nullptr);

    auto findVal = [](const ShaderVariant &v, const char *key) -> uint32_t {
        for (const auto &e : v.entries)
            if (e.key == Name(key))
                return e.value;
        return 0u;
    };

    DeviceCapability vulkanCaps;
    vulkanCaps.supportsTileLocalRead      = true;
    vulkanCaps.supportsDepthTileLocalRead = true;
    ShaderVariant vkPipeline;
    AppendTileLocalReadVariants(vulkanCaps, layout, vkPipeline);
    EXPECT_EQ(findVal(vkPipeline, "AURORA_TILE_LOCAL_READ"), 1u);
    EXPECT_EQ(findVal(vkPipeline, "AURORA_TILE_DEPTH_LOCAL_READ"), 1u);

    DeviceCapability metalAppleCaps;
    metalAppleCaps.supportsTileLocalRead      = true;
    metalAppleCaps.supportsDepthTileLocalRead = false;
    ShaderVariant mtlPipeline;
    AppendTileLocalReadVariants(metalAppleCaps, layout, mtlPipeline);
    EXPECT_EQ(findVal(mtlPipeline, "AURORA_TILE_LOCAL_READ"), 1u);
    EXPECT_EQ(findVal(mtlPipeline, "AURORA_TILE_DEPTH_LOCAL_READ"), 0u);

    DeviceCapability dx12Caps;
    ShaderVariant    dxPipeline;
    AppendTileLocalReadVariants(dx12Caps, layout, dxPipeline);
    EXPECT_EQ(findVal(dxPipeline, "AURORA_TILE_LOCAL_READ"), 0u);
    EXPECT_EQ(findVal(dxPipeline, "AURORA_TILE_DEPTH_LOCAL_READ"), 0u);
}

TEST(GlobalVariantLayoutTest, ReservedBudgetDoesNotDoubleCountPipelineKeys)
{
    const char *source = R"({
        "reservedBits": 100,
        "variants": [
            { "key": "KEY_A", "type": "uint32", "width": 32, "default": 0 },
            { "key": "KEY_B", "type": "uint32", "width": 32, "default": 0 }
        ]
    })";
    GlobalVariantLayout layout;
    std::string         error;
    EXPECT_TRUE(LoadLayout(source, layout, error)) << error;
    EXPECT_EQ(layout.reservedBits, 100u);
    EXPECT_EQ(layout.schema.totalBits, 64u);
}
