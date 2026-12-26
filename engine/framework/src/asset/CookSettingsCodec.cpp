//
// Reflection-driven cook settings codec (see CookSettingsCodec.h).
//

#include <framework/asset/CookSettingsCodec.h>

#include <core/file/BinaryCodec.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetRef.h>
#include <framework/serialization/SerializationContext.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <rapidjson/document.h>
#include <rapidjson/internal/dtoa.h>

namespace sky::cook_settings {

    namespace {

        template <typename T>
        bool MatchesType(const TypeInfoRT *info)
        {
            return detail::SameTypeInfo(info, TypeInfo<T>::RtInfo());
        }

        bool ParseStrictJsonUuid(const rapidjson::Value &val, std::string_view label, std::string_view key, Uuid &out, std::string &error)
        {
            if (!val.IsString()) {
                error = std::string(label) + " setting '" + std::string(key) + "' must be a string";
                return false;
            }
            const std::string_view text(val.GetString(), val.GetStringLength());
            out = {};
            if (!text.empty()) {
                if (!Uuid::TryParseCanonical(text, out)) {
                    error = std::string(label) + " setting '" + std::string(key) + "' must be a valid UUID string";
                    return false;
                }
                if (!out) {
                    error = std::string(label) + " setting '" + std::string(key) + "' must be a nonzero UUID";
                    return false;
                }
            }
            return true;
        }

        bool ParseStrictInt64(std::string_view text, int64_t &out)
        {
            if (text.empty()) {
                return false;
            }
            int64_t           val = 0;
            const char *const end = text.data() + text.size();
            const auto        res = std::from_chars(text.data(), end, val, 10);
            if (res.ec != std::errc{} || res.ptr != end) {
                return false;
            }
            out = val;
            return true;
        }

        bool ParseStrictUint64(std::string_view text, uint64_t &out)
        {
            if (text.empty()) {
                return false;
            }
            uint64_t          val = 0;
            const char *const end = text.data() + text.size();
            const auto        res = std::from_chars(text.data(), end, val, 10);
            if (res.ec != std::errc{} || res.ptr != end) {
                return false;
            }
            out = val;
            return true;
        }

        bool ParseStrictDouble(std::string_view text, double &out)
        {
            if (text.empty()) {
                return false;
            }
            size_t pos      = 0;
            bool   negative = false;
            if (text[pos] == '-') {
                negative = true;
                ++pos;
            } else if (text[pos] == '+') {
                ++pos;
            }
            if (pos >= text.size()) {
                return false;
            }

            const size_t intStart           = pos;
            bool         hasNonZeroMantissa = false;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                if (text[pos] != '0') {
                    hasNonZeroMantissa = true;
                }
                ++pos;
            }
            const size_t intLen = pos - intStart;

            size_t fracStart = 0;
            size_t fracLen   = 0;
            if (pos < text.size() && text[pos] == '.') {
                ++pos;
                fracStart = pos;
                while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                    if (text[pos] != '0') {
                        hasNonZeroMantissa = true;
                    }
                    ++pos;
                }
                fracLen = pos - fracStart;
            }
            if (intLen == 0 && fracLen == 0) {
                return false;
            }

