//
// Stage 3 CookConfig (cook_targets.jsonc) and reflection-driven CookSettingsCodec tests.
//

#include <gtest/gtest.h>

#include <core/file/FileSystem.h>
#include <core/type/TypeInfoObj.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookSettingsCodec.h>
#include <framework/serialization/SerializationContext.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace sky;

namespace {

    enum class CodecTestMode : uint8_t {
        FAST = 0,
        BALANCED,
        HIGH,
        END
    };

    struct CodecTestSettings {
        CodecTestMode mode    = CodecTestMode::BALANCED;
        uint32_t      maxSize = 1024;
        float         ratio   = 0.5f;
        bool          mips    = true;
        std::string   tag     = "default";
        Uuid          matId;
    };

    class CookSettingsCodecTest : public ::testing::Test {
    public:
        static void SetUpTestSuite()
        {
            auto *ctx = SerializationContext::Get();
            ctx->Register<CodecTestMode>("CodecTestMode")
                .Enum(CodecTestMode::FAST, "FAST")
                .Enum(CodecTestMode::BALANCED, "BALANCED")
                .Enum(CodecTestMode::HIGH, "HIGH");

            ctx->Register<CodecTestSettings>("CodecTestSettings")
                .Member<&CodecTestSettings::mode>("mode")
                .Member<&CodecTestSettings::maxSize>("maxSize")
                .Member<&CodecTestSettings::ratio>("ratio")
                .Member<&CodecTestSettings::mips>("mips")
                .Member<&CodecTestSettings::tag>("tag")
                .Member<&CodecTestSettings::matId>("matId");
        }
    };

    class CodecTestBuilder final : public AssetBuilder {
    public:
        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> exts{".ctest"};
            return exts;
        }
        std::string_view GetSettingsDomain() const override
        {
            return "ctest";
        }
        const TypeInfoRT *GetSettingsType() const override
        {
            return TypeInfoObj<CodecTestSettings>::Get()->RtInfo();
        }
        Any MakeDefaultSettings() const override
        {
            return Any(CodecTestSettings{});
        }
        bool ValidateSettings(const Any &settings, std::string &error) const override
        {
            const auto *s = settings.GetAsConst<CodecTestSettings>();
            if (s == nullptr) {
                error = "Invalid settings type";
                return false;
            }
            if (static_cast<uint8_t>(s->mode) >= static_cast<uint8_t>(CodecTestMode::END)) {
                error = "CodecTestMode out of range";
                return false;
            }
            if (!std::isfinite(s->ratio) || s->ratio <= 0.0f || s->ratio >= 1.0f) {
                error = "ratio must be in (0, 1)";
                return false;
            }
            return true;
        }
    };

} // namespace

TEST(CookConfigTest, ParseExtendsAbstractShaderAndResolution)
{
    CookConfig  config;
    std::string err;

    const std::string json = R"({
        // JSONC comments are supported
        "targets": {
            "base": {
                "abstract": true,
                "shader": { "targets": ["SPIRV"], "spirv": "1.3" },
                "image": { "encode": "NONE", "maxSize": 2048, "generateMip": true },
                "mesh": { "optimize": true, "lodLevels": 2 }
            },
            "pc_base": {
                "abstract": true,
                "extends": "base",
                "image": { "encode": "BC7" }
            },
            "windows": {
                "extends": "pc_base",
                "shader": { "targets": ["SPIRV", "DXIL"] }
            },
            "android": {
                "extends": "base",
                "image": { "encode": "ASTC", "block": 4, "maxSize": 1024 }
            }
        }
    })";

    ASSERT_TRUE(config.Parse(json, &err)) << err;
    EXPECT_FALSE(config.IsConcreteTarget("base"));
    EXPECT_FALSE(config.IsConcreteTarget("pc_base"));
    EXPECT_TRUE(config.IsConcreteTarget("windows"));
    EXPECT_TRUE(config.IsConcreteTarget("WINDOWS"));
    EXPECT_TRUE(config.IsConcreteTarget("android"));
    EXPECT_EQ(config.ResolveCanonicalTarget("ANDROID"), "android");
    EXPECT_EQ(config.GetConcreteTargets(), (std::vector<std::string>{"android", "windows"}));

    // Shader config inherits spirv from base while overriding targets.
    const auto winShader = config.ResolveShaderConfig("windows");
    EXPECT_EQ(winShader.targets, (std::vector<std::string>{"SPIRV", "DXIL"}));
    EXPECT_EQ(winShader.spirv, "1.3");

    // Domain JSON merges root->leaf.
    std::string winImg;
    ASSERT_TRUE(config.ResolveMergedDomainJson("windows", "image", winImg, &err)) << err;
    EXPECT_NE(winImg.find("\"BC7\""), std::string::npos);
    EXPECT_NE(winImg.find("2048"), std::string::npos);

    std::string andImg;
    ASSERT_TRUE(config.ResolveMergedDomainJson("android", "image", andImg, &err)) << err;
    EXPECT_NE(andImg.find("\"ASTC\""), std::string::npos);
    EXPECT_NE(andImg.find("1024"), std::string::npos);

    // Target resolution order: asset override -> active platform -> all concrete targets.
    EXPECT_EQ(config.GetTargets("", ""), (std::vector<std::string>{"android", "windows"}));
    config.SetActivePlatform("windows");
    EXPECT_EQ(config.ResolveTarget(""), "windows");
    EXPECT_EQ(config.ResolveTarget(R"({"targets":["android"]})"), "android");
    EXPECT_EQ(config.GetTargets("", "ANDROID"), (std::vector<std::string>{"android"}));
}

