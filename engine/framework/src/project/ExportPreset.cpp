//
// Created on 2026/10/12.
//

#include <framework/project/ExportPreset.h>

#include <core/archive/FileArchive.h>
#include <core/archive/StreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/file/PackageFormat.h>
#include <core/type/TypeInfo.h>
#include <core/util/Uuid.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/serialization/SerializationUtil.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <set>
#include <sstream>
#include <string_view>

namespace sky {

    namespace {

        const ContainerInfo *SequenceInfo(const serialize::TypeMemberNode &member)
        {
            const ContainerInfo *container = member.info != nullptr ? member.info->containerInfo : nullptr;
            if (container != nullptr && container->sequenceView != nullptr) {
                return container;
            }
            return nullptr;
        }

        bool ValidNonEmptyString(std::string_view value)
        {
            return !value.empty() && value.find('\0') == std::string_view::npos;
        }

        bool IsTargetCompatibleWithPlatform(std::string_view target, std::string_view platform)
        {
            if (target == "metal") {
                return platform == "macos" || platform == "ios";
            }
            if (target == "d3d12") {
                return platform == "windows";
            }
            if (target == "vulkan") {
                return platform == "windows" || platform == "macos" || platform == "android" ||
                       platform == "linux" || platform == "harmonyos";
            }
            return false;
        }

        bool ValidShaderEnvironments(const ExportPreset &preset)
        {
            std::set<std::string> selectedSet;
            if (preset.shaderTargets.empty()) {
                if (preset.platform == "macos" || preset.platform == "ios") {
                    selectedSet.insert("metal");
                } else {
                    selectedSet.insert("vulkan");
                    if (preset.platform == "windows") {
                        selectedSet.insert("d3d12");
                    }
                }
            } else {
                for (const auto &target : preset.shaderTargets) {
                    if (!IsTargetCompatibleWithPlatform(target, preset.platform) || !selectedSet.insert(target).second) {
                        return false;
                    }
                }
            }
            std::set<std::string> envTargets;
            for (const auto &value : preset.shaderEnvironments) {
                if (!IsTargetCompatibleWithPlatform(value.target, preset.platform) || !selectedSet.contains(value.target) ||
                    !envTargets.insert(value.target).second || value.matrixLayout > 1 ||
                    (!value.profile.empty() && !ValidNonEmptyString(value.profile))) {
                    return false;
                }
                if (value.codeFormat && (value.target == "vulkan"  ? value.codeFormat != 1
                                         : value.target == "metal" ? value.codeFormat != 2 && value.codeFormat != 4
                                                                   : value.codeFormat != 3)) {
                    return false;
                }
                if (std::any_of(value.options.begin(), value.options.end(),
                                [](const auto &option) { return !ValidNonEmptyString(option); })) {
                    return false;
                }
            }
            return true;
        }

        bool ValidOrientation(std::string_view value)
        {
            return value == "default" || value == "landscape" || value == "portrait" || value == "auto_rotation" ||
                   value == "auto_rotation_landscape" || value == "auto_rotation_portrait";
        }

        bool ValidPresetOrientation(const ExportPreset &preset)
        {
            return ValidOrientation(preset.orientation) &&
                   (preset.orientation == "default" || preset.orientation == "landscape" || preset.platform == "android" ||
                    preset.platform == "harmonyos" || preset.platform == "ios");
        }

        bool ValidAssetPackaging(std::string_view value)
        {
            return value == "loose" || value == "pkg";
        }

        bool ValidShaderCachePackaging(std::string_view value)
        {
            return value == "embedded" || value == "separate" || value == "none";
        }

