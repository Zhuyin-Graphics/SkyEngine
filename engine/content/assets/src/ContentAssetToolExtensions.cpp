//
// Created on 2027/01/02.
//

#include <content/assets/ContentAssetToolExtensions.h>

#include <content/scene/SceneInterchange.h>
#include <content/scene/SceneLayer.h>
#include <content/scene/SceneStage.h>
#include <content/scene/SceneWorldCompiler.h>
#include <core/file/FileSystem.h>
#include <core/logger/Logger.h>
#include <framework/asset/AssetToolExtensions.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

static const char *TAG = "ContentAssetToolExtensions";

namespace sky::content {

    namespace {

        struct ParsedSceneExportArgs {
            std::string scenePath;
            std::string format;
            std::string outputPath;
            std::string projectDirectory;
            std::string engineDirectory;
            bool        flatten                = false;
            bool        exportMeshes           = true;
            bool        exportMaterials        = true;
            bool        exportCustomComponents = false;
        };

        ProductStatus Invalid(std::string message)
        {
            return {ProductError::InvalidData, std::move(message)};
        }

        bool ParseValueOption(const std::vector<std::string> &args,
                              size_t                         &index,
                              std::string_view                optName,
                              std::string_view                inlineValue,
                              bool                            hasInlineValue,
                              std::string                    &outValue,
                              std::string                    &error)
        {
            if (hasInlineValue) {
                if (inlineValue.empty()) {
                    error = "missing value for option: " + std::string(optName);
                    return false;
                }
                outValue.assign(inlineValue);
                return true;
            }
            if (index + 1u >= args.size()) {
                error = "missing value for option: " + std::string(optName);
                return false;
            }
            outValue = args[++index];
            return true;
        }

        bool ParseSceneExportCli(const AssetToolCommandContext &context, ParsedSceneExportArgs &out, std::string &error)
        {
            out                  = {};
            out.projectDirectory = context.projectDir.string();
            out.engineDirectory  = context.engineDir.string();

            for (size_t i = 0; i < context.args.size(); ++i) {
                const std::string_view tok = context.args[i];
                if (tok.empty() || tok[0] != '-') {
                    error = "unexpected positional argument for export-scene: " + std::string(tok);
                    return false;
                }
                const size_t           eqPos          = tok.find('=');
                const bool             hasInlineValue = eqPos != std::string_view::npos;
                const std::string_view name           = hasInlineValue ? tok.substr(0, eqPos) : tok;
                const std::string_view inlineValue    = hasInlineValue ? tok.substr(eqPos + 1u) : std::string_view{};

                if (name == "--flatten") {
                    if (hasInlineValue) {
                        error = "flag does not take a value: --flatten";
                        return false;
                    }
                    out.flatten = true;
                } else if (name == "--no-meshes") {
                    if (hasInlineValue) {
                        error = "flag does not take a value: --no-meshes";
                        return false;
                    }
                    out.exportMeshes = false;
                } else if (name == "--no-materials") {
                    if (hasInlineValue) {
                        error = "flag does not take a value: --no-materials";
                        return false;
                    }
                    out.exportMaterials = false;
                } else if (name == "--include-custom-components") {
                    if (hasInlineValue) {
                        error = "flag does not take a value: --include-custom-components";
                        return false;
                    }
                    out.exportCustomComponents = true;
                } else if (name == "--export-scene") {
                    if (!ParseValueOption(context.args, i, name, inlineValue, hasInlineValue, out.scenePath, error)) {
                        return false;
                    }
                } else if (name == "--format") {
                    if (!ParseValueOption(context.args, i, name, inlineValue, hasInlineValue, out.format, error)) {
                        return false;
                    }
                } else if (name == "--output") {
                    if (!ParseValueOption(context.args, i, name, inlineValue, hasInlineValue, out.outputPath, error)) {
                        return false;
                    }
                } else if (name == "--project" || name == "-p") {
                    if (!ParseValueOption(context.args, i, name, inlineValue, hasInlineValue, out.projectDirectory, error)) {
                        return false;
                    }
                } else if (name == "--engine" || name == "-e") {
                    if (!ParseValueOption(context.args, i, name, inlineValue, hasInlineValue, out.engineDirectory, error)) {
                        return false;
                    }
                } else {
                    error = "unrecognized option for export-scene: " + std::string(name);
                    return false;
                }
            }
            return true;
        }

