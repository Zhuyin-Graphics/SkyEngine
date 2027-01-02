//
// Created on 2027/01/02.
//

#include <aurora/adaptor/assets/AuroraAssetToolExtensions.h>

#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/GlobalVariantLayout.h>
#include <aurora/shader/ShaderCacheStore.h>
#include <aurora/shader/ShaderCompanion.h>
#include <aurora/shader/ShaderDistribution.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderUsage.h>
#include <aurora/shader/ShaderVariant.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileIO.h>
#include <core/file/FileSystem.h>
#include <core/logger/Logger.h>
#include <core/util/String.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/AssetToolExtensions.h>
#include <framework/project/ExportPreset.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/project/ProjectResourceDiscovery.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/JsonArchive.h>

#include <rapidjson/document.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

static const char *TAG = "AuroraAssetToolExtensions";

namespace sky::aurora {

    namespace {

        using TargetEnvList = std::vector<std::pair<ShaderTarget, ShaderTargetEnvironment>>;

        struct ParsedShaderUsageArgs {
            std::filesystem::path    projectDir;
            std::filesystem::path    engineDir;
            std::filesystem::path    cookedDir;
            std::filesystem::path    shaderSourcesDir;
            std::filesystem::path    outputUsagePath;
            std::filesystem::path    outputDistributionPath;
            std::filesystem::path    modulesManifest;
            std::string              distribution;
            std::string              target;
            std::string              platform;
            std::string              presetName;
            std::vector<std::string> shaderTargets;
        };

        ProductStatus Invalid(std::string message)
        {
            return {ProductError::InvalidData, std::move(message)};
        }

        ProductStatus IoFail(std::string message)
        {
            return {ProductError::IOError, std::move(message)};
        }