        bool ValidChunksAndRoots(const ExportPreset &preset)
        {
            for (const auto &root : preset.extraRoots) {
                if (!ValidNonEmptyString(root)) {
                    return false;
                }
            }
            std::set<std::string> chunkNames;
            for (const auto &chunk : preset.chunks) {
                if (!IsValidPackageGroupName(chunk.name) || chunk.name == "base" || chunk.name == "shaders" ||
                    !chunkNames.insert(chunk.name).second) {
                    return false;
                }
                if (chunk.roots.empty() && chunk.pathPrefixes.empty()) {
                    return false;
                }
                for (const auto &root : chunk.roots) {
                    if (!ValidNonEmptyString(root)) {
                        return false;
                    }
                }
                for (const auto &prefix : chunk.pathPrefixes) {
                    if (!ValidNonEmptyString(prefix)) {
                        return false;
                    }
                }
            }
            return true;
        }

        bool ValidPackagingSettings(const ExportPreset &preset)
        {
            return ValidAssetPackaging(preset.assetPackaging) && ValidShaderCachePackaging(preset.shaderCachePackaging) &&
                   ValidChunksAndRoots(preset);
        }

        bool ValidPreset(const ExportPreset &preset)
        {
            return ValidPresetOrientation(preset) && ValidShaderEnvironments(preset) && ValidPackagingSettings(preset);
        }

        void CanonicalizeOptions(std::vector<std::string> &options)
        {
            std::sort(options.begin(), options.end());
            options.erase(std::unique(options.begin(), options.end()), options.end());
        }

        void SaveShaderEnvironment(const ExportPresetShaderEnvironment &value, JsonOutputArchive &ar)
        {
            ar.StartObject();
            if (value.codeFormat) {
                ar.Key("codeFormat");
                ar.SaveValue(value.codeFormat);
            }
            if (!value.profile.empty()) {
                ar.Key("profile");
                ar.SaveValue(value.profile);
            }
            if (value.minimumVersion) {
                ar.Key("minimumVersion");
                ar.SaveValue(value.minimumVersion);
            }
            if (value.requiredCapabilities) {
                ar.Key("requiredCapabilities");
                ar.SaveValue(value.requiredCapabilities);
            }
            if (value.matrixLayout) {
                ar.Key("matrixLayout");
                ar.SaveValue(value.matrixLayout);
            }
            ar.Key("options");
            ar.StartArray();
            for (const auto &option : value.options) {
                ar.SaveValue(option);
            }
            ar.EndArray();
            ar.EndObject();
        }

        bool LoadShaderEnvironment(ExportPresetShaderEnvironment &out, const JsonInputArchive::Value &json)
        {
            if (!json.IsObject()) {
                return false;
            }
            std::set<std::string> fields;
            for (const auto &field : json.GetObject()) {
                const std::string key(field.name.GetString(), field.name.GetStringLength());
                const auto       &value = field.value;
                if (!fields.insert(key).second) {
                    return false;
                }
                if (key == "profile") {
                    if (!value.IsString()) {
                        return false;
                    }
                    out.profile.assign(value.GetString(), value.GetStringLength());
                    if (!ValidNonEmptyString(out.profile)) {
                        return false;
                    }
                } else if (key == "options") {
                    if (!value.IsArray()) {
                        return false;
                    }
                    for (const auto &option : value.GetArray()) {
                        if (!option.IsString()) {
                            return false;
                        }
                        out.options.emplace_back(option.GetString(), option.GetStringLength());
                    }
                    CanonicalizeOptions(out.options);
                } else if (key == "requiredCapabilities") {
                    if (!value.IsUint64()) {
                        return false;
                    }
                    out.requiredCapabilities = value.GetUint64();
                } else {
                    if (!value.IsUint()) {
                        return false;
                    }
                    if (key == "codeFormat") {
                        out.codeFormat = value.GetUint();
                        if (!out.codeFormat) {
                            return false;
                        }
                    } else if (key == "minimumVersion") {
                        out.minimumVersion = value.GetUint();
                    } else if (key == "matrixLayout") {
                        out.matrixLayout = value.GetUint();
                    } else {
                        return false;
                    }
                }
            }
            return true;
        }