        class ContentSceneExportCommand final : public IAssetToolCommand {
        public:
            std::string_view Name() const override
            {
                return "export-scene";
            }

            std::string_view TriggerToken() const override
            {
                return "--export-scene";
            }

            AssetToolCommandMode Mode() const override
            {
                return AssetToolCommandMode::FULL_DEVELOP;
            }

            bool SupportsPostCookChaining() const override
            {
                return false;
            }

            ProductStatus Execute(const AssetToolCommandContext &context) const override
            {
                ParsedSceneExportArgs parsed;
                std::string           parseError;
                if (!ParseSceneExportCli(context, parsed, parseError)) {
                    return Invalid(parseError);
                }
                if (parsed.scenePath.empty()) {
                    return Invalid("export-scene requires --export-scene <scene.world>");
                }
                if (parsed.outputPath.empty()) {
                    return Invalid("export-scene requires --output <path>");
                }

                const std::string format   = parsed.format.empty() ? std::string("usd") : parsed.format;
                const auto        exporter = scene::SceneInterchangeRegistry::Get()->FindExporter(format);
                if (!exporter) {
                    return {ProductError::Unsupported,
                            "no scene exporter registered for format '" + format + "' (ensure its export module is enabled)"};
                }

                std::unique_ptr<scene::SceneStage> stage;
                if (const auto status = scene::SceneStage::Open(parsed.scenePath, stage); !status) {
                    ProductError errCode = ProductError::InvalidData;
                    if (status.code == scene::SceneError::NOT_FOUND) {
                        errCode = ProductError::NotFound;
                    } else if (status.code == scene::SceneError::IO_ERROR) {
                        errCode = ProductError::IOError;
                    } else if (status.code == scene::SceneError::UNSUPPORTED) {
                        errCode = ProductError::Unsupported;
                    }
                    return {errCode, "failed to open '" + parsed.scenePath + "': " + status.message};
                }

                scene::SceneExportOptions options;
                options.outputPath             = parsed.outputPath;
                options.mode                   = parsed.flatten ? scene::SceneExportMode::FLATTENED : scene::SceneExportMode::LAYERED;
                options.exportMeshes           = parsed.exportMeshes;
                options.exportMaterials        = parsed.exportMaterials;
                options.exportCustomComponents = parsed.exportCustomComponents;
                options.projectDirectory       = parsed.projectDirectory;

                const auto result = exporter->ExportStage(*stage, options);
                for (const auto &warn : result.warnings) {
                    LOG_W(TAG, "export-scene warning: %s", warn.c_str());
                }
                if (!result.ok) {
                    return Invalid(result.error.empty() ? "scene export failed" : result.error);
                }
                LOG_I(TAG, "export-scene: exported %zu file(s) to '%s'", result.writtenFiles.size(), options.outputPath.c_str());
                return {};
            }
        };

        class ContentPackageContributor final : public IPackageContributor {
        public:
            std::string_view Name() const override
            {
                return "content.scene";
            }

            bool HandlesSourceExtension(std::string_view extension) const override
            {
                return extension == ".world";
            }

            bool IsAuxiliarySourcePath(const FileSystemPtr &assetsFs, std::string_view canonicalRelPath) const override
            {
                if (scene::IsAuxiliarySceneLayerPath(canonicalRelPath)) {
                    return true;
                }
                if (!assetsFs) {
                    return false;
                }
                const auto kind = scene::PeekWorldFileKind(assetsFs, FilePath(std::string(canonicalRelPath)));
                return kind == scene::WorldFileKind::LAYERED_SUBLAYER || kind == scene::WorldFileKind::LAYERED_PREFAB;
            }
        };

    } // namespace

    std::shared_ptr<IAssetToolCommand> CreateContentSceneExportCommand()
    {
        return std::make_shared<ContentSceneExportCommand>();
    }

    std::shared_ptr<IPackageContributor> CreateContentPackageContributor()
    {
        return std::make_shared<ContentPackageContributor>();
    }

} // namespace sky::content
