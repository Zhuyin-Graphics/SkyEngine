//
// Created on 2026/12/24.
//

#include <aurora/shader/ShaderDistribution.h>

#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/ShaderCacheStore.h>
#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

    namespace aurora = sky::aurora;

    class ScopedTempDir {
    public:
        explicit ScopedTempDir(std::string_view prefix)
        {
            const std::string suffix = sky::Uuid::Create().ToString();
            dirPath                  = std::filesystem::temp_directory_path() / (std::string(prefix) + "_" + suffix);
            std::error_code ec;
            std::filesystem::create_directories(dirPath, ec);
        }

        ~ScopedTempDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(dirPath, ec);
        }

        ScopedTempDir(const ScopedTempDir &)            = delete;
        ScopedTempDir &operator=(const ScopedTempDir &) = delete;

        const std::filesystem::path &Path() const
        {
            return dirPath;
        }

    private:
        std::filesystem::path dirPath;
    };

    bool ManifestEquals(const aurora::ShaderDistributionManifest &lhs, const aurora::ShaderDistributionManifest &rhs)
    {
        return lhs.formatVersion == rhs.formatVersion && lhs.platform == rhs.platform && lhs.targets == rhs.targets &&
               lhs.environments == rhs.environments;
    }

    aurora::ShaderTargetEnvironment MakeCanonicalEnv(aurora::ShaderTarget target, aurora::ShaderPlatform platform)
    {
        aurora::ShaderTargetEnvironment env = aurora::DefaultShaderEnvironment(target, platform);
        std::string                     err;
        EXPECT_TRUE(aurora::NormalizeShaderEnvironment(env, err)) << err;
        return env;
    }

    aurora::ShaderTargetEnvironment MakeSentinelEnv()
    {
        aurora::ShaderTargetEnvironment env = MakeCanonicalEnv(aurora::ShaderTarget::MSL, aurora::ShaderPlatform::MACOS);
        env.profile                         = "sentinel_profile_value";
        env.options                         = {"SENTINEL_OPT=1"};
        env.minimumVersion                  = 99999u;
        env.requiredCapabilities            = 0x123456789ABCDEF0ull;
        return env;
    }

    aurora::ShaderDistributionManifest MakeSentinelManifest()
    {
        aurora::ShaderDistributionManifest manifest;
        manifest.formatVersion       = aurora::SHADER_DISTRIBUTION_FORMAT_VERSION;
        manifest.platform            = aurora::ShaderPlatform::MACOS;
        manifest.targets             = {"msl"};
        manifest.environments["msl"] = MakeSentinelEnv();
        return manifest;
    }

    aurora::ShaderDistributionManifest MakeValidSingleManifest(aurora::ShaderTarget target, aurora::ShaderPlatform platform)
    {
        aurora::ShaderDistributionManifest manifest;
        manifest.formatVersion             = aurora::SHADER_DISTRIBUTION_FORMAT_VERSION;
        manifest.platform                  = platform;
        const std::string targetName       = aurora::ShaderTargetDirName(static_cast<uint32_t>(target));
        manifest.targets                   = {targetName};
        manifest.environments[targetName]  = MakeCanonicalEnv(target, platform);
        return manifest;
    }

    std::string StringifyJson(const rapidjson::Value &val)
    {
        rapidjson::StringBuffer                    buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        val.Accept(writer);
        return std::string(buffer.GetString(), buffer.GetSize());
    }

    bool ParseJsonDoc(std::string_view text, rapidjson::Document &doc)
    {
        doc.Parse(text.data(), text.size());
        return !doc.HasParseError();
    }

    void ExpectReadEnvFailsPreservingOut(const rapidjson::Value &value)
    {
        const auto sentinel = MakeSentinelEnv();
        auto       out      = sentinel;
        EXPECT_FALSE(aurora::ReadShaderEnvironmentJson(value, out));
        EXPECT_EQ(out, sentinel);
    }

    void ExpectParseManifestFailsPreservingOut(std::string_view jsonText)
    {
        const auto  sentinel = MakeSentinelManifest();
        auto        out      = sentinel;
        std::string err;
        EXPECT_FALSE(aurora::ParseShaderDistributionJson(jsonText, out, err));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));
    }

} // namespace

