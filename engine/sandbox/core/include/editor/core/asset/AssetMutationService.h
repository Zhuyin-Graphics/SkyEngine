//
// Editor-side write operations on the source namespace (Import / Move / Duplicate / Delete), split out of
// the read model (EditorAssetCatalog). Every operation is gated to writable mounts and refreshes the
// catalog afterwards. Process-wide (cross-DLL) service.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/file/FileTransaction.h>
#include <core/util/Uuid.h>
#include <editor/core/command/UndoCommand.h>

#include <string>
#include <string_view>
#include <vector>

namespace sky {
    struct AssetMutationResult;
}

namespace sky::editor {

    struct AssetDeletePreflight {
        std::vector<Uuid>        dependents;
        std::vector<std::string> dependentPaths;
    };

    class AssetMutationService : public sky::Singleton<AssetMutationService> {
        friend class sky::Singleton<AssetMutationService>;

    public:
        Uuid                Import(const std::string &sourceFile, const std::string &destPath, bool cook);
        bool                Move(const std::string &from, const std::string &to);
        Uuid                Duplicate(const std::string &from, const std::string &to);
        AssetMutationResult Delete(const Uuid &uuid);
        FileOperationStatus SaveGeneratedSource(const std::string &displayPath, const Uuid &expectedOwner, std::string_view contents, Uuid &out);

        // Query assets referencing `uuid` (or its generated children) across source manifests and mounted catalog.bin.
        std::vector<Uuid>    FindDependents(const Uuid &uuid) const;
        AssetDeletePreflight CheckDelete(const Uuid &uuid) const;

        // Reversible CommandService commands for Move/Rename, Duplicate, and Delete.
        UndoCommandPtr MakeMoveCommand(const std::string &from, const std::string &to);
        UndoCommandPtr MakeDuplicateCommand(const std::string &from, const std::string &to);
        UndoCommandPtr MakeDeleteCommand(const Uuid &uuid);

    private:
        // Resolves a display path ("Project/textures/a.png") to a mount-relative path when its mount is
        // writable; false otherwise. Gates every mutating operation.
        static bool WritableRelative(const std::string &display, std::string &out, std::string *outMountId = nullptr);
    };

} // namespace sky::editor
