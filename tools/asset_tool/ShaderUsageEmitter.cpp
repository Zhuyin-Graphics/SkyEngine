//
// C++ shader usage emitter using real Aurora C++ variant/material schemas.
//

#include "ShaderUsageEmitter.h"

#include "ProjectQuery.h"
#include "ToolCommon.h"
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/pipeline/SceneRenderFeature.h>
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
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/project/ExportPreset.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/JsonArchive.h>

#include <rapidjson/document.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <string_view>
#include <unordered_set>

static const char *TAG = "ShaderUsageEmitter";

namespace sky {

    namespace {

        using TargetEnvList = std::vector<std::pair<aurora::ShaderTarget, aurora::ShaderTargetEnvironment>>;

        bool ParseTarget(std::string_view name, aurora::ShaderTarget &out)
        {
            if (name == "vulkan") {
                out = aurora::ShaderTarget::SPIRV;
                return true;
            }
            if (name == "metal") {
                out = aurora::ShaderTarget::MSL;
                return true;
            }
            if (name == "d3d12") {
                out = aurora::ShaderTarget::DXIL;
                return true;
            }
            return false;
        }

        bool IsTargetCompatible(aurora::ShaderTarget target, aurora::ShaderPlatform platform)
        {
            switch (target) {
            case aurora::ShaderTarget::MSL: return platform == aurora::ShaderPlatform::MACOS || platform == aurora::ShaderPlatform::IOS;
            case aurora::ShaderTarget::DXIL: return platform == aurora::ShaderPlatform::WINDOWS;
            case aurora::ShaderTarget::SPIRV:
                return platform == aurora::ShaderPlatform::WINDOWS || platform == aurora::ShaderPlatform::MACOS ||
                       platform == aurora::ShaderPlatform::ANDROID_OS || platform == aurora::ShaderPlatform::LINUX ||
                       platform == aurora::ShaderPlatform::HARMONYOS;
            case aurora::ShaderTarget::END:
            default: return false;
            }
        }

