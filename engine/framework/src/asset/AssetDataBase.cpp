//
// Created by blues on 2024/6/16.
//

#include <framework/asset/AssetDataBase.h>

#include "AssetBuildGuard.h"
#include "SourceManifestTransaction.h"

#include <core/file/FileUtil.h>
#include <core/file/MultiFileSystem.h>
#include <core/hash/Hash.h>
#include <core/logger/Logger.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/JsonArchive.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <unordered_set>

static const char *TAG = "AssetDataBase";

namespace sky {

    namespace {
        inline constexpr Uuid FALLBACK_SOURCE_UUID_NAMESPACE = Uuid::CreateFromString("A55E7000-50C0-51D0-9E2A-4B3C2D1E0F99");

        AssetMutationResult CommitResult(const AssetFileWriteResult &write, const AssetSourcePtr &source = {})
        {
            AssetMutationResult result;
            result.status   = write.status;
            result.recovery = write.recovery;
            result.stage    = "commit-manifest";
            if (write) {
                result.state  = AssetCommitState::Committed;
                result.source = source;
            }
            return result;
        }
    } // namespace

    void AssetDataBase::SetEngineFs(const NativeFileSystemPtr &fs)
    {
        std::lock_guard writeLock(*mutationMutex);
        const auto      next = fs ? CastPtr<NativeFileSystem>(fs->CreateSubSystem("assets", false)) : NativeFileSystemPtr{};
        std::lock_guard lock(assetMutex);
        for (const auto &[id, source] : idMap)
            source->revision->fetch_add(1, std::memory_order_acq_rel);
        engineFs        = next;
        const int idx   = FindMountIndexById("engine");
        if (next == nullptr) {
            if (idx >= 0) {
                mountInfos.erase(mountInfos.begin() + idx);
                mountFsList.erase(mountFsList.begin() + idx);
            }
        } else if (idx >= 0) {
            mountFsList[static_cast<size_t>(idx)] = next;
        } else {
            const int    wsIdx  = FindMountIndexById("workspace");
            const size_t insert = wsIdx >= 0 ? static_cast<size_t>(wsIdx + 1) : 0u;
            mountInfos.insert(mountInfos.begin() + static_cast<std::ptrdiff_t>(insert), AssetMount{"engine", "Engine", false});
            mountFsList.insert(mountFsList.begin() + static_cast<std::ptrdiff_t>(insert), next);
        }
        RebuildMounts();
        manifests.Clear();
        hasScanned.store(false, std::memory_order_release);
    }

    void AssetDataBase::SetWorkSpaceFs(const FileSystemPtr &fs)
    {
        std::lock_guard writeLock(*mutationMutex);
        std::lock_guard lock(assetMutex);
        for (const auto &[id, source] : idMap)
            source->revision->fetch_add(1, std::memory_order_acq_rel);
        workSpaceFs   = fs;
        const int idx = FindMountIndexById("workspace");
        if (fs == nullptr) {
            if (idx >= 0) {
                mountInfos.erase(mountInfos.begin() + idx);
                mountFsList.erase(mountFsList.begin() + idx);
            }
        } else if (idx >= 0) {
            mountFsList[static_cast<size_t>(idx)] = fs;
        } else {
            mountInfos.insert(mountInfos.begin(), AssetMount{"workspace", "Project", true});
            mountFsList.insert(mountFsList.begin(), fs);
        }
        RebuildMounts();
        manifests.Clear();
        hasScanned.store(false, std::memory_order_release);
    }

    bool AssetDataBase::AddMount(AssetMount mount, const FileSystemPtr &fs, bool prepend)
    {
        if (mount.id.empty() || fs == nullptr) {
            return false;
        }
        if (mount.displayName.empty()) {
            mount.displayName = mount.id;
        }
        std::lock_guard writeLock(*mutationMutex);
        std::lock_guard lock(assetMutex);
        if (FindMountIndexById(mount.id) >= 0) {
            return false;
        }
        for (const auto &[id, source] : idMap)
            source->revision->fetch_add(1, std::memory_order_acq_rel);
        if (prepend) {
            mountInfos.insert(mountInfos.begin(), std::move(mount));
            mountFsList.insert(mountFsList.begin(), fs);
        } else {
            mountInfos.push_back(std::move(mount));
            mountFsList.push_back(fs);
        }
        RebuildMounts();
        manifests.Clear();
        hasScanned.store(false, std::memory_order_release);
        return true;
    }

    void AssetDataBase::SetLockFileSystem(const FileSystemPtr &fs)
    {
        std::lock_guard writeLock(*mutationMutex);
        std::lock_guard lock(assetMutex);
        lockFs = fs;
    }

    FileSystemPtr AssetDataBase::GetLockFileSystem() const
    {
        std::lock_guard lock(assetMutex);
        return lockFs;
    }

    std::filesystem::path AssetDataBase::ResolveWorkspaceRootLocked() const
    {
        if (!workSpaceFs || workSpaceFs->GetPath().GetStr().empty()) {
            return {};
        }
        std::error_code       ec;
        const auto            raw = std::filesystem::path(workSpaceFs->GetPath().FullPath().GetStr());
        std::filesystem::path ws  = std::filesystem::weakly_canonical(raw, ec);
        if (ec) {
            ws = raw.lexically_normal();
        }
        ws = StripTrailingSeparators(ws);

        std::filesystem::path tempDir;
        {
            std::error_code tempEc;
            const auto      rawTemp = std::filesystem::temp_directory_path(tempEc);
            if (!tempEc && !rawTemp.empty()) {
                std::error_code canonTempEc;
                tempDir = std::filesystem::weakly_canonical(rawTemp, canonTempEc);
                if (canonTempEc) {
                    tempDir = rawTemp.lexically_normal();
                }
                tempDir = StripTrailingSeparators(tempDir);
            }
        }
        const std::string fsRootKey  = CanonicalLockIdentity(StripTrailingSeparators(ws.root_path()));
        const std::string tempDirKey = tempDir.empty() ? std::string{} : CanonicalLockIdentity(tempDir);
        const auto        isSafe     = [&](const std::filesystem::path &candidate) {
            if (candidate.empty()) {
                return false;
            }
            const std::string key = CanonicalLockIdentity(candidate);
            return key != fsRootKey && (tempDirKey.empty() || key != tempDirKey);
        };

        if (ToLowerAscii(ws.filename().string()) == "assets" && ws.has_parent_path()) {
            const auto parent = StripTrailingSeparators(ws.parent_path());
            if (parent != ws && isSafe(parent)) {
                return parent;
            }
        }
        if (isSafe(ws) && IsWorkspaceRootDir(ws)) {
            return ws;
        }
        if (ws.has_parent_path()) {
            const auto parent = StripTrailingSeparators(ws.parent_path());
            if (parent != ws && isSafe(parent) && IsWorkspaceRootDir(parent)) {
                return parent;
            }
        }
        return {};
    }

    FileSystemPtr AssetDataBase::ResolveActiveLockFs(const FileSystemPtr &sourceFs) const
    {
        FileSystemPtr         configured;
        std::filesystem::path workspaceRoot;
        {
            std::lock_guard lock(assetMutex);
            configured    = lockFs;
            workspaceRoot = ResolveWorkspaceRootLocked();
        }
        return ResolveLockFileSystem(sourceFs, configured, workspaceRoot);
    }

