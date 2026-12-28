//
// Canonical shader distribution.json v2 manifest and ShaderTargetEnvironment JSON codec.
//

#include <aurora/shader/ShaderDistribution.h>

#include <aurora/shader/ShaderCacheStore.h>

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <unordered_set>

namespace sky::aurora {

    namespace {
        rapidjson::Value MakeJsonString(std::string_view text, rapidjson::Document::AllocatorType &allocator)
        {
            return rapidjson::Value(text.data(), static_cast<rapidjson::SizeType>(text.size()), allocator);
        }

        bool HasEmbeddedNul(std::string_view text) noexcept
        {
            return text.find('\0') != std::string_view::npos;
        }
    } // namespace

    const char *ShaderPlatformJsonName(ShaderPlatform platform)
    {
        switch (platform) {
        case ShaderPlatform::WINDOWS: return "windows";
        case ShaderPlatform::MACOS: return "macos";
        case ShaderPlatform::IOS: return "ios";
        case ShaderPlatform::ANDROID_OS: return "android";
        case ShaderPlatform::LINUX: return "linux";
        case ShaderPlatform::HARMONYOS: return "harmonyos";
        case ShaderPlatform::UNKNOWN:
        case ShaderPlatform::END:
        default: return "unknown";
        }
    }

    bool ReadShaderEnvironmentJson(const rapidjson::Value &value, ShaderTargetEnvironment &out)
    {
        if (!value.IsObject()) {
            return false;
        }
        for (const char *key : {"target", "platform", "codeFormat", "minimumVersion", "matrixLayout"}) {
            if (!value.HasMember(key) || !value[key].IsUint()) {
                return false;
            }
        }
        if (!value.HasMember("profile") || !value["profile"].IsString() || !value.HasMember("requiredCapabilities") ||
            !value["requiredCapabilities"].IsUint64() || !value.HasMember("options") || !value["options"].IsArray()) {
            return false;
        }

        const uint32_t rawTarget       = value["target"].GetUint();
        const uint32_t rawPlatform     = value["platform"].GetUint();
        const uint32_t rawCodeFormat   = value["codeFormat"].GetUint();
        const uint32_t rawMatrixLayout = value["matrixLayout"].GetUint();
        if (rawTarget >= static_cast<uint32_t>(ShaderTarget::END) || rawPlatform <= static_cast<uint32_t>(ShaderPlatform::UNKNOWN) ||
            rawPlatform >= static_cast<uint32_t>(ShaderPlatform::END) || rawCodeFormat <= static_cast<uint32_t>(ShaderCodeFormat::UNKNOWN) ||
            rawCodeFormat >= static_cast<uint32_t>(ShaderCodeFormat::END) || rawMatrixLayout >= static_cast<uint32_t>(ShaderMatrixLayout::END)) {
            return false;
        }

        ShaderTargetEnvironment parsed;
        parsed.target     = static_cast<ShaderTarget>(rawTarget);
        parsed.platform   = static_cast<ShaderPlatform>(rawPlatform);
        parsed.codeFormat = static_cast<ShaderCodeFormat>(rawCodeFormat);
        parsed.profile.assign(value["profile"].GetString(), value["profile"].GetStringLength());
        parsed.minimumVersion       = value["minimumVersion"].GetUint();
        parsed.requiredCapabilities = value["requiredCapabilities"].GetUint64();
        parsed.matrixLayout         = static_cast<ShaderMatrixLayout>(rawMatrixLayout);
        if (parsed.profile.empty() || HasEmbeddedNul(parsed.profile)) {
            return false;
        }
        for (const auto &option : value["options"].GetArray()) {
            if (!option.IsString()) {
                return false;
            }
            std::string text(option.GetString(), option.GetStringLength());
            if (text.empty() || HasEmbeddedNul(text)) {
                return false;
            }
            parsed.options.push_back(std::move(text));
        }
        auto        canonical = parsed;
        std::string normError;
        if (!NormalizeShaderEnvironment(canonical, normError) || canonical != parsed) {
            return false;
        }
        out = std::move(parsed);
        return true;
    }

