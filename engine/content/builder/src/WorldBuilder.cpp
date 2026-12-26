//
// Created on 2026/10/27.
//

#include <content/builder/WorldBuilder.h>

#include <content/assets/WorldAsset.h>
#include <content/scene/SceneLayer.h>
#include <content/scene/SceneWorldCompiler.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/SourceSnapshot.h>

#include <algorithm>
#include <string>
#include <utility>

namespace sky::builder {

    std::string_view WorldBuilder::QueryType(const std::string &ext) const
    {
        return ext == ".world" ? AssetTraits<World>::ASSET_TYPE : std::string_view{};
    }

    bool WorldBuilder::IsPrimarySource(const FileSystemPtr &fs, const FilePath &path) const
    {
        const auto kind = scene::PeekWorldFileKind(fs, path);
        return kind != scene::WorldFileKind::LAYERED_SUBLAYER && kind != scene::WorldFileKind::LAYERED_PREFAB;
    }

    ProductStatus WorldBuilder::GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const
    {
        if (!view.filesystem) {
            return {};
        }
        scene::WorldFileKind kind = scene::WorldFileKind::UNKNOWN;
        if (view.primaryFile) {
            std::string header;
            if (view.primaryFile->ReadString(header)) {
                const size_t peek = std::min<size_t>(header.size(), 4096);
                kind              = scene::DetectWorldFileKind(std::string_view(header.data(), peek), view.logicalPath.GetStr());
            }
        } else {
            kind = scene::PeekWorldFileKind(view.filesystem, view.logicalPath);
        }
        if (kind != scene::WorldFileKind::LAYERED_ASSEMBLY) {
            return {};
        }
        std::vector<FilePath> auxPaths;
        if (const auto status = scene::CollectLayeredWorldAuxiliaryPaths(view.filesystem, view.logicalPath, auxPaths); !status) {
            return status;
        }
        out.auxiliaryFiles.insert(out.auxiliaryFiles.end(), auxPaths.begin(), auxPaths.end());
        return {};
    }

    void WorldBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();
        if (!request.assetInfo || !request.assetInfo->uuid || !request.file) {
            result.error = "World cook requires an identified source file";
            return;
        }

        std::string absHint;
        if (auto *db = AssetDataBase::Get()) {
            db->GetAbsoluteSourcePath(request.assetInfo->uuid, absHint);
        }
        if (absHint.empty()) {
            absHint = request.file->GetPath();
        }
        const FileSystemPtr fs = request.snapshot ? request.snapshot->mountFs : FileSystemPtr{};
        WorldAssetData      cooked;
        if (!scene::CompileWorldSource(fs, request.assetInfo->path, absHint, cooked, result.error, request.file)) {
            return;
        }

        const auto asset = CreateProduct<World>(request, result);
        if (!asset) {
            return;
        }
        asset->Data() = std::move(cooked);
        for (const auto &root : asset->Data().roots) {
            if (root.uuid == request.assetInfo->uuid) {
                result.error = "World cannot depend on its own product";
                return;
            }
            AddRuntimeDependency(asset, root.uuid, root.isSoft);
        }
        FinishProduct(asset, request, result);
    }

} // namespace sky::builder