        void SaveChunkRule(const ExportPresetChunkRule &value, JsonOutputArchive &ar)
        {
            ar.StartObject();
            ar.Key("name");
            ar.SaveValue(value.name);
            ar.Key("roots");
            ar.StartArray();
            for (const auto &root : value.roots) {
                ar.SaveValue(root);
            }
            ar.EndArray();
            ar.Key("pathPrefixes");
            ar.StartArray();
            for (const auto &prefix : value.pathPrefixes) {
                ar.SaveValue(prefix);
            }
            ar.EndArray();
            ar.EndObject();
        }

        bool LoadChunkRule(ExportPresetChunkRule &out, const JsonInputArchive::Value &json)
        {
            if (!json.IsObject()) {
                return false;
            }
            std::set<std::string> fields;
            for (const auto &field : json.GetObject()) {
                const std::string key(field.name.GetString(), field.name.GetStringLength());
                const auto       &value = field.value;
                if (!fields.insert(key).second) {
                    return false;
                }
                if (key == "name") {
                    if (!value.IsString()) {
                        return false;
                    }
                    out.name.assign(value.GetString(), value.GetStringLength());
                } else if (key == "roots" || key == "pathPrefixes") {
                    if (!value.IsArray()) {
                        return false;
                    }
                    auto &dest = (key == "roots") ? out.roots : out.pathPrefixes;
                    for (const auto &item : value.GetArray()) {
                        if (!item.IsString()) {
                            return false;
                        }
                        dest.emplace_back(item.GetString(), item.GetStringLength());
                    }
                } else {
                    return false;
                }
            }
            return true;
        }

        bool ParseCacheVariableValue(const JsonInputArchive::Value &jsonValue, std::string &out)
        {
            if (jsonValue.IsString()) {
                out.assign(jsonValue.GetString(), jsonValue.GetStringLength());
                return out.find('\0') == std::string::npos;
            }
            if (jsonValue.IsBool()) {
                out = jsonValue.GetBool() ? "ON" : "OFF";
                return true;
            }
            if (jsonValue.IsInt64()) {
                out = std::to_string(jsonValue.GetInt64());
                return true;
            }
            if (jsonValue.IsUint64()) {
                out = std::to_string(jsonValue.GetUint64());
                return true;
            }
            if (jsonValue.IsDouble()) {
                const double v = jsonValue.GetDouble();
                if (!std::isfinite(v)) {
                    return false;
                }
                std::ostringstream ss;
                ss << v;
                out = ss.str();
                return true;
            }
            return false;
        }

        bool ParseStringArray(const JsonInputArchive::Value &json, std::vector<std::string> &out)
        {
            if (!json.IsArray()) {
                return false;
            }
            out.clear();
            for (const auto &item : json.GetArray()) {
                if (!item.IsString()) {
                    return false;
                }
                std::string s(item.GetString(), item.GetStringLength());
                if (s.find('\0') != std::string::npos) {
                    return false;
                }
                out.push_back(std::move(s));
            }
            return true;
        }