TEST(CookConfigTest, RejectsUnknownTopLevelKeysCyclesAndPreservesPreviousState)
{
    CookConfig  config;
    std::string err;
    ASSERT_TRUE(config.Parse(R"({"targets":{"windows":{"image":{"encode":"BC7"}}}})", &err)) << err;

    // Unknown top-level keys (such as legacy bundles/presets) fail closed.
    EXPECT_FALSE(config.Parse(R"({"bundles":["common"],"targets":{"windows":{}}})", &err));
    EXPECT_EQ(config.GetConcreteTargets(), (std::vector<std::string>{"windows"}));

    // Cyclic extends fails transactionally.
    EXPECT_FALSE(config.Parse(R"({"targets":{"a":{"extends":"b"},"b":{"extends":"a"}}})", &err));
    EXPECT_EQ(config.GetConcreteTargets(), (std::vector<std::string>{"windows"}));

    // Unknown extends target fails transactionally.
    EXPECT_FALSE(config.Parse(R"({"targets":{"a":{"extends":"missing"}}})", &err));
    EXPECT_EQ(config.GetConcreteTargets(), (std::vector<std::string>{"windows"}));

    // Unknown shader sub-key fails transactionally.
    EXPECT_FALSE(config.Parse(R"({"targets":{"windows":{"shader":{"targets":["SPIRV"],"extra":1}}}})", &err));
    EXPECT_EQ(config.GetConcreteTargets(), (std::vector<std::string>{"windows"}));
}

TEST(CookConfigTest, LayeredEngineAndProjectDeepMerge)
{
    std::error_code ec;
    const auto      root = std::filesystem::temp_directory_path(ec) / ("sky-cookcfg-layered-" + Uuid::Create().ToString());
    ASSERT_FALSE(ec);
    std::filesystem::create_directories(root / "engine" / "configs", ec);
    std::filesystem::create_directories(root / "project" / "configs", ec);

    std::ofstream(root / "engine" / "configs" / "cook_targets.jsonc") << R"({
      "targets": {
        "base": { "abstract": true, "image": { "encode": "NONE", "maxSize": 2048, "srgb": true } },
        "windows": { "extends": "base", "image": { "encode": "BC7" } },
        "android": { "extends": "base", "image": { "encode": "ASTC", "block": 4, "maxSize": 1024 } }
      }
    })";
    std::ofstream(root / "project" / "configs" / "cook_targets.jsonc") << R"({
      "targets": {
        "windows": { "image": { "maxSize": 4096 } },
        "android_hd": { "extends": "android", "image": { "maxSize": 2048 } }
      }
    })";

    NativeFileSystemPtr engineCfg  = new NativeFileSystem(FilePath(root / "engine" / "configs"));
    NativeFileSystemPtr projectCfg = new NativeFileSystem(FilePath(root / "project" / "configs"));

    CookConfig  cfg;
    std::string err;
    ASSERT_TRUE(cfg.LoadLayered(engineCfg, projectCfg, &err)) << err;
    EXPECT_EQ(cfg.GetConcreteTargets(), (std::vector<std::string>{"android", "android_hd", "windows"}));

    std::string winImg;
    ASSERT_TRUE(cfg.ResolveMergedDomainJson("windows", "image", winImg, &err)) << err;
    EXPECT_NE(winImg.find("\"BC7\""), std::string::npos);
    EXPECT_NE(winImg.find("4096"), std::string::npos);
    EXPECT_NE(winImg.find("true"), std::string::npos);

    std::string hdImg;
    ASSERT_TRUE(cfg.ResolveMergedDomainJson("android_hd", "image", hdImg, &err)) << err;
    EXPECT_NE(hdImg.find("\"ASTC\""), std::string::npos);
    EXPECT_NE(hdImg.find("2048"), std::string::npos);

    std::filesystem::remove_all(root, ec);
}

