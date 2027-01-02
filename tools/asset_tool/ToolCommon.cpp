//
// Shared helpers for AssetTool built-in subcommands (see ToolCommon.h).
//

#include "ToolCommon.h"

#include <core/file/FileIO.h>
#include <framework/application/ShippingHygieneGenerated.h>
#include <framework/asset/AssetManager.h>

namespace sky::asset_tool {

    bool IsForbiddenShippingModule(std::string_view name)
    {
        return shipping::IsForbiddenShippingModule(name);
    }

    bool IsShippingDevOnlyConfig(std::string_view relLogical)
    {
        return shipping::IsShippingDevOnlyConfig(relLogical);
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

    bool IsPathWithinRoot(const std::filesystem::path &candidate, const std::filesystem::path &canonicalRoot, bool requireRegularFile)
    {
        std::error_code ec;
        if (requireRegularFile && !std::filesystem::is_regular_file(ToNativeFsPath(candidate), ec)) {
            return false;
        }
        const auto resolved = std::filesystem::weakly_canonical(candidate, ec);
        if (ec) {
            return false;
        }
        const auto rel = resolved.lexically_relative(canonicalRoot);
        return !rel.empty() && !rel.is_absolute() && rel.generic_string().rfind("..", 0) != 0;
    }

    ProductStatus VerifyCatalogEntryAgainstProduct(const AssetCatalogEntry &entry, const std::string &bundleKey, bool verifyPayload)
    {
        AssetProductInspection inspected;
        const auto             inspectStatus = AssetManager::Get()->InspectProduct(entry.uuid, bundleKey, inspected, verifyPayload);
        if (!inspectStatus) {
            return Invalid("product verification failed for " + entry.uuid.ToString() + ": " + inspectStatus.message);
        }
        if (entry.type != inspected.type || entry.headerSize != inspected.headerSize || entry.bulkSize != inspected.bulkSize ||
            entry.contentChecksum != inspected.checksum || entry.dependencies.size() != inspected.dependencies.size()) {
            return Invalid("catalog metadata mismatch for product: " + entry.uuid.ToString());
        }
        for (size_t d = 0; d < entry.dependencies.size(); ++d) {
            const uint32_t expectedFlag = d < inspected.dependencyFlags.size() ? inspected.dependencyFlags[d] : 0u;
            if (entry.dependencies[d].uuid != inspected.dependencies[d] || entry.dependencies[d].flags != expectedFlag) {
                return Invalid("catalog dependency mismatch for product: " + entry.uuid.ToString());
            }
        }
        return {};
    }

} // namespace sky::asset_tool
