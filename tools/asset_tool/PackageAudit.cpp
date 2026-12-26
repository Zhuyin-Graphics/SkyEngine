//
// C++ deep package auditor (`AssetTool audit --package`).
//

#include "PackageAudit.h"

#include "ToolCommon.h"
#include <aurora/shader/ShaderDistribution.h>
#include <core/file/FileSystem.h>
#include <core/file/PackageFormat.h>
#include <core/logger/Logger.h>
#include <core/util/String.h>
#include <framework/application/ModuleManifest.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetManager.h>
#include <framework/platform/BundleFileSystem.h>

#include <rapidjson/document.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

static const char *TAG = "PackageAudit";

namespace sky {

    namespace {

        bool IsForbiddenBinaryStem(std::string_view stem)
        {
            const std::string_view stripped = stem.starts_with("lib") ? stem.substr(3) : stem;
            if (stripped.starts_with("slang") || stripped.starts_with("dxcompiler") || stripped.starts_with("dxil") ||
                stripped.starts_with("shadercooktool") || stripped.starts_with("shaderheadertool") || stripped.starts_with("assettool") ||
                stripped.starts_with("sandbox") || stripped.starts_with("mcp") || stripped.starts_with("skymcpbridge") ||
                stripped.starts_with("skyusd")) {
                return true;
            }
            if (stripped.find("aurora.shadercompiler") != std::string_view::npos || stripped.find("aurora.cook") != std::string_view::npos ||
                stripped.find(".builder.") != std::string_view::npos || stripped.ends_with(".builder") ||
                stripped.find(".editor.") != std::string_view::npos || stripped.ends_with(".editor")) {
                return true;
            }
            return false;
        }

        bool StripBinaryExtension(std::string_view lowerName, std::string_view &outStem)
        {
            for (const std::string_view ext : {".dll", ".dylib", ".exe", ".pdb", ".lib", ".a", ".so", ".framework"}) {
                if (lowerName.size() > ext.size() && lowerName.ends_with(ext)) {
                    outStem = lowerName.substr(0, lowerName.size() - ext.size());
                    return true;
                }
            }
            const size_t soPos = lowerName.find(".so.");
            if (soPos == std::string_view::npos || soPos == 0u) {
                return false;
            }
            const std::string_view versionTail = lowerName.substr(soPos + 4u);
            if (versionTail.empty()) {
                return false;
            }
            bool sawDigit = false;
            bool prevDot  = true;
            for (const char ch : versionTail) {
                if (ch >= '0' && ch <= '9') {
                    sawDigit = true;
                    prevDot  = false;
                } else if (ch == '.' && !prevDot) {
                    prevDot = true;
                } else {
                    return false;
                }
            }
            if (!sawDigit || prevDot) {
                return false;
            }
            outStem = lowerName.substr(0, soPos);
            return true;
        }

        bool IsForbiddenExtensionlessTool(std::string_view lowerName)
        {
            return lowerName == "assettool" || lowerName == "shadercooktool" || lowerName == "shaderheadertool" ||
                   lowerName == "skymcpbridge" || lowerName == "sandboxeditor" || lowerName == "slangc" || lowerName == "dxc";
        }

        bool IsForbiddenScopedConfigOrManifest(std::string_view lowerRel)
        {
            return lowerRel == "configs/cook_targets.jsonc" || lowerRel == "configs/modules.json" ||
                   lowerRel == "configs/modules_editor.json" || lowerRel == "configs/modules_asset_tool.json" ||
                   lowerRel == "configs/modules_asset_audit.json" || lowerRel == "configs/export_preset.schema.json" ||
                   lowerRel == "configs/shader_requirements.json" || lowerRel == "products/bundles.json" ||
                   lowerRel == "products/asset-roots.json" || lowerRel == "products/asset-closure.json" ||
                   lowerRel == "products/shaders/requirements.json" || lowerRel == "bundles.json" ||
                   lowerRel == "resource.meta" || lowerRel == "shader.meta";
        }