        // Applies JSON object members onto `value` (used for both `defaults` and preset overlays).
        bool ApplyPresetJsonObject(ExportPreset &value, const JsonInputArchive::Value &obj)
        {
            if (!obj.IsObject()) {
                return false;
            }
            for (const auto &member : obj.GetObject()) {
                const std::string_view key(member.name.GetString(), member.name.GetStringLength());
                const auto            &json = member.value;

                if (key == "name") {
                    if (!json.IsString()) return false;
                    value.name.assign(json.GetString(), json.GetStringLength());
                } else if (key == "platform") {
                    if (!json.IsString()) return false;
                    value.platform.assign(json.GetString(), json.GetStringLength());
                } else if (key == "cookTarget") {
                    if (!json.IsString()) return false;
                    value.cookTarget.assign(json.GetString(), json.GetStringLength());
                } else if (key == "variant") {
                    if (!json.IsString()) return false;
                    value.variant.assign(json.GetString(), json.GetStringLength());
                } else if (key == "orientation") {
                    if (!json.IsString()) return false;
                    std::string s(json.GetString(), json.GetStringLength());
                    if (!ValidOrientation(s)) return false;
                    value.orientation = std::move(s);
                } else if (key == "bundleId") {
                    if (!json.IsString()) return false;
                    value.bundleId.assign(json.GetString(), json.GetStringLength());
                } else if (key == "versionName") {
                    if (!json.IsString()) return false;
                    value.versionName.assign(json.GetString(), json.GetStringLength());
                } else if (key == "versionCode") {
                    if (!json.IsInt()) return false;
                    value.versionCode = json.GetInt();
                } else if (key == "signing") {
                    if (!json.IsString()) return false;
                    value.signing.assign(json.GetString(), json.GetStringLength());
                } else if (key == "bundle") {
                    if (!json.IsBool()) return false;
                    value.bundle = json.GetBool();
                } else if (key == "team") {
                    if (!json.IsString()) return false;
                    value.team.assign(json.GetString(), json.GetStringLength());
                } else if (key == "signingIdentity") {
                    if (!json.IsString()) return false;
                    value.signingIdentity.assign(json.GetString(), json.GetStringLength());
                } else if (key == "provisioningProfile") {
                    if (!json.IsString()) return false;
                    value.provisioningProfile.assign(json.GetString(), json.GetStringLength());
                } else if (key == "worlds") {
                    if (!ParseStringArray(json, value.worlds)) return false;
                } else if (key == "extraRoots") {
                    if (!ParseStringArray(json, value.extraRoots)) return false;
                } else if (key == "chunks") {
                    if (json.IsNull()) {
                        value.chunks.clear();
                    } else if (json.IsArray()) {
                        value.chunks.clear();
                        for (const auto &elem : json.GetArray()) {
                            ExportPresetChunkRule rule;
                            if (!LoadChunkRule(rule, elem)) {
                                return false;
                            }
                            value.chunks.push_back(std::move(rule));
                        }
                    } else {
                        return false;
                    }
                } else if (key == "shaderTargets") {
                    if (!ParseStringArray(json, value.shaderTargets)) return false;
                } else if (key == "shaderEnvironments") {
                    if (json.IsNull()) {
                        value.shaderEnvironments.clear();
                    } else if (json.IsObject()) {
                        value.shaderEnvironments.clear();
                        for (const auto &entry : json.GetObject()) {
                            ExportPresetShaderEnvironment item;
                            item.target.assign(entry.name.GetString(), entry.name.GetStringLength());
                            if (!LoadShaderEnvironment(item, entry.value)) {
                                return false;
                            }
                            value.shaderEnvironments.push_back(std::move(item));
                        }
                    } else {
                        return false;
                    }
                } else if (key == "abis") {
                    if (!ParseStringArray(json, value.abis)) return false;
                } else if (key == "keystore") {
                    if (!json.IsString()) return false;
                    value.keystore.assign(json.GetString(), json.GetStringLength());
                } else if (key == "compileSdk") {
                    if (!json.IsInt()) return false;
                    value.compileSdk = json.GetInt();
                } else if (key == "minSdk") {
                    if (!json.IsInt()) return false;
                    value.minSdk = json.GetInt();
                } else if (key == "targetSdk") {
                    if (!json.IsInt()) return false;
                    value.targetSdk = json.GetInt();
                } else if (key == "ndkVersion") {
                    if (!json.IsString()) return false;
                    value.ndkVersion.assign(json.GetString(), json.GetStringLength());
                } else if (key == "packing") {
                    if (!json.IsString()) return false;
                    value.packing.assign(json.GetString(), json.GetStringLength());
                } else if (key == "assetPackaging") {
                    if (!json.IsString()) return false;
                    std::string s(json.GetString(), json.GetStringLength());
                    if (!ValidAssetPackaging(s)) return false;
                    value.assetPackaging = std::move(s);
                } else if (key == "assetPackagingVolumeBytes") {
                    if (!json.IsUint64()) return false;
                    value.assetPackagingVolumeBytes = json.GetUint64();
                } else if (key == "shaderCachePackaging") {
                    if (!json.IsString()) return false;
                    std::string s(json.GetString(), json.GetStringLength());
                    if (!ValidShaderCachePackaging(s)) return false;
                    value.shaderCachePackaging = std::move(s);
                } else if (key == "cacheVariables") {
                    if (!json.IsObject()) return false;
                    for (const auto &entry : json.GetObject()) {
                        std::string k(entry.name.GetString(), entry.name.GetStringLength());
                        std::string v;
                        if (!ParseCacheVariableValue(entry.value, v)) {
                            return false;
                        }
                        auto existing = std::find_if(value.cacheVariables.begin(), value.cacheVariables.end(),
                                                     [&](const ExportPresetCacheVariable &cv) { return cv.key == k; });
                        if (existing != value.cacheVariables.end()) {
                            existing->value = std::move(v);
                        } else {
                            value.cacheVariables.push_back({std::move(k), std::move(v)});
                        }
                    }
                } else if (key == "compileDefinitions") {
                    if (!ParseStringArray(json, value.compileDefinitions)) return false;
                } else if (key == "compileFlags") {
                    if (!ParseStringArray(json, value.compileFlags)) return false;
                } else if (key == "extraConfigureArgs") {
                    if (!ParseStringArray(json, value.extraConfigureArgs)) return false;
                } else if (key == "extraBuildArgs") {
                    if (!ParseStringArray(json, value.extraBuildArgs)) return false;
                }
            }
            return true;
        }