TEST(ShaderDistributionCodecBlindTest, PlatformJsonNamesAndFormatVersion)
{
    EXPECT_EQ(aurora::SHADER_DISTRIBUTION_FORMAT_VERSION, 2u);

    constexpr std::array<aurora::ShaderPlatform, 6> kValidPlatforms = {
        aurora::ShaderPlatform::WINDOWS,
        aurora::ShaderPlatform::MACOS,
        aurora::ShaderPlatform::IOS,
        aurora::ShaderPlatform::ANDROID_OS,
        aurora::ShaderPlatform::LINUX,
        aurora::ShaderPlatform::HARMONYOS,
    };

    std::set<std::string> seenNames;
    for (const auto platform : kValidPlatforms) {
        const char *name = aurora::ShaderPlatformJsonName(platform);
        ASSERT_NE(name, nullptr);
        EXPECT_NE(name[0], '\0');
        EXPECT_TRUE(seenNames.insert(name).second);
    }

    // Invalid/boundary platform values must never collide with any valid platform name.
    const std::array<aurora::ShaderPlatform, 3> kInvalidPlatforms = {
        aurora::ShaderPlatform::UNKNOWN,
        aurora::ShaderPlatform::END,
        static_cast<aurora::ShaderPlatform>(999u),
    };
    for (const auto invalid : kInvalidPlatforms) {
        const char *name = aurora::ShaderPlatformJsonName(invalid);
        if (name != nullptr) {
            EXPECT_EQ(seenNames.count(name), 0u);
        }
    }
}

TEST(ShaderDistributionCodecBlindTest, EnvironmentJsonRoundTripAcrossTargetsAndOptions)
{
    struct TargetPair {
        aurora::ShaderTarget   target;
        aurora::ShaderPlatform platform;
    };
    constexpr std::array<TargetPair, 7> kCases = {{
        {aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::WINDOWS},
        {aurora::ShaderTarget::DXIL, aurora::ShaderPlatform::WINDOWS},
        {aurora::ShaderTarget::MSL, aurora::ShaderPlatform::MACOS},
        {aurora::ShaderTarget::MSL, aurora::ShaderPlatform::IOS},
        {aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::ANDROID_OS},
        {aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::LINUX},
        {aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::HARMONYOS},
    }};

    for (const auto &entry : kCases) {
        aurora::ShaderTargetEnvironment env = MakeCanonicalEnv(entry.target, entry.platform);
        env.options                         = {"ALPHA=1", "BETA=2"};
        std::string normErr;
        ASSERT_TRUE(aurora::NormalizeShaderEnvironment(env, normErr)) << normErr;

        rapidjson::Document doc;
        rapidjson::Value    encoded = aurora::WriteShaderEnvironmentJson(env, doc.GetAllocator());
        ASSERT_TRUE(encoded.IsObject());
        EXPECT_TRUE(encoded.HasMember("target"));
        EXPECT_TRUE(encoded.HasMember("platform"));
        EXPECT_TRUE(encoded.HasMember("codeFormat"));
        EXPECT_TRUE(encoded.HasMember("profile"));
        EXPECT_TRUE(encoded.HasMember("matrixLayout"));
        EXPECT_TRUE(encoded.HasMember("options"));

        aurora::ShaderTargetEnvironment decoded = MakeSentinelEnv();
        ASSERT_TRUE(aurora::ReadShaderEnvironmentJson(encoded, decoded));
        EXPECT_EQ(decoded, env);
    }
}

