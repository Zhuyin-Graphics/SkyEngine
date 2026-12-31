//
// Created on 2026/10/05.
//

#include <framework/project/ProjectDescriptor.h>

#include "asset/AssetIoInternal.h"
#include <core/file/FileSystem.h>
#include <framework/platform/PlatformBase.h>

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <filesystem>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace sky {

    namespace {
        std::filesystem::path AsPath(const std::string &value)
        {
            return std::filesystem::path(value);
        }

        bool ReadAll(const std::string &path, std::string &out)
        {
            if (path.empty()) {
                return false;
            }
            std::vector<uint8_t> bytes;
            if (!NativeFile{FilePath(path)}.ReadBin(bytes)) {
                return false;
            }
            out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
            return true;
        }

        bool WriteAll(const std::string &path, const std::string &data)
        {
            if (path.empty()) {
                return false;
            }
            std::error_code             ec;
            const std::filesystem::path absPath = std::filesystem::absolute(AsPath(path), ec);
            if (ec) {
                return false;
            }
            const std::filesystem::path normTarget = absPath.lexically_normal();
            const std::filesystem::path fileName   = normTarget.filename();
            if (fileName.empty() || fileName == "." || fileName == "..") {
                return false;
            }

            const std::filesystem::path nativeTarget   = ToNativeFsPath(normTarget);
            const auto                  existingStatus = std::filesystem::symlink_status(nativeTarget, ec);
            if (!ec && std::filesystem::exists(existingStatus) && std::filesystem::is_directory(existingStatus)) {
                return false;
            }

            const std::filesystem::path parentDir = normTarget.parent_path();
            if (parentDir.empty()) {
                return false;
            }
            const std::filesystem::path nativeParent = ToNativeFsPath(parentDir);
            ec.clear();
            if (!std::filesystem::exists(nativeParent, ec)) {
                if (ec) {
                    return false;
                }
                std::filesystem::create_directories(nativeParent, ec);
                if (ec) {
                    return false;
                }
            }
            ec.clear();
            if (!std::filesystem::is_directory(nativeParent, ec) || ec) {
                return false;
            }

            const FileSystemPtr parentFs = new NativeFileSystem(FilePath(parentDir), false);
            const auto          bytes    = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(data.data()), data.size());
            return asset_io::SaveBytesAtomic(parentFs, FilePath(fileName), bytes);
        }

        bool ReadStrictString(const rapidjson::Value &value, std::string &out)
        {
            if (!value.IsString()) {
                return false;
            }
            const std::string_view sv(value.GetString(), value.GetStringLength());
            if (sv.find('\0') != std::string_view::npos) {
                return false;
            }
            out.assign(sv);
            return true;
        }

        bool ReadOptionalStringField(const rapidjson::Value &obj, const char *key, std::string &out)
        {
            if (!obj.HasMember(key)) {
                return true;
            }
            return ReadStrictString(obj[key], out);
        }

        bool ReadEntryArray(const rapidjson::Value &doc, const char *key, std::vector<ProjectEntryRef> &out)
        {
            if (!doc.HasMember(key)) {
                return true;
            }
            if (!doc[key].IsArray()) {
                return false;
            }
            for (const auto &element : doc[key].GetArray()) {
                if (element.IsString()) {
                    std::string id;
                    if (!ReadStrictString(element, id) || id.empty()) {
                        return false;
                    }
                    out.push_back(ProjectEntryRef{std::move(id), true, false, {}});
                } else if (element.IsObject()) {
                    if (!element.HasMember("id")) {
                        return false;
                    }
                    ProjectEntryRef entry;
                    entry.fromObject = true;
                    if (!ReadStrictString(element["id"], entry.id) || entry.id.empty()) {
                        return false;
                    }
                    if (element.HasMember("enabled")) {
                        if (!element["enabled"].IsBool()) {
                            return false;
                        }
                        entry.enabled = element["enabled"].GetBool();
                    }
                    bool hasExtra = false;
                    for (auto it = element.MemberBegin(); it != element.MemberEnd(); ++it) {
                        const std::string_view memberKey(it->name.GetString(), it->name.GetStringLength());
                        if (memberKey != "id" && memberKey != "enabled") {
                            hasExtra = true;
                            break;
                        }
                    }
                    if (hasExtra) {
                        rapidjson::StringBuffer                          buffer;
                        rapidjson::Writer<rapidjson::StringBuffer>       writer(buffer);
                        writer.StartObject();
                        for (auto it = element.MemberBegin(); it != element.MemberEnd(); ++it) {
                            const std::string_view memberKey(it->name.GetString(), it->name.GetStringLength());
                            if (memberKey == "id" || memberKey == "enabled") {
                                continue;
                            }
                            writer.Key(it->name.GetString(), it->name.GetStringLength());
                            it->value.Accept(writer);
                        }
                        writer.EndObject();
                        entry.extraJson.assign(buffer.GetString(), buffer.GetSize());
                    }
                    out.push_back(std::move(entry));
                } else {
                    return false;
                }
            }
            return true;
        }

        bool WriteEntryArray(rapidjson::PrettyWriter<rapidjson::StringBuffer> &writer,
                             const char                                       *key,
                             const std::vector<ProjectEntryRef>               &entries)
        {
            writer.Key(key);
            writer.StartArray();
            for (const auto &entry : entries) {
                if (!entry.fromObject && entry.enabled && entry.extraJson.empty()) {
                    writer.String(entry.id.data(), static_cast<rapidjson::SizeType>(entry.id.size()));
                    continue;
                }
                rapidjson::Document extraDoc;
                if (!entry.extraJson.empty()) {
                    extraDoc.Parse(entry.extraJson.data(), entry.extraJson.size());
                    if (extraDoc.HasParseError() || !extraDoc.IsObject()) {
                        return false;
                    }
                }
                writer.StartObject();
                writer.Key("id");
                writer.String(entry.id.data(), static_cast<rapidjson::SizeType>(entry.id.size()));
                writer.Key("enabled");
                writer.Bool(entry.enabled);
                if (!entry.extraJson.empty()) {
                    for (auto it = extraDoc.MemberBegin(); it != extraDoc.MemberEnd(); ++it) {
                        const std::string_view memberKey(it->name.GetString(), it->name.GetStringLength());
                        if (memberKey == "id" || memberKey == "enabled") {
                            continue;
                        }
                        writer.Key(it->name.GetString(), it->name.GetStringLength());
                        it->value.Accept(writer);
                    }
                }
                writer.EndObject();
            }
            writer.EndArray();
            return true;
        }

        std::vector<std::string> FilterEntries(const std::vector<ProjectEntryRef> &entries, bool wantEnabled)
        {
            std::vector<std::string> result;
            result.reserve(entries.size());
            for (const auto &entry : entries) {
                if (entry.enabled == wantEnabled) {
                    result.push_back(entry.id);
                }
            }
            return result;
        }
    } // namespace

    std::string ProjectDescriptor::Dir() const
    {
        return AsPath(filePath).parent_path().string();
    }

    std::string ProjectDescriptor::AssetsDir() const
    {
        return (AsPath(Dir()) / "assets").string();
    }

    std::string ProjectDescriptor::ConfigsDir() const
    {
        return (AsPath(Dir()) / "configs").string();
    }

    std::string ProjectDescriptor::CacheDir() const
    {
        return (AsPath(Dir()) / "cache").string();
    }

    std::vector<std::string> ProjectDescriptor::EnabledModules() const
    {
        return FilterEntries(modules, true);
    }

    std::vector<std::string> ProjectDescriptor::EnabledPlugins() const
    {
        return FilterEntries(plugins, true);
    }

    std::vector<std::string> ProjectDescriptor::DisabledPlugins() const
    {
        return FilterEntries(plugins, false);
    }

    bool ProjectDescriptor::Read(const std::string &skyprojPath)
    {
        std::string json;
        if (!ReadAll(skyprojPath, json)) {
            return false;
        }
        rapidjson::Document document;
        document.Parse(json.data(), json.size());
        if (document.HasParseError() || !document.IsObject()) {
            return false;
        }

        ProjectDescriptor candidate;
        candidate.filePath = skyprojPath;
        if (!ReadOptionalStringField(document, "id", candidate.id) ||
            !ReadOptionalStringField(document, "name", candidate.name) ||
            !ReadOptionalStringField(document, "engineVersion", candidate.engineVersion) ||
            !ReadOptionalStringField(document, "defaultScene", candidate.defaultScene)) {
            return false;
        }

        if (document.HasMember("settings")) {
            if (!document["settings"].IsObject()) {
                return false;
            }
            const auto &settings = document["settings"];
            if (!ReadOptionalStringField(settings, "rhi", candidate.rhi) ||
                !ReadOptionalStringField(settings, "versionName", candidate.versionName)) {
                return false;
            }
            if (settings.HasMember("versionCode")) {
                if (!settings["versionCode"].IsInt()) {
                    return false;
                }
                candidate.versionCode = settings["versionCode"].GetInt();
            }
        }

        if (!ReadEntryArray(document, "modules", candidate.modules) ||
            !ReadEntryArray(document, "plugins", candidate.plugins)) {
            return false;
        }

        if (document.HasMember("resourceModules")) {
            if (!document["resourceModules"].IsArray()) {
                return false;
            }
            for (const auto &module : document["resourceModules"].GetArray()) {
                std::string value;
                if (!ReadStrictString(module, value) || value.empty()) {
                    return false;
                }
                candidate.resourceModules.push_back(std::move(value));
            }
        }

        *this = std::move(candidate);
        return true;
    }

    bool ProjectDescriptor::Write(const std::string &skyprojPath) const
    {
        rapidjson::StringBuffer                          buffer;
        rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(buffer);
        writer.SetIndent(' ', 2);

        writer.StartObject();
        writer.Key("id");
        writer.String(id.data(), static_cast<rapidjson::SizeType>(id.size()));
        writer.Key("name");
        writer.String(name.data(), static_cast<rapidjson::SizeType>(name.size()));
        writer.Key("engineVersion");
        writer.String(engineVersion.data(), static_cast<rapidjson::SizeType>(engineVersion.size()));
        writer.Key("defaultScene");
        writer.String(defaultScene.data(), static_cast<rapidjson::SizeType>(defaultScene.size()));

        writer.Key("settings");
        writer.StartObject();
        writer.Key("rhi");
        writer.String(rhi.data(), static_cast<rapidjson::SizeType>(rhi.size()));
        writer.Key("versionName");
        writer.String(versionName.data(), static_cast<rapidjson::SizeType>(versionName.size()));
        writer.Key("versionCode");
        writer.Int(versionCode);
        writer.EndObject();

        if (!WriteEntryArray(writer, "modules", modules) ||
            !WriteEntryArray(writer, "plugins", plugins)) {
            return false;
        }

        writer.Key("resourceModules");
        writer.StartArray();
        for (const auto &entry : resourceModules) {
            writer.String(entry.data(), static_cast<rapidjson::SizeType>(entry.size()));
        }
        writer.EndArray();
        writer.EndObject();

        std::string json(buffer.GetString(), buffer.GetSize());
        json.push_back('\n');
        return WriteAll(skyprojPath, json);
    }

    std::string ProjectRegistry::FilePath() const
    {
        std::string base = Platform::Get() != nullptr ? Platform::Get()->GetUserConfigPath() : std::string{};
        if (base.empty()) {
            base = ".";
        }
        return (AsPath(base) / "skyengine" / "projects.json").string();
    }

    void ProjectRegistry::Load()
    {
        recent.clear();
        std::string json;
        if (!ReadAll(FilePath(), json)) {
            return;
        }
        rapidjson::Document document;
        document.Parse(json.data(), json.size());
        if (document.HasParseError() || !document.IsObject() || !document.HasMember("recent") || !document["recent"].IsArray()) {
            return;
        }
        for (const auto &entry : document["recent"].GetArray()) {
            std::string value;
            if (ReadStrictString(entry, value)) {
                recent.push_back(std::move(value));
            }
        }
    }

    void ProjectRegistry::Save()
    {
        rapidjson::StringBuffer                          buffer;
        rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(buffer);
        writer.SetIndent(' ', 2);
        writer.StartObject();
        writer.Key("recent");
        writer.StartArray();
        for (const auto &entry : recent) {
            writer.String(entry.data(), static_cast<rapidjson::SizeType>(entry.size()));
        }
        writer.EndArray();
        writer.EndObject();
        std::string json(buffer.GetString(), buffer.GetSize());
        json.push_back('\n');
        WriteAll(FilePath(), json);
    }

    void ProjectRegistry::Add(const std::string &skyprojPath)
    {
        const auto it = std::find(recent.begin(), recent.end(), skyprojPath);
        if (it != recent.end()) {
            recent.erase(it);
        }
        recent.insert(recent.begin(), skyprojPath);
        Save();
    }

    void ProjectRegistry::Remove(const std::string &skyprojPath)
    {
        const auto it = std::find(recent.begin(), recent.end(), skyprojPath);
        if (it != recent.end()) {
            recent.erase(it);
            Save();
        }
    }

} // namespace sky
