//
// Created by blues on 2026/10/2.
//

#include <framework/asset/CookConfig.h>

#include <core/logger/Logger.h>
#include <core/util/String.h>
#include <framework/asset/AssetBuilder.h>

#include <algorithm>
#include <cmath>
#include <rapidjson/document.h>
#include <rapidjson/internal/dtoa.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <unordered_set>

static const char *TAG = "CookConfig";

namespace sky {

    namespace {

        std::string SerializeValue(const rapidjson::Value &value)
        {
            rapidjson::StringBuffer                    buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
            value.Accept(writer);
            return std::string(buffer.GetString(), buffer.GetSize());
        }

        bool IsKnownOptionalDomain(std::string_view lowerDomain)
        {
            static const std::unordered_set<std::string_view> KNOWN = {
                "image", "mesh", "audio", "terrain", "vegetation", "navigation", "pvs", "animation", "particle", "weather", "physics", "softbody",
            };
            return KNOWN.find(lowerDomain) != KNOWN.end();
        }

        bool ScalarToString(const rapidjson::Value &value, std::string &out)
        {
            if (value.IsBool()) {
                out = value.GetBool() ? "true" : "false";
                return true;
            }
            if (value.IsInt()) {
                out = std::to_string(value.GetInt());
                return true;
            }
            if (value.IsUint()) {
                out = std::to_string(value.GetUint());
                return true;
            }
            if (value.IsInt64()) {
                out = std::to_string(value.GetInt64());
                return true;
            }
            if (value.IsUint64()) {
                out = std::to_string(value.GetUint64());
                return true;
            }
            if (value.IsDouble()) {
                double d = value.GetDouble();
                if (!std::isfinite(d)) {
                    return false;
                }
                if (d == 0.0) {
                    d = 0.0;
                }
                char        buf[64];
                char *const end = rapidjson::internal::dtoa(d, buf);
                out.assign(buf, static_cast<size_t>(end - buf));
                return true;
            }
            if (value.IsString()) {
                out.assign(value.GetString(), value.GetStringLength());
                return true;
            }
            return false;
        }

        std::vector<std::string> ParseAssetTargets(const std::string &assetCookJson)
        {
            std::vector<std::string> result;
            if (assetCookJson.empty()) {
                return result;
            }

            rapidjson::Document cook;
            cook.Parse<rapidjson::kParseCommentsFlag>(assetCookJson.c_str(), assetCookJson.size());
            if (!cook.HasParseError() && cook.IsObject() && cook.HasMember("targets") && cook["targets"].IsArray()) {
                for (const auto &target : cook["targets"].GetArray()) {
                    if (target.IsString() && target.GetStringLength() > 0) {
                        result.emplace_back(target.GetString(), target.GetStringLength());
                    }
                }
            }
            return result;
        }

        bool MergeJsonObjectTexts(const std::string &baseJson, const std::string &overlayJson, std::string &outJson, std::string *error)
        {
            rapidjson::Document baseDoc;
            if (baseJson.empty()) {
                baseDoc.SetObject();
            } else {
                baseDoc.Parse<rapidjson::kParseCommentsFlag>(baseJson.c_str(), baseJson.size());
                if (baseDoc.HasParseError() || !baseDoc.IsObject()) {
                    if (error != nullptr) {
                        *error = "Invalid base domain settings JSON object";
                    }
                    return false;
                }
            }

            if (!overlayJson.empty()) {
                rapidjson::Document overlayDoc;
                overlayDoc.Parse<rapidjson::kParseCommentsFlag>(overlayJson.c_str(), overlayJson.size());
                if (overlayDoc.HasParseError() || !overlayDoc.IsObject()) {
                    if (error != nullptr) {
                        *error = "Invalid overlay domain settings JSON object";
                    }
                    return false;
                }
                auto &alloc = baseDoc.GetAllocator();
                for (const auto &member : overlayDoc.GetObject()) {
                    const char *name = member.name.GetString();
                    if (baseDoc.HasMember(name)) {
                        baseDoc[name].CopyFrom(member.value, alloc);
                    } else {
                        rapidjson::Value keyCopy(member.name, alloc);
                        rapidjson::Value valCopy(member.value, alloc);
                        baseDoc.AddMember(std::move(keyCopy), std::move(valCopy), alloc);
                    }
                }
            }

            outJson = SerializeValue(baseDoc);
            return true;
        }