    rapidjson::Value WriteShaderEnvironmentJson(const ShaderTargetEnvironment &environment, rapidjson::Document::AllocatorType &allocator)
    {
        rapidjson::Value value(rapidjson::kObjectType);
        value.AddMember("target", static_cast<uint32_t>(environment.target), allocator);
        value.AddMember("platform", static_cast<uint32_t>(environment.platform), allocator);
        value.AddMember("codeFormat", static_cast<uint32_t>(environment.codeFormat), allocator);
        value.AddMember("profile", MakeJsonString(environment.profile, allocator), allocator);
        value.AddMember("minimumVersion", environment.minimumVersion, allocator);
        value.AddMember("requiredCapabilities", environment.requiredCapabilities, allocator);
        value.AddMember("matrixLayout", static_cast<uint32_t>(environment.matrixLayout), allocator);
        rapidjson::Value options(rapidjson::kArrayType);
        for (const auto &option : environment.options) {
            options.PushBack(MakeJsonString(option, allocator), allocator);
        }
        value.AddMember("options", options, allocator);
        return value;
    }

    bool ParseShaderDistributionJson(std::string_view jsonText, ShaderDistributionManifest &out, std::string &error)
    {
        error.clear();
        rapidjson::Document doc;
        doc.Parse(jsonText.data(), jsonText.size());
        if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("formatVersion") || !doc["formatVersion"].IsUint() ||
            doc["formatVersion"].GetUint() != SHADER_DISTRIBUTION_FORMAT_VERSION || !doc.HasMember("platform") || !doc["platform"].IsString() ||
            !doc.HasMember("targets") || !doc["targets"].IsArray() || !doc.HasMember("environments") || !doc["environments"].IsObject()) {
            error = "Shader product distribution protocol is incompatible; recook products";
            return false;
        }

        const std::string_view platformStr(doc["platform"].GetString(), doc["platform"].GetStringLength());
        if (platformStr.empty() || HasEmbeddedNul(platformStr)) {
            error = "Shader product distribution platform is invalid";
            return false;
        }

        const auto &targetsArr = doc["targets"].GetArray();
        const auto &envObj     = doc["environments"];
        if (targetsArr.Empty()) {
            error = "Shader product distribution declares no targets";
            return false;
        }

        ShaderDistributionManifest      parsed;
        std::unordered_set<std::string> seenTargets;
        parsed.targets.reserve(targetsArr.Size());

        for (const auto &entry : targetsArr) {
            if (!entry.IsString()) {
                error = "Shader product distribution target entry must be a string";
                return false;
            }
            const std::string targetName(entry.GetString(), entry.GetStringLength());
            if (targetName.empty() || HasEmbeddedNul(targetName) || !seenTargets.insert(targetName).second) {
                error = "Shader product distribution has invalid or repeated target: " + targetName;
                return false;
            }
            const auto envIt = envObj.FindMember(rapidjson::Value(targetName.c_str(), static_cast<rapidjson::SizeType>(targetName.size())));
            if (envIt == envObj.MemberEnd()) {
                error = "Shader product distribution is missing environment for target: " + targetName;
                return false;
            }
            ShaderTargetEnvironment env;
            if (!ReadShaderEnvironmentJson(envIt->value, env)) {
                error = "Shader product environment is invalid for target: " + targetName;
                return false;
            }
            if (targetName != ShaderTargetDirName(static_cast<uint32_t>(env.target))) {
                error = "Shader product environment target mismatch for: " + targetName;
                return false;
            }
            if (platformStr != ShaderPlatformJsonName(env.platform)) {
                error = "Shader product environment platform mismatch for: " + targetName;
                return false;
            }
            if (parsed.platform == ShaderPlatform::UNKNOWN) {
                parsed.platform = env.platform;
            } else if (parsed.platform != env.platform) {
                error = "Shader product distribution mixes platforms";
                return false;
            }
            parsed.targets.push_back(targetName);
            parsed.environments.emplace(targetName, std::move(env));
        }

