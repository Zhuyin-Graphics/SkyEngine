//
// GlobalVariantLayout implementation: load + validate JSON pipeline variant layout.
//

#include <aurora/shader/GlobalVariantLayout.h>

#include <aurora/rhi/Device.h>
#include <aurora/shader/ShaderCacheStore.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderHash.h>

#include <rapidjson/document.h>

#include <set>
#include <string_view>
#include <vector>

namespace sky::aurora {

    namespace {
        bool ValidateJsonTree(const rapidjson::Value &value, uint32_t depth)
        {
            if (depth > 64)
                return false;
            if (value.IsObject()) {
                std::set<std::string> names;
                for (const auto &member : value.GetObject()) {
                    if (!names.emplace(member.name.GetString(), member.name.GetStringLength()).second || !ValidateJsonTree(member.value, depth + 1)) {
                        return false;
                    }
                }
            } else if (value.IsArray()) {
                for (const auto &child : value.GetArray()) {
                    if (!ValidateJsonTree(child, depth + 1)) {
                        return false;
                    }
                }
            } else if (value.IsString()) {
                return std::string_view(value.GetString(), value.GetStringLength()).find('\0') == std::string_view::npos;
            }
            return true;
        }

        bool ParsePipelineVariantsJson(std::string_view json, ShaderVariantSchema &outSchema, uint16_t &outReservedBits, std::string &error)
        {
            rapidjson::Document doc;
            if (json.size() > 1024u * 1024u || doc.Parse(json.data(), json.size()).HasParseError() || !doc.IsObject()) {
                error = "Invalid pipeline variant JSON object";
                return false;
            }
            if (!ValidateJsonTree(doc, 0)) {
                error = "Duplicate member or invalid value in pipeline variant JSON";
                return false;
            }
            for (const auto &member : doc.GetObject()) {
                const std::string_view key(member.name.GetString(), member.name.GetStringLength());
                if (key != "reservedBits" && key != "variants") {
                    error = "Unknown pipeline variant field: " + std::string(key);
                    return false;
                }
            }
            if (!doc.HasMember("reservedBits") || !doc["reservedBits"].IsUint()) {
                error = "Pipeline variant JSON requires unsigned integer reservedBits";
                return false;
            }
            const uint32_t reserved = doc["reservedBits"].GetUint();
            if (reserved > ShaderVariantSchema::kMaxLogicalBits || reserved > UINT16_MAX) {
                error = "Pipeline reservedBits exceeds logical metadata budget";
                return false;
            }

            ShaderVariantSchema candidate;
            candidate.pipelineReservedBits = reserved;
            uint32_t running               = 0;

            if (doc.HasMember("variants")) {
                if (!doc["variants"].IsArray()) {
                    error = "Pipeline variants field must be an array";
                    return false;
                }
                const auto nonEmptyString = [](const rapidjson::Value &obj, const char *field) {
                    return obj.HasMember(field) && obj[field].IsString() && obj[field].GetStringLength() != 0;
                };
                for (const auto &item : doc["variants"].GetArray()) {
                    if (!item.IsObject()) {
                        error = "Pipeline variant entry must be a JSON object";
                        return false;
                    }
                    for (const auto &member : item.GetObject()) {
                        const std::string_view key(member.name.GetString(), member.name.GetStringLength());
                        if (key != "key" && key != "type" && key != "width" && key != "default" && key != "symbol") {
                            error = "Unknown pipeline variant entry field: " + std::string(key);
                            return false;
                        }
                    }
                    if (!nonEmptyString(item, "key")) {
                        error = "Pipeline variant requires nonempty key";
                        return false;
                    }
                    ShaderVariantSchema::Entry entry;
                    entry.key    = Name(item["key"].GetString());
                    entry.source = Name("pipeline");
                    entry.domain = ShaderVariantDomain::PIPELINE;
                    if (item.HasMember("type")) {
                        if (!nonEmptyString(item, "type")) {
                            error = "Invalid pipeline variant type";
                            return false;
                        }
                        const std::string_view type(item["type"].GetString());
                        if (type == "bool") {
                            entry.type = ShaderVariantType::BOOL;
                        } else if (type == "int32") {
                            entry.type = ShaderVariantType::INT32;
                        } else if (type != "uint32") {
                            error = "Only bool/int32/uint32 pipeline variant types are supported";
                            return false;
                        }
                    }
                    if (item.HasMember("width")) {
                        if (!item["width"].IsUint() || item["width"].GetUint() == 0 || item["width"].GetUint() > 32) {
                            error = "Pipeline variant width must be in [1, 32]";
                            return false;
                        }
                        entry.bitWidth = static_cast<uint8_t>(item["width"].GetUint());
                    } else {
                        entry.bitWidth = 1;
                    }
                    if (item.HasMember("default")) {
                        const auto &def = item["default"];
                        if (entry.type == ShaderVariantType::BOOL && def.IsBool()) {
                            entry.defaultValue = def.GetBool() ? 1u : 0u;
                        } else if (entry.type == ShaderVariantType::INT32 && def.IsInt()) {
                            entry.defaultValue = static_cast<uint32_t>(def.GetInt());
                        } else if (entry.type == ShaderVariantType::UINT32 && def.IsUint()) {
                            entry.defaultValue = def.GetUint();
                        } else {
                            error = "Pipeline variant default has the wrong scalar type or overflows";
                            return false;
                        }
                    }
                    if (item.HasMember("symbol")) {
                        if (!nonEmptyString(item, "symbol")) {
                            error = "Pipeline variant symbol must be a nonempty string";
                            return false;
                        }
                        entry.symbol = Name(item["symbol"].GetString());
                        if (entry.symbol == entry.key) {
                            error = "Pipeline variant symbol must differ from key";
                            return false;
                        }
                    }
                    if (running + entry.bitWidth > ShaderVariantSchema::kMaxLogicalBits) {
                        error = "Pipeline variant keys exceed logical metadata budget";
                        return false;
                    }
                    entry.bitOffset = static_cast<uint16_t>(running);
                    running += entry.bitWidth;
                    candidate.entries.push_back(entry);
                }
            }

            candidate.totalBits = running;
            if (running > 0) {
                candidate.sources.push_back({Name("pipeline"), 0, static_cast<uint16_t>(running)});
            }
            if (!candidate.Validate(&error)) {
                return false;
            }
            outSchema       = std::move(candidate);
            outReservedBits = static_cast<uint16_t>(reserved);
            return true;
        }
    } // namespace