        // Flat object form driven by registered members (cacheVariables & shaderEnvironments stay JSON objects).
        void SavePreset(const ExportPreset &value, JsonOutputArchive &ar)
        {
            const Uuid      typeId = TypeInfo<ExportPreset>::RegisteredId();
            const TypeNode *node   = GetTypeNode(typeId);
            ar.StartObject();
            for (const auto &entry : node->members) {
                const std::string name(entry.first);
                const auto       &member = entry.second;
                Any               field  = GetValueRawConst(&value, typeId, name);
                ar.Key(name.c_str());
                if (const ContainerInfo *container = SequenceInfo(member)) {
                    SequenceVisitor visitor(container, field.Data());
                    const size_t    count = visitor.Count();
                    if (container->valueType == TypeInfo<ExportPresetCacheVariable>::RegisteredId()) {
                        ar.StartObject();
                        for (size_t i = 0; i < count; ++i) {
                            const auto *item = static_cast<const ExportPresetCacheVariable *>(visitor.GetByIndex(i));
                            ar.Key(item->key.c_str());
                            ar.SaveValue(item->value);
                        }
                        ar.EndObject();
                    } else if (container->valueType == TypeInfo<ExportPresetShaderEnvironment>::RegisteredId()) {
                        ar.StartObject();
                        for (size_t i = 0; i < count; ++i) {
                            auto item = *static_cast<const ExportPresetShaderEnvironment *>(visitor.GetByIndex(i));
                            CanonicalizeOptions(item.options);
                            ar.Key(item.target.c_str());
                            SaveShaderEnvironment(item, ar);
                        }
                        ar.EndObject();
                    } else if (container->valueType == TypeInfo<ExportPresetChunkRule>::RegisteredId()) {
                        ar.StartArray();
                        for (size_t i = 0; i < count; ++i) {
                            const auto *item = static_cast<const ExportPresetChunkRule *>(visitor.GetByIndex(i));
                            SaveChunkRule(*item, ar);
                        }
                        ar.EndArray();
                    } else {
                        ar.StartArray();
                        for (size_t i = 0; i < count; ++i) {
                            ar.SaveValueObject(visitor.GetByIndex(i), visitor.GetValueType());
                        }
                        ar.EndArray();
                    }
                } else {
                    ar.SaveValueObject(field.Data(), member.info->registeredId);
                }
            }
            ar.EndObject();
        }