    FileOperationStatus AssetDataBase::AcquireDirectoryLock(const std::string &mount, const FilePath &directory, FileLockPtr &out) const
    {
        FileSystemPtr         fs;
        FileSystemPtr         configuredLockFs;
        std::filesystem::path workspaceRoot;
        {
            std::lock_guard lock(assetMutex);
            const int       index = FindMountIndexById(mount);
            if (index >= 0) {
                fs = mountFsList[static_cast<size_t>(index)];
            }
            configuredLockFs = lockFs;
            workspaceRoot    = ResolveWorkspaceRootLocked();
        }
        if (!fs) {
            return {FileOperationError::InvalidPath, "Source mount is unavailable"};
        }
        return AcquireManifestLock(fs, directory, out, {}, true, configuredLockFs, workspaceRoot);
    }

    FileOperationStatus AssetDataBase::AcquireAuthoringLock(const std::string &mount, const FilePath &logicalPath, FileLockPtr &out) const
    {
        FileSystemPtr         fs;
        FileSystemPtr         configuredLockFs;
        std::filesystem::path workspaceRoot;
        {
            std::lock_guard lock(assetMutex);
            const int       index = FindMountIndexById(mount);
            if (index >= 0) {
                fs = mountFsList[static_cast<size_t>(index)];
            }
            configuredLockFs = lockFs;
            workspaceRoot    = ResolveWorkspaceRootLocked();
        }
        if (!fs) {
            return {FileOperationError::InvalidPath, "Source mount is unavailable"};
        }
        const FileSystemPtr resolvedLockFs = ResolveLockFileSystem(fs, configuredLockFs, workspaceRoot);
        if (!resolvedLockFs) {
            return {FileOperationError::InvalidPath, "Lock filesystem is unavailable"};
        }
        const FilePath lockFile = ComputeExternalLockPath(
            "authoring", CanonicalLockIdentity(std::filesystem::path(fs->GetPath().FullPath().GetStr())), logicalPath);
        return resolvedLockFs->AcquireFileLock(lockFile, out);
    }

    void AssetDataBase::RebuildMounts()
    {
        auto mounts = new MultiFileSystem();
        for (const auto &fs : mountFsList) {
            if (fs != nullptr) {
                mounts->AddFileSystem(fs);
            }
        }
        mountFs = mounts;
    }