        bool IsForbiddenShippingRelativePath(std::string_view relPosix, bool isDirectory, std::string &outReason)
        {
            std::string normalized(relPosix);
            std::replace(normalized.begin(), normalized.end(), '\\', '/');
            while (!normalized.empty() && normalized.front() == '/') {
                normalized.erase(normalized.begin());
            }
            const std::string lower = ToLowerAscii(normalized);
            if (lower.empty()) {
                return false;
            }

            // Split path segments to catch .bulk_gen anywhere and *.framework/ segments.
            std::vector<std::string_view> parts;
            size_t                        pos = 0;
            while (pos < lower.size()) {
                const size_t next = lower.find('/', pos);
                const auto   seg =
                    (next == std::string::npos) ? std::string_view(lower).substr(pos) : std::string_view(lower).substr(pos, next - pos);
                if (!seg.empty()) {
                    parts.push_back(seg);
                }
                if (next == std::string::npos) {
                    break;
                }
                pos = next + 1u;
            }
            if (parts.empty()) {
                return false;
            }
            for (const auto seg : parts) {
                if (seg == ".bulk_gen") {
                    outReason = "forbidden .bulk_gen directory in shipping package: " + normalized;
                    return true;
                }
                if (seg.size() > 10u && seg.ends_with(".framework")) {
                    const std::string_view stem = seg.substr(0, seg.size() - 10u);
                    if (IsForbiddenBinaryStem(stem)) {
                        outReason = "forbidden shipping framework: " + normalized;
                        return true;
                    }
                }
            }
            if (lower == "assets/shaders" || lower.starts_with("assets/shaders/")) {
                outReason = "forbidden shader sources in shipping package: " + normalized;
                return true;
            }
            if (isDirectory) {
                return false;
            }
            if (IsForbiddenScopedConfigOrManifest(lower)) {
                outReason = "forbidden shipping config/manifest: " + normalized;
                return true;
            }
            const std::string_view fileName = parts.back();
            std::string_view       stem;
            if (StripBinaryExtension(fileName, stem)) {
                if (IsForbiddenBinaryStem(stem)) {
                    outReason = "forbidden shipping binary/library: " + normalized;
                    return true;
                }
            } else if (fileName.find('.') == std::string_view::npos && IsForbiddenExtensionlessTool(fileName)) {
                outReason = "forbidden shipping tool executable: " + normalized;
                return true;
            }
            return false;
        }

        bool ScanShippingContamination(const std::filesystem::path &rootDir, std::string &outViolation)
        {
            std::error_code ec;
            for (std::filesystem::recursive_directory_iterator it(rootDir, ec), end; !ec && it != end; it.increment(ec)) {
                const auto      rel = it->path().lexically_relative(rootDir).generic_string();
                std::error_code typeEc;
                const bool      isDir = it->is_directory(typeEc) && !typeEc;
                if (IsForbiddenShippingRelativePath(rel, isDir, outViolation)) {
                    return false;
                }
            }
            if (ec) {
                outViolation = "failed scanning shipping package directory '" + rootDir.string() + "': " + ec.message();
                return false;
            }
            return true;
        }

        bool VerifyShaderProducts(const FileSystemPtr &bundleFs, bool requireShaders, bool hasShaderEntries, std::string &error)
        {
            const bool hasDist = bundleFs->FileExist(FilePath("products/shaders/distribution.json"));
            if (!hasDist) {
                if (requireShaders || hasShaderEntries) {
                    error = "missing required products/shaders/distribution.json in shipping package";
                    return false;
                }
                return true;
            }
            const auto shaderFs = bundleFs->CreateSubSystem("products/shaders", false);
            if (!shaderFs) {
                error = "failed to open products/shaders sub-filesystem";
                return false;
            }
            aurora::ShaderDistributionManifest manifest;
            return aurora::ValidateShaderDistribution(*shaderFs, manifest, error, true);
        }

    } // namespace