TEST(CookConfigTest, AssetTargetSettingsOverride)
{
    CookConfig config;
    ASSERT_TRUE(config.Parse(R"({"targets":{"windows":{},"android":{}}})"));

    const std::string cook = R"({
        "targets": ["windows", "android"],
        "settings": {
            "android": { "encode": "ASTC", "block": 4, "maxSize": 512, "generateMip": false, "extra": { "nested": 1 } },
            "windows": { "quality": "SLOW" }
        }
    })";

    const auto targets = config.GetTargets(cook);
    ASSERT_EQ(targets.size(), 2u);

    const auto mobile = config.GetTargetSettings(cook, "android");
    EXPECT_EQ(mobile.at("encode"), "ASTC");
    EXPECT_EQ(mobile.at("block"), "4");
    EXPECT_EQ(mobile.at("maxSize"), "512");
    EXPECT_EQ(mobile.at("generateMip"), "false");
    EXPECT_EQ(mobile.count("extra"), 0u);

    const auto pc = config.GetTargetSettings(cook, "windows");
    EXPECT_EQ(pc.at("quality"), "SLOW");
    EXPECT_TRUE(config.GetTargetSettings(cook, "unknown").empty());
    EXPECT_TRUE(config.GetTargetSettings("", "android").empty());
}

TEST_F(CookSettingsCodecTest, StrictValidationCanonicalBytesAndDiff)
{
    const TypeInfoRT *rtType   = TypeInfoObj<CodecTestSettings>::Get()->RtInfo();
    ASSERT_NE(rtType, nullptr);
    const TypeNode   *typeNode = GetTypeNode(rtType->registeredId);
    ASSERT_NE(typeNode, nullptr);

    const Uuid        mat = Uuid::Create();
    Any               a(CodecTestSettings{});
    std::string       err;
    const std::string validJson = R"({"mode":"HIGH","maxSize":2048,"ratio":0.25,"mips":false,"tag":"hero","matId":")" + mat.ToString() + R"("})";
    ASSERT_TRUE(cook_settings::ApplyJsonObject(typeNode, validJson, a, false, err)) << err;
    const auto *sa = a.GetAsConst<CodecTestSettings>();
    ASSERT_NE(sa, nullptr);
    EXPECT_EQ(sa->mode, CodecTestMode::HIGH);
    EXPECT_EQ(sa->maxSize, 2048u);
    EXPECT_FLOAT_EQ(sa->ratio, 0.25f);
    EXPECT_FALSE(sa->mips);
    EXPECT_EQ(sa->tag, "hero");
    EXPECT_EQ(sa->matId, mat);

    // Unknown key, bad enum name, END sentinel, and wrong scalar type must fail closed.
    Any probe(CodecTestSettings{});
    EXPECT_FALSE(cook_settings::ApplyJsonObject(typeNode, R"({"meshlets":true})", probe, false, err));
    EXPECT_FALSE(cook_settings::ApplyJsonObject(typeNode, R"({"mode":"BOGUS"})", probe, false, err));
    EXPECT_FALSE(cook_settings::ApplyJsonObject(typeNode, R"({"mode":"END"})", probe, false, err));
    EXPECT_FALSE(cook_settings::ApplyJsonObject(typeNode, R"({"maxSize":"2048"})", probe, false, err));
    EXPECT_TRUE(cook_settings::ApplyJsonObject(typeNode, R"({"maxSize":"2048"})", probe, true, err));

    // Canonical bytes normalize -0.0f to +0.0f and are order-independent.
    CodecTestSettings s1;
    s1.ratio = 0.0f;
    CodecTestSettings s2;
    s2.ratio = -0.0f;
    std::vector<uint8_t> b1;
    std::vector<uint8_t> b2;
    ASSERT_TRUE(cook_settings::SerializeCanonicalBytes(typeNode, Any(s1), b1));
    ASSERT_TRUE(cook_settings::SerializeCanonicalBytes(typeNode, Any(s2), b2));
    EXPECT_EQ(b1, b2);

    // ValidateDomains enforces registered builder schemas across concrete targets.
    std::vector<std::unique_ptr<AssetBuilder>> builders;
    builders.emplace_back(std::make_unique<CodecTestBuilder>());

    CookConfig goodCfg;
    ASSERT_TRUE(goodCfg.Parse(R"({"targets":{"windows":{"ctest":{"mode":"FAST","ratio":0.4}}}})", &err)) << err;
    EXPECT_TRUE(goodCfg.ValidateDomains(builders, err)) << err;

    CookConfig badUnknown;
    ASSERT_TRUE(badUnknown.Parse(R"({"targets":{"windows":{"ctest":{"unknownField":1}}}})", &err)) << err;
    EXPECT_FALSE(badUnknown.ValidateDomains(builders, err));

    CookConfig badRange;
    ASSERT_TRUE(badRange.Parse(R"({"targets":{"windows":{"ctest":{"ratio":1.5}}}})", &err)) << err;
    EXPECT_FALSE(badRange.ValidateDomains(builders, err));

    // DiffSettings returns only fields differing from baseline.
    const auto baseline = builders[0]->MakeBaselineSettings(goodCfg, "windows");
    auto       edited   = *baseline.GetAsConst<CodecTestSettings>();
    edited.maxSize      = 512;
    edited.mips         = false;
    const auto diff     = builders[0]->DiffSettings(goodCfg, "windows", Any(edited));
    EXPECT_EQ(diff.size(), 2u);
    EXPECT_EQ(diff.at("maxSize"), "512");
    EXPECT_EQ(diff.at("mips"), "false");
}