    int AssetDataBase::FindMountIndexById(std::string_view mount) const
    {
        for (size_t i = 0; i < mountInfos.size(); ++i) {
            if (mountInfos[i].id == mount) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    FileSystemPtr AssetDataBase::ResolveOwningFs(const AssetSourcePtr &source) const
    {
        const int index = source ? FindMountIndexById(source->mount) : -1;
        return index >= 0 ? mountFsList[index] : FileSystemPtr{};
    }

    Uuid AssetDataBase::CalculateUuidByPath(const std::string &mount, const FilePath &path)
    {
        std::string canonical;
        if (!NormalizeLogicalPath(path.GetStr(), canonical)) {
            canonical = MakeCanonicalPath(path.GetStr());
        }
        std::string key;
        key.reserve(mount.size() + canonical.size() + 1);
        key.append(mount);
        key.push_back(':');
        key.append(canonical);
        return Uuid::CreateNameV5(FALLBACK_SOURCE_UUID_NAMESPACE, key);
    }

    AssetSourceSnapshot AssetDataBase::CaptureSource(const Uuid &id) const
    {
        std::lock_guard lock(assetMutex);
        const auto      found = idMap.find(id);
        if (found == idMap.end())
            return {};
        return {found->second->Clone(), ResolveOwningFs(found->second)};
    }

    ProductStatus AssetDataBase::PrepareBuildInput(const Uuid &id, AssetBuildRequest &out)
    {
        std::lock_guard writeLock(*mutationMutex);
        const auto      snapshot = CaptureSource(id);
        if (!snapshot.source || !snapshot.filesystem)
            return {ProductError::NotFound, "Cook source is not registered on an available mount"};
        const auto               &source       = snapshot.source;
        const FileSystemPtr       activeLockFs = ResolveActiveLockFs(snapshot.filesystem);
        SourceManifestTransaction transaction(manifests, snapshot.filesystem, source->path.Parent(), SourceCancellation(), activeLockFs);
        const int                 mount    = FindMountIndexById(source->mount);
        const bool                writable = mount >= 0 && mountInfos[mount].writable;
        if (const auto status = transaction.Open(writable); !status)
            return {status.error == FileOperationError::Busy ? ProductError::Busy : ProductError::IOError, status.message};
        const auto *entry = transaction.manifest.Find(source->path.FileName());
        if ((writable && !entry) || (entry && entry->id != id))
            return {ProductError::Stale, "Cook source manifest identity changed"};
        const auto           file = snapshot.filesystem->OpenFile(source->path);
        std::vector<uint8_t> bytes;
        if (!file || !file->ReadBin(bytes) || bytes.size() > std::numeric_limits<uint32_t>::max())
            return {ProductError::IOError, "Cook source could not be captured completely"};
        BinaryDataPtr data = new BinaryData(static_cast<uint32_t>(bytes.size()));
        if (!bytes.empty())
            std::memcpy(data->Data(), bytes.data(), bytes.size());
        auto guard                 = std::make_shared<SourcePublicationGuard>();
        guard->serialization       = mutationMutex;
        guard->filesystem          = snapshot.filesystem;
        guard->lockFilesystem      = activeLockFs;
        guard->path                = source->path;
        guard->uuid                = source->uuid;
        guard->cook                = entry ? entry->extra : std::string{};
        guard->hash                = BuildInputHash(bytes);
        guard->revision            = source->revision;
        guard->expectedRevision    = source->revision->load(std::memory_order_acquire);
        guard->writable            = writable;
        guard->hadManifestIdentity = entry != nullptr;
        AssetBuildRequest request;
        request.assetInfo        = source;
        request.file             = new BuildInputFile(file->GetPath(), data);
        request.publication      = guard;
        request.cookJson         = guard->cook;
        request.sourceRevision   = guard->expectedRevision;
        request.inputFingerprint = source->uuid.ToString();
        AppendBuildKey(request.inputFingerprint, source->mount);
        AppendBuildKey(request.inputFingerprint, source->path.GetStr());
        AppendBuildKey(request.inputFingerprint, guard->cook);
        AppendBuildKey(request.inputFingerprint, std::to_string(guard->hash));
        out = std::move(request);
        return {};
    }

    AssetMutationResult AssetDataBase::WriteSource(const Uuid &id, std::string_view text)
    {
        std::lock_guard writeLock(*mutationMutex);
        const auto      source = FindSource(id);
        FileSystemPtr   filesystem;
        if (const auto status = WritableSource(source, filesystem); !status)
            return {status, "validate"};
        SourceManifestTransaction transaction(manifests, filesystem, source->path.Parent(), SourceCancellation(), ResolveActiveLockFs(filesystem));
        if (const auto status = transaction.Open(); !status)
            return {status, "open-manifest"};
        const auto *entry = transaction.manifest.Find(source->path.FileName());
        if (!entry || entry->id != id)
            return {FileOperationError::AlreadyExists, "Source write requires its unchanged manifest identity"};
        auto result  = CommitResult(SaveAtomic(filesystem, source->path, std::string(text)), source);
        result.stage = "replace-source";
        if (result)
            source->revision->fetch_add(1, std::memory_order_acq_rel);
        return result;
    }

    AssetSourcePtr AssetDataBase::FindSource(const Uuid &id) const
    {
        const auto iter = idMap.find(id);
        return iter != idMap.end() ? iter->second : AssetSourcePtr{};
    }

    AssetSourcePtr AssetDataBase::FindSource(const FilePath &path) const
    {
        for (const auto &mount : mountInfos)
            if (const auto source = FindSource(mount.id, path))
                return source;
        return {};
    }

    AssetSourcePtr AssetDataBase::FindSource(const std::string &mount, const FilePath &path) const
    {
        const auto bucket = pathMap.find(mount);
        if (bucket == pathMap.end())
            return {};
        const auto found = bucket->second.find(path);
        return found != bucket->second.end() ? FindSource(found->second) : AssetSourcePtr{};
    }

    AssetSourcePtr AssetDataBase::FindAsset(const Uuid &id)
    {
        std::lock_guard lock(assetMutex);
        return FindSource(id);
    }

    AssetSourcePtr AssetDataBase::FindAsset(const FilePath &path)
    {
        std::lock_guard lock(assetMutex);
        return FindSource(path);
    }

    AssetSourcePtr AssetDataBase::FindAsset(const std::string &mount, const FilePath &path)
    {
        std::lock_guard lock(assetMutex);
        return FindSource(mount, path);
    }

    void AssetDataBase::InvalidatePath(const FilePath &path)
    {
        for (const auto &[mount, paths] : pathMap) {
            const auto found = paths.find(path);
            if (found == paths.end())
                continue;
            const auto source = idMap.find(found->second);
            if (source != idMap.end())
                source->second->revision->fetch_add(1, std::memory_order_acq_rel);
        }
    }

    std::function<bool()> AssetDataBase::SourceCancellation() const
    {
        const auto epoch = cancellationEpoch.load(std::memory_order_acquire);
        return [this, epoch] { return cancellationEpoch.load(std::memory_order_acquire) != epoch; };
    }

    std::vector<AssetSourcePtr> AssetDataBase::Gather(const std::string_view &category)
    {
        std::vector<AssetSourcePtr> res;
        // Snapshot sources before querying builderMutex so assetMutex never nests around builderMutex.
        const auto snapshot = GetSources();
        for (const auto &[id, asset] : snapshot) {
            (void)id;
            if (asset && QueryType(asset->ext) == category) {
                res.emplace_back(asset);
            }
        }
        return res;
    }

    std::unordered_map<Uuid, AssetSourcePtr> AssetDataBase::GetSources() const
    {
        std::lock_guard                          lock(assetMutex);
        std::unordered_map<Uuid, AssetSourcePtr> snapshot;
        snapshot.reserve(idMap.size());
        for (const auto &[id, asset] : idMap)
            snapshot.emplace(id, asset->Clone());
        return snapshot;
    }

    void AssetDataBase::ForEachSource(const std::function<void(const AssetSourcePtr &)> &fn) const
    {
        if (!fn) {
            return;
        }

        const auto snapshot = GetSources();
        for (const auto &[id, asset] : snapshot) {
            fn(asset);
        }
    }

    std::string AssetDataBase::QueryType(const std::string &ext) const
    {
        auto *builder = AssetBuilderManager::Get()->QueryBuilder(ext);
        return builder != nullptr ? std::string(builder->QueryType(ext)) : std::string{};
    }

    void AssetDataBase::BuildDependencyGraph(AssetDependencyGraph &graph) const
    {
        graph.Clear();

        std::lock_guard lock(assetMutex);
        for (const auto &[id, info] : idMap) {
            graph.Add(id, info->dependencies);
        }
        for (const auto &[id, record] : generatedAssets) {
            if (record.active && idMap.contains(record.owner)) {
                graph.Add(id, {record.owner});
            }
        }
    }

    bool AssetDataBase::ResolvePath(const std::string &path, Uuid &out) const
    {
        auto src = const_cast<AssetDataBase *>(this)->FindAsset(path);
        if (src == nullptr) {
            return false;
        }
        out = src->uuid;
        return true;
    }

    bool AssetDataBase::Exists(const Uuid &id) const
    {
        Uuid owner;
        return GetOwner(id, owner);
    }

    bool AssetDataBase::GetType(const Uuid &id, std::string &out) const
    {
        GeneratedAssetRecord child;
        if (GetGenerated(id, child)) {
            if (!child.active || !const_cast<AssetDataBase *>(this)->FindAsset(child.owner)) {
                return false;
            }
            out = child.type;
            return true;
        }
        const auto snapshot = CaptureSource(id);
        if (!snapshot.source)
            return false;
        out = QueryType(snapshot.source->ext);
        return !out.empty();
    }

    bool AssetDataBase::GetTarget(const Uuid &id, std::string &out) const
    {
        Uuid owner;
        if (!GetOwner(id, owner)) {
            return false;
        }
        const auto snapshot = CaptureSource(owner);
        if (!snapshot.source)
            return false;
        out = AssetBuilderManager::Get()->GetCookConfig().ResolveTarget(CookJsonFor(snapshot));
        return true;
    }

    bool AssetDataBase::GetSourcePath(const Uuid &id, std::string &out) const
    {
        Uuid owner;
        if (!GetOwner(id, owner)) {
            return false;
        }
        const auto snapshot = CaptureSource(owner);
        if (!snapshot.source)
            return false;
        out = snapshot.source->path.GetStr();
        return true;
    }

    AssetSourcePtr AssetDataBase::RegisterAsset(const FilePath &path, bool build)
    {
        std::vector<std::pair<std::string, FileSystemPtr>> mounts;
        {
            std::lock_guard lock(assetMutex);
            for (size_t i = 0; i < mountInfos.size(); ++i)
                mounts.emplace_back(mountInfos[i].id, mountFsList[i]);
        }
        for (const auto &[mount, filesystem] : mounts)
            if (filesystem && filesystem->FileExist(path))
                return RegisterAsset(mount, path, build);
        return {};
    }

    AssetSourcePtr AssetDataBase::RegisterAsset(const std::string &mount, const FilePath &path, bool build)
    {
        std::unique_lock writeLock(*mutationMutex);
        const auto       cancelled = SourceCancellation();
        const int        index     = FindMountIndexById(mount);
        if (index < 0 || !mountFsList[index] || !mountFsList[index]->FileExist(path)) {
            LOG_E(TAG, "Source is missing from mount %s: %s", mount.c_str(), path.GetStr().c_str());
            return {};
        }
        const auto                fs        = mountFsList[index];
        const bool                writable  = mountInfos[index].writable;
        const auto                directory = path.Parent();
        SourceManifestTransaction transaction(manifests, fs, directory, cancelled, ResolveActiveLockFs(fs));
        if (const auto status = transaction.Open(writable); !status) {
            LOG_E(TAG, "%s: %s", path.GetStr().c_str(), status.message.c_str());
            return {};
        }
        auto &manifest = transaction.manifest;
        manifests.Invalidate(fs, directory);
        const auto *entry = manifest.Find(path.FileName());
        auto        info  = FindSource(mount, path);
        if (info && entry && entry->id != info->uuid) {
            LOG_E(TAG, "Source manifest identity changed: %s", path.GetStr().c_str());
            return {};
        }
        const Uuid uuid     = entry      ? entry->id
                              : info     ? info->uuid
                              : writable ? Uuid::Create()
                                         : CalculateUuidByPath(mount, path);
        const auto existing = idMap.find(uuid);
        if ((existing != idMap.end() && (existing->second->mount != mount || existing->second->path != path)) || generatedAssets.contains(uuid)) {
            LOG_E(TAG, "Source UUID belongs to another asset: %s", path.GetStr().c_str());
            return {};
        }
        if (!entry && writable) {
            IndexFileEntry added;
            added.key = path.FileName();
            added.id  = uuid;
            manifest.Set(added);
            if (const auto saved = transaction.Commit(manifest); !saved) {
                LOG_E(TAG, "Cannot persist source identity: %s: %s", path.GetStr().c_str(), saved.status.message.c_str());
                for (const auto &issue : saved.recovery)
                    LOG_E(TAG, "%s at %s: %s", issue.stage.c_str(), issue.path.GetStr().c_str(), issue.status.message.c_str());
                return {};
            }
        }
        transaction.Unlock();
        std::unique_lock publish(assetMutex);
        if (!info) {
            info        = new AssetSourceInfo();
            info->path  = path;
            info->uuid  = uuid;
            info->ext   = path.Extension();
            info->mount = mount;
            InvalidatePath(path);
            idMap.emplace(uuid, info);
            pathMap[mount].emplace(path, uuid);
        }
        entry = manifest.Find(path.FileName());
        if ((entry && !entry->generated.empty()) || generatedManifests.contains(info->uuid)) {
            GeneratedAssetManifest generated;
            const auto             parsed = ParseGeneratedAssets(info->uuid, entry ? entry->generated : std::string{}, generated);
            if (!parsed || !PublishGeneratedCatalog(info->uuid, generated))
                LOG_E(TAG, "Generated catalog refresh failed for %s", info->uuid.ToString().c_str());
        }
        if (build) {
            const auto id = info->uuid;
            publish.unlock();
            writeLock.unlock();
            AssetBuildRequest request;
            auto             *builder = AssetBuilderManager::Get();
            if (const auto status = builder->PrepareRequest(id, {}, request, this); status)
                builder->BuildRequest(request);
            else
                LOG_E(TAG, "Cannot prepare cook input: %s", status.Describe().c_str());
        }
        return info;
    }

    AssetMutationResult AssetDataBase::PersistSourceIdentity(const Uuid &id)
    {
        std::unique_lock writeLock(*mutationMutex);
        const auto       cancelled = SourceCancellation();
        const auto       source    = FindSource(id);
        FileSystemPtr    filesystem;
        if (const auto status = WritableSource(source, filesystem); !status)
            return {status, "validate"};
        SourceManifestTransaction transaction(manifests, filesystem, source->path.Parent(), cancelled, ResolveActiveLockFs(filesystem));
        if (const auto status = transaction.Open(); !status)
            return {status, "open-manifest"};
        auto       &manifest = transaction.manifest;
        const auto *entry    = manifest.Find(source->path.FileName());
        if (entry && entry->id != id)
            return {FileOperationError::AlreadyExists, "Source manifest belongs to a different identity"};
        if (!entry)
            manifest.Set({source->path.FileName(), id, {}, {}});
        return CommitResult(transaction.Commit(manifest), source);
    }

    FileOperationStatus AssetDataBase::WritableSource(const AssetSourcePtr &source, FileSystemPtr &out) const
    {
        if (!source)
            return {FileOperationError::InvalidPath, "Source asset is not registered"};
        for (size_t i = 0; i < mountInfos.size(); ++i) {
            if (mountInfos[i].id == source->mount) {
                if (!mountInfos[i].writable || !mountFsList[i] || mountFsList[i]->IsReadOnly())
                    return {FileOperationError::InvalidPath, "Source asset belongs to a read-only mount"};
                out = mountFsList[i];
                return {};
            }
        }
        return {FileOperationError::InvalidPath, "Source asset has no owning mount"};
    }

    AssetMutationResult AssetDataBase::RemoveAsset(const Uuid &id)
    {
        return RemoveSource(id, false);
    }

    AssetMutationResult AssetDataBase::DeleteAsset(const Uuid &id)
    {
        return RemoveSource(id, true);
    }

    void AssetDataBase::UnpublishSource(const AssetSourcePtr &source)
    {
        std::lock_guard publish(assetMutex);
        source->revision->fetch_add(1, std::memory_order_acq_rel);
        InvalidatePath(source->path);
        pathMap[source->mount].erase(source->path);
        idMap.erase(source->uuid);
        for (auto &[childId, record] : generatedAssets)
            if (record.owner == source->uuid)
                record.active = false;
        generatedManifests.erase(source->uuid);
    }

    AssetMutationResult AssetDataBase::RemoveSource(const Uuid &id, bool deleteFile)
    {
        std::unique_lock writeLock(*mutationMutex);
        const auto       cancelled = SourceCancellation();
        const auto       source    = FindSource(id);
        FileSystemPtr    fs;
        if (const auto status = WritableSource(source, fs); !status)
            return {status, "validate"};
        const auto                path = source->path;
        SourceManifestTransaction transaction(manifests, fs, path.Parent(), cancelled, ResolveActiveLockFs(fs));
        if (const auto status = transaction.Open(); !status)
            return {status, "open-manifest"};
        auto       &manifest = transaction.manifest;
        const auto *entry    = manifest.Find(path.FileName());
        if (!entry || entry->id != id)
            return {FileOperationError::AlreadyExists, "Source manifest identity is missing or belongs to another asset"};
        const FilePath temporary(path.GetStr() + ".deleted-" + Uuid::Create().ToString());
        if (deleteFile && !fs->Rename(path, temporary))
            return {{FileOperationError::IOError, "Could not stage source deletion"}, "stage-delete"};
        manifest.Remove(path.FileName());
        auto result = CommitResult(transaction.Commit(manifest));
        if (!result) {
            if (deleteFile && !fs->Rename(temporary, path)) {
                result.state = AssetCommitState::RollbackFailed;
                result.recovery.push_back({"restore-source",
                                           fs->GetPath() / temporary,
                                           {FileOperationError::IOError, "Source bytes remain staged; restore the original manifest path"}});
                transaction.Unlock();
                UnpublishSource(source);
            }
            return result;
        }
        // The manifest is the commit point. A failed garbage-file removal cannot resurrect the deleted identity.
        transaction.Unlock();
        std::vector<Uuid> removedUuids{source->uuid};
        {
            std::lock_guard lock(assetMutex);
            for (const auto &[childId, record] : generatedAssets) {
                if (record.owner == source->uuid) {
                    removedUuids.push_back(childId);
                }
            }
        }
        UnpublishSource(source);
        if (deleteFile) {
            if (const auto cleanup = fs->RemoveFile(temporary); !cleanup) {
                result.state  = AssetCommitState::CommittedNeedsRepair;
                result.status = cleanup;
                result.stage  = "remove-staged-source";
                result.recovery.push_back({result.stage, fs->GetPath() / temporary, cleanup});
            }
            AssetManager::Get()->RemoveProductsFromWritableBundles(removedUuids);
        }
        return result;
    }

    AssetMutationResult AssetDataBase::MoveAsset(const FilePath &from, const FilePath &to)
    {
        std::unique_lock writeLock(*mutationMutex);
        const auto       cancelled = SourceCancellation();
        const auto       source    = FindSource(from);
        FileSystemPtr    fs;
        if (const auto status = WritableSource(source, fs); !status)
            return {status, "validate"};
        AssetDestination destinationPath;
        if (const auto status = ResolveWritableDestination(to, destinationPath, source->mount); !status)
            return {status, "validate"};
        if (FindSource(source->mount, to) || fs->FileExist(to))
            return {FileOperationError::AlreadyExists, "Move destination is occupied"};
        const bool                sameDirectory = from.Parent() == to.Parent();
        const FileSystemPtr       activeLockFs  = ResolveActiveLockFs(fs);
        SourceManifestTransaction origin(manifests, fs, from.Parent(), cancelled, activeLockFs);
        SourceManifestTransaction destination(manifests, fs, to.Parent(), cancelled, activeLockFs);
        auto                     *first  = &origin;
        auto                     *second = &destination;
        if (!sameDirectory && to.Parent().GetStr() < from.Parent().GetStr())
            std::swap(first, second);
        if (const auto status = first->Open(); !status)
            return {status, "open-manifest"};
        if (!sameDirectory) {
            if (const auto status = second->Open(); !status)
                return {status, "open-manifest"};
        }
        const auto &original = origin.manifest;
        const auto &target   = sameDirectory ? original : destination.manifest;
        const auto *entry    = original.Find(from.FileName());
        if (!fs->FileExist(from) || fs->FileExist(to) || !entry || entry->id != source->uuid || target.Find(to.FileName()))
            return {FileOperationError::AlreadyExists, "Move source or destination identity changed"};
        GeneratedAssetManifest children;
        if (const auto status = ParseGeneratedAssets(source->uuid, entry->generated, children); !status)
            return {FileOperationError::InvalidPath, status.message};
        if (const auto status = CheckGeneratedCatalogConflicts(source->uuid, children); !status)
            return {FileOperationError::AlreadyExists, status.message};
        auto moved   = *entry;
        moved.key    = to.FileName();
        auto updated = original;
        updated.Remove(from.FileName());
        auto next = sameDirectory ? updated : target;
        next.Set(moved);
        if (const auto installed = fs->InstallFileNoReplace(from, to); !installed)
            return {installed, "move-source"};
        auto      &targetTransaction = sameDirectory ? origin : destination;
        const auto destinationWrite  = targetTransaction.Commit(next);
        auto       result            = CommitResult(destinationWrite);
        if (destinationWrite && !sameDirectory)
            result = CommitResult(origin.Commit(updated));
        if (!result) {
            bool restored = true;
            if (destinationWrite && !sameDirectory) {
                const auto rollback = destination.Commit(target);
                result.recovery.insert(result.recovery.end(), rollback.recovery.begin(), rollback.recovery.end());
                if (!rollback) {
                    restored = false;
                    result.recovery.push_back(
                        {"restore-destination-manifest", fs->GetPath() / to.Parent() / FilePath("assets.jsonl"), rollback.status});
                }
            }
            if (restored && !fs->InstallFileNoReplace(to, from)) {
                restored = false;
                result.recovery.push_back({"restore-source", fs->GetPath() / to, {FileOperationError::IOError, "Source rename compensation failed"}});
            }
            if (!restored) {
                result.state = AssetCommitState::RollbackFailed;
                result.recovery.push_back({"recover-move",
                                           fs->GetPath() / to,
                                           {FileOperationError::IOError, "Reconcile source and destination manifests before restoring this source"}});
                origin.Unlock();
                destination.Unlock();
                UnpublishSource(source);
            }
            return result;
        }
        origin.Unlock();
        destination.Unlock();
        {
            std::lock_guard publish(assetMutex);
            InvalidatePath(from);
            InvalidatePath(to);
            pathMap[source->mount].erase(from);
            auto updatedSource = source->Clone();
            updatedSource->revision->fetch_add(1, std::memory_order_acq_rel);
            updatedSource->path = to;
            updatedSource->ext  = to.Extension();
            idMap[source->uuid] = updatedSource;
            pathMap[source->mount].emplace(to, source->uuid);
            result.source = updatedSource;
            if (const auto status = PublishGeneratedCatalog(source->uuid, children); !status) {
                result.state  = AssetCommitState::CommittedNeedsRepair;
                result.status = {FileOperationError::IOError, status.message};
                result.stage  = "publish-catalog";
            }
        }
        Uuid        winner;
        std::string normTo;
        const bool  isWinner = NormalizeLogicalPath(to.GetStr(), normTo) && ResolvePath(normTo, winner) && winner == source->uuid;
        AssetManager::Get()->RenameProductPathInWritableBundles(source->uuid, from.GetStr(), isWinner ? normTo : std::string{});
        return result;
    }

    FileOperationStatus AssetDataBase::ResolveWritableDestination(const FilePath &path, AssetDestination &out, const std::string &mount) const
    {
        std::lock_guard lock(*mutationMutex);
        auto            text = path.GetStr();
        if constexpr (std::filesystem::path::preferred_separator == '\\')
            std::replace(text.begin(), text.end(), '\\', '/');
        std::string canonical;
        if (!NormalizeLogicalPath(text, canonical) || canonical != text)
            return {FileOperationError::InvalidPath, "Destination must be a canonical mount-relative file path"};
        for (size_t i = 0; i < mountInfos.size(); ++i) {
            if (mountInfos[i].writable && (mount.empty() || mountInfos[i].id == mount) && mountFsList[i] && !mountFsList[i]->IsReadOnly()) {
                out = {mountInfos[i].id, mountFsList[i], path};
                return {};
            }
        }
        return {FileOperationError::InvalidPath, "Writable destination mount is unavailable"};
    }

    AssetMutationResult AssetDataBase::CreateSource(const AssetDestination       &destination,
                                                    std::span<const uint8_t>      bytes,
                                                    const std::string            &cook,
                                                    const GeneratedAssetManifest &generated,
                                                    const Uuid                   &explicitId)
    {
        std::unique_lock    writeLock(*mutationMutex);
        const auto          cancelled = SourceCancellation();
        AssetMutationResult result;
        const auto         &fs    = destination.filesystem;
        const auto         &path  = destination.path;
        const int           mount = FindMountIndexById(destination.mount);
        if (mount < 0 || !mountInfos[mount].writable || mountFsList[mount].Get() != fs.Get()) {
            result.status = {FileOperationError::InvalidPath, "Destination mount changed before source creation"};
            return result;
        }
        SourceManifestTransaction transaction(manifests, fs, path.Parent(), cancelled, ResolveActiveLockFs(fs));
        result.stage  = "open-manifest";
        result.status = transaction.Open();
        if (!result.status)
            return result;
        auto &manifest = transaction.manifest;
        if (manifest.Find(path.FileName()) || FindSource(destination.mount, path) || fs->FileExist(path)) {
            result.status = {FileOperationError::AlreadyExists, "Destination file or identity already exists"};
            return result;
        }
        const auto id = explicitId ? explicitId : Uuid::Create();
        {
            std::lock_guard check(assetMutex);
            if (idMap.contains(id) || generatedAssets.contains(id)) {
                result.status = {FileOperationError::AlreadyExists, "Asset UUID already exists"};
                return result;
            }
        }
        GeneratedAssetManifest children;
        bool                   hasGenerated = false;
        if (explicitId && (!generated.records.empty() || !generated.defaults.empty())) {
            children = generated;
            for (auto &rec : children.records) {
                rec.owner = id;
            }
            hasGenerated = true;
        } else {
            std::vector<GeneratedAssetDescriptor> requested;
            for (const auto &record : generated.records)
                if (record.active)
                    requested.push_back({record.key, record.type});
            if (const auto status = ReconcileGeneratedAssets(id, {}, requested, generated.defaults, children); !status) {
                result.status = {FileOperationError::InvalidPath, status.message};
                return result;
            }
            hasGenerated = !requested.empty() || !generated.defaults.empty();
        }
        if (const auto status = CheckGeneratedCatalogConflicts(id, children); !status) {
            result.status = {FileOperationError::AlreadyExists, status.message};
            return result;
        }
        manifest.Set({path.FileName(), id, cook, hasGenerated ? SerializeGeneratedAssets(children) : std::string{}});
        result.stage  = "write-source";
        result.status = fs->WriteFileExclusive(path, bytes);
        if (!result.status) {
            if (result.status.error != FileOperationError::AlreadyExists && fs->FileExist(path)) {
                result.recovery.push_back({"write-source",
                                           fs->GetPath() / path,
                                           {FileOperationError::IOError, "Failed exclusive write left a file; verify ownership before removal"}});
            }
            return result;
        }
        result = CommitResult(transaction.Commit(manifest));
        if (!result) {
            if (const auto cleanup = fs->RemoveFile(path); !cleanup) {
                result.state = AssetCommitState::RollbackFailed;
                result.recovery.push_back({"remove-source", fs->GetPath() / path, cleanup});
            }
            return result;
        }
        transaction.Unlock();
        std::lock_guard publish(assetMutex);
        result.source        = new AssetSourceInfo;
        result.source->uuid  = id;
        result.source->path  = path;
        result.source->mount = destination.mount;
        result.source->ext   = path.Extension();
        InvalidatePath(path);
        idMap.emplace(id, result.source);
        pathMap[destination.mount].emplace(path, id);
        result.state = AssetCommitState::Committed;
        if (!children.records.empty() || !children.defaults.empty()) {
            if (const auto status = PublishGeneratedCatalog(id, children); !status) {
                result.state  = AssetCommitState::CommittedNeedsRepair;
                result.status = {FileOperationError::IOError, "Source committed; generated catalog requires repair: " + status.message};
                result.stage  = "publish-catalog";
            }
        }
        return result;
    }

    AssetMutationResult AssetDataBase::CreateAsset(const std::string &mount, const FilePath &path, std::span<const uint8_t> bytes)
    {
        AssetDestination destination;
        if (const auto status = ResolveWritableDestination(path, destination, mount); !status)
            return {status, "validate"};
        return CreateSource(destination, bytes, {}, {});
    }

    AssetMutationResult AssetDataBase::RestoreAsset(const std::string            &mount,
                                                    const FilePath               &path,
                                                    const Uuid                   &uuid,
                                                    std::span<const uint8_t>      bytes,
                                                    const std::string            &cookJson,
                                                    const GeneratedAssetManifest &generated)
    {
        if (!uuid) {
            return {FileOperationError::InvalidPath, "RestoreAsset requires a valid UUID"};
        }
        AssetDestination destination;
        if (const auto status = ResolveWritableDestination(path, destination, mount); !status)
            return {status, "validate"};
        return CreateSource(destination, bytes, cookJson, generated, uuid);
    }

    AssetMutationResult AssetDataBase::DuplicateAsset(const FilePath &from, const FilePath &to)
    {
        std::unique_lock    writeLock(*mutationMutex);
        const auto          cancelled = SourceCancellation();
        AssetMutationResult result;
        AssetDestination    destination;
        result.status = ResolveWritableDestination(to, destination);
        if (!result.status)
            return result;
        const auto original = FindSource(from);
        const auto fs       = ResolveOwningFs(original);
        if (!original || !fs) {
            result.status = {FileOperationError::IOError, "Duplicate source could not be read"};
            return result;
        }
        const int                 srcMountIdx = FindMountIndexById(original->mount);
        const bool                srcWritable = srcMountIdx >= 0 && mountInfos[srcMountIdx].writable;
        SourceManifestTransaction sourceTx(manifests, fs, from.Parent(), cancelled, ResolveActiveLockFs(fs));
        if (const auto status = sourceTx.Open(srcWritable); !status) {
            result.status = status;
            result.stage  = "open-source-manifest";
            return result;
        }
        const auto *entry = sourceTx.manifest.Find(from.FileName());
        if (!entry || entry->id != original->uuid) {
            result.status = {FileOperationError::InvalidPath, "Duplicate source manifest is damaged or its identity changed"};
            return result;
        }
        const auto           input = fs->OpenFile(from);
        std::vector<uint8_t> bytes;
        if (!input || !input->ReadBin(bytes)) {
            result.status = {FileOperationError::IOError, "Duplicate source could not be read"};
            return result;
        }
        const std::string      cookCopy = entry->extra;
        GeneratedAssetManifest children;
        if (const auto status = ParseGeneratedAssets(original->uuid, entry->generated, children); !status) {
            result.status = {FileOperationError::InvalidPath, status.message};
            return result;
        }
        sourceTx.Unlock();
        return CreateSource(destination, bytes, cookCopy, children);
    }

    AssetMutationResult AssetDataBase::ImportAsset(const FilePath &sourceFile, const FilePath &dest, bool cook)
    {
        AssetMutationResult result;
        AssetDestination    destination;
        result.status = ResolveWritableDestination(dest, destination);
        if (!result.status)
            return result;
        auto input = sourceFile.OpenIFStream(std::ios::binary);
        if (!input) {
            result.status = {FileOperationError::IOError, "Import source could not be opened"};
            return result;
        }
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        if (input.bad()) {
            result.status = {FileOperationError::IOError, "Import source could not be read completely"};
            return result;
        }
        input.close();
        result = CreateSource(destination, bytes, {}, {});
        if (result.state == AssetCommitState::Committed && cook)
            BuildAllTargets(result.source->uuid);
        return result;
    }

    FilePtr AssetDataBase::OpenFile(const AssetSourcePtr &src)
    {
        const auto snapshot = src ? CaptureSource(src->uuid) : AssetSourceSnapshot{};
        return snapshot.source && snapshot.filesystem ? snapshot.filesystem->OpenFile(snapshot.source->path) : FilePtr{};
    }

    FilePtr AssetDataBase::OpenFile(const FilePath &path)
    {
        FileSystemPtr filesystem;
        {
            std::lock_guard lock(assetMutex);
            filesystem = mountFs;
        }
        return filesystem ? filesystem->OpenFile(path) : FilePtr{};
    }

    FilePtr AssetDataBase::CreateOrOpenFile(const FilePath &path)
    {
        FileSystemPtr filesystem;
        {
            std::lock_guard lock(assetMutex);
            filesystem = mountFs;
        }
        return filesystem ? filesystem->CreateOrOpenFile(path) : FilePtr{};
    }

    void AssetDataBase::SetBuildDependencies(const Uuid &id, const std::vector<Uuid> &dependencies)
    {
        std::lock_guard writeLock(*mutationMutex);
        std::lock_guard lock(assetMutex);
        const auto      entry = idMap.find(id);
        if (entry != idMap.end()) {
            auto updated          = entry->second->Clone();
            updated->dependencies = dependencies;
            entry->second         = std::move(updated);
        }
    }

    bool AssetDataBase::SetBuildDependencies(const AssetBuildRequest &request)
    {
        if (!request.assetInfo)
            return false;
        std::lock_guard writeLock(*mutationMutex);
        std::lock_guard lock(assetMutex);
        const auto      current = FindSource(request.assetInfo->uuid);
        if (!current || current->mount != request.assetInfo->mount || current->path != request.assetInfo->path ||
            (request.publication &&
             (current->revision != request.assetInfo->revision || current->revision->load(std::memory_order_acquire) != request.sourceRevision)))
            return false;
        auto updated                   = current->Clone();
        updated->dependencies          = request.assetInfo->dependencies;
        idMap[request.assetInfo->uuid] = std::move(updated);
        return true;
    }

    void AssetDataBase::EvictSourceLocked(const Uuid &id)
    {
        if (const auto found = idMap.find(id); found != idMap.end()) {
            pathMap[found->second->mount].erase(found->second->path);
            found->second->revision->fetch_add(1, std::memory_order_acq_rel);
            InvalidatePath(found->second->path);
            idMap.erase(found);
        }
        generatedManifests.erase(id);
        std::erase_if(generatedAssets, [&](const auto &child) { return child.second.owner == id; });
    }

    FileScanReport AssetDataBase::Load()
    {
        return RebuildCacheFromScan();
    }

    void AssetDataBase::Save()
    {
        AssetExecutor::Get()->WaitForAll();
    }

    void AssetDataBase::Reset()
    {
        cancellationEpoch.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard writeLock(*mutationMutex);
        {
            std::lock_guard lock(assetMutex);
            for (const auto &[id, source] : idMap)
                source->revision->fetch_add(1, std::memory_order_acq_rel);
            pathMap.clear();
            idMap.clear();
            generatedAssets.clear();
            generatedManifests.clear();
            hasScanned.store(false, std::memory_order_release);
        }
        manifests.Clear();
    }

    FileScanReport AssetDataBase::RebuildCacheFromScan()
    {
        std::lock_guard writeLock(*mutationMutex);
        manifests.Clear();
        const auto scanned = ScanSources();
        if (const auto *error = std::get_if<FileScanError>(&scanned)) {
            return {{*error}, {}, {}};
        }
        const auto report = RegisterScannedSources(std::get<std::vector<MountedPath>>(scanned));
        if (report.Succeeded()) {
            hasScanned.store(true, std::memory_order_release);
        }
        return report;
    }

    FileScanReport AssetDataBase::RegisterScannedSources(const std::vector<MountedPath> &sources)
    {
        std::unique_lock writeLock(*mutationMutex);
        const auto       cancelled = SourceCancellation();
        FileScanReport   report;
        struct Directory {
            std::string                  mount;
            FilePath                     path;
            FileSystemPtr                filesystem;
            bool                         writable = false;
            bool                         blocked  = false;
            AssetIndexFile               manifest{"file", "cook"};
            std::unordered_set<FilePath> sources;
        };
        std::map<std::pair<std::string, std::string>, Directory> directories;
        std::unordered_map<std::string, std::unordered_set<FilePath>> scannedByMount;

        const auto directoryFor = [&](size_t index, const FilePath &path) -> Directory & {
            const auto &mount     = mountInfos[index];
            auto       &directory = directories[{mount.id, path.Parent().GetStr()}];
            directory.mount       = mount.id;
            directory.path        = path.Parent();
            directory.filesystem  = mountFsList[index];
            directory.writable    = mount.writable;
            return directory;
        };
        for (const auto &[mount, path] : sources) {
            const int index = FindMountIndexById(mount);
            if (index < 0 || !mountFsList[index]) {
                report.errors.push_back({path, std::make_error_code(std::errc::no_such_device)});
                continue;
            }
            directoryFor(static_cast<size_t>(index), path).sources.insert(path);
            scannedByMount[mount].insert(path);
        }
        const auto block = [&](Directory &directory, const std::string &reason, bool recoverable = false) {
            if (!directory.blocked)
                report.blockedDirs.push_back({directory.mount, directory.path, reason, recoverable});
            directory.blocked = true;
        };
        std::unordered_map<Uuid, Directory *> owners;
        std::unordered_set<Uuid>              conflicts;
        for (auto &[key, directory] : directories) {
            {
                FileLockPtr manifestLock;
                if (directory.writable && !directory.filesystem->IsReadOnly()) {
                    const auto status =
                        AcquireManifestLock(directory.filesystem, directory.path, manifestLock, cancelled, false, ResolveActiveLockFs(directory.filesystem));
                    if (!status) {
                        const bool recoverable = status.error == FileOperationError::Busy;
                        block(directory, status.message, recoverable);
                        report.errors.push_back(
                            {directory.filesystem->GetPath() / directory.path,
                             std::make_error_code(recoverable ? std::errc::resource_unavailable_try_again : std::errc::io_error)});
                        // Cross-directory identity checks cannot publish from an incomplete scan.
                        return report;
                    }
                }
                manifests.Invalidate(directory.filesystem, directory.path);
                directory.manifest = *manifests.Get(directory.filesystem, directory.path);
            }
            for (const auto &error : directory.manifest.Errors()) {
                report.warnings.push_back({directory.mount, directory.path / FilePath("assets.jsonl"), error.line, error.message});
                block(directory, error.message);
            }
            for (const auto &entry : directory.manifest.Entries()) {
                const auto [previous, inserted] = owners.emplace(entry.id, &directory);
                if (!inserted) {
                    conflicts.insert(entry.id);
                    block(directory, "Source UUID is duplicated across directories");
                    block(*previous->second, "Source UUID is duplicated across directories");
                }
                GeneratedAssetManifest generated;
                if (const auto status = ParseGeneratedAssets(entry.id, entry.generated, generated); !status) {
                    block(directory, status.message);
                    report.warnings.push_back({directory.mount, directory.path / FilePath(entry.key), 0, status.message});
                }
                // Preserve manifest-tracked files present on disk even when no builder handles their extension yet.
                const FilePath entryPath = directory.path.GetStr().empty() ? FilePath(entry.key) : (directory.path / FilePath(entry.key));
                if (!scannedByMount[directory.mount].contains(entryPath) && directory.filesystem->FileExist(entryPath)) {
                    const auto *builder = AssetBuilderManager::Get()->QueryBuilder(entryPath.Extension());
                    if (builder == nullptr || builder->IsPrimarySource(directory.filesystem, entryPath)) {
                        directory.sources.insert(entryPath);
                        scannedByMount[directory.mount].insert(entryPath);
                    }
                }
            }
        }
        for (const auto &[id, owner] : owners) {
            if (conflicts.contains(id))
                continue;
            const auto cached = idMap.find(id);
            if (cached == idMap.end())
                continue;
            const auto  info  = cached->second;
            const auto *entry = owner->manifest.Find(info->path.FileName());
            if (info->mount == owner->mount && info->path.Parent() == owner->path && entry && entry->id == id)
                continue;
            report.warnings.push_back({info->mount, info->path, 0, "Cached UUID belongs to a different manifest source"});
            const auto previous = directories.find({info->mount, info->path.Parent().GetStr()});
            if (previous != directories.end())
                block(previous->second, "Cached identity conflicts with an authoritative source");
            std::lock_guard publish(assetMutex);
            EvictSourceLocked(id);
        }
        for (auto &[key, directory] : directories) {
            const auto &fs = directory.filesystem;
            FileLockPtr fileLock;
            const bool  missing = std::any_of(directory.sources.begin(), directory.sources.end(),
                                              [&](const auto &path) { return !directory.manifest.Find(path.FileName()); });
            if (missing && directory.writable && !directory.blocked) {
                const auto status = AcquireManifestLock(fs, directory.path, fileLock, cancelled, false, ResolveActiveLockFs(fs));
                if (!status) {
                    block(directory, status.message, true);
                    report.errors.push_back({fs->GetPath() / directory.path, std::make_error_code(std::errc::resource_unavailable_try_again)});
                    continue;
                }
                if (const auto read = manifests.Reload(fs, directory.path, directory.manifest); !read) {
                    block(directory, read.message);
                    report.warnings.push_back({directory.mount, directory.path / FilePath("assets.jsonl"), 0, read.message});
                    directory.manifest = AssetIndexFile::Load(fs, directory.path / FilePath("assets.jsonl"), "file", "cook");
                }
                manifests.Invalidate(fs, directory.path);
                for (const auto &entry : directory.manifest.Entries()) {
                    const auto owner = owners.find(entry.id);
                    if (owner != owners.end() && owner->second != &directory) {
                        conflicts.insert(entry.id);
                        block(directory, "Source UUID changed to another directory's identity");
                        block(*owner->second, "Source UUID is duplicated across directories");
                    }
                    GeneratedAssetManifest generated;
                    if (const auto parsed = ParseGeneratedAssets(entry.id, entry.generated, generated); !parsed)
                        block(directory, parsed.message);
                }
            }
            std::vector<IndexFileEntry> additions;
            for (const auto &path : directory.sources) {
                if (directory.manifest.Find(path.FileName()) || directory.blocked || !directory.writable)
                    continue;
                auto       existing = FindSource(directory.mount, path);
                const auto id       = existing ? existing->uuid : Uuid::Create();
                if (conflicts.contains(id) || generatedAssets.contains(id) || owners.contains(id)) {
                    block(directory, "Cached source UUID conflicts with a manifest identity");
                    break;
                }
                additions.push_back({path.FileName(), id, {}});
            }
            if (!directory.blocked && !additions.empty()) {
                directory.manifest.SetEntries(additions);
                if (const auto saved = manifests.Save(fs, directory.path, directory.manifest); !saved) {
                    block(directory, saved.status.message, true);
                    for (const auto &issue : saved.recovery)
                        report.warnings.push_back({directory.mount, issue.path, 0, issue.stage + ": " + issue.status.message});
                    report.errors.push_back({fs->GetPath() / directory.path, std::make_error_code(std::errc::io_error)});
                    continue;
                }
            }
            fileLock.reset();
            std::lock_guard publish(assetMutex);
            for (const auto &path : directory.sources) {
                const auto *entry = directory.manifest.Find(path.FileName());
                if ((!entry && directory.blocked) || (entry && conflicts.contains(entry->id))) {
                    if (const auto previous = FindSource(directory.mount, path)) {
                        EvictSourceLocked(previous->uuid);
                    }
                    continue;
                }
                auto       info = FindSource(directory.mount, path);
                const auto id   = entry ? entry->id : info ? info->uuid : CalculateUuidByPath(directory.mount, path);
                if (info && info->uuid != id) {
                    report.warnings.push_back({directory.mount, path, 0, "Manifest identity supersedes cached source identity"});
                    EvictSourceLocked(info->uuid);
                    info = {};
                }
                const auto existing = idMap.find(id);
                if ((existing != idMap.end() && (existing->second->mount != directory.mount || existing->second->path != path)) ||
                    generatedAssets.contains(id)) {
                    block(directory, "Source identity conflicts with the published catalog");
                    continue;
                }
                if (!info) {
                    info        = new AssetSourceInfo;
                    info->uuid  = id;
                    info->path  = path;
                    info->mount = directory.mount;
                    info->ext   = path.Extension();
                    InvalidatePath(path);
                    idMap.emplace(id, info);
                    pathMap[directory.mount].emplace(path, id);
                }
                if ((entry && !entry->generated.empty()) || generatedManifests.contains(id)) {
                    GeneratedAssetManifest generated;
                    const auto             parsed = ParseGeneratedAssets(id, entry ? entry->generated : std::string{}, generated);
                    if (!parsed || !PublishGeneratedCatalog(id, generated)) {
                        generatedManifests.erase(id);
                        std::erase_if(generatedAssets, [&](const auto &child) { return child.second.owner == id; });
                        block(directory, "Generated catalog requires repair");
                    }
                }
            }
        }
        std::lock_guard publish(assetMutex);
        for (const auto &id : conflicts) {
            EvictSourceLocked(id);
        }
        // Prune sources that were removed externally from disk since the previous scan.
        std::vector<Uuid> pruned;
        for (const auto &[id, source] : idMap) {
            const auto mountIt = scannedByMount.find(source->mount);
            if (mountIt == scannedByMount.end() || !mountIt->second.contains(source->path)) {
                pruned.push_back(id);
            }
        }
        for (const auto &id : pruned) {
            EvictSourceLocked(id);
        }
        for (const auto &warning : report.warnings)
            LOG_W(TAG, "%s:%s:%zu: %s", warning.mount.c_str(), warning.path.GetStr().c_str(), warning.line, warning.message.c_str());
        for (const auto &directory : report.blockedDirs)
            LOG_W(TAG, "Blocked %s:%s: %s", directory.mount.c_str(), directory.directory.GetStr().c_str(), directory.reason.c_str());
        return report;
    }

    AssetDataBase::SourceScanResult AssetDataBase::ScanSources() const
    {
        auto extensions = AssetBuilderManager::Get()->GetExtensions();
        extensions.push_back(".world");

        // Complete every mount before publishing assets or seeding manifests.
        std::vector<MountedPath> files;
        for (size_t index = 0; index < mountFsList.size(); ++index) {
            const auto &fs = mountFsList[index];
            if (fs == nullptr) {
                continue;
            }
            auto scanned = NativeFileSystem::FilterFiles(fs->GetPath(), extensions);
            if (const auto *error = std::get_if<FileScanError>(&scanned)) {
                return *error;
            }
            auto &paths = std::get<std::vector<FilePath>>(scanned);
            for (auto &path : paths) {
                if (const auto *builder = AssetBuilderManager::Get()->QueryBuilder(path.Extension());
                    builder != nullptr && !builder->IsPrimarySource(fs, path)) {
                    continue;
                }
                files.emplace_back(mountInfos[index].id, std::move(path));
            }
        }
        return files;
    }

    void AssetDataBase::BuildAllTargets(const Uuid &uuid)
    {
        Uuid owner;
        if (!GetOwner(uuid, owner)) {
            return;
        }
        const auto snapshot = CaptureSource(owner);
        if (!snapshot.source) {
            return;
        }
        const auto cookCfg = AssetBuilderManager::Get()->GetCookConfig();
        const auto targets = cookCfg.GetTargets(CookJsonFor(snapshot), cookCfg.GetActivePlatform());
        for (const auto &target : targets) {
            AssetBuilderManager::Get()->RequestCook(owner, target);
        }
    }

    std::string AssetDataBase::CookJsonFor(const AssetSourceSnapshot &snapshot) const
    {
        if (!snapshot.source || !snapshot.filesystem)
            return {};
        const auto  manifest = manifests.Get(snapshot.filesystem, snapshot.source->path.Parent());
        const auto *entry    = manifest->Find(snapshot.source->path.FileName());
        return entry && entry->id == snapshot.source->uuid ? entry->extra : std::string{};
    }

    std::string AssetDataBase::GetCookJson(const Uuid &id) const
    {
        Uuid owner;
        return GetOwner(id, owner) ? CookJsonFor(CaptureSource(owner)) : std::string{};
    }

    AssetMutationResult AssetDataBase::SetCookJson(const Uuid &id, const std::string &cookJson)
    {
        if (!cookJson.empty()) {
            rapidjson::Document doc;
            doc.Parse(cookJson.c_str(), cookJson.size());
            if (doc.HasParseError() || !doc.IsObject()) {
                return {FileOperationError::InvalidPath, "Cook settings must be a valid JSON object"};
            }
        }
        std::unique_lock writeLock(*mutationMutex);
        const auto       cancelled = SourceCancellation();
        const auto       source    = FindSource(id);
        FileSystemPtr    filesystem;
        if (const auto status = WritableSource(source, filesystem); !status)
            return {status, "validate"};
        SourceManifestTransaction transaction(manifests, filesystem, source->path.Parent(), cancelled, ResolveActiveLockFs(filesystem));
        if (const auto status = transaction.Open(); !status)
            return {status, "open-manifest"};
        auto       &manifest = transaction.manifest;
        const auto *entry    = manifest.Find(source->path.FileName());
        if (!entry || entry->id != id)
            return {FileOperationError::AlreadyExists, "Cook settings require the unchanged manifest identity"};
        auto updated  = *entry;
        updated.extra = cookJson;
        manifest.Set(updated);
        auto result = CommitResult(transaction.Commit(manifest), source);
        if (result)
            source->revision->fetch_add(1, std::memory_order_acq_rel);
        return result;
    }

    bool AssetDataBase::GetAbsoluteSourcePath(const Uuid &id, std::string &out) const
    {
        Uuid owner;
        if (!GetOwner(id, owner)) {
            return false;
        }
        const auto snapshot = CaptureSource(owner);
        if (!snapshot.source || !snapshot.filesystem)
            return false;
        out = (snapshot.filesystem->GetPath() / snapshot.source->path).GetStr();
        return true;
    }

    void AssetDataBase::Dump(std::ostream &stream)
    {
        const auto snapshot = GetSources();
        for (const auto &[id, info] : snapshot) {
            stream << id.ToString() << "\t" << QueryType(info->ext) << "\t" << info->name << "\t" << info->path.GetStr() << "\n";
        }
    }

} // namespace sky