TEST(ShaderDistributionCodecBlindTest, ReadShaderEnvironmentJsonRejectsInvalidEnumBoundsAndTypes)
{
    // Non-object root values must fail without clobbering out.
    {
        rapidjson::Document doc;
        doc.SetNull();
        ExpectReadEnvFailsPreservingOut(doc);
        doc.SetBool(true);
        ExpectReadEnvFailsPreservingOut(doc);
        doc.SetInt(42);
        ExpectReadEnvFailsPreservingOut(doc);
        doc.SetString("spirv", doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
        doc.SetArray();
        ExpectReadEnvFailsPreservingOut(doc);
    }

    const auto baseEnv = MakeCanonicalEnv(aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::WINDOWS);
    const auto makeBaseDoc = [&]() {
        rapidjson::Document doc;
        rapidjson::Value    val = aurora::WriteShaderEnvironmentJson(baseEnv, doc.GetAllocator());
        static_cast<rapidjson::Value &>(doc).Swap(val);
        return doc;
    };

    const auto testBadUintField = [&](const char *field, const std::vector<uint64_t> &badUints) {
        for (const uint64_t bad : badUints) {
            auto doc = makeBaseDoc();
            doc[field].SetUint64(bad);
            ExpectReadEnvFailsPreservingOut(doc);
        }
        {
            auto doc = makeBaseDoc();
            doc[field].SetInt(-1);
            ExpectReadEnvFailsPreservingOut(doc);
        }
        {
            auto doc = makeBaseDoc();
            doc[field].SetString("bad_type", doc.GetAllocator());
            ExpectReadEnvFailsPreservingOut(doc);
        }
        {
            auto doc = makeBaseDoc();
            doc.RemoveMember(field);
            ExpectReadEnvFailsPreservingOut(doc);
        }
    };

    constexpr uint64_t kMaxU32 = std::numeric_limits<uint32_t>::max();
    constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();

    testBadUintField("target", {
        static_cast<uint64_t>(aurora::ShaderTarget::END),
        static_cast<uint64_t>(aurora::ShaderTarget::END) + 1u,
        256u,
        kMaxU32,
        kMaxU64,
    });
    testBadUintField("platform", {
        static_cast<uint64_t>(aurora::ShaderPlatform::UNKNOWN),
        static_cast<uint64_t>(aurora::ShaderPlatform::END),
        static_cast<uint64_t>(aurora::ShaderPlatform::END) + 1u,
        256u,
        kMaxU32,
        kMaxU64,
    });
    testBadUintField("codeFormat", {
        static_cast<uint64_t>(aurora::ShaderCodeFormat::UNKNOWN),
        static_cast<uint64_t>(aurora::ShaderCodeFormat::END),
        static_cast<uint64_t>(aurora::ShaderCodeFormat::END) + 1u,
        256u,
        kMaxU32,
        kMaxU64,
    });
    testBadUintField("matrixLayout", {
        static_cast<uint64_t>(aurora::ShaderMatrixLayout::END),
        static_cast<uint64_t>(aurora::ShaderMatrixLayout::END) + 1u,
        256u,
        kMaxU32,
        kMaxU64,
    });
}

TEST(ShaderDistributionCodecBlindTest, ReadShaderEnvironmentJsonRejectsBadStringsAndNonCanonical)
{
    const auto baseEnv = MakeCanonicalEnv(aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::WINDOWS);
    const auto makeBaseDoc = [&]() {
        rapidjson::Document doc;
        rapidjson::Value    val = aurora::WriteShaderEnvironmentJson(baseEnv, doc.GetAllocator());
        static_cast<rapidjson::Value &>(doc).Swap(val);
        return doc;
    };

    // Empty profile and embedded NUL in profile.
    {
        auto doc = makeBaseDoc();
        doc["profile"].SetString("", 0u, doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
    }
    {
        auto             doc = makeBaseDoc();
        const std::string withNul("spirv\0_1_3", 10u);
        doc["profile"].SetString(withNul.data(), static_cast<rapidjson::SizeType>(withNul.size()), doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
    }
    {
        auto doc = makeBaseDoc();
        doc["profile"].SetUint(1u);
        ExpectReadEnvFailsPreservingOut(doc);
    }

    // Empty option, embedded NUL in option, non-string option, and non-array options.
    {
        auto doc = makeBaseDoc();
        doc["options"].SetArray();
        doc["options"].PushBack(rapidjson::Value("", 0u, doc.GetAllocator()), doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
    }
    {
        auto              doc = makeBaseDoc();
        const std::string optWithNul("FOO\0BAR", 7u);
        doc["options"].SetArray();
        doc["options"].PushBack(
            rapidjson::Value(optWithNul.data(), static_cast<rapidjson::SizeType>(optWithNul.size()), doc.GetAllocator()),
            doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
    }
    {
        auto doc = makeBaseDoc();
        doc["options"].SetArray();
        doc["options"].PushBack(123, doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
    }
    {
        auto doc = makeBaseDoc();
        doc["options"].SetString("A=1", doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
    }

    // Non-canonical: incompatible target vs codeFormat.
    {
        auto doc = makeBaseDoc();
        doc["codeFormat"].SetUint(static_cast<uint32_t>(aurora::ShaderCodeFormat::DXIL));
        ExpectReadEnvFailsPreservingOut(doc);
    }

    // Non-canonical: unsorted or duplicate options.
    {
        auto doc = makeBaseDoc();
        doc["options"].SetArray();
        doc["options"].PushBack(rapidjson::Value("Z_OPT=1", doc.GetAllocator()), doc.GetAllocator());
        doc["options"].PushBack(rapidjson::Value("A_OPT=1", doc.GetAllocator()), doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
    }
    {
        auto doc = makeBaseDoc();
        doc["options"].SetArray();
        doc["options"].PushBack(rapidjson::Value("DUP=1", doc.GetAllocator()), doc.GetAllocator());
        doc["options"].PushBack(rapidjson::Value("DUP=1", doc.GetAllocator()), doc.GetAllocator());
        ExpectReadEnvFailsPreservingOut(doc);
    }

    // Non-canonical: zero minimumVersion when canonical baseline is non-zero.
    if (baseEnv.minimumVersion != 0u) {
        auto doc = makeBaseDoc();
        doc["minimumVersion"].SetUint(0u);
        ExpectReadEnvFailsPreservingOut(doc);
    }
}

TEST(ShaderDistributionCodecBlindTest, DistributionJsonRoundTripAndDeterminism)
{
    // Multi-target Windows manifest.
    aurora::ShaderDistributionManifest manifest;
    manifest.formatVersion        = aurora::SHADER_DISTRIBUTION_FORMAT_VERSION;
    manifest.platform             = aurora::ShaderPlatform::WINDOWS;
    const std::string spirvKey    = aurora::ShaderTargetDirName(static_cast<uint32_t>(aurora::ShaderTarget::SPIRV));
    const std::string dxilKey     = aurora::ShaderTargetDirName(static_cast<uint32_t>(aurora::ShaderTarget::DXIL));
    manifest.targets              = {spirvKey, dxilKey};
    manifest.environments[spirvKey] = MakeCanonicalEnv(aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::WINDOWS);
    manifest.environments[dxilKey]  = MakeCanonicalEnv(aurora::ShaderTarget::DXIL, aurora::ShaderPlatform::WINDOWS);

    const std::string json1 = aurora::SerializeShaderDistributionJson(manifest);
    const std::string json2 = aurora::SerializeShaderDistributionJson(manifest);
    EXPECT_FALSE(json1.empty());
    EXPECT_EQ(json1, json2);

    rapidjson::Document doc;
    ASSERT_TRUE(ParseJsonDoc(json1, doc));
    ASSERT_TRUE(doc.IsObject());
    ASSERT_TRUE(doc.HasMember("formatVersion"));
    ASSERT_TRUE(doc.HasMember("platform"));
    ASSERT_TRUE(doc.HasMember("targets"));
    ASSERT_TRUE(doc.HasMember("environments"));
    EXPECT_EQ(doc["formatVersion"].GetUint(), aurora::SHADER_DISTRIBUTION_FORMAT_VERSION);
    EXPECT_STREQ(doc["platform"].GetString(), aurora::ShaderPlatformJsonName(aurora::ShaderPlatform::WINDOWS));

    aurora::ShaderDistributionManifest parsed = MakeSentinelManifest();
    std::string                        err    = "prior_error";
    ASSERT_TRUE(aurora::ParseShaderDistributionJson(json1, parsed, err)) << err;
    EXPECT_TRUE(ManifestEquals(parsed, manifest));

    // Single-target manifests across remaining platforms.
    const std::array<std::pair<aurora::ShaderTarget, aurora::ShaderPlatform>, 5> kSingleCases = {{
        {aurora::ShaderTarget::MSL, aurora::ShaderPlatform::MACOS},
        {aurora::ShaderTarget::MSL, aurora::ShaderPlatform::IOS},
        {aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::ANDROID_OS},
        {aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::LINUX},
        {aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::HARMONYOS},
    }};
    for (const auto &[target, platform] : kSingleCases) {
        const auto        expected = MakeValidSingleManifest(target, platform);
        const std::string encoded  = aurora::SerializeShaderDistributionJson(expected);
        auto              decoded  = MakeSentinelManifest();
        std::string       parseErr;
        ASSERT_TRUE(aurora::ParseShaderDistributionJson(encoded, decoded, parseErr)) << parseErr;
        EXPECT_TRUE(ManifestEquals(decoded, expected));
    }
}

TEST(ShaderDistributionCodecBlindTest, ParseShaderDistributionJsonRejectsMalformedInputsWithoutClobbering)
{
    // Syntax and root type errors.
    ExpectParseManifestFailsPreservingOut("");
    ExpectParseManifestFailsPreservingOut("{");
    ExpectParseManifestFailsPreservingOut("[]");
    ExpectParseManifestFailsPreservingOut("null");
    ExpectParseManifestFailsPreservingOut("42");

    const auto        baseManifest = MakeValidSingleManifest(aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::WINDOWS);
    const std::string baseJson     = aurora::SerializeShaderDistributionJson(baseManifest);
    const std::string spirvKey     = aurora::ShaderTargetDirName(static_cast<uint32_t>(aurora::ShaderTarget::SPIRV));
    const std::string dxilKey      = aurora::ShaderTargetDirName(static_cast<uint32_t>(aurora::ShaderTarget::DXIL));

    const auto mutateAndExpectFail = [&](auto &&mutator) {
        rapidjson::Document doc;
        ASSERT_TRUE(ParseJsonDoc(baseJson, doc));
        mutator(doc);
        ExpectParseManifestFailsPreservingOut(StringifyJson(doc));
    };

    // Wrong or missing formatVersion.
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["formatVersion"].SetUint(0u); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["formatVersion"].SetUint(1u); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["formatVersion"].SetUint(3u); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["formatVersion"].SetString("2", doc.GetAllocator()); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc.RemoveMember("formatVersion"); });

    // Invalid platform string or type.
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["platform"].SetString("", doc.GetAllocator()); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["platform"].SetString("unknown", doc.GetAllocator()); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["platform"].SetString("invalid_platform", doc.GetAllocator()); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["platform"].SetUint(1u); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc.RemoveMember("platform"); });

    // Empty targets, duplicate targets, unknown target, wrong targets type.
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["targets"].SetArray(); });
    mutateAndExpectFail([&](rapidjson::Document &doc) {
        doc["targets"].PushBack(rapidjson::Value(spirvKey.c_str(), doc.GetAllocator()), doc.GetAllocator());
    });
    mutateAndExpectFail([](rapidjson::Document &doc) {
        doc["targets"].SetArray();
        doc["targets"].PushBack(rapidjson::Value("bogus_target", doc.GetAllocator()), doc.GetAllocator());
    });
    mutateAndExpectFail([](rapidjson::Document &doc) {
        doc["targets"].SetArray();
        doc["targets"].PushBack(0, doc.GetAllocator());
    });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["targets"].SetObject(); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc.RemoveMember("targets"); });

    // Missing environments entry for a declared target.
    mutateAndExpectFail([&](rapidjson::Document &doc) {
        doc["targets"].PushBack(rapidjson::Value(dxilKey.c_str(), doc.GetAllocator()), doc.GetAllocator());
    });
    mutateAndExpectFail([&](rapidjson::Document &doc) { doc["environments"].RemoveMember(spirvKey.c_str()); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc.RemoveMember("environments"); });
    mutateAndExpectFail([](rapidjson::Document &doc) { doc["environments"].SetArray(); });

    // Extra unreferenced key in environments.
    mutateAndExpectFail([&](rapidjson::Document &doc) {
        const auto       dxilEnv = MakeCanonicalEnv(aurora::ShaderTarget::DXIL, aurora::ShaderPlatform::WINDOWS);
        rapidjson::Value val     = aurora::WriteShaderEnvironmentJson(dxilEnv, doc.GetAllocator());
        doc["environments"].AddMember(rapidjson::Value(dxilKey.c_str(), doc.GetAllocator()), val, doc.GetAllocator());
    });

    // Manifest platform string disagrees with environment platform.
    mutateAndExpectFail([](rapidjson::Document &doc) {
        const char *linuxName = aurora::ShaderPlatformJsonName(aurora::ShaderPlatform::LINUX);
        doc["platform"].SetString(linuxName, doc.GetAllocator());
    });

    // Target key disagrees with env.target (spirv key mapped to valid DXIL env).
    mutateAndExpectFail([&](rapidjson::Document &doc) {
        const auto       dxilEnv = MakeCanonicalEnv(aurora::ShaderTarget::DXIL, aurora::ShaderPlatform::WINDOWS);
        rapidjson::Value val     = aurora::WriteShaderEnvironmentJson(dxilEnv, doc.GetAllocator());
        doc["environments"][spirvKey.c_str()] = val;
    });

    // Embedded NUL inside profile transmitted via JSON \u0000 escape.
    mutateAndExpectFail([&](rapidjson::Document &doc) {
        const std::string withNul("spirv\0_1_3", 10u);
        doc["environments"][spirvKey.c_str()]["profile"].SetString(
            withNul.data(), static_cast<rapidjson::SizeType>(withNul.size()), doc.GetAllocator());
    });
}