        bool ParseShaderBlock(const rapidjson::Value &obj, ShaderTargetConfig &inOut, std::string &error)
        {
            if (!obj.IsObject()) {
                error = "'shader' section must be a JSON object";
                return false;
            }
            for (const auto &member : obj.GetObject()) {
                const std::string_view key(member.name.GetString(), member.name.GetStringLength());
                if (key == "targets") {
                    if (!member.value.IsArray() || member.value.Empty()) {
                        error = "'shader.targets' must be a nonempty string array";
                        return false;
                    }
                    std::vector<std::string> parsedTargets;
                    for (const auto &entry : member.value.GetArray()) {
                        if (!entry.IsString() || entry.GetStringLength() == 0) {
                            error = "'shader.targets' entries must be nonempty strings";
                            return false;
                        }
                        parsedTargets.emplace_back(entry.GetString(), entry.GetStringLength());
                    }
                    inOut.targets = std::move(parsedTargets);
                } else if (key == "spirv") {
                    if (!member.value.IsString() || member.value.GetStringLength() == 0) {
                        error = "'shader.spirv' must be a nonempty string";
                        return false;
                    }
                    inOut.spirv.assign(member.value.GetString(), member.value.GetStringLength());
                } else {
                    error = "Unknown key '" + std::string(key) + "' in 'shader' target block";
                    return false;
                }
            }
            return true;
        }

        bool ValidateTargetInheritance(const std::map<std::string, CookTarget>            &targets,
                                       const std::unordered_map<std::string, std::string> &lookup,
                                       std::string                                        &error)
        {
            for (const auto &[name, def] : targets) {
                if (def.extends.empty()) {
                    continue;
                }
                std::unordered_set<std::string> visited;
                visited.insert(ToLowerAscii(name));
                std::string current = ToLowerAscii(def.extends);
                while (!current.empty()) {
                    if (!visited.insert(current).second) {
                        error = "Cyclic target extends detected at '" + name + "'";
                        return false;
                    }
                    const auto canon = lookup.find(current);
                    if (canon == lookup.end()) {
                        error = "Target '" + name + "' extends unknown parent '" + current + "'";
                        return false;
                    }
                    const auto parentIt = targets.find(canon->second);
                    if (parentIt == targets.end()) {
                        error = "Target '" + name + "' extends missing parent '" + current + "'";
                        return false;
                    }
                    current = ToLowerAscii(parentIt->second.extends);
                }
            }
            return true;
        }