            size_t expStart = 0;
            size_t expLen   = 0;
            if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
                expStart = pos;
                ++pos;
                if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) {
                    ++pos;
                }
                const size_t expDigitsStart = pos;
                while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                    ++pos;
                }
                if (pos == expDigitsStart) {
                    return false;
                }
                expLen = pos - expStart;
            }
            if (pos != text.size()) {
                return false;
            }

            // Normalize into strict RFC 8259 JSON number syntax for kParseFullPrecisionFlag.
            std::string jsonNum;
            jsonNum.reserve(text.size() + 4);
            if (negative) {
                jsonNum.push_back('-');
            }
            if (intLen == 0) {
                jsonNum.push_back('0');
            } else {
                size_t firstNonZero = intStart;
                while (firstNonZero + 1 < intStart + intLen && text[firstNonZero] == '0') {
                    ++firstNonZero;
                }
                jsonNum.append(text.data() + firstNonZero, (intStart + intLen) - firstNonZero);
            }
            if (fracLen > 0) {
                jsonNum.push_back('.');
                jsonNum.append(text.data() + fracStart, fracLen);
            }
            if (expLen > 0) {
                jsonNum.append(text.data() + expStart, expLen);
            }

            rapidjson::Document doc;
            doc.Parse<rapidjson::kParseFullPrecisionFlag>(jsonNum.c_str(), jsonNum.size());
            if (doc.HasParseError() || !doc.IsNumber()) {
                return false;
            }
            const double val = doc.GetDouble();
            if (!std::isfinite(val) || (hasNonZeroMantissa && val == 0.0)) {
                return false;
            }
            out = val;
            return true;
        }

        bool FormatFiniteDouble(double value, std::string &out)
        {
            if (!std::isfinite(value)) {
                return false;
            }
            if (value == 0.0) {
                value = 0.0;
            }
            char        buf[64];
            char *const end = rapidjson::internal::dtoa(value, buf);
            out.assign(buf, static_cast<size_t>(end - buf));
            return true;
        }

        bool IsUuidType(const TypeInfoRT *info)
        {
            return MatchesType<Uuid>(info);
        }

        bool IsStringType(const TypeInfoRT *info)
        {
            return MatchesType<std::string>(info);
        }

        template <typename T>
        bool AssignSigned(const serialize::TypeMemberNode &member, void *obj, int64_t val, std::string_view key, std::string &error)
        {
            if (val < static_cast<int64_t>(std::numeric_limits<T>::min()) || val > static_cast<int64_t>(std::numeric_limits<T>::max())) {
                error = "Setting '" + std::string(key) + "' integer value is out of range";
                return false;
            }
            const T typed = static_cast<T>(val);
            return member.setterFn != nullptr && member.setterFn(obj, &typed);
        }

        template <typename T>
        bool AssignUnsigned(const serialize::TypeMemberNode &member, void *obj, uint64_t val, std::string_view key, std::string &error)
        {
            if (val > static_cast<uint64_t>(std::numeric_limits<T>::max())) {
                error = "Setting '" + std::string(key) + "' unsigned integer value is out of range";
                return false;
            }
            const T typed = static_cast<T>(val);
            return member.setterFn != nullptr && member.setterFn(obj, &typed);
        }

        bool ParseJsonIntoSigned(const rapidjson::Value &val, bool allowStringCoercion, int64_t &out)
        {
            if (val.IsInt64()) {
                out = val.GetInt64();
                return true;
            }
            if (val.IsUint64()) {
                const uint64_t u = val.GetUint64();
                if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                    out = static_cast<int64_t>(u);
                    return true;
                }
                return false;
            }
            if (allowStringCoercion && val.IsString()) {
                return ParseStrictInt64(std::string_view(val.GetString(), val.GetStringLength()), out);
            }
            return false;
        }

        bool ParseJsonIntoUnsigned(const rapidjson::Value &val, bool allowStringCoercion, uint64_t &out)
        {
            if (val.IsUint64()) {
                out = val.GetUint64();
                return true;
            }
            if (val.IsInt64()) {
                const int64_t s = val.GetInt64();
                if (s >= 0) {
                    out = static_cast<uint64_t>(s);
                    return true;
                }
                return false;
            }
            if (allowStringCoercion && val.IsString()) {
                return ParseStrictUint64(std::string_view(val.GetString(), val.GetStringLength()), out);
            }
            return false;
        }

        bool ParseJsonIntoDouble(const rapidjson::Value &val, bool allowStringCoercion, double &out)
        {
            if (val.IsNumber()) {
                const double d = val.GetDouble();
                if (!std::isfinite(d)) {
                    return false;
                }
                out = d;
                return true;
            }
            if (allowStringCoercion && val.IsString()) {
                return ParseStrictDouble(std::string_view(val.GetString(), val.GetStringLength()), out);
            }
            return false;
        }

        bool ApplyJsonValueToMember(const serialize::TypeMemberNode &member,
                                    std::string_view                 key,
                                    const rapidjson::Value          &val,
                                    bool                             allowStringCoercion,
                                    void                            *obj,
                                    std::string                     &error)
        {
            const TypeInfoRT *info = member.info;
            if (info == nullptr || info->staticInfo == nullptr || member.setterFn == nullptr) {
                error = "Setting '" + std::string(key) + "' is not writable through reflection";
                return false;
            }

            if (info->staticInfo->isEnum) {
                const TypeNode *enumNode = GetTypeNode(info);
                if (enumNode == nullptr || info->writeEnum == nullptr) {
                    error = "Enum reflection unavailable for setting '" + std::string(key) + "'";
                    return false;
                }
                uint64_t rawValue = 0;
                bool     matched  = false;
                if (val.IsString()) {
                    const std::string_view token(val.GetString(), val.GetStringLength());
                    for (const auto &[enumVal, enumName] : enumNode->enums) {
                        if (enumName == token) {
                            rawValue = enumVal;
                            matched  = true;
                            break;
                        }
                    }
                    if (!matched && allowStringCoercion) {
                        uint64_t parsed = 0;
                        if (ParseStrictUint64(token, parsed) && enumNode->enums.contains(parsed)) {
                            rawValue = parsed;
                            matched  = true;
                        }
                    }
                } else if (val.IsInt64() || val.IsUint64()) {
                    uint64_t parsed = 0;
                    if (ParseJsonIntoUnsigned(val, false, parsed) && enumNode->enums.contains(parsed)) {
                        rawValue = parsed;
                        matched  = true;
                    }
                }
                if (!matched) {
                    error = "Invalid enum value for setting '" + std::string(key) + "'";
                    return false;
                }
                Any temp = MakeAny(info->registeredId);
                if (!temp || !info->writeEnum(temp.Data(), static_cast<int64_t>(rawValue)) || !member.setterFn(obj, temp.Data())) {
                    error = "Failed to assign enum setting '" + std::string(key) + "'";
                    return false;
                }
                return true;
            }

            if (const auto *assetRefInfo = GetAssetRefInfo(info); assetRefInfo != nullptr) {
                Uuid id;
                if (!ParseStrictJsonUuid(val, "AssetRef", key, id, error)) {
                    return false;
                }
                Any temp = MakeAny(info->registeredId);
                if (!temp) {
                    error = "Failed to construct AssetRef for setting '" + std::string(key) + "'";
                    return false;
                }
                static_cast<AssetRefBase *>(temp.Data())->id = id;
                if (!member.setterFn(obj, temp.Data())) {
                    error = "Failed to assign AssetRef setting '" + std::string(key) + "'";
                    return false;
                }
                return true;
            }

            if (IsUuidType(info)) {
                Uuid id;
                if (!ParseStrictJsonUuid(val, "UUID", key, id, error)) {
                    return false;
                }
                if (!member.setterFn(obj, &id)) {
                    error = "Failed to assign UUID setting '" + std::string(key) + "'";
                    return false;
                }
                return true;
            }

            if (IsStringType(info)) {
                if (!val.IsString()) {
                    error = "String setting '" + std::string(key) + "' must be a string";
                    return false;
                }
                const std::string str(val.GetString(), val.GetStringLength());
                if (!member.setterFn(obj, &str)) {
                    error = "Failed to assign string setting '" + std::string(key) + "'";
                    return false;
                }
                return true;
            }

            switch (info->staticInfo->primitiveKind) {
            case PrimitiveKind::BOOL: {
                bool parsed = false;
                if (val.IsBool()) {
                    parsed = val.GetBool();
                } else if (allowStringCoercion && val.IsString()) {
                    const std::string_view token(val.GetString(), val.GetStringLength());
                    if (token == "true" || token == "1") {
                        parsed = true;
                    } else if (token == "false" || token == "0") {
                        parsed = false;
                    } else {
                        error = "Boolean setting '" + std::string(key) + "' has invalid value";
                        return false;
                    }
                } else {
                    error = "Boolean setting '" + std::string(key) + "' must be a boolean";
                    return false;
                }
                return member.setterFn(obj, &parsed);
            }
            case PrimitiveKind::INT8:
            case PrimitiveKind::INT16:
            case PrimitiveKind::INT32:
            case PrimitiveKind::INT64: {
                int64_t parsed = 0;
                if (!ParseJsonIntoSigned(val, allowStringCoercion, parsed)) {
                    error = "Integer setting '" + std::string(key) + "' has invalid value";
                    return false;
                }
                if (info->staticInfo->primitiveKind == PrimitiveKind::INT8) {
                    return AssignSigned<int8_t>(member, obj, parsed, key, error);
                }
                if (info->staticInfo->primitiveKind == PrimitiveKind::INT16) {
                    return AssignSigned<int16_t>(member, obj, parsed, key, error);
                }
                if (info->staticInfo->primitiveKind == PrimitiveKind::INT32) {
                    return AssignSigned<int32_t>(member, obj, parsed, key, error);
                }
                return AssignSigned<int64_t>(member, obj, parsed, key, error);
            }
            case PrimitiveKind::UINT8:
            case PrimitiveKind::UINT16:
            case PrimitiveKind::UINT32:
            case PrimitiveKind::UINT64: {
                uint64_t parsed = 0;
                if (!ParseJsonIntoUnsigned(val, allowStringCoercion, parsed)) {
                    error = "Unsigned integer setting '" + std::string(key) + "' has invalid value";
                    return false;
                }
                if (info->staticInfo->primitiveKind == PrimitiveKind::UINT8) {
                    return AssignUnsigned<uint8_t>(member, obj, parsed, key, error);
                }
                if (info->staticInfo->primitiveKind == PrimitiveKind::UINT16) {
                    return AssignUnsigned<uint16_t>(member, obj, parsed, key, error);
                }
                if (info->staticInfo->primitiveKind == PrimitiveKind::UINT32) {
                    return AssignUnsigned<uint32_t>(member, obj, parsed, key, error);
                }
                return AssignUnsigned<uint64_t>(member, obj, parsed, key, error);
            }
            case PrimitiveKind::FLOAT: {
                double parsed = 0.0;
                if (!ParseJsonIntoDouble(val, allowStringCoercion, parsed)) {
                    error = "Float setting '" + std::string(key) + "' has invalid value";
                    return false;
                }
                const float f = static_cast<float>(parsed);
                if (!std::isfinite(f) || (parsed != 0.0 && f == 0.0f)) {
                    error = "Float setting '" + std::string(key) + "' is out of range";
                    return false;
                }
                return member.setterFn(obj, &f);
            }
            case PrimitiveKind::DOUBLE: {
                double parsed = 0.0;
                if (!ParseJsonIntoDouble(val, allowStringCoercion, parsed)) {
                    error = "Double setting '" + std::string(key) + "' has invalid value";
                    return false;
                }
                return member.setterFn(obj, &parsed);
            }
            default:
                error = "Unsupported reflected setting type for '" + std::string(key) + "'";
                return false;
            }
        }

        bool FormatMemberValue(const serialize::TypeMemberNode &member, const void *obj, std::string &out)
        {
            if (member.info == nullptr || member.info->staticInfo == nullptr || member.getterConstFn == nullptr) {
                return false;
            }
            const Any value = member.getterConstFn(obj);
            if (!value) {
                return false;
            }
            const TypeInfoRT *info = member.info;

            if (info->staticInfo->isEnum) {
                int64_t  rawSigned   = 0;
                uint64_t rawUnsigned = 0;
                if (info->readEnum == nullptr || !info->readEnum(value.Data(), rawSigned, rawUnsigned)) {
                    return false;
                }
                if (const TypeNode *enumNode = GetTypeNode(info); enumNode != nullptr) {
                    if (const auto it = enumNode->enums.find(rawUnsigned); it != enumNode->enums.end()) {
                        out.assign(it->second.data(), it->second.size());
                        return true;
                    }
                }
                out = std::to_string(rawUnsigned);
                return true;
            }

            if (GetAssetRefInfo(info) != nullptr) {
                const Uuid id = static_cast<const AssetRefBase *>(value.Data())->GetId();
                out           = id ? id.ToString() : std::string{};
                return true;
            }

            if (IsUuidType(info)) {
                const Uuid &id = *static_cast<const Uuid *>(value.Data());
                out            = id ? id.ToString() : std::string{};
                return true;
            }

            if (IsStringType(info)) {
                out = *static_cast<const std::string *>(value.Data());
                return true;
            }

            switch (info->staticInfo->primitiveKind) {
            case PrimitiveKind::BOOL:
                out = *static_cast<const bool *>(value.Data()) ? "true" : "false";
                return true;
            case PrimitiveKind::INT8:
                out = std::to_string(static_cast<int>(*static_cast<const int8_t *>(value.Data())));
                return true;
            case PrimitiveKind::INT16:
                out = std::to_string(*static_cast<const int16_t *>(value.Data()));
                return true;
            case PrimitiveKind::INT32:
                out = std::to_string(*static_cast<const int32_t *>(value.Data()));
                return true;
            case PrimitiveKind::INT64:
                out = std::to_string(*static_cast<const int64_t *>(value.Data()));
                return true;
            case PrimitiveKind::UINT8:
                out = std::to_string(static_cast<unsigned>(*static_cast<const uint8_t *>(value.Data())));
                return true;
            case PrimitiveKind::UINT16:
                out = std::to_string(*static_cast<const uint16_t *>(value.Data()));
                return true;
            case PrimitiveKind::UINT32:
                out = std::to_string(*static_cast<const uint32_t *>(value.Data()));
                return true;
            case PrimitiveKind::UINT64:
                out = std::to_string(*static_cast<const uint64_t *>(value.Data()));
                return true;
            case PrimitiveKind::FLOAT: {
                const float f = *static_cast<const float *>(value.Data());
                return FormatFiniteDouble(static_cast<double>(f), out);
            }
            case PrimitiveKind::DOUBLE: {
                const double d = *static_cast<const double *>(value.Data());
                return FormatFiniteDouble(d, out);
            }
            default:
                return false;
            }
        }

        void AppendString(std::vector<uint8_t> &buf, std::string_view s)
        {
            AppendU32LE(buf, static_cast<uint32_t>(s.size()));
            buf.insert(buf.end(), s.begin(), s.end());
        }

        bool SerializeMemberCanonical(const serialize::TypeMemberNode &member, const void *obj, std::vector<uint8_t> &out)
        {
            if (member.info == nullptr || member.info->staticInfo == nullptr || member.getterConstFn == nullptr) {
                return false;
            }
            const Any value = member.getterConstFn(obj);
            if (!value) {
                return false;
            }
            const TypeInfoRT *info = member.info;

            if (info->staticInfo->isEnum) {
                int64_t  rawSigned   = 0;
                uint64_t rawUnsigned = 0;
                if (info->readEnum == nullptr || !info->readEnum(value.Data(), rawSigned, rawUnsigned)) {
                    return false;
                }
                out.push_back(0x01);
                AppendU64LE(out, rawUnsigned);
                return true;
            }

            if (GetAssetRefInfo(info) != nullptr) {
                const Uuid id = static_cast<const AssetRefBase *>(value.Data())->GetId();
                out.push_back(0x02);
                AppendU64LE(out, id.word[0]);
                AppendU64LE(out, id.word[1]);
                return true;
            }

            if (IsUuidType(info)) {
                const Uuid &id = *static_cast<const Uuid *>(value.Data());
                out.push_back(0x03);
                AppendU64LE(out, id.word[0]);
                AppendU64LE(out, id.word[1]);
                return true;
            }

            if (IsStringType(info)) {
                out.push_back(0x04);
                AppendString(out, *static_cast<const std::string *>(value.Data()));
                return true;
            }

            switch (info->staticInfo->primitiveKind) {
            case PrimitiveKind::BOOL:
                out.push_back(0x10);
                out.push_back(*static_cast<const bool *>(value.Data()) ? 1u : 0u);
                return true;
            case PrimitiveKind::INT8:
                out.push_back(0x11);
                AppendU64LE(out, static_cast<uint64_t>(static_cast<int64_t>(*static_cast<const int8_t *>(value.Data()))));
                return true;
            case PrimitiveKind::INT16:
                out.push_back(0x12);
                AppendU64LE(out, static_cast<uint64_t>(static_cast<int64_t>(*static_cast<const int16_t *>(value.Data()))));
                return true;
            case PrimitiveKind::INT32:
                out.push_back(0x13);
                AppendU64LE(out, static_cast<uint64_t>(static_cast<int64_t>(*static_cast<const int32_t *>(value.Data()))));
                return true;
            case PrimitiveKind::INT64:
                out.push_back(0x14);
                AppendU64LE(out, static_cast<uint64_t>(*static_cast<const int64_t *>(value.Data())));
                return true;
            case PrimitiveKind::UINT8:
                out.push_back(0x15);
                AppendU64LE(out, *static_cast<const uint8_t *>(value.Data()));
                return true;
            case PrimitiveKind::UINT16:
                out.push_back(0x16);
                AppendU64LE(out, *static_cast<const uint16_t *>(value.Data()));
                return true;
            case PrimitiveKind::UINT32:
                out.push_back(0x17);
                AppendU64LE(out, *static_cast<const uint32_t *>(value.Data()));
                return true;
            case PrimitiveKind::UINT64:
                out.push_back(0x18);
                AppendU64LE(out, *static_cast<const uint64_t *>(value.Data()));
                return true;
            case PrimitiveKind::FLOAT: {
                float f = *static_cast<const float *>(value.Data());
                if (f == 0.0f) {
                    f = 0.0f;
                }
                uint32_t bits = 0;
                std::memcpy(&bits, &f, sizeof(bits));
                out.push_back(0x19);
                AppendU32LE(out, bits);
                return true;
            }
            case PrimitiveKind::DOUBLE: {
                double d = *static_cast<const double *>(value.Data());
                if (d == 0.0) {
                    d = 0.0;
                }
                uint64_t bits = 0;
                std::memcpy(&bits, &d, sizeof(bits));
                out.push_back(0x1A);
                AppendU64LE(out, bits);
                return true;
            }
            default:
                return false;
            }
        }

        bool MemberValuesEqual(const serialize::TypeMemberNode &member, const void *lhsObj, const void *rhsObj)
        {
            if (member.getterConstFn == nullptr || member.info == nullptr) {
                return true;
            }
            const Any lhs = member.getterConstFn(lhsObj);
            const Any rhs = member.getterConstFn(rhsObj);
            if (!lhs || !rhs) {
                return !lhs && !rhs;
            }
            if (member.info->equals != nullptr) {
                return member.info->equals(lhs.Data(), rhs.Data());
            }
            std::vector<uint8_t> lhsBytes;
            std::vector<uint8_t> rhsBytes;
            if (SerializeMemberCanonical(member, lhsObj, lhsBytes) && SerializeMemberCanonical(member, rhsObj, rhsBytes)) {
                return lhsBytes == rhsBytes;
            }
            return false;
        }

    } // namespace

    bool ApplyJsonObject(const TypeNode *type,
                         std::string_view jsonObjectText,
                         Any             &inOutInstance,
                         bool             allowStringCoercion,
                         std::string     &error)
    {
        error.clear();
        if (type == nullptr || type->info == nullptr || !inOutInstance || inOutInstance.Info() == nullptr ||
            inOutInstance.Info()->registeredId != type->info->registeredId) {
            error = "Cook settings instance does not match reflected settings type";
            return false;
        }
        if (jsonObjectText.empty()) {
            return true;
        }

        rapidjson::Document doc;
        doc.Parse<rapidjson::kParseCommentsFlag | rapidjson::kParseFullPrecisionFlag>(jsonObjectText.data(), jsonObjectText.size());
        if (doc.HasParseError() || !doc.IsObject()) {
            error = "Cook settings JSON must be a valid object";
            return false;
        }

        Any working = inOutInstance;
        for (const auto &entry : doc.GetObject()) {
            const std::string_view key(entry.name.GetString(), entry.name.GetStringLength());
            const auto             memberIt = type->members.find(key);
            if (memberIt == type->members.end()) {
                error = "Unknown cook setting '" + std::string(key) + "' for type '" + std::string(type->info->name) + "'";
                return false;
            }
            if (!ApplyJsonValueToMember(memberIt->second, key, entry.value, allowStringCoercion, working.Data(), error)) {
                return false;
            }
        }
        inOutInstance = std::move(working);
        return true;
    }

    bool ApplyOverrideMap(const TypeNode                          *type,
                          const std::map<std::string, std::string> &overrides,
                          Any                                      &inOutInstance,
                          std::string                              &error)
    {
        error.clear();
        if (type == nullptr || type->info == nullptr || !inOutInstance || inOutInstance.Info() == nullptr ||
            inOutInstance.Info()->registeredId != type->info->registeredId) {
            error = "Cook settings instance does not match reflected settings type";
            return false;
        }
        if (overrides.empty()) {
            return true;
        }

        Any working = inOutInstance;
        for (const auto &[key, token] : overrides) {
            const auto memberIt = type->members.find(key);
            if (memberIt == type->members.end()) {
                error = "Unknown cook setting override '" + key + "' for type '" + std::string(type->info->name) + "'";
                return false;
            }
            rapidjson::Value strVal(token.c_str(), static_cast<rapidjson::SizeType>(token.size()));
            if (!ApplyJsonValueToMember(memberIt->second, key, strVal, true, working.Data(), error)) {
                return false;
            }
        }
        inOutInstance = std::move(working);
        return true;
    }

    bool SerializeCanonicalBytes(const TypeNode *type, const Any &instance, std::vector<uint8_t> &outBytes)
    {
        outBytes.clear();
        if (type == nullptr || type->info == nullptr || !instance || instance.Info() == nullptr ||
            instance.Info()->registeredId != type->info->registeredId) {
            return false;
        }

        std::vector<std::pair<std::string_view, const serialize::TypeMemberNode *>> sortedMembers;
        sortedMembers.reserve(type->members.size());
        for (const auto &[name, member] : type->members) {
            sortedMembers.emplace_back(name, &member);
        }
        std::sort(sortedMembers.begin(), sortedMembers.end(), [](const auto &a, const auto &b) { return a.first < b.first; });

        AppendString(outBytes, type->info->name);
        AppendU32LE(outBytes, static_cast<uint32_t>(sortedMembers.size()));
        for (const auto &[name, member] : sortedMembers) {
            AppendString(outBytes, name);
            if (!SerializeMemberCanonical(*member, instance.Data(), outBytes)) {
                outBytes.clear();
                return false;
            }
        }
        return true;
    }

    std::vector<std::pair<std::string, std::string>> Describe(const TypeNode *type, const Any &instance)
    {
        std::vector<std::pair<std::string, std::string>> out;
        if (type == nullptr || type->info == nullptr || !instance || instance.Info() == nullptr ||
            instance.Info()->registeredId != type->info->registeredId) {
            return out;
        }
        out.reserve(type->members.size());
        for (const auto &[name, member] : type->members) {
            std::string formatted;
            if (FormatMemberValue(member, instance.Data(), formatted)) {
                out.emplace_back(std::string(name), std::move(formatted));
            }
        }
        return out;
    }

    std::map<std::string, std::string> Diff(const TypeNode *type, const Any &baseline, const Any &edited)
    {
        std::map<std::string, std::string> out;
        if (type == nullptr || type->info == nullptr || !baseline || !edited || baseline.Info() == nullptr || edited.Info() == nullptr ||
            baseline.Info()->registeredId != type->info->registeredId || edited.Info()->registeredId != type->info->registeredId) {
            return out;
        }
        for (const auto &[name, member] : type->members) {
            if (!MemberValuesEqual(member, baseline.Data(), edited.Data())) {
                std::string formatted;
                if (FormatMemberValue(member, edited.Data(), formatted)) {
                    out.emplace(std::string(name), std::move(formatted));
                }
            }
        }
        return out;
    }

} // namespace sky::cook_settings
