//
// Asset mutation operations split out of EditorAssetCatalog (see AssetMutationService.h).
//

#include <editor/core/asset/AssetMutationService.h>

#include <editor/core/asset/AssetCookService.h>
#include <editor/core/asset/EditorAssetCatalog.h>

#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetManager.h>

#include <core/file/FileSystem.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <filesystem>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sky::editor {

    namespace {

        struct DeletedAssetSnapshot {
            Uuid                   uuid;
            std::string            mount;
            FilePath               relativePath;
            std::vector<uint8_t>   bytes;
            std::string            cookJson;
            GeneratedAssetManifest generated;
            bool                   valid = false;
        };

        bool RestoreAssetSnapshot(const DeletedAssetSnapshot &snapshot)
        {
            if (!snapshot.valid) {
                return false;
            }
            auto *db = sky::AssetDataBase::Get();
            if (db == nullptr) {
                return false;
            }
            const auto res = db->RestoreAsset(snapshot.mount, snapshot.relativePath, snapshot.uuid, snapshot.bytes, snapshot.cookJson,
                                              snapshot.generated);
            if (res) {
                EditorAssetCatalog::Get()->ResetCookState(snapshot.uuid);
                AssetCookService::Get()->RequestCook(snapshot.uuid);
            } else {
                LOG_E("AssetMutation", "%s", res.Describe().c_str());
            }
            EditorAssetCatalog::Get()->Refresh();
            return static_cast<bool>(res);
        }

        bool CaptureAssetSnapshot(const Uuid &uuid, DeletedAssetSnapshot &out)
        {
            auto *db = sky::AssetDataBase::Get();
            if (db == nullptr || !uuid) {
                return false;
            }
            const auto captured = db->CaptureSource(uuid);
            if (!captured.source || !captured.filesystem) {
                return false;
            }
            bool writable = false;
            for (const auto &mount : db->GetMounts()) {
                if (mount.id == captured.source->mount) {
                    writable = mount.writable;
                    break;
                }
            }
            if (!writable) {
                return false;
            }
            const auto file = captured.filesystem->OpenFile(captured.source->path);
            if (!file) {
                return false;
            }
            std::vector<uint8_t> bytes;
            if (!file->ReadBin(bytes)) {
                return false;
            }
            out.uuid         = captured.source->uuid;
            out.mount        = captured.source->mount;
            out.relativePath = captured.source->path;
            out.bytes        = std::move(bytes);
            out.cookJson     = db->GetCookJson(uuid);
            out.generated    = {};
            (void)db->GetGeneratedManifest(uuid, out.generated);
            out.valid = true;
            return true;
        }

        class MoveAssetCommand final : public UndoCommand {
        public:
            MoveAssetCommand(std::string fromPath, std::string toPath)
                : UndoCommand("Move Asset"), from(std::move(fromPath)), to(std::move(toPath))
            {
            }

            void Do() override
            {
                (void)TryDo();
            }
            void Undo() override
            {
                (void)TryUndo();
            }
            bool TryDo() override
            {
                return AssetMutationService::Get()->Move(from, to);
            }
            bool TryUndo() override
            {
                return AssetMutationService::Get()->Move(to, from);
            }

        private:
            std::string from;
            std::string to;
        };

        class DuplicateAssetCommand final : public UndoCommand {
        public:
            DuplicateAssetCommand(std::string fromPath, std::string toPath)
                : UndoCommand("Duplicate Asset"), from(std::move(fromPath)), to(std::move(toPath))
            {
            }

            void Do() override
            {
                (void)TryDo();
            }
            void Undo() override
            {
                (void)TryUndo();
            }
            bool TryDo() override
            {
                if (!snapshot.valid) {
                    const Uuid created = AssetMutationService::Get()->Duplicate(from, to);
                    if (!created) {
                        return false;
                    }
                    return CaptureAssetSnapshot(created, snapshot);
                }
                return RestoreAssetSnapshot(snapshot);
            }
            bool TryUndo() override
            {
                if (!snapshot.valid) {
                    return false;
                }
                const auto res = AssetMutationService::Get()->Delete(snapshot.uuid);
                if (!res) {
                    LOG_E("AssetMutation", "%s", res.Describe().c_str());
                }
                return static_cast<bool>(res);
            }

        private:
            std::string          from;
            std::string          to;
            DeletedAssetSnapshot snapshot;
        };

        class DeleteAssetCommand final : public UndoCommand {
        public:
            explicit DeleteAssetCommand(Uuid targetUuid) : UndoCommand("Delete Asset"), uuid(targetUuid)
            {
            }

            void Do() override
            {
                (void)TryDo();
            }
            void Undo() override
            {
                (void)TryUndo();
            }
            bool TryDo() override
            {
                DeletedAssetSnapshot latest;
                if (!CaptureAssetSnapshot(uuid, latest)) {
                    return false;
                }
                snapshot       = std::move(latest);
                const auto res = AssetMutationService::Get()->Delete(uuid);
                if (!res) {
                    LOG_E("AssetMutation", "%s", res.Describe().c_str());
                }
                return static_cast<bool>(res);
            }
            bool TryUndo() override
            {
                return RestoreAssetSnapshot(snapshot);
            }

        private:
            Uuid                 uuid;
            DeletedAssetSnapshot snapshot;
        };

    } // namespace

    bool AssetMutationService::WritableRelative(const std::string &display, std::string &out)
    {
        auto *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return false;
        }
        std::string mountName;
        std::string relative;
        SplitDisplayPath(display, mountName, relative);
        for (const auto &mount : db->GetMounts()) {
            if (mount.writable && mount.displayName == mountName && !relative.empty()) {
                out = relative;
                return true;
            }
        }
        return false;
    }

    Uuid AssetMutationService::Import(const std::string &sourceFile, const std::string &destPath, bool cook)
    {
        std::string relative;
        if (!WritableRelative(destPath, relative)) {
            return {};
        }
        auto *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return {};
        }
        auto source = db->ImportAsset(sky::FilePath(sourceFile), sky::FilePath(relative), false);
        EditorAssetCatalog::Get()->Refresh();
        if (!source) {
            LOG_E("AssetMutation", "%s", source.Describe().c_str());
        } else if (cook && source.source) {
            AssetCookService::Get()->RequestCook(source.source->uuid);
        }
        return source.source ? source.source->uuid : Uuid{};
    }

    bool AssetMutationService::Move(const std::string &from, const std::string &to)
    {
        std::string fromRel;
        std::string toRel;
        if (!WritableRelative(from, fromRel) || !WritableRelative(to, toRel)) {
            return false;
        }
        auto *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return false;
        }
        const auto result = db->MoveAsset(sky::FilePath(fromRel), sky::FilePath(toRel));
        EditorAssetCatalog::Get()->Refresh();
        if (!result)
            LOG_E("AssetMutation", "%s", result.Describe().c_str());
        return static_cast<bool>(result);
    }

    Uuid AssetMutationService::Duplicate(const std::string &from, const std::string &to)
    {
        std::string fromRel;
        std::string toRel;
        if (!WritableRelative(from, fromRel) || !WritableRelative(to, toRel)) {
            return {};
        }
        auto *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return {};
        }
        auto source = db->DuplicateAsset(sky::FilePath(fromRel), sky::FilePath(toRel));
        EditorAssetCatalog::Get()->Refresh();
        if (!source)
            LOG_E("AssetMutation", "%s", source.Describe().c_str());
        return source.source ? source.source->uuid : Uuid{};
    }

    AssetMutationResult AssetMutationService::Delete(const Uuid &uuid)
    {
        auto *db = sky::AssetDataBase::Get();
        if (!db)
            return {FileOperationError::InvalidPath, "Asset database is unavailable"};
        const auto status = db->DeleteAsset(uuid);
        EditorAssetCatalog::Get()->Refresh();
        return status;
    }

    FileOperationStatus
    AssetMutationService::SaveGeneratedSource(const std::string &displayPath, const Uuid &expectedOwner, std::string_view contents, Uuid &out)
    {
        std::string relative;
        if (!WritableRelative(displayPath, relative) || contents.empty()) {
            return {FileOperationError::InvalidPath, "Generated source requires a writable mount and nonempty contents"};
        }
        auto       *database = AssetDataBase::Get();
        std::string displayMount;
        std::string ignored;
        SplitDisplayPath(displayPath, displayMount, ignored);
        AssetDestination resolved;
        for (const auto &mount : database->GetMounts()) {
            if (mount.displayName == displayMount) {
                if (const auto status = database->ResolveWritableDestination(FilePath(relative), resolved, mount.id); !status)
                    return status;
                break;
            }
        }
        const auto filesystem = resolved.filesystem;
        if (!filesystem)
            return {FileOperationError::InvalidPath, "Writable source filesystem is unavailable"};
        const FilePath destination(relative);
        FileLockPtr    writeLock;
        if (const auto status = database->AcquireAuthoringLock(resolved.mount, destination, writeLock); !status) {
            return status;
        }
        const auto existing = database->FindAsset(resolved.mount, destination);
        if ((expectedOwner && (!existing || existing->uuid != expectedOwner)) ||
            (!expectedOwner && (existing || filesystem->FileExist(destination)))) {
            return {FileOperationError::AlreadyExists, "Generated source destination does not match the expected saved owner"};
        }
        if (existing) {
            EditorAssetItem item;
            if (!EditorAssetCatalog::Get()->Find(existing->uuid, item) || !item.writable || item.path != displayPath) {
                return {FileOperationError::InvalidPath, "Saved source no longer belongs to the selected writable mount"};
            }
            if (const auto status = database->PersistSourceIdentity(existing->uuid); !status)
                return {status.status.error, status.Describe()};
        }
        const std::vector<uint8_t> bytes(contents.begin(), contents.end());
        if (!existing) {
            const auto created = database->CreateAsset(resolved.mount, destination, bytes);
            EditorAssetCatalog::Get()->Refresh();
            if (!created)
                return {created.status.error, created.Describe()};
            out = created.source->uuid;
            return {};
        }
        if (const auto status = database->WriteSource(existing->uuid, contents); !status)
            return {status.status.error, status.Describe()};
        out = existing->uuid;
        EditorAssetCatalog::Get()->Refresh();
        return {};
    }

    std::vector<Uuid> AssetMutationService::FindDependents(const Uuid &uuid) const
    {
        std::vector<Uuid> out;
        if (!uuid) {
            return out;
        }

        // Collect target UUID plus any generated child UUIDs owned by `uuid`.
        std::unordered_set<Uuid> targets;
        targets.insert(uuid);
        if (auto *db = sky::AssetDataBase::Get(); db != nullptr) {
            sky::GeneratedAssetManifest manifest;
            if (db->GetGeneratedManifest(uuid, manifest)) {
                for (const auto &child : manifest.records) {
                    if (child.active && child.uuid) {
                        targets.insert(child.uuid);
                    }
                }
            }
        }

        sky::AssetDependencyGraph graph;
        if (auto *db = sky::AssetDataBase::Get(); db != nullptr) {
            db->BuildDependencyGraph(graph);
        }
        if (auto *assets = sky::AssetManager::Get(); assets != nullptr) {
            assets->BuildDependencyGraph(graph);
        }

        std::unordered_set<Uuid> seen;
        graph.ForEach([&](const Uuid &node, const std::vector<Uuid> &deps) {
            if (targets.contains(node)) {
                return;
            }
            for (const auto &dep : deps) {
                if (targets.contains(dep)) {
                    if (seen.insert(node).second) {
                        out.push_back(node);
                    }
                    break;
                }
            }
        });
        std::sort(out.begin(), out.end());
        return out;
    }

    AssetDeletePreflight AssetMutationService::CheckDelete(const Uuid &uuid) const
    {
        AssetDeletePreflight result;
        result.dependents = FindDependents(uuid);
        result.dependentPaths.reserve(result.dependents.size());
        auto *catalog = EditorAssetCatalog::Get();
        for (const auto &dep : result.dependents) {
            std::string path;
            if (catalog != nullptr && catalog->GetPath(dep, path) && !path.empty()) {
                result.dependentPaths.push_back(std::move(path));
            } else {
                result.dependentPaths.push_back(dep.ToString());
            }
        }
        return result;
    }

    UndoCommandPtr AssetMutationService::MakeMoveCommand(const std::string &from, const std::string &to)
    {
        std::string fromRel;
        std::string toRel;
        if (!WritableRelative(from, fromRel) || !WritableRelative(to, toRel) || from == to) {
            return nullptr;
        }
        return std::make_unique<MoveAssetCommand>(from, to);
    }

    UndoCommandPtr AssetMutationService::MakeDuplicateCommand(const std::string &from, const std::string &to)
    {
        std::string fromRel;
        std::string toRel;
        if (!WritableRelative(from, fromRel) || !WritableRelative(to, toRel) || from == to) {
            return nullptr;
        }
        return std::make_unique<DuplicateAssetCommand>(from, to);
    }

    UndoCommandPtr AssetMutationService::MakeDeleteCommand(const Uuid &uuid)
    {
        if (!uuid) {
            return nullptr;
        }
        EditorAssetItem item;
        if (auto *catalog = EditorAssetCatalog::Get(); catalog == nullptr || !catalog->Find(uuid, item) || !item.writable || item.generated) {
            return nullptr;
        }
        return std::make_unique<DeleteAssetCommand>(uuid);
    }

} // namespace sky::editor