        bool ParseIntoTargets(std::string_view                              text,
                              std::map<std::string, CookTarget>            &targets,
                              std::unordered_map<std::string, std::string> &lookup,
                              std::string                                  &error)
        {
            rapidjson::Document doc;
            doc.Parse<rapidjson::kParseCommentsFlag>(text.data(), text.size());
            if (doc.HasParseError() || !doc.IsObject()) {
                error = "Cook targets config must be a valid JSONC object";
                return false;
            }

            bool foundTargets = false;
            for (const auto &top : doc.GetObject()) {
                const std::string_view key(top.name.GetString(), top.name.GetStringLength());
                if (key != "targets") {
                    error = "Unknown top-level key '" + std::string(key) + "' in cook_targets.jsonc";
                    return false;
                }
                if (!top.value.IsObject()) {
                    error = "'targets' in cook_targets.jsonc must be a JSON object";
                    return false;
                }
                foundTargets = true;
            }
            if (!foundTargets) {
                error = "cook_targets.jsonc requires a 'targets' object";
                return false;
            }

            for (const auto &entry : doc["targets"].GetObject()) {
                const std::string rawName(entry.name.GetString(), entry.name.GetStringLength());
                if (rawName.empty() || !entry.value.IsObject()) {
                    error = "Cook target '" + rawName + "' must be a JSON object with a nonempty name";
                    return false;
                }
                const std::string lowerName = ToLowerAscii(rawName);
                std::string       canonical = rawName;
                if (const auto existing = lookup.find(lowerName); existing != lookup.end()) {
                    canonical = existing->second;
                }
                CookTarget &target = targets[canonical];
                target.name        = canonical;
                lookup[lowerName]  = canonical;

                for (const auto &field : entry.value.GetObject()) {
                    const std::string_view key(field.name.GetString(), field.name.GetStringLength());
                    if (key == "extends") {
                        if (!field.value.IsString() || field.value.GetStringLength() == 0) {
                            error = "Target '" + canonical + "' field 'extends' must be a nonempty string";
                            return false;
                        }
                        target.extends.assign(field.value.GetString(), field.value.GetStringLength());
                    } else if (key == "abstract") {
                        if (!field.value.IsBool()) {
                            error = "Target '" + canonical + "' field 'abstract' must be a boolean";
                            return false;
                        }
                        target.isAbstract = field.value.GetBool();
                    } else if (key == "shader") {
                        if (!ParseShaderBlock(field.value, target.shader, error)) {
                            error = "Target '" + canonical + "': " + error;
                            return false;
                        }
                    } else if (field.value.IsObject()) {
                        const std::string lowerDomain = ToLowerAscii(key);
                        const std::string overlayJson = SerializeValue(field.value);
                        std::string       merged;
                        if (!MergeJsonObjectTexts(target.domainJson[lowerDomain], overlayJson, merged, &error)) {
                            error = "Target '" + canonical + "' domain '" + lowerDomain + "': " + error;
                            return false;
                        }
                        target.domainJson[lowerDomain] = std::move(merged);
                    } else {
                        error = "Unknown or non-object field '" + std::string(key) + "' in target '" + canonical + "'";
                        return false;
                    }
                }
            }

            return ValidateTargetInheritance(targets, lookup, error);
        }

    } // namespace

    bool CookConfig::Parse(std::string_view text, std::string *error)
    {
        std::map<std::string, CookTarget>            parsedTargets;
        std::unordered_map<std::string, std::string> parsedLookup;
        std::string                                  localError;
        if (!ParseIntoTargets(text, parsedTargets, parsedLookup, localError)) {
            if (error != nullptr) {
                *error = localError;
            }
            LOG_W(TAG, "%s", localError.c_str());
            return false;
        }
        targets      = std::move(parsedTargets);
        targetLookup = std::move(parsedLookup);
        return true;
    }

    bool CookConfig::MergeOverlay(std::string_view text, std::string *error)
    {
        auto        mergedTargets = targets;
        auto        mergedLookup  = targetLookup;
        std::string localError;
        if (!ParseIntoTargets(text, mergedTargets, mergedLookup, localError)) {
            if (error != nullptr) {
                *error = localError;
            }
            LOG_W(TAG, "%s", localError.c_str());
            return false;
        }
        targets      = std::move(mergedTargets);
        targetLookup = std::move(mergedLookup);
        return true;
    }

    bool CookConfig::LoadLayered(const FileSystemPtr &engineConfigs, const FileSystemPtr &projectConfigs, std::string *error)
    {
        CookConfig  candidate;
        candidate.activePlatform = activePlatform;
        std::string localError;
        bool        loadedAny = false;

        if (engineConfigs != nullptr) {
            if (const auto file = engineConfigs->OpenFile(FilePath(CONFIG_FILENAME)); file != nullptr) {
                std::string text;
                if (!file->ReadString(text)) {
                    localError = "Failed to read engine configs/cook_targets.jsonc";
                    if (error != nullptr) {
                        *error = localError;
                    }
                    return false;
                }
                if (!candidate.Parse(text, &localError)) {
                    if (error != nullptr) {
                        *error = localError;
                    }
                    return false;
                }
                loadedAny = true;
            }
        }

        if (projectConfigs != nullptr) {
            if (const auto file = projectConfigs->OpenFile(FilePath(CONFIG_FILENAME)); file != nullptr) {
                std::string text;
                if (!file->ReadString(text)) {
                    localError = "Failed to read project configs/cook_targets.jsonc";
                    if (error != nullptr) {
                        *error = localError;
                    }
                    return false;
                }
                const bool ok = loadedAny ? candidate.MergeOverlay(text, &localError) : candidate.Parse(text, &localError);
                if (!ok) {
                    if (error != nullptr) {
                        *error = localError;
                    }
                    return false;
                }
            }
        }

        *this = std::move(candidate);
        return true;
    }