        void AppendCsvValues(std::string_view raw, std::vector<std::string> &out)
        {
            std::stringstream ss{std::string(raw)};
            std::string       item;
            while (std::getline(ss, item, ',')) {
                while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) {
                    item.erase(item.begin());
                }
                while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) {
                    item.pop_back();
                }
                if (!item.empty()) {
                    out.push_back(std::move(item));
                }
            }
        }

        bool ParseCliOptionToken(const std::vector<std::string> &args,
                                 size_t                         &index,
                                 std::string_view               &outName,
                                 std::string                    &outValue,
                                 std::string                    &error)
        {
            const std::string_view tok = args[index];
            if (tok.empty() || tok[0] != '-') {
                error = "unexpected positional argument for emit-shader-usage: " + std::string(tok);
                return false;
            }
            const size_t eqPos = tok.find('=');
            if (eqPos != std::string_view::npos) {
                outName  = tok.substr(0, eqPos);
                outValue = std::string(tok.substr(eqPos + 1u));
                if (outValue.empty()) {
                    error = "missing value for option: " + std::string(outName);
                    return false;
                }
                return true;
            }
            outName = tok;
            if (index + 1u >= args.size()) {
                error = "missing value for option: " + std::string(outName);
                return false;
            }
            outValue = args[++index];
            return true;
        }

        bool ParseShaderUsageCli(const AssetToolCommandContext &context, ParsedShaderUsageArgs &out, std::string &error)
        {
            out            = {};
            out.projectDir = context.projectDir;
            out.engineDir  = context.engineDir;
            out.presetName = context.presetName;
            out.target     = context.resolvedCookTarget;

            for (size_t i = 0; i < context.args.size(); ++i) {
                std::string_view name;
                std::string      value;
                if (!ParseCliOptionToken(context.args, i, name, value, error)) {
                    return false;
                }
                if (name == "--emit-shader-usage") {
                    out.outputUsagePath = value;
                } else if (name == "--shader-sources") {
                    out.shaderSourcesDir = value;
                } else if (name == "--distribution-out") {
                    out.outputDistributionPath = value;
                } else if (name == "--distribution") {
                    out.distribution = value;
                } else if (name == "--shader-target") {
                    AppendCsvValues(value, out.shaderTargets);
                } else if (name == "--cooked") {
                    if (value.empty()) {
                        error = "missing value for option: --cooked";
                        return false;
                    }
                    out.cookedDir = value;
                } else if (name == "--target") {
                    out.target = value;
                } else if (name == "--platform") {
                    out.platform = value;
                } else if (name == "--modules-manifest") {
                    out.modulesManifest = value;
                } else if (name == "--preset") {
                    out.presetName = value;
                } else if (name == "--project" || name == "-p") {
                    out.projectDir = value;
                } else if (name == "--engine" || name == "-e") {
                    out.engineDir = value;
                } else {
                    error = "unrecognized option for emit-shader-usage: " + std::string(name);
                    return false;
                }
            }

            std::error_code ec;
            if (!out.projectDir.empty() && std::filesystem::is_regular_file(ToNativeFsPath(out.projectDir), ec) &&
                out.projectDir.extension() == ".skyproj") {
                out.projectDir = out.projectDir.parent_path();
            }

            if (out.cookedDir.empty() && !context.resolvedCookTarget.empty() && !out.projectDir.empty()) {
                const std::string           effectiveTarget = !out.target.empty() ? out.target : context.resolvedCookTarget;
                const std::filesystem::path candidate       = out.projectDir / "Intermediate" / "cooked" / effectiveTarget;
                ec.clear();
                if (std::filesystem::is_directory(ToNativeFsPath(candidate), ec) && !ec) {
                    out.cookedDir = candidate;
                }
            }
            return true;
        }

        ShaderPlatform ParseShaderPlatformName(std::string_view name)
        {
            const std::string lower = ToLowerAscii(name);
            if (lower == "windows") {
                return ShaderPlatform::WINDOWS;
            }
            if (lower == "macos") {
                return ShaderPlatform::MACOS;
            }
            if (lower == "ios") {
                return ShaderPlatform::IOS;
            }
            if (lower == "android") {
                return ShaderPlatform::ANDROID_OS;
            }
            if (lower == "linux") {
                return ShaderPlatform::LINUX;
            }
            if (lower == "harmonyos") {
                return ShaderPlatform::HARMONYOS;
            }
            return ShaderPlatform::UNKNOWN;
        }

        bool ParseJsonFile(const std::filesystem::path &path, rapidjson::Document &out, std::string &error)
        {
            std::string text;
            if (!ReadString(FilePath(path), text)) {
                error = "failed to read JSON file: " + path.string();
                return false;
            }
            out.Parse(text.data(), text.size());
            if (out.HasParseError()) {
                error = "invalid JSON in file: " + path.string();
                return false;
            }
            return true;
        }

        bool ParseTarget(std::string_view name, ShaderTarget &out)
        {
            if (name == "vulkan") {
                out = ShaderTarget::SPIRV;
                return true;
            }
            if (name == "metal") {
                out = ShaderTarget::MSL;
                return true;
            }
            if (name == "d3d12") {
                out = ShaderTarget::DXIL;
                return true;
            }
            return false;
        }

        bool IsTargetCompatible(ShaderTarget target, ShaderPlatform platform)
        {
            switch (target) {
            case ShaderTarget::MSL:
                return platform == ShaderPlatform::MACOS || platform == ShaderPlatform::IOS;
            case ShaderTarget::DXIL:
                return platform == ShaderPlatform::WINDOWS;
            case ShaderTarget::SPIRV:
                return platform == ShaderPlatform::WINDOWS || platform == ShaderPlatform::MACOS ||
                       platform == ShaderPlatform::ANDROID_OS || platform == ShaderPlatform::LINUX ||
                       platform == ShaderPlatform::HARMONYOS;
            case ShaderTarget::END:
            default:
                return false;
            }
        }

        bool ParseStage(std::string_view name, ShaderStageFlagBit &out)
        {
            if (name == "vertex") {
                out = ShaderStageFlagBit::VS;
                return true;
            }
            if (name == "fragment") {
                out = ShaderStageFlagBit::FS;
                return true;
            }
            if (name == "compute") {
                out = ShaderStageFlagBit::CS;
                return true;
            }
            if (name == "task") {
                out = ShaderStageFlagBit::TAS;
                return true;
            }
            if (name == "mesh") {
                out = ShaderStageFlagBit::MS;
                return true;
            }
            return false;
        }

        bool IsValidIdentifier(std::string_view key)
        {
            if (key.empty()) {
                return false;
            }
            const auto isAlpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
            const auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
            if (!isAlpha(key[0])) {
                return false;
            }
            for (size_t i = 1; i < key.size(); ++i) {
                if (!isAlpha(key[i]) && !isDigit(key[i])) {
                    return false;
                }
            }
            return true;
        }

        bool ParseJsonVariantObject(const rapidjson::Value &obj, ShaderVariant &out, std::string &error)
        {
            out.entries.clear();
            if (!obj.IsObject()) {
                error = "shader variant entry must be a JSON object";
                return false;
            }
            for (const auto &member : obj.GetObject()) {
                const std::string key(member.name.GetString(), member.name.GetStringLength());
                if (!IsValidIdentifier(key)) {
                    error = "invalid shader variant key: " + key;
                    return false;
                }
                const auto        &val = member.value;
                ShaderVariantEntry entry;
                entry.key = Name(key.c_str());
                if (val.IsBool()) {
                    entry.type  = ShaderVariantType::BOOL;
                    entry.value = val.GetBool() ? 1u : 0u;
                } else if (val.IsInt64()) {
                    const int64_t v = val.GetInt64();
                    if (v < std::numeric_limits<int32_t>::min() || v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
                        error = "shader variant integer out of range: " + key;
                        return false;
                    }
                    if (v < 0) {
                        entry.type  = ShaderVariantType::INT32;
                        entry.value = static_cast<uint32_t>(static_cast<int32_t>(v));
                    } else {
                        entry.type  = ShaderVariantType::UINT32;
                        entry.value = static_cast<uint32_t>(v);
                    }
                } else if (val.IsUint64()) {
                    const uint64_t v = val.GetUint64();
                    if (v > std::numeric_limits<uint32_t>::max()) {
                        error = "shader variant uint out of range: " + key;
                        return false;
                    }
                    entry.type  = ShaderVariantType::UINT32;
                    entry.value = static_cast<uint32_t>(v);
                } else if (val.IsObject() && val.HasMember("type") && val.HasMember("value") && val.MemberCount() == 2u &&
                           val["type"].IsUint() && val["value"].IsUint()) {
                    const uint32_t t = val["type"].GetUint();
                    const uint32_t v = val["value"].GetUint();
                    if (t >= static_cast<uint32_t>(ShaderVariantType::END)) {
                        error = "invalid shader variant type enum: " + key;
                        return false;
                    }
                    entry.type  = static_cast<ShaderVariantType>(t);
                    entry.value = v;
                    if (entry.type == ShaderVariantType::BOOL && entry.value > 1u) {
                        error = "boolean shader variant value must be 0 or 1: " + key;
                        return false;
                    }
                } else {
                    error = "invalid shader variant value for key: " + key;
                    return false;
                }
                out.entries.push_back(entry);
            }
            return true;
        }

        bool AppendProgramJson(const rapidjson::Value &program,
                               const TargetEnvList    &targets,
                               ShaderFileSystem       &sources,
                               ShaderUsageCollector   &collector,
                               std::string            &error)
        {
            if (!program.IsObject() || !program.HasMember("path") || !program["path"].IsString() || !program.HasMember("entries") ||
                !program["entries"].IsArray()) {
                error = "shader program requirement must be an object with path and entries";
                return false;
            }
            const std::string path(program["path"].GetString(), program["path"].GetStringLength());
            std::string       content;
            if (!path.ends_with(".slang") || !sources.ReadFile(path, content)) {
                error = "missing shader program source: " + path;
                return false;
            }
            const auto entriesArr = program["entries"].GetArray();
            if (entriesArr.Empty()) {
                error = "shader program declares zero entries: " + path;
                return false;
            }

            std::vector<ShaderVariant> variants;
            if (program.HasMember("variants")) {
                if (!program["variants"].IsArray() || program["variants"].Empty()) {
                    error = "invalid shader variant requirements: " + path;
                    return false;
                }
                for (const auto &v : program["variants"].GetArray()) {
                    ShaderVariant parsed;
                    if (!ParseJsonVariantObject(v, parsed, error)) {
                        return false;
                    }
                    variants.push_back(std::move(parsed));
                }
            } else {
                variants.emplace_back();
            }

            for (const auto &entryVal : entriesArr) {
                if (!entryVal.IsObject() || !entryVal.HasMember("stage") || !entryVal["stage"].IsString() || !entryVal.HasMember("name") ||
                    !entryVal["name"].IsString() || entryVal["name"].GetStringLength() == 0) {
                    error = "invalid shader entry in program: " + path;
                    return false;
                }
                ShaderStageFlagBit stage = ShaderStageFlagBit::VS;
                if (!ParseStage(std::string_view(entryVal["stage"].GetString(), entryVal["stage"].GetStringLength()), stage)) {
                    error = "unsupported shader stage in program: " + path;
                    return false;
                }
                const std::string entryName(entryVal["name"].GetString(), entryVal["name"].GetStringLength());
                for (const auto &[targetEnum, env] : targets) {
                    for (const auto &var : variants) {
                        ShaderUsageEntry req;
                        req.relativePath = path;
                        req.entry        = entryName;
                        req.stage        = static_cast<uint32_t>(stage);
                        req.target       = static_cast<uint32_t>(targetEnum);
                        req.variant      = var;
                        req.environment  = env;
                        if (!collector.Record(req, &error)) {
                            return false;
                        }
                    }
                }
            }
            return true;
        }

        bool LoadStageVariantSchema(ShaderFileSystem    &sources,
                                    const std::string   &shaderPath,
                                    ShaderVariantSchema &outSchema,
                                    bool                &outHasSchema,
                                    std::string         &error)
        {
            outSchema    = {};
            outHasSchema = false;

            std::string compText;
            if (sources.ReadFile(shaderPath + ".json", compText)) {
                ShaderCompanion comp;
                if (!ParseShaderCompanion(compText, comp, &error)) {
                    return false;
                }
                outSchema    = std::move(comp.schema);
                outHasSchema = true;
                return true;
            }

            std::string src;
            if (!sources.ReadFile(shaderPath, src)) {
                error = "missing material shader source: " + shaderPath;
                return false;
            }
            // A valid zero-option stage shader without a .slang.json companion declares an empty schema.
            outHasSchema = true;
            return true;
        }

        std::vector<ShaderVariant> BuildVertexSwitchCombos(const ShaderVariantSchema &vsSchema, const ShaderVariantSchema &fsSchema)
        {
            std::vector<ShaderVariantSchema::Entry> vertexSwitches;
            std::unordered_set<std::string>         seenVertexKeys;
            const auto                              collect = [&](const ShaderVariantSchema &schema) {
                for (const auto &e : schema.entries) {
                    if (e.domain == ShaderVariantDomain::VERTEX && seenVertexKeys.emplace(e.key.GetStr()).second) {
                        vertexSwitches.push_back(e);
                    }
                }
            };
            collect(vsSchema);
            collect(fsSchema);

            std::vector<ShaderVariant>              combos;
            std::vector<ShaderVariantSchema::Entry> customSwitches;
            combos.emplace_back();
            const auto appendNamed = [&](std::string_view key) {
                for (const auto &sw : vertexSwitches) {
                    if (sw.key.GetStr() == key) {
                        ShaderVariant v;
                        v.entries.push_back({sw.key, 1u, sw.type});
                        combos.push_back(std::move(v));
                        return;
                    }
                }
            };
            appendNamed("SKINNED");
            appendNamed("INSTANCED");
            for (const auto &sw : vertexSwitches) {
                const std::string_view k = sw.key.GetStr();
                if (k == "SKINNED" || k == "INSTANCED") {
                    continue;
                }
                customSwitches.push_back(sw);
            }
            if (customSwitches.size() <= 4u) {
                const uint32_t maskLimit = 1u << customSwitches.size();
                for (uint32_t mask = 1u; mask < maskLimit; ++mask) {
                    ShaderVariant v;
                    for (size_t bit = 0; bit < customSwitches.size(); ++bit) {
                        if ((mask & (1u << bit)) != 0u) {
                            v.entries.push_back({customSwitches[bit].key, 1u, customSwitches[bit].type});
                        }
                    }
                    combos.push_back(std::move(v));
                }
            } else {
                for (const auto &sw : customSwitches) {
                    ShaderVariant v;
                    v.entries.push_back({sw.key, 1u, sw.type});
                    combos.push_back(std::move(v));
                }
            }
            return combos;
        }

        bool EmitMaterialUsage(const MaterialAssetData          &material,
                               const std::string                &label,
                               const TargetEnvList              &targets,
                               const GlobalVariantLayout        &globalLayout,
                               const std::vector<ShaderVariant> &pipelineRequests,
                               ShaderFileSystem                 &sources,
                               ShaderUsageCollector             &collector,
                               std::string                      &error)
        {
            if (!ValidateMaterialAssetData(material, error)) {
                error = label + ": " + error;
                return false;
            }

            const std::vector<ShaderVariant>  defaultPipeList{{}};
            const std::vector<ShaderVariant> &pipeList = pipelineRequests.empty() ? defaultPipeList : pipelineRequests;

            for (const auto &technique : material.techniques) {
                const auto &prog = technique.program;
                if (prog.vertex.relativePath.empty() || prog.vertex.entry.empty() || prog.fragment.relativePath.empty() ||
                    prog.fragment.entry.empty() || !prog.compute.relativePath.empty()) {
                    error = label + ": material technique requires explicit vertex and fragment shaders";
                    return false;
                }

                ShaderVariantSchema vsSchema;
                ShaderVariantSchema fsSchema;
                bool                vsHasSchema = false;
                bool                fsHasSchema = false;
                if (!LoadStageVariantSchema(sources, prog.vertex.relativePath, vsSchema, vsHasSchema, error) ||
                    !LoadStageVariantSchema(sources, prog.fragment.relativePath, fsSchema, fsHasSchema, error)) {
                    error = label + ": " + error;
                    return false;
                }

                if (vsHasSchema && fsHasSchema) {
                    std::unordered_set<std::string> allShaderOptionKeys;
                    for (const auto *schema : {&vsSchema, &fsSchema}) {
                        for (const auto &e : schema->entries) {
                            if (e.domain == ShaderVariantDomain::SHADER) {
                                allShaderOptionKeys.emplace(e.key.GetStr());
                            }
                        }
                    }
                    for (const auto &v : prog.variant.entries) {
                        const std::string keyStr(v.key.GetStr());
                        if (!allShaderOptionKeys.contains(keyStr)) {
                            error = label + ": Material program contains an unknown or non-Shader option: " + keyStr;
                            return false;
                        }
                    }
                }

                const auto vertexCombos = BuildVertexSwitchCombos(vsSchema, fsSchema);

                struct StageSpec {
                    ShaderStageFlagBit         stage;
                    const ShaderRef           *ref;
                    const ShaderVariantSchema *schema;
                    bool                       hasSchema;
                };
                const StageSpec stages[2] = {
                    {ShaderStageFlagBit::VS, &prog.vertex, &vsSchema, vsHasSchema},
                    {ShaderStageFlagBit::FS, &prog.fragment, &fsSchema, fsHasSchema},
                };

                for (const auto &st : stages) {
                    ShaderVariant                   baseShaderOptions;
                    std::unordered_set<std::string> setKeys;
                    for (const auto &ve : prog.variant.entries) {
                        if (st.hasSchema) {
                            const auto *decl = st.schema->FindEntry(ve.key);
                            if (decl == nullptr || decl->domain != ShaderVariantDomain::SHADER) {
                                continue;
                            }
                            if (!ValidateShaderVariantValue(*decl, ve)) {
                                error = label + ": material option out of range or wrong type: " + std::string(ve.key.GetStr());
                                return false;
                            }
                        }
                        setKeys.emplace(ve.key.GetStr());
                        baseShaderOptions.entries.push_back(ve);
                    }
                    if (st.hasSchema) {
                        for (const auto &prop : material.properties) {
                            const auto *decl = st.schema->FindEntry(Name(prop.name.c_str()));
                            if (decl != nullptr && decl->domain == ShaderVariantDomain::SHADER && !setKeys.insert(prop.name).second) {
                                error = label + ": duplicate Material option " + prop.name;
                                return false;
                            }
                        }
                        if (!AppendMaterialShaderOptions(*st.schema, material.properties, baseShaderOptions, error)) {
                            error = label + ": " + error;
                            return false;
                        }
                    }

                    for (const auto &vCombo : vertexCombos) {
                        for (const auto &pReq : pipeList) {
                            ShaderVariant combined = baseShaderOptions;
                            for (const auto &ve : vCombo.entries) {
                                if (!st.hasSchema || st.schema->FindEntry(ve.key) != nullptr) {
                                    combined.entries.push_back(ve);
                                }
                            }
                            for (const auto &pe : pReq.entries) {
                                if (globalLayout.Find(pe.key) != nullptr) {
                                    combined.entries.push_back(pe);
                                }
                            }
                            for (const auto &[targetEnum, env] : targets) {
                                ShaderUsageEntry req;
                                req.relativePath = st.ref->relativePath;
                                req.entry        = st.ref->entry;
                                req.stage        = static_cast<uint32_t>(st.stage);
                                req.target       = static_cast<uint32_t>(targetEnum);
                                req.variant      = combined;
                                req.environment  = env;
                                if (!collector.Record(req, &error)) {
                                    error = label + ": " + error;
                                    return false;
                                }
                            }
                        }
                    }
                }
            }
            return true;
        }

        bool ParseSpirvVersion(std::string_view text, uint32_t &outMajor, uint32_t &outMinor)
        {
            const size_t dot = text.find('.');
            if (dot == std::string_view::npos || dot == 0u || dot + 1u >= text.size()) {
                return false;
            }
            const auto parsePart = [](std::string_view part, uint32_t &out) {
                if (part.empty()) {
                    return false;
                }
                for (const char c : part) {
                    if (c < '0' || c > '9') {
                        return false;
                    }
                }
                uint32_t value       = 0;
                const auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), value, 10);
                if (ec != std::errc{} || ptr != part.data() + part.size()) {
                    return false;
                }
                out = value;
                return true;
            };
            uint32_t major = 0;
            uint32_t minor = 0;
            if (!parsePart(text.substr(0, dot), major) || !parsePart(text.substr(dot + 1u), minor)) {
                return false;
            }
            if (major == 0u || major > 99u || minor >= 100u) {
                return false;
            }
            outMajor = major;
            outMinor = minor;
            return true;
        }

        ProductStatus BuildTargetEnvironments(const ResolvedTargetAndShaders &resolved,
                                              const ExportPreset             &preset,
                                              bool                            hasPreset,
                                              ShaderPlatform                 &outPlatform,
                                              TargetEnvList                  &outTargets)
        {
            outTargets.clear();
            outPlatform = ParseShaderPlatformName(resolved.platform);
            if (outPlatform == ShaderPlatform::UNKNOWN) {
                return Invalid("explicit valid --platform is required for shader usage emission");
            }
            if (resolved.shaderTargets.empty()) {
                return Invalid("at least one shader target is required for shader usage emission");
            }

            std::unordered_set<std::string> seenTargets;
            for (const auto &tName : resolved.shaderTargets) {
                ShaderTarget tEnum = ShaderTarget::END;
                if (!ParseTarget(tName, tEnum) || !IsTargetCompatible(tEnum, outPlatform)) {
                    return Invalid("incompatible or unknown shader target '" + tName + "' for platform '" + resolved.platform + "'");
                }
                if (!seenTargets.insert(tName).second) {
                    return Invalid("duplicate shader target: " + tName);
                }
                ShaderTargetEnvironment env = DefaultShaderEnvironment(tEnum, outPlatform);
                if (tEnum == ShaderTarget::SPIRV && !resolved.spirv.empty()) {
                    uint32_t major = 0;
                    uint32_t minor = 0;
                    if (!ParseSpirvVersion(resolved.spirv, major, minor)) {
                        return Invalid("invalid shader.spirv version '" + resolved.spirv + "' for target '" + resolved.canonicalTarget + "'");
                    }
                    env.profile        = "spirv_" + std::to_string(major) + "_" + std::to_string(minor);
                    env.minimumVersion = major * 10000u + minor * 100u;
                }
                if (hasPreset) {
                    for (const auto &ov : preset.shaderEnvironments) {
                        if (ov.target != tName) {
                            continue;
                        }
                        if (ov.codeFormat != 0u) {
                            if (ov.codeFormat >= static_cast<uint32_t>(ShaderCodeFormat::END)) {
                                return Invalid("invalid shader codeFormat override for target: " + tName);
                            }
                            env.codeFormat = static_cast<ShaderCodeFormat>(ov.codeFormat);
                        }
                        if (!ov.profile.empty()) {
                            env.profile = ov.profile;
                        }
                        if (ov.minimumVersion != 0u) {
                            env.minimumVersion = ov.minimumVersion;
                        }
                        env.requiredCapabilities = ov.requiredCapabilities;
                        if (ov.matrixLayout >= static_cast<uint32_t>(ShaderMatrixLayout::END)) {
                            return Invalid("invalid shader matrixLayout override for target: " + tName);
                        }
                        env.matrixLayout = static_cast<ShaderMatrixLayout>(ov.matrixLayout);
                        env.options      = ov.options;
                    }
                }
                std::string envErr;
                if (!NormalizeShaderEnvironment(env, envErr)) {
                    return Invalid("invalid shader target environment for '" + tName + "': " + envErr);
                }
                outTargets.emplace_back(tEnum, std::move(env));
            }
            return {};
        }

        ProductStatus CollectMaterialShaderUsage(const ParsedShaderUsageArgs      &options,
                                                 const TargetEnvList              &targets,
                                                 const GlobalVariantLayout        &globalLayout,
                                                 const std::vector<ShaderVariant> &pipelineRequests,
                                                 ShaderFileSystem                 &sources,
                                                 ShaderUsageCollector             &collector)
        {
            std::string err;
            bool        scannedCookedMaterials = false;
            if (!options.cookedDir.empty()) {
                const FileSystemPtr cookedFs = new NativeFileSystem(FilePath(options.cookedDir), true);
                AssetCatalog        catalog;
                bool                existed = false;
                if (!AssetCatalog::Load(cookedFs, catalog, &existed) || !existed) {
                    return Invalid("missing or corrupt SCAT v2 catalog.bin in cooked directory: " + options.cookedDir.string());
                }
                scannedCookedMaterials      = true;
                const std::string bundleKey = "__shader_usage_cooked__";
                AssetManager::Get()->MountOrReplaceProductBundle(cookedFs, bundleKey);
                struct ScopedBundleUnmount {
                    std::string key;
                    ~ScopedBundleUnmount()
                    {
                        AssetManager::Get()->UnmountProductBundle(key);
                    }
                } unmountGuard{bundleKey};
                for (const auto &entry : catalog.ToEntries()) {
                    if (entry.type != AssetTraits<Material>::ASSET_TYPE) {
                        continue;
                    }
                    AssetProductInspection inspected;
                    const auto             st = AssetManager::Get()->InspectProduct(entry.uuid, bundleKey, inspected);
                    if (!st || !inspected.payload) {
                        return Invalid("failed to inspect cooked material '" + entry.path + "': " + st.message);
                    }
                    BinaryInputArchive bin(*inspected.payload);
                    MaterialAssetData  matData;
                    matData.Load(bin);
                    if (!bin.IsValid()) {
                        return Invalid("failed to decode cooked MaterialAssetData: " + entry.path);
                    }
                    const std::string label = !entry.path.empty() ? entry.path : entry.uuid.ToString();
                    if (!EmitMaterialUsage(matData, label, targets, globalLayout, pipelineRequests, sources, collector, err)) {
                        return Invalid(err);
                    }
                }
            }

            if (!scannedCookedMaterials) {
                std::error_code                    ec;
                std::vector<std::filesystem::path> matFiles;
                const auto                         scanAssets = [&](const std::filesystem::path &root) {
                    if (root.empty() || !std::filesystem::is_directory(ToNativeFsPath(root), ec)) {
                        return;
                    }
                    for (std::filesystem::recursive_directory_iterator it(ToNativeFsPath(root), ec), end; !ec && it != end; it.increment(ec)) {
                        std::error_code fileEc;
                        if (it->is_regular_file(fileEc) && it->path().extension() == ".mat") {
                            matFiles.push_back(it->path());
                        }
                    }
                };
                scanAssets(options.engineDir / "assets");
                scanAssets(options.projectDir / "assets");
                std::sort(matFiles.begin(), matFiles.end());
                for (const auto &matPath : matFiles) {
                    std::string text;
                    if (!ReadString(FilePath(matPath), text)) {
                        return IoFail("cannot read material source: " + matPath.string());
                    }
                    IMemoryArchive    mem(text.data(), text.size());
                    JsonInputArchive  ar(mem);
                    MaterialAssetData matData;
                    ar.LoadValueObject(matData);
                    if (!ar.GetError().empty()) {
                        return Invalid(matPath.string() + ": " + ar.GetError());
                    }
                    if (!EmitMaterialUsage(matData, matPath.string(), targets, globalLayout, pipelineRequests, sources, collector, err)) {
                        return Invalid(err);
                    }
                }
            }
            return {};
        }

        class AuroraShaderUsageCommand final : public IAssetToolCommand {
        public:
            std::string_view Name() const override
            {
                return "emit-shader-usage";
            }

            std::string_view TriggerToken() const override
            {
                return "--emit-shader-usage";
            }

            AssetToolCommandMode Mode() const override
            {
                return AssetToolCommandMode::METADATA_ONLY;
            }

            bool SupportsPostCookChaining() const override
            {
                return true;
            }

            ProductStatus Execute(const AssetToolCommandContext &context) const override
            {
                ParsedShaderUsageArgs options;
                std::string           err;
                if (!ParseShaderUsageCli(context, options, err)) {
                    return Invalid(err);
                }
                if (options.projectDir.empty() || options.engineDir.empty() || options.shaderSourcesDir.empty() || options.outputUsagePath.empty()) {
                    return Invalid("emit-shader-usage requires --project, --engine, --shader-sources, and output path");
                }

                ProjectDescriptor projectDesc;
                bool              hasProject = false;
                ExportPreset      preset;
                bool              hasPreset = false;
                if (!LoadProjectAndPreset(options.projectDir, options.presetName, projectDesc, hasProject, preset, hasPreset, err)) {
                    return Invalid(err);
                }

                ResolvedTargetAndShaders resolved;
                if (!ResolveEffectiveTargetAndShaders(options.engineDir, options.projectDir, options.target, options.platform, options.presetName,
                                                      options.shaderTargets, resolved, err, hasPreset ? &preset : nullptr)) {
                    return Invalid(err);
                }

                ShaderPlatform platform = ShaderPlatform::UNKNOWN;
                TargetEnvList  targets;
                if (const auto status = BuildTargetEnvironments(resolved, preset, hasPreset, platform, targets); !status) {
                    return status;
                }

                ShaderFileSystem    sources;
                const FileSystemPtr srcFs = new NativeFileSystem(FilePath(options.shaderSourcesDir), true);
                if (!sources.LoadBundles(*srcFs, "", &err)) {
                    return Invalid("failed to load staged shader sources from '" + options.shaderSourcesDir.string() + "': " + err);
                }

                GlobalVariantLayout        globalLayout;
                std::vector<ShaderVariant> pipelineRequests;
                std::string                pipeSrc;
                if (sources.ReadFile("aurora/config/pipeline_variants.json", pipeSrc)) {
                    if (!globalLayout.Load(sources, "aurora/config/pipeline_variants.json", &err)) {
                        return Invalid("failed to parse pipeline_variants.json: " + err);
                    }
                    const bool isMobilePlatform = platform == ShaderPlatform::ANDROID_OS || platform == ShaderPlatform::IOS ||
                                                  platform == ShaderPlatform::HARMONYOS;
                    const ScenePipelineProfile targetProfile =
                        isMobilePlatform ? ScenePipelineProfile::MOBILE : ScenePipelineProfile::DESKTOP;
                    ShaderVariant pipeVariant;
                    AppendPipelineProfileVariants(targetProfile, globalLayout, pipeVariant);
                    pipelineRequests = {std::move(pipeVariant)};
                }

                std::vector<LoadedResourceConfig> resourceConfigs;
                if (!CollectProjectResourceConfigs(options.engineDir, options.projectDir, hasProject ? &projectDesc : nullptr,
                                                   options.modulesManifest, resourceConfigs, err)) {
                    return Invalid(err);
                }

                ShaderUsageCollector collector;
                collector.SetEnabled(true);

                // 1. Engine, plugin, and resourceModule shader program declarations.
                for (const auto &cfg : resourceConfigs) {
                    if (!cfg.doc.IsObject() || !cfg.doc.HasMember("resources") || !cfg.doc["resources"].IsObject()) {
                        return Invalid("invalid resources config: " + cfg.path.string());
                    }
                    const auto &resources = cfg.doc["resources"];
                    if (!resources.HasMember("roots") || !resources["roots"].IsArray()) {
                        continue;
                    }
                    for (const auto &root : resources["roots"].GetArray()) {
                        if (!root.IsObject() || !root.HasMember("kind") || !root["kind"].IsString() ||
                            std::string_view(root["kind"].GetString(), root["kind"].GetStringLength()) != "shader") {
                            continue;
                        }
                        if (root.HasMember("bundle") && root["bundle"].IsString()) {
                            const std::string_view bundleName(root["bundle"].GetString(), root["bundle"].GetStringLength());
                            if (bundleName != "common") {
                                continue;
                            }
                        }
                        if (!root.HasMember("programs") || !root["programs"].IsArray()) {
                            continue;
                        }
                        for (const auto &program : root["programs"].GetArray()) {
                            if (!AppendProgramJson(program, targets, sources, collector, err)) {
                                return Invalid(cfg.path.string() + ": " + err);
                            }
                        }
                    }
                }

                // 2. Optional <project>/configs/shader_requirements.json.
                std::error_code ec;
                const auto      reqPath = options.projectDir / "configs" / "shader_requirements.json";
                if (std::filesystem::is_regular_file(ToNativeFsPath(reqPath), ec)) {
                    rapidjson::Document reqDoc;
                    if (!ParseJsonFile(reqPath, reqDoc, err)) {
                        return Invalid(err);
                    }
                    if (reqDoc.IsObject() && reqDoc.HasMember("programs") && reqDoc["programs"].IsArray()) {
                        for (const auto &program : reqDoc["programs"].GetArray()) {
                            if (!AppendProgramJson(program, targets, sources, collector, err)) {
                                return Invalid(reqPath.string() + ": " + err);
                            }
                        }
                    }
                }

                // 3. Material usage (cooked SPRD v3 products when available, else authoring .mat files).
                if (const auto status = CollectMaterialShaderUsage(options, targets, globalLayout, pipelineRequests, sources, collector); !status) {
                    return status;
                }

                // 4. Write usage JSON and optional canonical distribution.json v2 atomically.
                const auto usageParent =
                    options.outputUsagePath.parent_path().empty() ? std::filesystem::path(".") : options.outputUsagePath.parent_path();
                ec.clear();
                std::filesystem::create_directories(ToNativeFsPath(usageParent), ec);
                if (ec) {
                    return IoFail("failed to create shader usage output directory: " + ec.message());
                }
                std::filesystem::remove(ToNativeFsPath(options.outputUsagePath), ec);
                const FileSystemPtr usageFs = new NativeFileSystem(FilePath(usageParent));
                if (!collector.Flush(*usageFs, options.outputUsagePath.filename().string(), &err)) {
                    return IoFail("failed to write shader usage JSON: " + err);
                }

                if (!options.outputDistributionPath.empty()) {
                    const auto distParent = options.outputDistributionPath.parent_path().empty()
                                                ? std::filesystem::path(".")
                                                : options.outputDistributionPath.parent_path();
                    ec.clear();
                    std::filesystem::create_directories(ToNativeFsPath(distParent), ec);
                    if (ec) {
                        return IoFail("failed to create distribution.json directory: " + ec.message());
                    }
                    ShaderDistributionManifest manifest;
                    manifest.platform = platform;
                    for (const auto &[tEnum, env] : targets) {
                        const std::string dirName = ShaderTargetDirName(static_cast<uint32_t>(tEnum));
                        manifest.targets.push_back(dirName);
                        manifest.environments.emplace(dirName, env);
                    }
                    std::string body = SerializeShaderDistributionJson(manifest);
                    body.push_back('\n');
                    const FileSystemPtr distFs = new NativeFileSystem(FilePath(distParent));
                    const auto          saved  = SaveAtomic(distFs, FilePath(options.outputDistributionPath.filename()), body);
                    if (!saved) {
                        return IoFail("failed to write distribution.json: " + saved.status.message);
                    }
                }

                LOG_I(TAG, "emitted %zu shader usage entry/entries -> %s", collector.Size(), options.outputUsagePath.string().c_str());
                return {};
            }
        };

        class AuroraPackageContributor final : public IPackageContributor {
        public:
            std::string_view Name() const override
            {
                return "aurora.shaders";
            }

            bool HandlesSubsystem(std::string_view logicalPrefix) const override
            {
                return logicalPrefix == "products/shaders";
            }

            ProductStatus ValidateSubsystem(const PackageSubsystemContext &context) const override
            {
                if (context.logicalPrefix != "products/shaders") {
                    return {};
                }
                if (!context.fs) {
                    return Invalid("shader distribution filesystem is null");
                }
                ShaderPlatform platform = ShaderPlatform::UNKNOWN;
                if (!context.expectedPlatform.empty()) {
                    platform = ParseShaderPlatformName(context.expectedPlatform);
                    if (platform == ShaderPlatform::UNKNOWN) {
                        return Invalid("unknown expected shader platform: " + std::string(context.expectedPlatform));
                    }
                }
                ShaderDistributionManifest manifest;
                std::string                err;
                if (!aurora::ValidateShaderDistribution(*context.fs, manifest, err, context.verifyFiles, platform)) {
                    return Invalid(err);
                }
                return {};
            }
        };

    } // namespace

    std::shared_ptr<IAssetToolCommand> CreateAuroraShaderUsageCommand()
    {
        return std::make_shared<AuroraShaderUsageCommand>();
    }

    std::shared_ptr<IPackageContributor> CreateAuroraPackageContributor()
    {
        return std::make_shared<AuroraPackageContributor>();
    }

} // namespace sky::aurora