        if (envObj.MemberCount() != seenTargets.size()) {
            error = "Shader product distribution has extra unreferenced environment entries";
            return false;
        }

        out = std::move(parsed);
        return true;
    }

    std::string SerializeShaderDistributionJson(const ShaderDistributionManifest &manifest)
    {
        rapidjson::Document doc;
        doc.SetObject();
        auto &alloc = doc.GetAllocator();
        doc.AddMember("formatVersion", SHADER_DISTRIBUTION_FORMAT_VERSION, alloc);
        const char *platformName = ShaderPlatformJsonName(manifest.platform);
        doc.AddMember("platform", MakeJsonString(platformName, alloc), alloc);

        rapidjson::Value targets(rapidjson::kArrayType);
        rapidjson::Value environments(rapidjson::kObjectType);
        for (const auto &targetName : manifest.targets) {
            targets.PushBack(MakeJsonString(targetName, alloc), alloc);
            if (const auto it = manifest.environments.find(targetName); it != manifest.environments.end()) {
                environments.AddMember(MakeJsonString(targetName, alloc), WriteShaderEnvironmentJson(it->second, alloc), alloc);
            }
        }
        doc.AddMember("targets", targets, alloc);
        doc.AddMember("environments", environments, alloc);

        rapidjson::StringBuffer                    sb;
        rapidjson::Writer<rapidjson::StringBuffer> writer(sb);
        doc.Accept(writer);
        return std::string(sb.GetString(), sb.GetSize());
    }

    bool LoadShaderDistribution(IFileSystem &products, ShaderDistributionManifest &out, std::string &error)
    {
        error.clear();
        const auto  manifestFile = products.OpenFile("distribution.json");
        std::string text;
        if (!manifestFile || !manifestFile->ReadString(text)) {
            error = "Shader product distribution is missing";
            return false;
        }
        return ParseShaderDistributionJson(text, out, error);
    }

    bool ValidateShaderTargetIndex(IFileSystem                   &products,
                                   std::string_view               targetName,
                                   const ShaderTargetEnvironment &expectedEnv,
                                   bool                           allowEmptyPaths,
                                   std::string                   &error)
    {
        error.clear();
        const std::string targetDir(targetName);
        ShaderCacheIndex  index;
        if (!LoadIndex(products, targetDir, index) || index.formatVersion != ShaderCacheIndex::kFormatVersion ||
            (!allowEmptyPaths && index.paths.empty())) {
            error = "Shader product index is missing or incompatible for " + targetDir;
            return false;
        }
        if (!index.paths.empty()) {
            const bool usable = std::ranges::any_of(index.paths, [&](const auto &path) {
                return std::ranges::any_of(path.second.artifacts,
                                           [&](const auto &record) { return record.second.identity.environment == expectedEnv; });
            });
            if (!usable) {
                error = "Shader product index has no artifact for its declared environment; recook products";
                return false;
            }
        }
        return true;
    }

    bool ValidateShaderDistribution(IFileSystem                &products,
                                    ShaderDistributionManifest &out,
                                    std::string                &error,
                                    bool                        requireIndices,
                                    ShaderPlatform              expectedPlatform)
    {
        error.clear();
        ShaderDistributionManifest manifest;
        if (!LoadShaderDistribution(products, manifest, error)) {
            return false;
        }
        if (expectedPlatform != ShaderPlatform::UNKNOWN && manifest.platform != expectedPlatform) {
            error = "Shader product distribution belongs to another platform; recook products";
            return false;
        }
        if (requireIndices) {
            for (const auto &targetName : manifest.targets) {
                if (!ValidateShaderTargetIndex(products, targetName, manifest.environments.at(targetName), true, error)) {
                    return false;
                }
            }
        }
        out = std::move(manifest);
        return true;
    }

} // namespace sky::aurora