    bool CookConfig::ValidateDomains(const std::vector<std::unique_ptr<AssetBuilder>> &builders, std::string &error) const
    {
        error.clear();
        std::unordered_map<std::string, const AssetBuilder *> domainBuilders;
        for (const auto &builder : builders) {
            if (!builder) {
                continue;
            }
            const std::string_view domain = builder->GetSettingsDomain();
            if (!domain.empty() && builder->GetSettingsType() != nullptr) {
                domainBuilders[ToLowerAscii(domain)] = builder.get();
            }
        }

        // Reject unrecognized domain blocks on any target (including abstract bases).
        for (const auto &[targetName, def] : targets) {
            for (const auto &[domain, json] : def.domainJson) {
                (void)json;
                if (domainBuilders.find(domain) == domainBuilders.end() && !IsKnownOptionalDomain(domain)) {
                    error = "Unknown settings domain '" + domain + "' in cook target '" + targetName + "'";
                    return false;
                }
            }
        }

        // Validate merged effective settings for every concrete target against every loaded builder domain.
        for (const auto &[targetName, def] : targets) {
            if (def.isAbstract) {
                continue;
            }
            for (const auto &[domain, builder] : domainBuilders) {
                Any         resolved;
                std::string resolveErr;
                if (!builder->ResolveSettings(*this, targetName, {}, resolved, resolveErr)) {
                    error = "Target '" + targetName + "' domain '" + domain + "': " + resolveErr;
                    return false;
                }
            }
        }
        return true;
    }

    const CookTarget *CookConfig::FindTarget(std::string_view name) const
    {
        if (name.empty()) {
            return nullptr;
        }
        const std::string key(name);
        if (const auto exact = targets.find(key); exact != targets.end()) {
            return &exact->second;
        }
        const auto lower = targetLookup.find(ToLowerAscii(name));
        if (lower == targetLookup.end()) {
            return nullptr;
        }
        const auto iter = targets.find(lower->second);
        return iter != targets.end() ? &iter->second : nullptr;
    }

    std::string CookConfig::ResolveCanonicalTarget(std::string_view name) const
    {
        const CookTarget *found = FindTarget(name);
        return found != nullptr ? found->name : std::string{};
    }

    bool CookConfig::IsConcreteTarget(std::string_view name) const
    {
        const CookTarget *found = FindTarget(name);
        return found != nullptr && !found->isAbstract;
    }

    namespace {
        std::vector<const CookTarget *> CollectInheritanceChain(const CookConfig &cfg, std::string_view targetName)
        {
            std::vector<const CookTarget *> chain;
            const CookTarget               *current = cfg.FindTarget(targetName);
            while (current != nullptr) {
                chain.push_back(current);
                current = current->extends.empty() ? nullptr : cfg.FindTarget(current->extends);
            }
            return chain;
        }
    } // namespace