    bool GlobalVariantLayout::Init(std::string *error)
    {
        schema.pipelineReservedBits = reservedBits;
        for (auto &entry : schema.entries)
            entry.domain = ShaderVariantDomain::PIPELINE;
        if (schema.totalBits > reservedBits) {
            if (error != nullptr) {
                *error = "pipeline variant keys exceed reserved bits";
            }
            return false;
        }
        if (reservedBits > ShaderVariantSchema::kMaxLogicalBits) {
            if (error != nullptr) {
                *error = "pipeline reserved bits exceed logical metadata budget";
            }
            return false;
        }

        uint64_t fp = kFnv1aBasis;
        fp          = HashMixU64(fp, reservedBits);
        for (const auto &source : schema.sources) {
            fp = HashMixU64(fp, HashString(source.name.GetStr()));
            fp = HashMixU64(fp, source.bitOffset);
            fp = HashMixU64(fp, source.bitWidth);
        }
        for (const auto &entry : schema.entries) {
            fp = HashMixU64(fp, HashString(entry.key.GetStr()));
            fp = HashMixU64(fp, HashString(entry.source.GetStr()));
            fp = HashMixU64(fp, entry.bitOffset);
            fp = HashMixU64(fp, entry.bitWidth);
            fp = HashMixU64(fp, entry.defaultValue);
            fp = HashMixU64(fp, static_cast<uint32_t>(entry.type));
            fp = HashMixU64(fp, HashString(entry.symbol.GetStr()));
        }
        fingerprint = fp;
        return true;
    }