    ProductStatus RunPackageAudit(const PackageAuditOptions &options)
    {
        if (options.packageDir.empty()) {
            return asset_tool::Invalid("AssetTool audit requires --package <dir>");
        }
        if (options.requireShaders && options.allowNoShaders) {
            return asset_tool::Invalid("--require-shaders and --allow-no-shaders are mutually exclusive");
        }
        std::error_code ec;
        if (!std::filesystem::is_directory(options.packageDir, ec)) {
            return asset_tool::Invalid("package directory does not exist: " + options.packageDir.string());
        }

        if (options.shipping) {
            std::string violation;
            if (!ScanShippingContamination(options.packageDir, violation)) {
                return asset_tool::Invalid(violation);
            }
        }

        // Mount via real runtime CreateBundleFileSystem over a read-only NativeFileSystem.
        const FileSystemPtr baseFs   = new NativeFileSystem(FilePath(options.packageDir), true);
        const FileSystemPtr bundleFs = CreateBundleFileSystem(baseFs);
        if (!bundleFs) {
            return asset_tool::Invalid("CreateBundleFileSystem failed to mount package (corrupt package.meta or SKYPGK2 volume): " +
                                       options.packageDir.string());
        }

        std::vector<std::string> bundleFiles;
        if (!bundleFs->ListFiles(bundleFiles)) {
            return asset_tool::Invalid("failed to enumerate files in mounted package: " + options.packageDir.string());
        }

        ec.clear();
        bool hasShaderEntries = std::filesystem::exists(options.packageDir / "products" / "shaders", ec);
        for (const auto &rel : bundleFiles) {
            const std::string lowerRel = ToLowerAscii(rel);
            if (lowerRel == "products/shaders" || lowerRel.starts_with("products/shaders/")) {
                hasShaderEntries = true;
            }
            if (options.shipping) {
                std::string violation;
                if (IsForbiddenShippingRelativePath(rel, false, violation)) {
                    return asset_tool::Invalid("inside mounted package: " + violation);
                }
            }
        }

        // Verify configs/modules_game.json if present.
        std::string defaultScene;
        if (const auto cfgFile = bundleFs->OpenFile(FilePath("configs/modules_game.json"))) {
            std::string cfgText;
            if (!cfgFile->ReadString(cfgText)) {
                return asset_tool::Invalid("failed to read configs/modules_game.json from mounted package");
            }
            rapidjson::Document doc;
            doc.Parse(cfgText.c_str(), cfgText.size());
            if (doc.HasParseError() || !doc.IsObject()) {
                return asset_tool::Invalid("invalid JSON in packaged configs/modules_game.json");
            }
            if (doc.HasMember("modules")) {
                const auto parsed = ParseModuleManifest(cfgText);
                if (const auto *err = std::get_if<std::string>(&parsed)) {
                    return asset_tool::Invalid("invalid module manifest in package: " + *err);
                }
                if (options.shipping) {
                    for (const auto &mod : std::get<std::vector<ModuleInfo>>(parsed)) {
                        if (asset_tool::IsForbiddenShippingModule(mod.name)) {
                            return asset_tool::Invalid("forbidden shipping module declared in configs/modules_game.json: " + mod.name);
                        }
                    }
                }
            }
            if (doc.HasMember("game") && doc["game"].IsObject() && doc["game"].HasMember("defaultScene") &&
                doc["game"]["defaultScene"].IsString()) {
                defaultScene.assign(doc["game"]["defaultScene"].GetString(), doc["game"]["defaultScene"].GetStringLength());
            }
        }

        // Verify products/catalog.bin (SCAT v2) and every referenced SPRD v3 product.
        const auto productsFs = bundleFs->CreateSubSystem("products", false);
        if (!productsFs) {
            return asset_tool::Invalid("mounted package has no products/ filesystem");
        }
        AssetCatalog catalog;
        bool         catalogExisted = false;
        if (!AssetCatalog::Load(productsFs, catalog, &catalogExisted) || !catalogExisted) {
            return asset_tool::Invalid("missing or corrupt products/catalog.bin in mounted package");
        }

        const std::string auditBundleKey = "__package_audit_products__";
        AssetManager::Get()->ResetRuntimeState();
        AssetManager::Get()->AddAssetProductBundle(new AssetProductBundle(productsFs, auditBundleKey));

        const auto               entries = catalog.ToEntries();
        std::unordered_set<Uuid> catalogUuids;
        catalogUuids.reserve(entries.size());
        for (const auto &e : entries) {
            catalogUuids.insert(e.uuid);
        }

        if (!defaultScene.empty()) {
            std::string normScene;
            if (!NormalizeLogicalPath(defaultScene, normScene)) {
                return asset_tool::Invalid("non-canonical defaultScene in configs/modules_game.json: " + defaultScene);
            }
            const Uuid sceneId = catalog.FindPath(normScene);
            if (!sceneId) {
                return asset_tool::Invalid("defaultScene missing from packaged products/catalog.bin: " + normScene);
            }
            AssetCatalogEntryView view;
            if (!catalog.FindUuid(sceneId, view) || view.type != "World") {
                return asset_tool::Invalid("defaultScene does not resolve to a World asset: " + normScene);
            }
        }

        for (const auto &entry : entries) {
            for (const auto &dep : entry.dependencies) {
                if (dep.uuid && !catalogUuids.contains(dep.uuid)) {
                    return asset_tool::Invalid("incomplete package closure: " + entry.uuid.ToString() + " references missing dependency " +
                                               dep.uuid.ToString());
                }
            }
            if (const auto status = asset_tool::VerifyCatalogEntryAgainstProduct(entry, auditBundleKey, options.verifyPayloads); !status) {
                return status;
            }
        }

        const bool  requireShaders = options.requireShaders || (options.shipping && !options.allowNoShaders);
        std::string shaderErr;
        if (!VerifyShaderProducts(bundleFs, requireShaders, hasShaderEntries, shaderErr)) {
            return asset_tool::Invalid(shaderErr);
        }

        LOG_I(TAG, "audited packaged bundle '%s': %zu verified product(s) (%s)", options.packageDir.string().c_str(), entries.size(),
              options.verifyPayloads ? "deep payload decode" : "checksum & metadata");
        return {};
    }

} // namespace sky