    ShaderTargetConfig CookConfig::ResolveShaderConfig(std::string_view targetName) const
    {
        const auto         chain = CollectInheritanceChain(*this, targetName);
        ShaderTargetConfig merged;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            if (!(*it)->shader.targets.empty()) {
                merged.targets = (*it)->shader.targets;
            }
            if (!(*it)->shader.spirv.empty()) {
                merged.spirv = (*it)->shader.spirv;
            }
        }
        return merged;
    }

    bool CookConfig::ResolveMergedDomainJson(std::string_view targetName, std::string_view domain, std::string &outJson, std::string *error) const
    {
        outJson.clear();
        if (domain.empty()) {
            return true;
        }
        const auto        chain       = CollectInheritanceChain(*this, targetName);
        const std::string lowerDomain = ToLowerAscii(domain);
        std::string       merged;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const auto domIt = (*it)->domainJson.find(lowerDomain);
            if (domIt == (*it)->domainJson.end()) {
                continue;
            }
            std::string next;
            if (!MergeJsonObjectTexts(merged, domIt->second, next, error)) {
                return false;
            }
            merged = std::move(next);
        }
        outJson = std::move(merged);
        return true;
    }

    std::string CookConfig::ResolveTarget(const std::string &assetCookJson) const
    {
        const auto assetTargets = ParseAssetTargets(assetCookJson);
        if (!assetTargets.empty()) {
            const std::string canonical = ResolveCanonicalTarget(assetTargets.front());
            return canonical.empty() ? assetTargets.front() : canonical;
        }
        if (!activePlatform.empty()) {
            const std::string canonical = ResolveCanonicalTarget(activePlatform);
            return canonical.empty() ? activePlatform : canonical;
        }
        const auto concrete = GetConcreteTargets();
        return concrete.empty() ? std::string{} : concrete.front();
    }

    std::vector<std::string> CookConfig::GetTargets(const std::string &assetCookJson) const
    {
        return GetTargets(assetCookJson, activePlatform);
    }

    std::vector<std::string> CookConfig::GetTargets(const std::string &assetCookJson, const std::string &targetOrPlatform) const
    {
        std::vector<std::string> result;
        const auto               assetTargets = ParseAssetTargets(assetCookJson);
        if (!assetTargets.empty()) {
            for (const auto &t : assetTargets) {
                const CookTarget *found = FindTarget(t);
                if (found != nullptr) {
                    if (!found->isAbstract) {
                        result.push_back(found->name);
                    }
                } else {
                    result.push_back(t);
                }
            }
            return result;
        }

        if (!targetOrPlatform.empty()) {
            const CookTarget *found = FindTarget(targetOrPlatform);
            if (found != nullptr) {
                if (!found->isAbstract) {
                    result.push_back(found->name);
                }
                return result;
            }
            if (targets.empty()) {
                result.push_back(targetOrPlatform);
                return result;
            }
            return result;
        }

        return GetConcreteTargets();
    }

    bool CookConfig::GetTargetSettingsJson(const std::string &assetCookJson, const std::string &target, std::string &outJson) const
    {
        outJson.clear();
        if (assetCookJson.empty() || target.empty()) {
            return false;
        }

        rapidjson::Document cook;
        cook.Parse<rapidjson::kParseCommentsFlag>(assetCookJson.c_str(), assetCookJson.size());
        if (cook.HasParseError() || !cook.IsObject() || !cook.HasMember("settings") || !cook["settings"].IsObject()) {
            return false;
        }

        const auto &settings = cook["settings"];
        if (settings.HasMember(target.c_str()) && settings[target.c_str()].IsObject()) {
            outJson = SerializeValue(settings[target.c_str()]);
            return true;
        }
        const std::string lowerTarget = ToLowerAscii(target);
        for (const auto &entry : settings.GetObject()) {
            const std::string_view key(entry.name.GetString(), entry.name.GetStringLength());
            if (ToLowerAscii(key) == lowerTarget && entry.value.IsObject()) {
                outJson = SerializeValue(entry.value);
                return true;
            }
        }
        return false;
    }

    std::map<std::string, std::string> CookConfig::GetTargetSettings(const std::string &assetCookJson, const std::string &target) const
    {
        std::map<std::string, std::string> result;
        std::string                        rawJson;
        if (!GetTargetSettingsJson(assetCookJson, target, rawJson)) {
            return result;
        }
        rapidjson::Document obj;
        obj.Parse<rapidjson::kParseCommentsFlag | rapidjson::kParseFullPrecisionFlag>(rawJson.c_str(), rawJson.size());
        if (obj.HasParseError() || !obj.IsObject()) {
            return result;
        }
        for (const auto &entry : obj.GetObject()) {
            std::string value;
            if (entry.name.IsString() && ScalarToString(entry.value, value)) {
                result[std::string(entry.name.GetString(), entry.name.GetStringLength())] = std::move(value);
            }
        }
        return result;
    }

    std::vector<std::string> CookConfig::GetConcreteTargets() const
    {
        std::vector<std::string> out;
        out.reserve(targets.size());
        for (const auto &[name, def] : targets) {
            if (!def.isAbstract) {
                out.push_back(name);
            }
        }
        return out;
    }

} // namespace sky