TEST(ShaderDistributionCodecBlindTest, LoadAndValidateShaderDistributionIndicesAndExpectedPlatform)
{
    ScopedTempDir tempDir("sky_shader_dist_blind");
    auto          fs = sky::NativeFileSystem::Create(sky::FilePath(tempDir.Path()));
    ASSERT_NE(fs, nullptr);

    const auto sentinel = MakeSentinelManifest();

    // Missing distribution.json fails cleanly without clobbering out.
    {
        auto        out = sentinel;
        std::string err;
        EXPECT_FALSE(aurora::LoadShaderDistribution(*fs, out, err));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));

        err.clear();
        EXPECT_FALSE(aurora::ValidateShaderDistribution(*fs, out, err, false, aurora::ShaderPlatform::UNKNOWN));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));
    }

    // Corrupt distribution.json fails cleanly without clobbering out.
    {
        const std::string          broken = "{not valid json";
        const std::vector<uint8_t> bytes(broken.begin(), broken.end());
        ASSERT_TRUE(aurora::WriteFileAtomic(*fs, "distribution.json", bytes));

        auto        out = sentinel;
        std::string err;
        EXPECT_FALSE(aurora::LoadShaderDistribution(*fs, out, err));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));
    }

    // Write valid multi-target distribution.json without index.bin files.
    aurora::ShaderDistributionManifest manifest;
    manifest.formatVersion          = aurora::SHADER_DISTRIBUTION_FORMAT_VERSION;
    manifest.platform               = aurora::ShaderPlatform::WINDOWS;
    const std::string spirvKey      = aurora::ShaderTargetDirName(static_cast<uint32_t>(aurora::ShaderTarget::SPIRV));
    const std::string dxilKey       = aurora::ShaderTargetDirName(static_cast<uint32_t>(aurora::ShaderTarget::DXIL));
    manifest.targets                = {spirvKey, dxilKey};
    manifest.environments[spirvKey] = MakeCanonicalEnv(aurora::ShaderTarget::SPIRV, aurora::ShaderPlatform::WINDOWS);
    manifest.environments[dxilKey]  = MakeCanonicalEnv(aurora::ShaderTarget::DXIL, aurora::ShaderPlatform::WINDOWS);

    const std::string          jsonText = aurora::SerializeShaderDistributionJson(manifest);
    const std::vector<uint8_t> jsonBytes(jsonText.begin(), jsonText.end());
    ASSERT_TRUE(aurora::WriteFileAtomic(*fs, "distribution.json", jsonBytes));

    // LoadShaderDistribution succeeds.
    {
        auto        out = sentinel;
        std::string err;
        ASSERT_TRUE(aurora::LoadShaderDistribution(*fs, out, err)) << err;
        EXPECT_TRUE(ManifestEquals(out, manifest));
    }

    // ValidateShaderDistribution with requireIndices = false honors expectedPlatform.
    {
        auto        out = sentinel;
        std::string err;
        ASSERT_TRUE(aurora::ValidateShaderDistribution(*fs, out, err, false, aurora::ShaderPlatform::UNKNOWN)) << err;
        EXPECT_TRUE(ManifestEquals(out, manifest));

        out = sentinel;
        err.clear();
        ASSERT_TRUE(aurora::ValidateShaderDistribution(*fs, out, err, false, aurora::ShaderPlatform::WINDOWS)) << err;
        EXPECT_TRUE(ManifestEquals(out, manifest));

        out = sentinel;
        err.clear();
        EXPECT_FALSE(aurora::ValidateShaderDistribution(*fs, out, err, false, aurora::ShaderPlatform::LINUX));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));
    }

    // ValidateShaderDistribution with requireIndices = true fails when any target index.bin is missing or corrupt.
    {
        auto        out = sentinel;
        std::string err;
        EXPECT_FALSE(aurora::ValidateShaderDistribution(*fs, out, err, true, aurora::ShaderPlatform::WINDOWS));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));

        // Only spirv/index.bin exists; dxil/index.bin is still missing.
        ASSERT_TRUE(aurora::SaveIndex(*fs, spirvKey, aurora::ShaderCacheIndex{}));
        out = sentinel;
        err.clear();
        EXPECT_FALSE(aurora::ValidateShaderDistribution(*fs, out, err, true, aurora::ShaderPlatform::WINDOWS));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));

        // Corrupt dxil/index.bin fails validation.
        fs->MakeDir(sky::FilePath(dxilKey));
        const std::vector<uint8_t> corruptIdx = {0xDEu, 0xADu, 0xBEu, 0xEFu};
        ASSERT_TRUE(aurora::WriteFileAtomic(*fs, dxilKey + "/index.bin", corruptIdx));
        out = sentinel;
        err.clear();
        EXPECT_FALSE(aurora::ValidateShaderDistribution(*fs, out, err, true, aurora::ShaderPlatform::WINDOWS));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));

        // Valid dxil/index.bin makes full validation pass, while expectedPlatform mismatch still fails.
        ASSERT_TRUE(aurora::SaveIndex(*fs, dxilKey, aurora::ShaderCacheIndex{}));
        out = sentinel;
        err.clear();
        ASSERT_TRUE(aurora::ValidateShaderDistribution(*fs, out, err, true, aurora::ShaderPlatform::WINDOWS)) << err;
        EXPECT_TRUE(ManifestEquals(out, manifest));

        out = sentinel;
        err.clear();
        EXPECT_FALSE(aurora::ValidateShaderDistribution(*fs, out, err, true, aurora::ShaderPlatform::MACOS));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(ManifestEquals(out, sentinel));
    }
}
