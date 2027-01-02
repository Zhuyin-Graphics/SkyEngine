//
// Created on 2027/01/02.
//

#include <framework/project/ShaderSourceStager.h>

#include <core/file/FileIO.h>
#include <core/file/FileSystem.h>
#include <core/util/String.h>
#include <framework/asset/AssetProduct.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/project/ProjectResourceDiscovery.h>

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

#include <algorithm>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace sky {

    namespace {

        constexpr std::string_view kShaderSourcesManifest = "shader-sources.json";
        constexpr std::string_view kGeneratedMarkerPrefix = "// Generated from ";

        bool IsShaderLogicalPath(std::string_view path)
        {
            if (path.empty() || path.front() == '/' || path.back() == '/') {
                return false;
            }
            for (const unsigned char ch : path) {
                const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                                ch == '_' || ch == '-' || ch == '.' || ch == '/';
                if (!ok) {
                    return false;
                }
            }
            size_t start = 0;
            while (start < path.size()) {
                const size_t           end     = path.find('/', start);
                const std::string_view segment = (end == std::string_view::npos) ? path.substr(start) : path.substr(start, end - start);
                if (segment.empty() || segment == "." || segment == "..") {
                    return false;
                }
                if (end == std::string_view::npos) {
                    break;
                }
                start = end + 1u;
            }
            return true;
        }

        std::filesystem::path StripWindowsExtendedPrefix(const std::filesystem::path &path)
        {
#if defined(_WIN32)
            const auto &native = path.native();
            if (native.rfind(L"\\\\?\\UNC\\", 0) == 0) {
                return std::filesystem::path(L"\\\\" + native.substr(8));
            }
            if (native.rfind(L"\\\\?\\", 0) == 0) {
                return std::filesystem::path(native.substr(4));
            }
#endif
            return path;
        }

        bool IsLexicallyStrictlyInside(const std::filesystem::path &candidate, const std::filesystem::path &container)
        {
            const auto rel = StripWindowsExtendedPrefix(candidate).lexically_relative(StripWindowsExtendedPrefix(container));
            if (rel.empty() || rel.is_absolute()) {
                return false;
            }
            const std::string relStr = rel.generic_string();
            return relStr != "." && relStr != ".." && !relStr.starts_with("../");
        }

        bool IsLexicallyWithinOrEqual(const std::filesystem::path &candidate, const std::filesystem::path &container)
        {
            return StripWindowsExtendedPrefix(candidate) == StripWindowsExtendedPrefix(container) ||
                   IsLexicallyStrictlyInside(candidate, container);
        }

        bool HasSymlinkBetween(const std::filesystem::path &root, std::string_view logicalRel, std::string &error)
        {
            std::filesystem::path cur   = StripWindowsExtendedPrefix(root);
            size_t                start = 0;
            while (start < logicalRel.size()) {
                const size_t           end     = logicalRel.find('/', start);
                const std::string_view segment = (end == std::string_view::npos) ? logicalRel.substr(start) : logicalRel.substr(start, end - start);
                cur /= std::filesystem::path(segment);
                std::error_code ec;
                const auto      st = std::filesystem::symlink_status(ToNativeFsPath(cur), ec);
                if (ec) {
                    if (ec == std::errc::no_such_file_or_directory) {
                        return false;
                    }
                    error = "Failed to inspect path '" + cur.string() + "': " + ec.message();
                    return true;
                }
                if (st.type() == std::filesystem::file_type::not_found) {
                    return false;
                }
                if (std::filesystem::is_symlink(st)) {
                    error = "Symlink is not allowed in shader staging path: " + cur.string();
                    return true;
                }
                if (end == std::string_view::npos) {
                    break;
                }
                start = end + 1u;
            }
            return false;
        }

        bool ReadRawBytesToString(const std::filesystem::path &path, std::string &out, std::string &error)
        {
            std::vector<uint8_t> bytes;
            if (!ReadBin(FilePath(path), bytes)) {
                error = "Failed to read file: " + path.string();
                return false;
            }
            out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
            return true;
        }

        void NormalizeCrlfToLf(std::string &content)
        {
            size_t write = 0;
            for (size_t read = 0; read < content.size(); ++read) {
                if (content[read] == '\r' && read + 1u < content.size() && content[read + 1u] == '\n') {
                    continue;
                }
                content[write++] = content[read];
            }
            content.resize(write);
        }

        bool ParseStringArrayField(const rapidjson::Value   &obj,
                                   const char               *member,
                                   const std::string        &owner,
                                   std::vector<std::string> &out,
                                   std::string              &error)
        {
            out.clear();
            if (!obj.HasMember(member)) {
                return true;
            }
            if (!obj[member].IsArray()) {
                error = std::string("Invalid ") + member + ": " + owner;
                return false;
            }
            std::unordered_set<std::string> seen;
            for (const auto &item : obj[member].GetArray()) {
                if (!item.IsString()) {
                    error = std::string("Invalid ") + member + ": " + owner;
                    return false;
                }
                std::string value(item.GetString(), item.GetStringLength());
                if (!IsShaderLogicalPath(value)) {
                    error = std::string("Invalid logical path in ") + member + ": " + value;
                    return false;
                }
                if (!seen.insert(ToLowerAscii(value)).second) {
                    error = std::string("Repeated ") + member + ": " + owner;
                    return false;
                }
                out.push_back(std::move(value));
            }
            return true;
        }

        bool ValidateDestinationDirectories(const std::filesystem::path &destination, std::string &error)
        {
            if (destination.empty()) {
                error = "Shader staging destination directory is empty";
                return false;
            }
            const auto checkRealDirOrAbsent = [&](const std::filesystem::path &p) -> bool {
                if (p.empty()) {
                    return true;
                }
                std::error_code ec;
                const auto      st = std::filesystem::symlink_status(ToNativeFsPath(p), ec);
                if (ec) {
                    if (ec == std::errc::no_such_file_or_directory) {
                        return true;
                    }
                    error = "Failed to inspect staging path '" + p.string() + "': " + ec.message();
                    return false;
                }
                if (std::filesystem::is_symlink(st)) {
                    error = "Stage shader root and its asset container must be real directories: " + destination.string();
                    return false;
                }
                if (std::filesystem::exists(st) && !std::filesystem::is_directory(st)) {
                    error = "Stage shader path is not a directory: " + p.string();
                    return false;
                }
                return true;
            };

            const auto parent      = destination.parent_path();
            const auto grandParent = parent.parent_path();
            if (!checkRealDirOrAbsent(destination) || !checkRealDirOrAbsent(parent)) {
                return false;
            }
            // Also verify the deepest existing ancestor of destination is not a symlink.
            std::filesystem::path probe = destination;
            while (!probe.empty()) {
                std::error_code ec;
                const auto      st = std::filesystem::symlink_status(ToNativeFsPath(probe), ec);
                if (!ec && std::filesystem::exists(st)) {
                    if (std::filesystem::is_symlink(st)) {
                        error = "Stage shader root ancestor must not be a symlink: " + probe.string();
                        return false;
                    }
                    break;
                }
                const auto next = probe.parent_path();
                if (next == probe) {
                    break;
                }
                probe = next;
            }

            std::error_code ec;
            if (!parent.empty() && !grandParent.empty() && std::filesystem::exists(ToNativeFsPath(parent), ec) &&
                std::filesystem::exists(ToNativeFsPath(grandParent), ec)) {
                const auto canonParent = std::filesystem::canonical(ToNativeFsPath(parent), ec);
                if (ec) {
                    error = "Failed to canonicalize staging parent: " + ec.message();
                    return false;
                }
                const auto canonGrand = std::filesystem::canonical(ToNativeFsPath(grandParent), ec);
                if (ec) {
                    error = "Failed to canonicalize staging container: " + ec.message();
                    return false;
                }
                if (!parent.filename().empty() &&
                    StripWindowsExtendedPrefix(canonParent) != StripWindowsExtendedPrefix(canonGrand) / parent.filename()) {
                    error = "Stage shader root and its asset container must be real directories: " + destination.string();
                    return false;
                }
            }
            ec.clear();
            if (!parent.empty() && std::filesystem::exists(ToNativeFsPath(destination), ec) &&
                std::filesystem::exists(ToNativeFsPath(parent), ec)) {
                const auto canonDest = std::filesystem::canonical(ToNativeFsPath(destination), ec);
                if (ec) {
                    error = "Failed to canonicalize staging destination: " + ec.message();
                    return false;
                }
                const auto canonParent = std::filesystem::canonical(ToNativeFsPath(parent), ec);
                if (ec) {
                    error = "Failed to canonicalize staging parent: " + ec.message();
                    return false;
                }
                if (!destination.filename().empty() &&
                    StripWindowsExtendedPrefix(canonDest) != StripWindowsExtendedPrefix(canonParent) / destination.filename()) {
                    error = "Stage shader root and its asset container must be real directories: " + destination.string();
                    return false;
                }
            }
            return true;
        }

        bool WriteChangedAtomic(const std::filesystem::path &canonicalDest,
                                const FileSystemPtr         &destFs,
                                const std::string           &logicalPath,
                                const std::string           &content,
                                std::string                 &error)
        {
            const auto      targetPath = canonicalDest / logicalPath;
            std::error_code ec;
            const auto      st = std::filesystem::symlink_status(ToNativeFsPath(targetPath), ec);
            if (!ec && std::filesystem::is_symlink(st)) {
                error = "Refusing to overwrite symlink in shader staging directory: " + targetPath.string();
                return false;
            }
            if (!ec && std::filesystem::is_regular_file(st)) {
                std::vector<uint8_t> existing;
                if (ReadBin(FilePath(targetPath), existing) && existing.size() == content.size() &&
                    (content.empty() || std::memcmp(existing.data(), content.data(), content.size()) == 0)) {
                    return true;
                }
            }
            ec.clear();
            std::filesystem::create_directories(ToNativeFsPath(targetPath.parent_path()), ec);
            if (ec) {
                error = "Failed to create directory for staged shader '" + logicalPath + "': " + ec.message();
                return false;
            }
            const auto saved = SaveAtomic(destFs, FilePath(logicalPath), content);
            if (!saved) {
                error = "Failed to atomically write staged shader '" + logicalPath + "': " + saved.status.message;
                return false;
            }
            return true;
        }

        std::string SerializeShaderSourcesManifest(const StagedShaderInventory &inventory)
        {
            rapidjson::StringBuffer                          buffer;
            rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(buffer);
            writer.SetIndent(' ', 2);

            const auto writeStr = [&](const std::string &s) {
                writer.String(s.data(), static_cast<rapidjson::SizeType>(s.size()));
            };

            writer.StartObject();
            writer.Key("version");
            writer.Uint(1u);
            writer.Key("modules");
            writer.StartArray();
            for (const auto &mod : inventory.modules) {
                writer.StartObject();
                writer.Key("owner");
                writeStr(mod.owner);
                writer.Key("dependencies");
                writer.StartArray();
                for (const auto &dep : mod.dependencies) {
                    writeStr(dep);
                }
                writer.EndArray();
                writer.Key("includeRoots");
                writer.StartArray();
                for (const auto &root : mod.includeRoots) {
                    writeStr(root);
                }
                writer.EndArray();
                writer.Key("files");
                writer.StartArray();
                for (const auto &file : mod.files) {
                    writeStr(file);
                }
                writer.EndArray();
                writer.EndObject();
            }
            writer.EndArray();
            writer.EndObject();

            std::string result(buffer.GetString(), buffer.GetSize());
            result.push_back('\n');
            return result;
        }

    } // namespace

    bool CollectShaderSourceInventory(const std::vector<std::filesystem::path> &configPaths,
                                      StagedShaderInventory                    &outInventory,
                                      std::string                              &error)
    {
        outInventory = {};
        error.clear();
        if (configPaths.empty()) {
            error = "No shader resource configurations provided";
            return false;
        }

        StagedShaderInventory           result;
        std::unordered_set<std::string> seenOwnersLower;
        std::unordered_set<std::string> seenSourcesLower;
        std::unordered_set<std::string> seenExportIncludesLower;

        for (const auto &rawConfigPath : configPaths) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(ToNativeFsPath(rawConfigPath), ec)) {
                error = "Module description is missing: " + rawConfigPath.string();
                return false;
            }
            const auto canonicalConfig = std::filesystem::canonical(ToNativeFsPath(rawConfigPath), ec);
            if (ec) {
                error = "Failed to resolve resource config '" + rawConfigPath.string() + "': " + ec.message();
                return false;
            }
            const auto moduleRoot = canonicalConfig.parent_path();

            std::string configText;
            if (!ReadRawBytesToString(canonicalConfig, configText, error)) {
                return false;
            }
            rapidjson::Document doc;
            doc.Parse(configText.data(), configText.size());
            if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("resources") || !doc["resources"].IsObject()) {
                error = "Invalid resources description: " + rawConfigPath.string();
                return false;
            }
            const auto &resources = doc["resources"];
            if (!resources.HasMember("owner") || !resources["owner"].IsString() || !resources.HasMember("roots") ||
                !resources["roots"].IsArray()) {
                error = "Invalid resource owner or roots: " + rawConfigPath.string();
                return false;
            }

            const std::string owner(resources["owner"].GetString(), resources["owner"].GetStringLength());
            if (!IsShaderLogicalPath(owner) || owner.find('/') != std::string::npos) {
                error = "Invalid resource owner: " + owner;
                return false;
            }
            if (!seenOwnersLower.insert(ToLowerAscii(owner)).second) {
                error = "Duplicate resource owner: " + owner;
                return false;
            }

            std::vector<const rapidjson::Value *> shaderRoots;
            for (const auto &rootVal : resources["roots"].GetArray()) {
                if (!rootVal.IsObject()) {
                    error = "Invalid resource root: " + rawConfigPath.string();
                    return false;
                }
                if (rootVal.HasMember("kind") && rootVal["kind"].IsString() &&
                    std::string_view(rootVal["kind"].GetString(), rootVal["kind"].GetStringLength()) == "shader") {
                    shaderRoots.push_back(&rootVal);
                }
            }
            if (shaderRoots.size() != 1u) {
                error = "Expected one shader root for " + owner;
                return false;
            }
            const rapidjson::Value &description = *shaderRoots.front();

            if (!description.HasMember("path") || !description["path"].IsString()) {
                error = "Missing shader root path for " + owner;
                return false;
            }
            const std::string rootRel(description["path"].GetString(), description["path"].GetStringLength());
            if (!IsShaderLogicalPath(rootRel)) {
                error = "Invalid shader root path: " + rootRel;
                return false;
            }
            if (HasSymlinkBetween(moduleRoot, rootRel, error)) {
                return false;
            }
            const auto shaderRootCandidate = moduleRoot / rootRel;
            ec.clear();
            if (!std::filesystem::is_directory(ToNativeFsPath(shaderRootCandidate), ec)) {
                error = "Missing shader root: " + shaderRootCandidate.string();
                return false;
            }
            const auto canonicalShaderRoot = std::filesystem::canonical(ToNativeFsPath(shaderRootCandidate), ec);
            if (ec || !IsLexicallyWithinOrEqual(canonicalShaderRoot, moduleRoot)) {
                error = "Shader root escapes its module: " + rootRel;
                return false;
            }

            std::vector<std::string> dependencies;
            std::vector<std::string> includeRoots;
            if (!ParseStringArrayField(description, "dependencies", owner, dependencies, error) ||
                !ParseStringArrayField(description, "includeRoots", owner, includeRoots, error)) {
                return false;
            }
            for (const auto &dep : dependencies) {
                if (dep.find('/') != std::string::npos) {
                    error = "Invalid shader dependency: " + dep;
                    return false;
                }
            }

            // Validate declared exports ({source, include}) and collect generated .slangh logical paths.
            std::unordered_set<std::string> declaredExportLogicals;
            if (description.HasMember("exports")) {
                if (!description["exports"].IsArray()) {
                    error = "Invalid exports array: " + rawConfigPath.string();
                    return false;
                }
                for (const auto &expVal : description["exports"].GetArray()) {
                    if (!expVal.IsObject() || !expVal.HasMember("source") || !expVal["source"].IsString() || !expVal.HasMember("include") ||
                        !expVal["include"].IsString()) {
                        error = "Invalid export entry: " + rawConfigPath.string();
                        return false;
                    }
                    const std::string expSource(expVal["source"].GetString(), expVal["source"].GetStringLength());
                    const std::string expInclude(expVal["include"].GetString(), expVal["include"].GetStringLength());
                    if (!IsShaderLogicalPath(expSource) || !IsShaderLogicalPath(expInclude) || !expInclude.starts_with(owner + "/") ||
                        !expInclude.ends_with(".h")) {
                        error = "Invalid export mapping: " + expSource + " -> " + expInclude;
                        return false;
                    }
                    if (!seenExportIncludesLower.insert(ToLowerAscii(expInclude)).second) {
                        error = "Duplicate or case-colliding export: " + expInclude;
                        return false;
                    }
                    if (HasSymlinkBetween(moduleRoot, expSource, error)) {
                        return false;
                    }
                    const auto sourceFile = moduleRoot / expSource;
                    ec.clear();
                    const auto srcStatus = std::filesystem::symlink_status(ToNativeFsPath(sourceFile), ec);
                    if (ec || std::filesystem::is_symlink(srcStatus) || !std::filesystem::is_regular_file(srcStatus)) {
                        error = "Missing or out-of-root declaration: " + expSource;
                        return false;
                    }
                    const auto canonSource = std::filesystem::canonical(ToNativeFsPath(sourceFile), ec);
                    if (ec || !IsLexicallyStrictlyInside(canonSource, moduleRoot)) {
                        error = "Missing or out-of-root declaration: " + expSource;
                        return false;
                    }

                    const std::string outLogical = expInclude.substr(0, expInclude.size() - 2u) + ".slangh";
                    if (HasSymlinkBetween(canonicalShaderRoot, outLogical, error)) {
                        return false;
                    }
                    const auto outFile = canonicalShaderRoot / outLogical;
                    ec.clear();
                    const auto outStatus = std::filesystem::symlink_status(ToNativeFsPath(outFile), ec);
                    if (ec || std::filesystem::is_symlink(outStatus) || !std::filesystem::is_regular_file(outStatus)) {
                        error = "Missing exported shader header: " + outLogical;
                        return false;
                    }
                    const auto canonOut = std::filesystem::canonical(ToNativeFsPath(outFile), ec);
                    if (ec || !IsLexicallyStrictlyInside(canonOut, canonicalShaderRoot)) {
                        error = "Exported shader header escapes shader root: " + outLogical;
                        return false;
                    }

                    std::string outContent;
                    if (!ReadRawBytesToString(canonOut, outContent, error)) {
                        return false;
                    }
                    NormalizeCrlfToLf(outContent);
                    const std::string expectedMarker = std::string(kGeneratedMarkerPrefix) + expInclude + "; do not edit.\n";
                    if (!outContent.starts_with(expectedMarker)) {
                        error = "Export collides with an unowned or mismatched shader asset: " + outLogical;
                        return false;
                    }
                    declaredExportLogicals.insert(outLogical);
                }
            }

            // Collect and validate all files under canonicalShaderRoot.
            std::vector<std::pair<std::string, std::filesystem::path>> discoveredFiles;
            ec.clear();
            for (std::filesystem::recursive_directory_iterator it(ToNativeFsPath(canonicalShaderRoot), ec), end; !ec && it != end;
                 it.increment(ec)) {
                std::error_code stEc;
                const auto      entryPath = it->path();
                const auto      st        = std::filesystem::symlink_status(entryPath, stEc);
                if (stEc) {
                    error = "Failed to inspect shader entry '" + entryPath.string() + "': " + stEc.message();
                    return false;
                }
                if (std::filesystem::is_symlink(st)) {
                    error = "Symlink is not allowed inside shader root: " + entryPath.string();
                    return false;
                }
                if (!std::filesystem::is_regular_file(st)) {
                    continue;
                }
                const auto relGeneric =
                    StripWindowsExtendedPrefix(entryPath).lexically_relative(StripWindowsExtendedPrefix(canonicalShaderRoot)).generic_string();
                discoveredFiles.emplace_back(relGeneric, entryPath);
            }
            if (ec) {
                error = "Failed scanning shader root '" + canonicalShaderRoot.string() + "': " + ec.message();
                return false;
            }
            std::sort(discoveredFiles.begin(), discoveredFiles.end(),
                      [](const auto &a, const auto &b) { return a.first < b.first; });

            std::vector<std::string> moduleFiles;
            moduleFiles.reserve(discoveredFiles.size());
            for (const auto &[logical, filePath] : discoveredFiles) {
                ec.clear();
                const auto canonFile = std::filesystem::canonical(filePath, ec);
                if (ec || !IsLexicallyStrictlyInside(canonFile, canonicalShaderRoot) || !IsShaderLogicalPath(logical) ||
                    !logical.starts_with(owner + "/")) {
                    error = "Invalid or out-of-owner asset: " + filePath.string();
                    return false;
                }
                if (!logical.ends_with(".slang") && !logical.ends_with(".slangh") && !logical.ends_with(".json")) {
                    error = "Unsupported shader asset (C++ headers belong outside the shader root): " + filePath.string();
                    return false;
                }
                if (!seenSourcesLower.insert(ToLowerAscii(logical)).second) {
                    error = "Duplicate/case-colliding shader asset: " + logical;
                    return false;
                }

                std::string content;
                if (!ReadRawBytesToString(canonFile, content, error)) {
                    return false;
                }
                NormalizeCrlfToLf(content);
                if (content.starts_with(kGeneratedMarkerPrefix) && !declaredExportLogicals.contains(logical)) {
                    error = "Orphaned generated export; remove or update it with its declaration mapping: " + filePath.string();
                    return false;
                }

                result.sources.emplace(logical, std::move(content));
                moduleFiles.push_back(logical);
            }
            if (moduleFiles.empty()) {
                error = "Empty shader inventory: " + owner;
                return false;
            }

            for (const auto &inc : includeRoots) {
                const std::string incPrefix = inc + "/";
                const bool        hasMatch  = std::any_of(moduleFiles.begin(), moduleFiles.end(),
                                                          [&](const std::string &f) { return f.starts_with(incPrefix); });
                if (!inc.starts_with(owner + "/") || !hasMatch) {
                    error = "Include root must name a nonempty owner directory: " + inc;
                    return false;
                }
            }

            std::sort(dependencies.begin(), dependencies.end());
            std::sort(includeRoots.begin(), includeRoots.end());
            std::sort(moduleFiles.begin(), moduleFiles.end());

            StagedShaderModule mod;
            mod.owner        = owner;
            mod.dependencies = std::move(dependencies);
            mod.includeRoots = std::move(includeRoots);
            mod.files        = std::move(moduleFiles);
            result.modules.push_back(std::move(mod));
        }

        std::sort(result.modules.begin(), result.modules.end(),
                  [](const StagedShaderModule &a, const StagedShaderModule &b) { return a.owner < b.owner; });

        std::unordered_map<std::string, size_t> byOwner;
        byOwner.reserve(result.modules.size());
        for (size_t i = 0; i < result.modules.size(); ++i) {
            byOwner.emplace(result.modules[i].owner, i);
        }

        // Verify all dependencies exist and form a DAG (reject missing or cyclic module shader dependencies).
        std::unordered_set<std::string> resolved;
        resolved.reserve(result.modules.size());
        while (resolved.size() < result.modules.size()) {
            const size_t before = resolved.size();
            for (const auto &mod : result.modules) {
                if (resolved.contains(mod.owner)) {
                    continue;
                }
                const bool ready = std::all_of(mod.dependencies.begin(), mod.dependencies.end(),
                                               [&](const std::string &dep) { return resolved.contains(dep); });
                if (ready) {
                    resolved.insert(mod.owner);
                }
            }
            if (resolved.size() == before) {
                error = "Missing or cyclic module shader dependency";
                return false;
            }
        }

        // Verify case-insensitive include alias uniqueness per module's transitive dependency scope.
        for (const auto &mod : result.modules) {
            std::unordered_set<std::string> scope;
            std::vector<std::string>        pending{mod.owner};
            while (!pending.empty()) {
                std::string cur = std::move(pending.back());
                pending.pop_back();
                if (scope.insert(cur).second) {
                    const auto &deps = result.modules[byOwner.at(cur)].dependencies;
                    pending.insert(pending.end(), deps.begin(), deps.end());
                }
            }
            std::vector<std::string> roots{""};
            for (const auto &name : scope) {
                const auto &inc = result.modules[byOwner.at(name)].includeRoots;
                roots.insert(roots.end(), inc.begin(), inc.end());
            }
            std::unordered_map<std::string, std::string> aliases;
            for (const auto &name : scope) {
                for (const auto &filePath : result.modules[byOwner.at(name)].files) {
                    for (const auto &root : roots) {
                        if (!root.empty() && !filePath.starts_with(root + "/")) {
                            continue;
                        }
                        const std::string_view rel = root.empty() ? std::string_view(filePath)
                                                                  : std::string_view(filePath).substr(root.size() + 1u);
                        std::string            alias         = ToLowerAscii(rel);
                        const auto [it, inserted]            = aliases.emplace(std::move(alias), filePath);
                        if (!inserted && it->second != filePath) {
                            error = "Ambiguous shader include in " + mod.owner + ": " + it->first;
                            return false;
                        }
                    }
                }
            }
        }

        outInventory = std::move(result);
        return true;
    }

    bool StageShaderSourceInventory(const std::vector<std::filesystem::path> &configPaths,
                                    const std::filesystem::path              &destination,
                                    std::string                              &error)
    {
        error.clear();

        // Validate full inventory before touching destination.
        StagedShaderInventory inventory;
        if (!CollectShaderSourceInventory(configPaths, inventory, error)) {
            return false;
        }
        if (!ValidateDestinationDirectories(destination, error)) {
            return false;
        }

        std::vector<std::string> oldFiles;
        std::error_code          ec;
        const bool               destExisted = std::filesystem::exists(ToNativeFsPath(destination), ec);
        if (ec) {
            error = "Failed to inspect shader staging destination: " + ec.message();
            return false;
        }

        if (destExisted) {
            const auto canonicalExisting = std::filesystem::canonical(ToNativeFsPath(destination), ec);
            if (ec) {
                error = "Failed to canonicalize shader staging destination: " + ec.message();
                return false;
            }
            const auto manifestPath = canonicalExisting / std::string(kShaderSourcesManifest);
            ec.clear();
            const auto manifestStatus = std::filesystem::symlink_status(ToNativeFsPath(manifestPath), ec);
            if (!ec && std::filesystem::is_symlink(manifestStatus)) {
                error = "Existing shader-sources.json must not be a symlink: " + manifestPath.string();
                return false;
            }
            if (!ec && std::filesystem::exists(manifestStatus)) {
                if (!std::filesystem::is_regular_file(manifestStatus)) {
                    error = "Existing shader-sources.json is not a regular file: " + manifestPath.string();
                    return false;
                }
                std::string prevText;
                if (!ReadRawBytesToString(manifestPath, prevText, error)) {
                    return false;
                }
                rapidjson::Document prevDoc;
                prevDoc.Parse(prevText.data(), prevText.size());
                if (prevDoc.HasParseError() || !prevDoc.IsObject() || !prevDoc.HasMember("modules") || !prevDoc["modules"].IsArray()) {
                    error = "Corrupt existing shader-sources.json: " + manifestPath.string();
                    return false;
                }
                for (const auto &modVal : prevDoc["modules"].GetArray()) {
                    if (!modVal.IsObject() || !modVal.HasMember("files") || !modVal["files"].IsArray()) {
                        error = "Malformed module entry in existing shader-sources.json: " + manifestPath.string();
                        return false;
                    }
                    for (const auto &fileVal : modVal["files"].GetArray()) {
                        if (!fileVal.IsString()) {
                            error = "Malformed file path in existing shader-sources.json: " + manifestPath.string();
                            return false;
                        }
                        std::string oldName(fileVal.GetString(), fileVal.GetStringLength());
                        if (!IsShaderLogicalPath(oldName)) {
                            error = "Unsafe previous staged inventory: " + oldName;
                            return false;
                        }
                        if (HasSymlinkBetween(canonicalExisting, oldName, error)) {
                            return false;
                        }
                        ec.clear();
                        const auto target = std::filesystem::weakly_canonical(canonicalExisting / oldName, ec);
                        if (ec || !IsLexicallyStrictlyInside(target, canonicalExisting)) {
                            error = "Unsafe previous staged inventory: " + oldName;
                            return false;
                        }
                        oldFiles.push_back(std::move(oldName));
                    }
                }
            }

            // Pre-validate all incoming target paths before mutating any file in destination.
            for (const auto &[logicalPath, _] : inventory.sources) {
                if (HasSymlinkBetween(canonicalExisting, logicalPath, error)) {
                    return false;
                }
                ec.clear();
                const auto target = std::filesystem::weakly_canonical(canonicalExisting / logicalPath, ec);
                if (ec || !IsLexicallyStrictlyInside(target, canonicalExisting)) {
                    error = "Stage path escapes destination: " + logicalPath;
                    return false;
                }
            }
        }

        ec.clear();
        std::filesystem::create_directories(ToNativeFsPath(destination), ec);
        if (ec) {
            error = "Failed to create shader staging destination '" + destination.string() + "': " + ec.message();
            return false;
        }
        const auto canonicalDest = std::filesystem::canonical(ToNativeFsPath(destination), ec);
        if (ec) {
            error = "Failed to canonicalize shader staging destination: " + ec.message();
            return false;
        }

        const FileSystemPtr destFs = new NativeFileSystem(FilePath(canonicalDest));
        for (const auto &[logicalPath, content] : inventory.sources) {
            if (!WriteChangedAtomic(canonicalDest, destFs, logicalPath, content, error)) {
                return false;
            }
        }

        // Only retire paths owned by the previous shader-sources.json, never unrelated destination files.
        for (const auto &oldName : oldFiles) {
            if (inventory.sources.contains(oldName)) {
                continue;
            }
            const auto target = canonicalDest / oldName;
            ec.clear();
            const auto st = std::filesystem::symlink_status(ToNativeFsPath(target), ec);
            if (!ec && !std::filesystem::is_symlink(st) && std::filesystem::is_regular_file(st)) {
                std::error_code permEc;
                std::filesystem::permissions(ToNativeFsPath(target), std::filesystem::perms::owner_write,
                                             std::filesystem::perm_options::add, permEc);
                std::filesystem::remove(ToNativeFsPath(target), ec);
                if (ec) {
                    error = "Failed to remove stale staged shader '" + oldName + "': " + ec.message();
                    return false;
                }
            }
        }

        const std::string manifestJson = SerializeShaderSourcesManifest(inventory);
        if (!WriteChangedAtomic(canonicalDest, destFs, std::string(kShaderSourcesManifest), manifestJson, error)) {
            return false;
        }
        return true;
    }

    bool StageProjectShaderSources(const std::filesystem::path &engineDir,
                                   const ProjectDescriptor     &project,
                                   const std::filesystem::path &destination,
                                   std::string                 &error,
                                   const std::filesystem::path &modulesManifestOverride)
    {
        error.clear();
        const std::string projectDirStr = project.Dir();
        if (projectDirStr.empty()) {
            error = "Project descriptor has no resolved project directory";
            return false;
        }
        std::vector<LoadedResourceConfig> configs;
        if (!CollectProjectResourceConfigs(engineDir, std::filesystem::path(projectDirStr), &project, modulesManifestOverride, configs, error)) {
            return false;
        }
        std::vector<std::filesystem::path> configPaths;
        configPaths.reserve(configs.size());
        for (const auto &cfg : configs) {
            configPaths.push_back(cfg.path);
        }
        return StageShaderSourceInventory(configPaths, destination, error);
    }

} // namespace sky
