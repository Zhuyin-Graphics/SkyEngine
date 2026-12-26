#pragma once

#include <content/scene/SceneTypes.h>
#include <core/file/FileSystem.h>
#include <framework/asset/AssetProduct.h>

#include <string>
#include <vector>

namespace sky {
    class Any;
    struct WorldAssetData;
}

namespace sky::scene {
    class SceneStage;

    // Classifies a .world file via auxiliary path conventions and a bounded 4 KiB header peek.
    WorldFileKind PeekWorldFileKind(const FileSystemPtr &fs, const FilePath &path);

    // Collects normalized mount-relative auxiliary layer/prefab/payload paths for a layered .world assembly.
    ProductStatus CollectLayeredWorldAuxiliaryPaths(const FileSystemPtr &fs, const FilePath &logicalPath, std::vector<FilePath> &outAuxPaths);

    // Compiles either a layered assembly or flat JSON .world source into WorldAssetData (rejects auxiliary files).
    bool CompileWorldSource(const FileSystemPtr &fs,
                            const FilePath      &logicalPath,
                            const std::string   &absolutePathHint,
                            WorldAssetData      &outCooked,
                            std::string         &error,
                            const FilePtr       &primaryFile = {});

    // Strict fail-closed lowering: compiles a composed native SceneStage into runtime binary WorldAssetData.
    bool CompileSceneStageToWorld(const SceneStage &stage, WorldAssetData &out, std::string &error);

    // Reads a single component's persistent data from a composed prim for incremental live World sync.
    bool CompileComposedComponent(const ComposedPrim &prim,
                                  const std::string  &componentName,
                                  Uuid               &outComponentType,
                                  Any                &outPersistentData,
                                  std::string        &error);

} // namespace sky::scene