    bool GlobalVariantLayout::Load(ShaderFileSystem &fs, const std::string &path, std::string *error)
    {
        std::string source;
        if (!fs.ReadFile(path, source)) {
            if (error != nullptr) {
                *error = "failed to read " + path;
            }
            return false;
        }

        GlobalVariantLayout candidate;
        std::string         parseError;
        if (!ParsePipelineVariantsJson(source, candidate.schema, candidate.reservedBits, parseError)) {
            if (error != nullptr) {
                *error = parseError;
            }
            return false;
        }
        if (!candidate.Init(error)) {
            return false;
        }
        *this = std::move(candidate);
        return true;
    }

    const ShaderVariantSchema::Entry *GlobalVariantLayout::Find(Name key) const
    {
        return schema.FindEntry(key);
    }

    bool GlobalVariantLayout::LoadPublished(sky::IFileSystem &products, std::string *error)
    {
        bool                found = false;
        ShaderVariantSchema published;
        for (uint32_t target = 0; target < static_cast<uint32_t>(ShaderTarget::END); ++target) {
            ShaderCacheIndex index;
            if (!LoadIndex(products, ShaderTargetDirName(target), index))
                continue;
            for (const auto &[path, entry] : index.paths) {
                if (!entry.schema.pipelineReservedBits)
                    continue;
                auto candidate = SelectVariantDomain(entry.schema, true);
                if (found && HashSchema(published) != HashSchema(candidate)) {
                    if (error)
                        *error = "Published shaders disagree on Pipeline selection metadata";
                    return false;
                }
                published = std::move(candidate);
                found     = true;
            }
        }
        if (!found) {
            if (error)
                *error = "Published Pipeline selection metadata is missing or obsolete; recook shaders";
            return false;
        }
        schema       = std::move(published);
        reservedBits = static_cast<uint16_t>(schema.pipelineReservedBits);
        return Init(error);
    }

    void AppendTileLocalReadVariants(const DeviceCapability &caps, const GlobalVariantLayout &layout, ShaderVariant &pipelineValues)
    {
        auto setKey = [&](Name key, uint32_t value) {
            const auto *entry = layout.Find(key);
            if (!entry)
                return;
            for (auto &existing : pipelineValues.entries) {
                if (existing.key == key) {
                    existing.value = value;
                    return;
                }
            }
            if (value != entry->defaultValue)
                pipelineValues.entries.push_back({key, value, entry->type});
        };
        setKey(Name("AURORA_TILE_LOCAL_READ"), caps.supportsTileLocalRead ? 1u : 0u);
        setKey(Name("AURORA_TILE_DEPTH_LOCAL_READ"), caps.supportsDepthTileLocalRead ? 1u : 0u);
    }

    void AppendPipelineProfileVariants(ScenePipelineProfile profile, const GlobalVariantLayout &layout, ShaderVariant &pipelineValues)
    {
        const Name  key("AURORA_MOBILE_PROFILE");
        const auto *entry = layout.Find(key);
        if (!entry) {
            return;
        }
        const ScenePipelineProfile resolved = ResolveScenePipelineProfile(profile);
        const uint32_t             value    = resolved == ScenePipelineProfile::MOBILE ? 1u : 0u;
        if (value == entry->defaultValue) {
            std::erase_if(pipelineValues.entries, [&](const ShaderVariantEntry &existing) { return existing.key == key; });
            return;
        }
        for (auto &existing : pipelineValues.entries) {
            if (existing.key == key) {
                existing.value = value;
                existing.type  = entry->type;
                return;
            }
        }
        pipelineValues.entries.push_back({key, value, entry->type});
    }

} // namespace sky::aurora