        bool LoadPreset(ExportPreset &value, JsonInputArchive &ar)
        {
            rapidjson::Document tmp;
            // Rebuild current object value via ForEachMember is not needed when LoadPresets parses rapidjson directly;
            // keep reflection JsonLoad path working by constructing an object view from archive members.
            auto &alloc = tmp.GetAllocator();
            tmp.SetObject();
            ar.ForEachMember([&](const std::string &key, const JsonInputArchive::Value &json) {
                rapidjson::Value k(key.c_str(), static_cast<rapidjson::SizeType>(key.size()), alloc);
                rapidjson::Value v;
                v.CopyFrom(json, alloc);
                tmp.AddMember(k, v, alloc);
            });
            return ApplyPresetJsonObject(value, tmp) && ValidPreset(value);
        }

        bool LoadPresetsFromDocument(ExportPresets &out, const rapidjson::Document &doc)
        {
            if (doc.IsArray()) {
                out.hasDefaults = false;
                for (const auto &elem : doc.GetArray()) {
                    ExportPreset preset;
                    if (!ApplyPresetJsonObject(preset, elem) || !ValidPreset(preset)) {
                        return false;
                    }
                    out.presets.push_back(std::move(preset));
                }
                return true;
            }
            if (!doc.IsObject() || !doc.HasMember("presets") || !doc["presets"].IsArray()) {
                return false;
            }
            if (doc.HasMember("defaults")) {
                if (!doc["defaults"].IsObject()) {
                    return false;
                }
                out.hasDefaults = true;
                if (!ApplyPresetJsonObject(out.defaults, doc["defaults"])) {
                    return false;
                }
            }
            for (const auto &elem : doc["presets"].GetArray()) {
                ExportPreset preset = out.hasDefaults ? out.defaults : ExportPreset{};
                if (!ApplyPresetJsonObject(preset, elem) || !ValidPreset(preset)) {
                    return false;
                }
                out.presets.push_back(std::move(preset));
            }
            return true;
        }

        bool LoadPresets(ExportPresets &value, JsonInputArchive &ar)
        {
            if (ar.IsRootArray()) {
                const uint32_t count = ar.StartRootArray();
                for (uint32_t i = 0; i < count; ++i) {
                    ExportPreset preset;
                    if (!LoadPreset(preset, ar)) {
                        return false;
                    }
                    ar.NextArrayElement();
                    value.presets.emplace_back(std::move(preset));
                }
                ar.End();
                return true;
            }
            if (!ar.HasMember("presets")) {
                return false;
            }
            rapidjson::Document doc;
            auto               &alloc = doc.GetAllocator();
            doc.SetObject();
            ar.ForEachMember([&](const std::string &key, const JsonInputArchive::Value &json) {
                rapidjson::Value k(key.c_str(), static_cast<rapidjson::SizeType>(key.size()), alloc);
                rapidjson::Value v;
                v.CopyFrom(json, alloc);
                doc.AddMember(k, v, alloc);
            });
            return LoadPresetsFromDocument(value, doc);
        }

        void SavePresets(const ExportPresets &value, JsonOutputArchive &ar)
        {
            if (value.hasDefaults) {
                ar.StartObject();
                ar.Key("defaults");
                SavePreset(value.defaults, ar);
                ar.Key("presets");
                ar.StartArray();
                for (const auto &preset : value.presets) {
                    SavePreset(preset, ar);
                }
                ar.EndArray();
                ar.EndObject();
                return;
            }
            ar.StartArray();
            for (const auto &preset : value.presets) {
                SavePreset(preset, ar);
            }
            ar.EndArray();
        }

    } // namespace

