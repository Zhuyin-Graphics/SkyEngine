//
// Created on 2026/10/12.
//

#include <framework/project/ExportPreset.h>

#include "asset/AssetIoInternal.h"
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
#include <filesystem>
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

        bool ReadValidatedString(const JsonInputArchive::Value &json, std::string &out, bool (*validate)(std::string_view) = nullptr)
        {
            if (!json.IsString()) {
                return false;
            }
            const std::string_view sv(json.GetString(), json.GetStringLength());
            if (validate != nullptr && !validate(sv)) {
                return false;
            }
            out.assign(sv);
            return true;
        }

        struct StringField {
            std::string_view key;
            std::string ExportPreset::*member;
            bool (*validate)(std::string_view) = nullptr;
        };

        struct IntField {
            std::string_view key;
            int ExportPreset::*member;
        };

        struct StringArrayField {
            std::string_view key;
            std::vector<std::string> ExportPreset::*member;
        };

        template <typename FieldT, size_t N>
        const FieldT *FindField(const FieldT (&table)[N], std::string_view key)
        {
            for (const auto &entry : table) {
                if (entry.key == key) {
                    return &entry;
                }
            }
            return nullptr;
        }

        // Applies JSON object members onto `value` (used for both `defaults` and preset overlays).
        bool ApplyPresetJsonObject(ExportPreset &value, const JsonInputArchive::Value &obj)
        {
            if (!obj.IsObject()) {
                return false;
            }
            static constexpr StringField STRING_FIELDS[] = {
                {"name",                 &ExportPreset::name,                 nullptr},
                {"platform",             &ExportPreset::platform,             nullptr},
                {"cookTarget",           &ExportPreset::cookTarget,           nullptr},
                {"variant",              &ExportPreset::variant,              nullptr},
                {"orientation",          &ExportPreset::orientation,          &ValidOrientation},
                {"bundleId",             &ExportPreset::bundleId,             nullptr},
                {"versionName",          &ExportPreset::versionName,          nullptr},
                {"signing",              &ExportPreset::signing,              nullptr},
                {"team",                 &ExportPreset::team,                 nullptr},
                {"signingIdentity",      &ExportPreset::signingIdentity,      nullptr},
                {"provisioningProfile",  &ExportPreset::provisioningProfile,  nullptr},
                {"keystore",             &ExportPreset::keystore,             nullptr},
                {"ndkVersion",           &ExportPreset::ndkVersion,           nullptr},
                {"packing",              &ExportPreset::packing,              nullptr},
                {"assetPackaging",       &ExportPreset::assetPackaging,       &ValidAssetPackaging},
                {"shaderCachePackaging", &ExportPreset::shaderCachePackaging, &ValidShaderCachePackaging},
            };
            static constexpr IntField INT_FIELDS[] = {
                {"versionCode", &ExportPreset::versionCode},
                {"compileSdk",  &ExportPreset::compileSdk},
                {"minSdk",      &ExportPreset::minSdk},
                {"targetSdk",   &ExportPreset::targetSdk},
            };
            static constexpr StringArrayField STRING_ARRAY_FIELDS[] = {
                {"worlds",             &ExportPreset::worlds},
                {"extraRoots",         &ExportPreset::extraRoots},
                {"shaderTargets",      &ExportPreset::shaderTargets},
                {"abis",               &ExportPreset::abis},
                {"compileDefinitions", &ExportPreset::compileDefinitions},
                {"compileFlags",       &ExportPreset::compileFlags},
                {"extraConfigureArgs", &ExportPreset::extraConfigureArgs},
                {"extraBuildArgs",     &ExportPreset::extraBuildArgs},
            };

            for (const auto &member : obj.GetObject()) {
                const std::string_view key(member.name.GetString(), member.name.GetStringLength());
                const auto            &json = member.value;

                if (const auto *sf = FindField(STRING_FIELDS, key); sf != nullptr) {
                    if (!ReadValidatedString(json, value.*(sf->member), sf->validate)) {
                        return false;
                    }
                    continue;
                }
                if (const auto *inf = FindField(INT_FIELDS, key); inf != nullptr) {
                    if (!json.IsInt()) {
                        return false;
                    }
                    value.*(inf->member) = json.GetInt();
                    continue;
                }
                if (const auto *af = FindField(STRING_ARRAY_FIELDS, key); af != nullptr) {
                    if (!ParseStringArray(json, value.*(af->member))) {
                        return false;
                    }
                    continue;
                }
                if (key == "bundle") {
                    if (!json.IsBool()) {
                        return false;
                    }
                    value.bundle = json.GetBool();
                } else if (key == "assetPackagingVolumeBytes") {
                    if (!json.IsUint64()) {
                        return false;
                    }
                    value.assetPackagingVolumeBytes = json.GetUint64();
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
                } else if (key == "cacheVariables") {
                    if (!json.IsObject()) {
                        return false;
                    }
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

        void CopyArchiveObjectToDocument(JsonInputArchive &ar, rapidjson::Document &doc)
        {
            auto &alloc = doc.GetAllocator();
            doc.SetObject();
            ar.ForEachMember([&](const std::string &key, const JsonInputArchive::Value &json) {
                rapidjson::Value k(key.c_str(), static_cast<rapidjson::SizeType>(key.size()), alloc);
                rapidjson::Value v;
                v.CopyFrom(json, alloc);
                doc.AddMember(k, v, alloc);
            });
        }

        bool LoadPreset(ExportPreset &value, JsonInputArchive &ar)
        {
            rapidjson::Document tmp;
            CopyArchiveObjectToDocument(ar, tmp);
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
            CopyArchiveObjectToDocument(ar, doc);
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

        template <auto Member>
        MemberFactory<ExportPreset> RegPresetField(TypeFactory<ExportPreset> &preset,
                                                   std::string_view           name,
                                                   std::string_view           label,
                                                   std::string_view           category,
                                                   int                        order)
        {
            auto field = preset.Member<Member>(name).Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(label));
            if (!category.empty()) {
                field.Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(category));
            }
            field.Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(order));
            return field;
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
        std::ifstream in(ToNativeFsPath(std::filesystem::path(path)), std::ios::binary);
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
        const FileSystemPtr fs = parent.GetStr().empty() ? FileSystemPtr(new NativeFileSystem(FilePath("."), false))
                                                         : FileSystemPtr(NativeFileSystem::Create(parent));
        const auto          bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(payload.data()), payload.size());
        return asset_io::SaveBytesAtomic(fs, name, bytes);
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

        auto preset = context->Register<ExportPreset>("ExportPreset");
        RegPresetField<&ExportPreset::name>(preset, "name", "Name", "", 1);
        RegPresetField<&ExportPreset::platform>(preset, "platform", "Platform", "Identity", 2);
        RegPresetField<&ExportPreset::cookTarget>(preset, "cookTarget", "Cook Target (optional)", "Identity", 3);
        RegPresetField<&ExportPreset::variant>(preset, "variant", "Variant", "Identity", 4);
        RegPresetField<&ExportPreset::bundleId>(preset, "bundleId", "Bundle Id", "Identity", 5);
        RegPresetField<&ExportPreset::versionName>(preset, "versionName", "Version Name", "Identity", 6);
        RegPresetField<&ExportPreset::versionCode>(preset, "versionCode", "Version Code", "Identity", 7)
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(0.0f));
        RegPresetField<&ExportPreset::orientation>(preset, "orientation", "Orientation", "Mobile", 8)
            .Property(static_cast<uint32_t>(CommonPropertyKey::TOOLTIP),
                      Any(std::string_view("landscape (default), portrait, auto_rotation, auto_rotation_landscape, auto_rotation_portrait")));
        RegPresetField<&ExportPreset::worlds>(preset, "worlds", "Worlds (asset paths)", "Content", 20);
        RegPresetField<&ExportPreset::extraRoots>(preset, "extraRoots", "Extra Roots (paths/UUIDs/prefixes)", "Content", 21);
        RegPresetField<&ExportPreset::chunks>(preset, "chunks", "Delivery Chunks", "Content", 22);
        RegPresetField<&ExportPreset::signing>(preset, "signing", "Signing (auto|off)", "Apple", 30);
        RegPresetField<&ExportPreset::bundle>(preset, "bundle", "macOS .app Bundle", "Apple", 31);
        RegPresetField<&ExportPreset::team>(preset, "team", "Team Id", "Apple", 32);
        RegPresetField<&ExportPreset::signingIdentity>(preset, "signingIdentity", "Signing Identity", "Apple", 33);
        RegPresetField<&ExportPreset::provisioningProfile>(preset, "provisioningProfile", "Provisioning Profile", "Apple", 34);
        RegPresetField<&ExportPreset::abis>(preset, "abis", "ABIs", "Android", 40);
        RegPresetField<&ExportPreset::keystore>(preset, "keystore", "Keystore", "Android", 41);
        RegPresetField<&ExportPreset::compileSdk>(preset, "compileSdk", "Compile SDK", "Android", 42);
        RegPresetField<&ExportPreset::minSdk>(preset, "minSdk", "Min SDK", "Android", 43);
        RegPresetField<&ExportPreset::targetSdk>(preset, "targetSdk", "Target SDK", "Android", 44);
        RegPresetField<&ExportPreset::ndkVersion>(preset, "ndkVersion", "NDK Version", "Android", 45);
        RegPresetField<&ExportPreset::packing>(preset, "packing", "Module Packing (dynamic|static)", "Build", 46);
        RegPresetField<&ExportPreset::assetPackaging>(preset, "assetPackaging", "Asset Packaging (loose|pkg)", "Build", 47);
        RegPresetField<&ExportPreset::assetPackagingVolumeBytes>(preset, "assetPackagingVolumeBytes",
                                                                 "Asset Pkg Volume Bytes (0 = single)", "Build", 48);
        RegPresetField<&ExportPreset::shaderCachePackaging>(preset, "shaderCachePackaging",
                                                            "Shader Cache Packaging (embedded|separate|none)", "Build", 49);
        RegPresetField<&ExportPreset::shaderTargets>(preset, "shaderTargets", "Shader Targets (vulkan|metal|d3d12)", "Build", 50);
        RegPresetField<&ExportPreset::shaderEnvironments>(preset, "shaderEnvironments", "Shader Environments", "Build", 51);
        RegPresetField<&ExportPreset::cacheVariables>(preset, "cacheVariables", "Cache Variables", "Build", 52);
        RegPresetField<&ExportPreset::compileDefinitions>(preset, "compileDefinitions", "Compile Definitions", "Build", 53);
        RegPresetField<&ExportPreset::compileFlags>(preset, "compileFlags", "Compile Flags", "Build", 54);
        RegPresetField<&ExportPreset::extraConfigureArgs>(preset, "extraConfigureArgs", "Extra Configure Args", "Build", 55);
        RegPresetField<&ExportPreset::extraBuildArgs>(preset, "extraBuildArgs", "Extra Build Args", "Build", 56);
        preset.JsonSave<&SavePreset>().JsonLoad<&LoadPreset>();

        context->Register<ExportPresets>("ExportPresets")
            .Member<&ExportPresets::presets>("presets")
            .JsonSave<&SavePresets>()
            .JsonLoad<&LoadPresets>();
    }

} // namespace sky