        bool ParseStage(std::string_view name, aurora::ShaderStageFlagBit &out)
        {
            if (name == "vertex") {
                out = aurora::ShaderStageFlagBit::VS;
                return true;
            }
            if (name == "fragment") {
                out = aurora::ShaderStageFlagBit::FS;
                return true;
            }
            if (name == "compute") {
                out = aurora::ShaderStageFlagBit::CS;
                return true;
            }
            if (name == "task") {
                out = aurora::ShaderStageFlagBit::TAS;
                return true;
            }
            if (name == "mesh") {
                out = aurora::ShaderStageFlagBit::MS;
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

        bool ParseJsonVariantObject(const rapidjson::Value &obj, aurora::ShaderVariant &out, std::string &error)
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
                const auto                &val = member.value;
                aurora::ShaderVariantEntry entry;
                entry.key = Name(key.c_str());
                if (val.IsBool()) {
                    entry.type  = aurora::ShaderVariantType::BOOL;
                    entry.value = val.GetBool() ? 1u : 0u;
                } else if (val.IsInt64()) {
                    const int64_t v = val.GetInt64();
                    if (v < std::numeric_limits<int32_t>::min() || v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
                        error = "shader variant integer out of range: " + key;
                        return false;
                    }
                    if (v < 0) {
                        entry.type  = aurora::ShaderVariantType::INT32;
                        entry.value = static_cast<uint32_t>(static_cast<int32_t>(v));
                    } else {
                        entry.type  = aurora::ShaderVariantType::UINT32;
                        entry.value = static_cast<uint32_t>(v);
                    }
                } else if (val.IsUint64()) {
                    const uint64_t v = val.GetUint64();
                    if (v > std::numeric_limits<uint32_t>::max()) {
                        error = "shader variant uint out of range: " + key;
                        return false;
                    }
                    entry.type  = aurora::ShaderVariantType::UINT32;
                    entry.value = static_cast<uint32_t>(v);
                } else if (val.IsObject() && val.HasMember("type") && val.HasMember("value") && val.MemberCount() == 2u && val["type"].IsUint() &&
                           val["value"].IsUint()) {
                    const uint32_t t = val["type"].GetUint();
                    const uint32_t v = val["value"].GetUint();
                    if (t >= static_cast<uint32_t>(aurora::ShaderVariantType::END)) {
                        error = "invalid shader variant type enum: " + key;
                        return false;
                    }
                    entry.type  = static_cast<aurora::ShaderVariantType>(t);
                    entry.value = v;
                    if (entry.type == aurora::ShaderVariantType::BOOL && entry.value > 1u) {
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

        bool IsVariantSupportedOnTarget(aurora::ShaderTarget target, const aurora::ShaderVariant &variant)
        {
            if (target != aurora::ShaderTarget::DXIL) {
                return true;
            }
            for (const auto &entry : variant.entries) {
                const std::string_view key = entry.key.GetStr();
                if ((key == "AURORA_TILE_LOCAL_READ" || key == "AURORA_TILE_DEPTH_LOCAL_READ") && entry.value != 0u) {
                    return false;
                }
            }
            return true;
        }

        bool AppendProgramJson(const rapidjson::Value       &program,
                               const TargetEnvList          &targets,
                               aurora::ShaderFileSystem     &sources,
                               aurora::ShaderUsageCollector &collector,
                               std::string                  &error)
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

            std::vector<aurora::ShaderVariant> variants;
            if (program.HasMember("variants")) {
                if (!program["variants"].IsArray() || program["variants"].Empty()) {
                    error = "invalid shader variant requirements: " + path;
                    return false;
                }
                for (const auto &v : program["variants"].GetArray()) {
                    aurora::ShaderVariant parsed;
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
                aurora::ShaderStageFlagBit stage = aurora::ShaderStageFlagBit::VS;
                if (!ParseStage(std::string_view(entryVal["stage"].GetString(), entryVal["stage"].GetStringLength()), stage)) {
                    error = "unsupported shader stage in program: " + path;
                    return false;
                }
                const std::string entryName(entryVal["name"].GetString(), entryVal["name"].GetStringLength());
                for (const auto &[targetEnum, env] : targets) {
                    for (const auto &var : variants) {
                        if (!IsVariantSupportedOnTarget(targetEnum, var)) {
                            continue;
                        }
                        aurora::ShaderUsageEntry req;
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

        bool LoadStageVariantSchema(aurora::ShaderFileSystem    &sources,
                                    const std::string           &shaderPath,
                                    aurora::ShaderVariantSchema &outSchema,
                                    bool                        &outHasSchema,
                                    std::string                 &error)
        {
            outSchema    = {};
            outHasSchema = false;

            std::string compText;
            if (sources.ReadFile(shaderPath + ".json", compText)) {
                aurora::ShaderCompanion comp;
                if (!aurora::ParseShaderCompanion(compText, comp, &error)) {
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

        std::vector<aurora::ShaderVariant> BuildVertexSwitchCombos(const aurora::ShaderVariantSchema &vsSchema,
                                                                   const aurora::ShaderVariantSchema &fsSchema)
        {
            std::vector<aurora::ShaderVariantSchema::Entry> vertexSwitches;
            std::unordered_set<std::string>                 seenVertexKeys;
            const auto                                      collect = [&](const aurora::ShaderVariantSchema &schema) {
                for (const auto &e : schema.entries) {
                    if (e.domain == aurora::ShaderVariantDomain::VERTEX && seenVertexKeys.emplace(e.key.GetStr()).second) {
                        vertexSwitches.push_back(e);
                    }
                }
            };
            collect(vsSchema);
            collect(fsSchema);

            std::vector<aurora::ShaderVariant>              combos;
            std::vector<aurora::ShaderVariantSchema::Entry> customSwitches;
            combos.emplace_back();
            const auto appendNamed = [&](std::string_view key) {
                for (const auto &sw : vertexSwitches) {
                    if (sw.key.GetStr() == key) {
                        aurora::ShaderVariant v;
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
                    aurora::ShaderVariant v;
                    for (size_t bit = 0; bit < customSwitches.size(); ++bit) {
                        if ((mask & (1u << bit)) != 0u) {
                            v.entries.push_back({customSwitches[bit].key, 1u, customSwitches[bit].type});
                        }
                    }
                    combos.push_back(std::move(v));
                }
            } else {
                for (const auto &sw : customSwitches) {
                    aurora::ShaderVariant v;
                    v.entries.push_back({sw.key, 1u, sw.type});
                    combos.push_back(std::move(v));
                }
            }
            return combos;
        }

        bool EmitMaterialUsage(const aurora::MaterialAssetData          &material,
                               const std::string                        &label,
                               const TargetEnvList                      &targets,
                               const aurora::GlobalVariantLayout        &globalLayout,
                               const std::vector<aurora::ShaderVariant> &pipelineRequests,
                               aurora::ShaderFileSystem                 &sources,
                               aurora::ShaderUsageCollector             &collector,
                               std::string                              &error)
        {
            if (!aurora::ValidateMaterialAssetData(material, error)) {
                error = label + ": " + error;
                return false;
            }

            const std::vector<aurora::ShaderVariant>  defaultPipeList{{}};
            const std::vector<aurora::ShaderVariant> &pipeList = pipelineRequests.empty() ? defaultPipeList : pipelineRequests;

            for (const auto &technique : material.techniques) {
                const auto &prog = technique.program;
                if (prog.vertex.relativePath.empty() || prog.vertex.entry.empty() || prog.fragment.relativePath.empty() ||
                    prog.fragment.entry.empty() || !prog.compute.relativePath.empty()) {
                    error = label + ": material technique requires explicit vertex and fragment shaders";
                    return false;
                }

                aurora::ShaderVariantSchema vsSchema;
                aurora::ShaderVariantSchema fsSchema;
                bool                        vsHasSchema = false;
                bool                        fsHasSchema = false;
                if (!LoadStageVariantSchema(sources, prog.vertex.relativePath, vsSchema, vsHasSchema, error) ||
                    !LoadStageVariantSchema(sources, prog.fragment.relativePath, fsSchema, fsHasSchema, error)) {
                    error = label + ": " + error;
                    return false;
                }

                if (vsHasSchema && fsHasSchema) {
                    std::unordered_set<std::string> allShaderOptionKeys;
                    for (const auto *schema : {&vsSchema, &fsSchema}) {
                        for (const auto &e : schema->entries) {
                            if (e.domain == aurora::ShaderVariantDomain::SHADER) {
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
                    aurora::ShaderStageFlagBit         stage;
                    const aurora::ShaderRef           *ref;
                    const aurora::ShaderVariantSchema *schema;
                    bool                               hasSchema;
                };
                const StageSpec stages[2] = {
                    {aurora::ShaderStageFlagBit::VS, &prog.vertex, &vsSchema, vsHasSchema},
                    {aurora::ShaderStageFlagBit::FS, &prog.fragment, &fsSchema, fsHasSchema},
                };

                for (const auto &st : stages) {
                    aurora::ShaderVariant           baseShaderOptions;
                    std::unordered_set<std::string> setKeys;
                    for (const auto &ve : prog.variant.entries) {
                        if (st.hasSchema) {
                            const auto *decl = st.schema->FindEntry(ve.key);
                            if (decl == nullptr || decl->domain != aurora::ShaderVariantDomain::SHADER) {
                                continue;
                            }
                            if (!aurora::ValidateShaderVariantValue(*decl, ve)) {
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
                            if (decl != nullptr && decl->domain == aurora::ShaderVariantDomain::SHADER && !setKeys.insert(prop.name).second) {
                                error = label + ": duplicate Material option " + prop.name;
                                return false;
                            }
                        }
                        if (!aurora::AppendMaterialShaderOptions(*st.schema, material.properties, baseShaderOptions, error)) {
                            error = label + ": " + error;
                            return false;
                        }
                    }

                    for (const auto &vCombo : vertexCombos) {
                        for (const auto &pReq : pipeList) {
                            aurora::ShaderVariant combined = baseShaderOptions;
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
                                if (!IsVariantSupportedOnTarget(targetEnum, combined)) {
                                    continue;
                                }
                                aurora::ShaderUsageEntry req;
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

        ProductStatus ResolveShaderTargets(const ShaderUsageEmitOptions &options,
                                           const ExportPreset           &preset,
                                           bool                          hasPreset,
                                           aurora::ShaderPlatform       &outPlatform,
                                           TargetEnvList                &outTargets)
        {
            asset_tool::ResolvedTargetAndShaders resolved;
            std::string                          resolveErr;
            if (!asset_tool::ResolveEffectiveTargetAndShaders(options.engineDir, options.projectDir, options.target, options.platform,
                                                              options.presetName, options.shaderTargets, resolved, resolveErr,
                                                              hasPreset ? &preset : nullptr)) {
                return asset_tool::Invalid(resolveErr);
            }
            const std::string &platformStr = resolved.platform;
            outPlatform                    = asset_tool::ParseShaderPlatformName(platformStr);
            if (outPlatform == aurora::ShaderPlatform::UNKNOWN) {
                return asset_tool::Invalid("explicit valid --platform is required for shader usage emission");
            }

            std::unordered_set<std::string> seenTargets;
            for (const auto &tName : resolved.shaderTargets) {
                aurora::ShaderTarget tEnum = aurora::ShaderTarget::END;
                if (!ParseTarget(tName, tEnum) || !IsTargetCompatible(tEnum, outPlatform)) {
                    return asset_tool::Invalid("incompatible or unknown shader target '" + tName + "' for platform '" + platformStr + "'");
                }
                if (!seenTargets.insert(tName).second) {
                    return asset_tool::Invalid("duplicate shader target: " + tName);
                }
                aurora::ShaderTargetEnvironment env = aurora::DefaultShaderEnvironment(tEnum, outPlatform);
                if (tEnum == aurora::ShaderTarget::SPIRV && !resolved.spirv.empty()) {
                    uint32_t major = 0;
                    uint32_t minor = 0;
                    if (!ParseSpirvVersion(resolved.spirv, major, minor)) {
                        return asset_tool::Invalid("invalid shader.spirv version '" + resolved.spirv + "' for target '" + resolved.canonicalTarget +
                                                   "'");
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
                            if (ov.codeFormat >= static_cast<uint32_t>(aurora::ShaderCodeFormat::END)) {
                                return asset_tool::Invalid("invalid shader codeFormat override for target: " + tName);
                            }
                            env.codeFormat = static_cast<aurora::ShaderCodeFormat>(ov.codeFormat);
                        }
                        if (!ov.profile.empty()) {
                            env.profile = ov.profile;
                        }
                        if (ov.minimumVersion != 0u) {
                            env.minimumVersion = ov.minimumVersion;
                        }
                        env.requiredCapabilities = ov.requiredCapabilities;
                        if (ov.matrixLayout >= static_cast<uint32_t>(aurora::ShaderMatrixLayout::END)) {
                            return asset_tool::Invalid("invalid shader matrixLayout override for target: " + tName);
                        }
                        env.matrixLayout = static_cast<aurora::ShaderMatrixLayout>(ov.matrixLayout);
                        env.options      = ov.options;
                    }
                }
                std::string envErr;
                if (!aurora::NormalizeShaderEnvironment(env, envErr)) {
                    return asset_tool::Invalid("invalid shader target environment for '" + tName + "': " + envErr);
                }
                outTargets.emplace_back(tEnum, std::move(env));
            }
            return {};
        }

        ProductStatus CollectMaterialShaderUsage(const ShaderUsageEmitOptions             &options,
                                                 const TargetEnvList                      &targets,
                                                 const aurora::GlobalVariantLayout        &globalLayout,
                                                 const std::vector<aurora::ShaderVariant> &pipelineRequests,
                                                 aurora::ShaderFileSystem                 &sources,
                                                 aurora::ShaderUsageCollector             &collector)
        {
            std::string err;
            bool        scannedCookedMaterials = false;
            if (!options.cookedDir.empty()) {
                const FileSystemPtr cookedFs = new NativeFileSystem(FilePath(options.cookedDir), true);
                AssetCatalog        catalog;
                bool                existed = false;
                if (!AssetCatalog::Load(cookedFs, catalog, &existed) || !existed) {
                    return asset_tool::Invalid("missing or corrupt SCAT v2 catalog.bin in cooked directory: " + options.cookedDir.string());
                }
                scannedCookedMaterials      = true;
                const std::string bundleKey = "__shader_usage_cooked__";
                AssetManager::Get()->MountOrReplaceProductBundle(cookedFs, bundleKey);
                for (const auto &entry : catalog.ToEntries()) {
                    if (entry.type != AssetTraits<aurora::Material>::ASSET_TYPE) {
                        continue;
                    }
                    AssetProductInspection inspected;
                    const auto             st = AssetManager::Get()->InspectProduct(entry.uuid, bundleKey, inspected);
                    if (!st || !inspected.payload) {
                        return asset_tool::Invalid("failed to inspect cooked material '" + entry.path + "': " + st.message);
                    }
                    BinaryInputArchive        bin(*inspected.payload);
                    aurora::MaterialAssetData matData;
                    matData.Load(bin);
                    if (!bin.IsValid()) {
                        return asset_tool::Invalid("failed to decode cooked MaterialAssetData: " + entry.path);
                    }
                    const std::string label = !entry.path.empty() ? entry.path : entry.uuid.ToString();
                    if (!EmitMaterialUsage(matData, label, targets, globalLayout, pipelineRequests, sources, collector, err)) {
                        return asset_tool::Invalid(err);
                    }
                }
            }

            if (!scannedCookedMaterials) {
                std::error_code                    ec;
                std::vector<std::filesystem::path> matFiles;
                const auto                         scanAssets = [&](const std::filesystem::path &root) {
                    if (!std::filesystem::is_directory(root, ec)) {
                        return;
                    }
                    for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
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
                        return asset_tool::IoFail("cannot read material source: " + matPath.string());
                    }
                    IMemoryArchive            mem(text.data(), text.size());
                    JsonInputArchive          ar(mem);
                    aurora::MaterialAssetData matData;
                    ar.LoadValueObject(matData);
                    if (!ar.GetError().empty()) {
                        return asset_tool::Invalid(matPath.string() + ": " + ar.GetError());
                    }
                    if (!EmitMaterialUsage(matData, matPath.string(), targets, globalLayout, pipelineRequests, sources, collector, err)) {
                        return asset_tool::Invalid(err);
                    }
                }
            }
            return {};
        }

    } // namespace

    ProductStatus EmitShaderUsage(const ShaderUsageEmitOptions &options)
    {
        if (options.projectDir.empty() || options.engineDir.empty() || options.shaderSourcesDir.empty() || options.outputUsagePath.empty()) {
            return asset_tool::Invalid("emit-shader-usage requires --project, --engine, --shader-sources, and output path");
        }

        ProjectDescriptor projectDesc;
        bool              hasProject = false;
        ExportPreset      preset;
        bool              hasPreset = false;
        std::string       err;
        if (!asset_tool::LoadProjectAndPreset(options.projectDir, options.presetName, projectDesc, hasProject, preset, hasPreset, err)) {
            return asset_tool::Invalid(err);
        }

        aurora::ShaderPlatform platform = aurora::ShaderPlatform::UNKNOWN;
        TargetEnvList          targets;
        if (const auto status = ResolveShaderTargets(options, preset, hasPreset, platform, targets); !status) {
            return status;
        }

        aurora::ShaderFileSystem sources;
        const FileSystemPtr      srcFs = new NativeFileSystem(FilePath(options.shaderSourcesDir), true);
        if (!sources.LoadBundles(*srcFs, "", &err)) {
            return asset_tool::Invalid("failed to load staged shader sources from '" + options.shaderSourcesDir.string() + "': " + err);
        }

        aurora::GlobalVariantLayout        globalLayout;
        std::vector<aurora::ShaderVariant> pipelineRequests;
        std::string                        pipeSrc;
        if (sources.ReadFile("aurora/config/pipeline_variants.json", pipeSrc)) {
            if (!globalLayout.Load(sources, "aurora/config/pipeline_variants.json", &err)) {
                return asset_tool::Invalid("failed to parse pipeline_variants.json: " + err);
            }
            const bool isMobilePlatform = platform == aurora::ShaderPlatform::ANDROID_OS || platform == aurora::ShaderPlatform::IOS ||
                                          platform == aurora::ShaderPlatform::HARMONYOS;
            const aurora::ScenePipelineProfile targetProfile =
                isMobilePlatform ? aurora::ScenePipelineProfile::MOBILE : aurora::ScenePipelineProfile::DESKTOP;
            pipelineRequests = aurora::ScenePipelineRequests(globalLayout.schema, targetProfile);
        }

        std::vector<asset_tool::LoadedResourceConfig> resourceConfigs;
        if (!asset_tool::CollectProjectResourceConfigs(options.engineDir, options.projectDir, hasProject ? &projectDesc : nullptr,
                                                       options.modulesManifest, resourceConfigs, err)) {
            return asset_tool::Invalid(err);
        }

        aurora::ShaderUsageCollector collector;
        collector.SetEnabled(true);

        // 1. Engine, plugin, and resourceModule shader program declarations (reusing cached JSON docs).
        for (const auto &cfg : resourceConfigs) {
            if (!cfg.doc.IsObject() || !cfg.doc.HasMember("resources") || !cfg.doc["resources"].IsObject()) {
                return asset_tool::Invalid("invalid resources config: " + cfg.path.string());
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
                        return asset_tool::Invalid(cfg.path.string() + ": " + err);
                    }
                }
            }
        }

        // 2. Optional <project>/configs/shader_requirements.json.
        std::error_code ec;
        const auto      reqPath = options.projectDir / "configs" / "shader_requirements.json";
        if (std::filesystem::is_regular_file(reqPath, ec)) {
            rapidjson::Document reqDoc;
            if (!asset_tool::ParseJsonFile(reqPath, reqDoc, err)) {
                return asset_tool::Invalid(err);
            }
            if (reqDoc.IsObject() && reqDoc.HasMember("programs") && reqDoc["programs"].IsArray()) {
                for (const auto &program : reqDoc["programs"].GetArray()) {
                    if (!AppendProgramJson(program, targets, sources, collector, err)) {
                        return asset_tool::Invalid(reqPath.string() + ": " + err);
                    }
                }
            }
        }

        // 3. Material usage (cooked SPRD v3 products when available, else authoring .mat files).
        if (const auto status = CollectMaterialShaderUsage(options, targets, globalLayout, pipelineRequests, sources, collector); !status) {
            return status;
        }

        // 4. Write usage JSON and optional canonical distribution.json v2 atomically.
        const auto usageParent = options.outputUsagePath.parent_path().empty() ? std::filesystem::path(".") : options.outputUsagePath.parent_path();
        std::filesystem::create_directories(usageParent, ec);
        if (ec) {
            return asset_tool::IoFail("failed to create shader usage output directory: " + ec.message());
        }
        std::filesystem::remove(options.outputUsagePath, ec);
        const FileSystemPtr usageFs = new NativeFileSystem(FilePath(usageParent));
        if (!collector.Flush(*usageFs, options.outputUsagePath.filename().string(), &err)) {
            return asset_tool::IoFail("failed to write shader usage JSON: " + err);
        }

        if (!options.outputDistributionPath.empty()) {
            const auto distParent =
                options.outputDistributionPath.parent_path().empty() ? std::filesystem::path(".") : options.outputDistributionPath.parent_path();
            ec.clear();
            std::filesystem::create_directories(distParent, ec);
            if (ec) {
                return asset_tool::IoFail("failed to create distribution.json directory: " + ec.message());
            }
            aurora::ShaderDistributionManifest manifest;
            manifest.platform = platform;
            for (const auto &[tEnum, env] : targets) {
                const std::string dirName = aurora::ShaderTargetDirName(static_cast<uint32_t>(tEnum));
                manifest.targets.push_back(dirName);
                manifest.environments.emplace(dirName, env);
            }
            std::string body = aurora::SerializeShaderDistributionJson(manifest);
            body.push_back('\n');
            const FileSystemPtr distFs = new NativeFileSystem(FilePath(distParent));
            const auto          saved  = SaveAtomic(distFs, FilePath(options.outputDistributionPath.filename()), body);
            if (!saved) {
                return asset_tool::IoFail("failed to write distribution.json: " + saved.status.message);
            }
        }

        LOG_I(TAG, "emitted %zu shader usage entries to '%s'", collector.Size(), options.outputUsagePath.string().c_str());
        return {};
    }

} // namespace sky