    const ExportPreset *ExportPresets::Find(const std::string &name) const
    {
        for (const auto &preset : presets) {
            if (preset.name == name) {
                return &preset;
            }
        }
        return nullptr;
    }

    bool ExportPresets::Load(const std::string &path)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) {
            return false;
        }
        const std::string   text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        rapidjson::Document doc;
        doc.Parse(text.c_str(), text.size());
        if (doc.HasParseError()) {
            return false;
        }
        ExportPresets loaded;
        if (!LoadPresetsFromDocument(loaded, doc)) {
            return false;
        }
        hasDefaults = loaded.hasDefaults;
        defaults    = std::move(loaded.defaults);
        presets     = std::move(loaded.presets);
        return true;
    }

    bool ExportPresets::Save(const std::string &path) const
    {
        for (const auto &preset : presets) {
            if (!ValidPreset(preset)) {
                return false;
            }
        }
        std::ostringstream oss;
        {
            OStreamArchive    memOut(oss);
            JsonOutputArchive json(memOut);
            SavePresets(*this, json);
        }
        const std::string payload = oss.str();
        const FilePath dest(path);
        const FilePath parent = dest.Parent();
        const FilePath name(dest.FileName());
        if (name.GetStr().empty()) {
            return false;
        }
        const NativeFileSystemPtr fs = parent.GetStr().empty() ? NativeFileSystemPtr(new NativeFileSystem(FilePath("."), false))
                                                               : NativeFileSystem::Create(parent);
        if (!fs) {
            return false;
        }
        const FilePath tmp(name.GetStr() + "." + Uuid::Create().ToString() + ".tmp");
        const auto     bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(payload.data()), payload.size());
        if (!fs->WriteFileExclusive(tmp, bytes) || !fs->ReplaceFileAtomic(tmp, name)) {
            (void)fs->RemoveFile(tmp);
            return false;
        }
        return true;
    }

    void RegisterExportPresetReflection(SerializationContext *context)
    {
        context->Register<ExportPresetCacheVariable>("ExportPresetCacheVariable")
            .Member<&ExportPresetCacheVariable::key>("key")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Key")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(1))
            .Member<&ExportPresetCacheVariable::value>("value")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Value")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(2));

        context->Register<ExportPresetShaderEnvironment>("ExportPresetShaderEnvironment")
            .Member<&ExportPresetShaderEnvironment::target>("target")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Target (vulkan|metal|d3d12)")))
            .Member<&ExportPresetShaderEnvironment::codeFormat>("codeFormat")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Code Format (0 = target default)")))
            .Member<&ExportPresetShaderEnvironment::profile>("profile")
            .Member<&ExportPresetShaderEnvironment::minimumVersion>("minimumVersion")
            .Member<&ExportPresetShaderEnvironment::requiredCapabilities>("requiredCapabilities")
            .Member<&ExportPresetShaderEnvironment::matrixLayout>("matrixLayout")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Matrix Layout (0 = column, 1 = row)")))
            .Member<&ExportPresetShaderEnvironment::options>("options");

        context->Register<ExportPresetChunkRule>("ExportPresetChunkRule")
            .Member<&ExportPresetChunkRule::name>("name")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Chunk Name")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(1))
            .Member<&ExportPresetChunkRule::roots>("roots")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Root Assets")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(2))
            .Member<&ExportPresetChunkRule::pathPrefixes>("pathPrefixes")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Path Prefixes")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(3));

        context->Register<ExportPreset>("ExportPreset")
            .Member<&ExportPreset::name>("name")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Name")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(1))
            .Member<&ExportPreset::platform>("platform")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Platform")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Identity")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(2))
            .Member<&ExportPreset::cookTarget>("cookTarget")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Cook Target (optional)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Identity")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(3))
            .Member<&ExportPreset::variant>("variant")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Variant")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Identity")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(4))
            .Member<&ExportPreset::bundleId>("bundleId")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Bundle Id")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Identity")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(5))
            .Member<&ExportPreset::versionName>("versionName")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Version Name")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Identity")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(6))
            .Member<&ExportPreset::versionCode>("versionCode")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Version Code")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Identity")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(7))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(0.0f))
            .Member<&ExportPreset::orientation>("orientation")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Orientation")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Mobile")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(8))
            .Property(static_cast<uint32_t>(CommonPropertyKey::TOOLTIP),
                      Any(std::string_view("landscape (default), portrait, auto_rotation, auto_rotation_landscape, auto_rotation_portrait")))
            .Member<&ExportPreset::worlds>("worlds")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Worlds (asset paths)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Content")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(20))
            .Member<&ExportPreset::extraRoots>("extraRoots")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Extra Roots (paths/UUIDs/prefixes)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Content")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(21))
            .Member<&ExportPreset::chunks>("chunks")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Delivery Chunks")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Content")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(22))
            .Member<&ExportPreset::signing>("signing")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Signing (auto|off)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Apple")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(30))
            .Member<&ExportPreset::bundle>("bundle")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("macOS .app Bundle")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Apple")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(31))
            .Member<&ExportPreset::team>("team")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Team Id")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Apple")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(32))
            .Member<&ExportPreset::signingIdentity>("signingIdentity")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Signing Identity")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Apple")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(33))
            .Member<&ExportPreset::provisioningProfile>("provisioningProfile")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Provisioning Profile")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Apple")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(34))
            .Member<&ExportPreset::abis>("abis")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("ABIs")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Android")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(40))
            .Member<&ExportPreset::keystore>("keystore")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Keystore")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Android")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(41))
            .Member<&ExportPreset::compileSdk>("compileSdk")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Compile SDK")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Android")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(42))
            .Member<&ExportPreset::minSdk>("minSdk")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Min SDK")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Android")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(43))
            .Member<&ExportPreset::targetSdk>("targetSdk")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Target SDK")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Android")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(44))
            .Member<&ExportPreset::ndkVersion>("ndkVersion")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("NDK Version")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Android")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(45))
            .Member<&ExportPreset::packing>("packing")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Module Packing (dynamic|static)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(46))
            .Member<&ExportPreset::assetPackaging>("assetPackaging")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Asset Packaging (loose|pkg)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(47))
            .Member<&ExportPreset::assetPackagingVolumeBytes>("assetPackagingVolumeBytes")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Asset Pkg Volume Bytes (0 = single)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(48))
            .Member<&ExportPreset::shaderCachePackaging>("shaderCachePackaging")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Shader Cache Packaging (embedded|separate|none)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(49))
            .Member<&ExportPreset::shaderTargets>("shaderTargets")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Shader Targets (vulkan|metal|d3d12)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(50))
            .Member<&ExportPreset::shaderEnvironments>("shaderEnvironments")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Shader Environments")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(51))
            .Member<&ExportPreset::cacheVariables>("cacheVariables")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Cache Variables")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(52))
            .Member<&ExportPreset::compileDefinitions>("compileDefinitions")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Compile Definitions")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(53))
            .Member<&ExportPreset::compileFlags>("compileFlags")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Compile Flags")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(54))
            .Member<&ExportPreset::extraConfigureArgs>("extraConfigureArgs")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Extra Configure Args")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(55))
            .Member<&ExportPreset::extraBuildArgs>("extraBuildArgs")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string_view("Extra Build Args")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string_view("Build")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(56))
            .JsonSave<&SavePreset>()
            .JsonLoad<&LoadPreset>();

        context->Register<ExportPresets>("ExportPresets")
            .Member<&ExportPresets::presets>("presets")
            .JsonSave<&SavePresets>()
            .JsonLoad<&LoadPresets>();
    }

} // namespace sky
