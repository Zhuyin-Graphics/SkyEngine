//
// Created on 2026/10/04.
//

#include <core/util/String.h>
#include <editor/core/asset/EditorAssetCatalog.h>
#include <editor/core/property/PropertyDescriptor.h>

#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCommon.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/serialization/SerializationContext.h>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sky::editor {

    namespace {

        std::string JoinDisplay(const std::string &mount, const std::string &relative)
        {
            if (relative.empty()) {
                return mount;
            }
            return mount + "/" + relative;
        }

        // Logical paths use '/' regardless of the host separator.
        std::string NormalizeSlashes(std::string path)
        {
            std::replace(path.begin(), path.end(), '\\', '/');
            return path;
        }

        // Immediate parent logical path ("a/b/c.tex" -> "a/b"; "a.tex" -> "").
        std::string ParentPath(const std::string &path)
        {
            const auto slash = path.rfind('/');
            return slash == std::string::npos ? std::string{} : path.substr(0, slash);
        }

        // Writability of a mount by its display name (from the framework mount record).
        bool MountWritable(const std::string &displayName)
        {
            auto *db = sky::AssetDataBase::Get();
            if (db == nullptr) {
                return false;
            }
            for (const auto &mount : db->GetMounts()) {
                if (mount.displayName == displayName) {
                    return mount.writable;
                }
            }
            return false;
        }

        std::string SerializeJson(const rapidjson::Value &value)
        {
            rapidjson::StringBuffer                    buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
            value.Accept(writer);
            return std::string(buffer.GetString(), buffer.GetSize());
        }

        // Parse a raw cook block into an object document (empty/invalid becomes an empty object).
        void ParseCook(const std::string &cookJson, rapidjson::Document &doc)
        {
            doc.Parse<rapidjson::kParseCommentsFlag>(cookJson.c_str(), cookJson.size());
            if (doc.HasParseError() || !doc.IsObject()) {
                doc.SetObject();
            }
        }

        class AssetCookSettingsCommand final : public UndoCommand {
        public:
            AssetCookSettingsCommand(EditorAssetCatalog        &inCatalog,
                                     Uuid                       inAsset,
                                     std::string                inTarget,
                                     Uuid                       inSchema,
                                     sky::BuildSettingsOverride inBefore,
                                     sky::BuildSettingsOverride inAfter)
                : UndoCommand("Cook settings: " + inTarget)
                , catalog(inCatalog)
                , asset(inAsset)
                , target(std::move(inTarget))
                , schema(inSchema)
                , before(std::move(inBefore))
                , after(std::move(inAfter))
            {
            }
            void Do() override
            {
                catalog.ApplyCookSettingsOverride(asset, target, after, schema);
            }
            void Undo() override
            {
                catalog.ApplyCookSettingsOverride(asset, target, before, schema);
            }

        private:
            EditorAssetCatalog        &catalog;
            Uuid                       asset;
            std::string                target;
            Uuid                       schema;
            sky::BuildSettingsOverride before;
            sky::BuildSettingsOverride after;
        };

    } // namespace

    // Internal asset-event listener (defined here so the framework event interface stays out of the
    // catalog's public header).
    struct EditorAssetCatalog::BuildListener : public sky::IAssetEvent {
        explicit BuildListener(EditorAssetCatalog *o) : owner(o)
        {
        }

        void OnAssetBuildFinished(const sky::AssetBuildResult &result) override
        {
            // Session-managed CookEngine builds settle solely via AssetCookService::onDone with sessionId.
            if (result.cookSessionId != 0) {
                return;
            }
            const bool ok = result.retCode == sky::AssetBuildRetCode::SUCCESS || result.retCode == sky::AssetBuildRetCode::SKIPPED;
            owner->OnBuildFinished(result.uuid, result.target, ok, result.error);
        }

        EditorAssetCatalog *owner;
    };

    EditorAssetCatalog::EditorAssetCatalog() : listener(std::make_unique<BuildListener>(this))
    {
    }
    EditorAssetCatalog::~EditorAssetCatalog()
    {
        std::vector<Uuid> toDisconnect;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            toDisconnect.swap(trackedCooks);
        }
        if (listener) {
            for (const auto &uuid : toDisconnect) {
                sky::AssetEvent::DisConnect(uuid, listener.get());
            }
        }
    }

    EditorAssetCatalog::MountInfoMap EditorAssetCatalog::SnapshotMountMap(const sky::AssetDataBase *db)
    {
        MountInfoMap map;
        if (db != nullptr) {
            const auto mounts = db->GetMounts();
            map.reserve(mounts.size());
            for (const auto &mount : mounts) {
                map.emplace(mount.id, std::make_pair(mount.displayName, mount.writable));
            }
        }
        return map;
    }

    void EditorAssetCatalog::ApplyCookState(EditorAssetItem &item, const CookStateMap &states)
    {
        item.state = AggregateState(states);
        for (const auto &[bundle, state] : states) {
            if (state.state == AssetCookState::Failed && !state.error.empty()) {
                item.error = state.error;
                break;
            }
        }
    }

    EditorAssetItem EditorAssetCatalog::MakeItemWithContext(const sky::AssetSourceInfo &source,
                                                            sky::AssetDataBase         *db,
                                                            const MountInfoMap         &mountMap,
                                                            const CookStateSnapshot    *statesSnapshot) const
    {
        EditorAssetItem item;
        item.uuid = source.uuid;
        item.name = source.path.FileName();

        const std::string relative = NormalizeSlashes(source.path.GetStr());

        std::string mountName = source.mount;
        bool        writable  = false;
        if (const auto mountIt = mountMap.find(source.mount); mountIt != mountMap.end()) {
            mountName = mountIt->second.first;
            writable  = mountIt->second.second;
        }
        if (db != nullptr) {
            db->GetType(source.uuid, item.type);
        }
        item.mount    = mountName;
        item.writable = writable;
        item.path     = JoinDisplay(mountName, relative);

        if (statesSnapshot != nullptr) {
            if (const auto iter = statesSnapshot->find(source.uuid); iter != statesSnapshot->end()) {
                ApplyCookState(item, iter->second);
            }
        } else {
            std::lock_guard lock(stateMutex);
            if (const auto iter = cookStates.find(source.uuid); iter != cookStates.end()) {
                ApplyCookState(item, iter->second);
            }
        }
        return item;
    }

    EditorAssetItem EditorAssetCatalog::MakeGeneratedItemWithContext(const sky::AssetSourceInfo      &owner,
                                                                     const sky::GeneratedAssetRecord &child,
                                                                     sky::AssetDataBase              *db,
                                                                     const MountInfoMap              &mountMap,
                                                                     const CookStateSnapshot         *statesSnapshot) const
    {
        EditorAssetItem item = MakeItemWithContext(owner, db, mountMap, statesSnapshot);
        item.uuid            = child.uuid;
        item.sourceOwner     = child.owner;
        item.generated       = true;
        item.name            = child.key;
        item.path += "#" + child.key;
        item.type     = child.type;
        item.writable = false;
        return item;
    }

    std::vector<EditorAssetItem> EditorAssetCatalog::CollectItems() const
    {
        std::lock_guard lock(itemsMutex);
        const auto      revision = stateRevision.load(std::memory_order_acquire);
        if (itemsRevision != revision) {
            itemsCache    = BuildItems();
            itemsRevision = revision;
        }
        return itemsCache;
    }

    void EditorAssetCatalog::BumpRevision()
    {
        stateRevision.fetch_add(1, std::memory_order_release);
    }

    std::vector<EditorAssetItem> EditorAssetCatalog::BuildItems() const
    {
        std::vector<EditorAssetItem> items;
        auto                        *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return items;
        }

        const MountInfoMap mountMap = SnapshotMountMap(db);
        CookStateSnapshot  statesSnapshot;
        {
            std::lock_guard lock(stateMutex);
            statesSnapshot = cookStates;
        }

        db->ForEachSource([&](const sky::AssetSourcePtr &source) {
            if (!source) {
                return;
            }
            // Manifest/sidecar files are never registered as sources; builder-derived types are optional.
            items.push_back(MakeItemWithContext(*source, db, mountMap, &statesSnapshot));
        });
        db->ForEachGenerated([&](const sky::GeneratedAssetRecord &child) {
            const auto owner = db->FindAsset(child.owner);
            if (!child.active || !owner) {
                return;
            }
            items.emplace_back(MakeGeneratedItemWithContext(*owner, child, db, mountMap, &statesSnapshot));
        });

        std::sort(items.begin(), items.end(), [](const EditorAssetItem &a, const EditorAssetItem &b) {
            if (a.path != b.path) {
                return a.path < b.path;
            }
            return a.uuid < b.uuid;
        });
        return items;
    }

    std::vector<EditorAssetItem> EditorAssetCatalog::Gather(const std::string &type) const
    {
        auto items = CollectItems();
        if (type.empty()) {
            return items;
        }
        std::vector<EditorAssetItem> out;
        for (auto &item : items) {
            if (item.type == type) {
                out.push_back(std::move(item));
            }
        }
        return out;
    }

    bool EditorAssetCatalog::GetType(const Uuid &uuid, std::string &outType) const
    {
        auto *db = sky::AssetDataBase::Get();
        return db != nullptr && db->GetType(uuid, outType);
    }

    bool EditorAssetCatalog::GetName(const Uuid &uuid, std::string &outName) const
    {
        auto *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return false;
        }
        sky::GeneratedAssetRecord child;
        if (db->GetGenerated(uuid, child)) {
            if (!child.active) {
                return false;
            }
            outName = child.key;
            return true;
        }
        const auto source = db->FindAsset(uuid);
        if (!source) {
            return false;
        }
        outName = source->path.FileName();
        return true;
    }

    bool EditorAssetCatalog::GetPath(const Uuid &uuid, std::string &outPath) const
    {
        EditorAssetItem item;
        if (!Find(uuid, item) || item.path.empty())
            return false;
        outPath = std::move(item.path);
        return true;
    }

    std::vector<EditorAssetFolder> EditorAssetCatalog::GetRoots()
    {
        // The synthetic root's children are the mount folders.
        return ListFolder({}).folders;
    }

    EditorAssetFolder EditorAssetCatalog::GetTree() const
    {
        EditorAssetFolder root;
        const auto        items = CollectItems();

        // Phase 1: one node per folder path; attach each item to its containing folder.
        std::map<std::string, EditorAssetFolder> nodes;
        const auto                               ensure = [&nodes](const std::string &path) {
            if (path.empty() || nodes.find(path) != nodes.end()) {
                return;
            }
            EditorAssetFolder folder;
            folder.path           = path;
            const auto firstSlash = path.find('/');
            folder.mount          = firstSlash == std::string::npos ? path : path.substr(0, firstSlash);
            folder.name           = firstSlash == std::string::npos ? path : path.substr(path.rfind('/') + 1);
            folder.writable       = MountWritable(folder.mount);
            nodes.emplace(path, std::move(folder));
        };

        for (const auto &item : items) {
            const std::string dir = ParentPath(item.path);
            for (size_t i = 0; i < dir.size(); ++i) {
                if (dir[i] == '/') {
                    ensure(dir.substr(0, i));
                }
            }
            ensure(dir);
            if (dir.empty()) {
                root.items.push_back(item);
            } else {
                nodes[dir].items.push_back(item);
            }
        }

        // Phase 2: link nodes into parents, deepest first (children complete before a parent moves).
        std::vector<std::string> paths;
        paths.reserve(nodes.size());
        for (const auto &[path, node] : nodes) {
            paths.push_back(path);
        }
        std::sort(paths.begin(), paths.end(), [](const std::string &a, const std::string &b) {
            const auto depthA = std::count(a.begin(), a.end(), '/');
            const auto depthB = std::count(b.begin(), b.end(), '/');
            return depthA != depthB ? depthA > depthB : a < b;
        });
        for (const auto &path : paths) {
            const std::string parent     = ParentPath(path);
            auto              parentIter = nodes.find(parent);
            if (parent.empty() || parentIter == nodes.end()) {
                root.folders.push_back(std::move(nodes[path]));
            } else {
                parentIter->second.folders.push_back(std::move(nodes[path]));
            }
        }

        // Deterministic order.
        std::function<void(EditorAssetFolder &)> sortRecursive = [&](EditorAssetFolder &folder) {
            std::sort(folder.folders.begin(), folder.folders.end(),
                      [](const EditorAssetFolder &a, const EditorAssetFolder &b) { return a.name < b.name; });
            std::sort(folder.items.begin(), folder.items.end(),
                      [](const EditorAssetItem &a, const EditorAssetItem &b) { return a.name != b.name ? a.name < b.name : a.uuid < b.uuid; });
            for (auto &child : folder.folders) {
                sortRecursive(child);
            }
        };
        sortRecursive(root);
        return root;
    }

    EditorAssetFolder EditorAssetCatalog::ListFolder(const std::string &path)
    {
        EditorAssetFolder folder;
        folder.path = path;

        const auto items = CollectItems();
        if (path.empty()) {
            folder.name = {};
            for (const auto &item : items) {
                folder.folders.push_back(EditorAssetFolder{item.mount, item.mount, item.mount, item.writable, {}, {}});
            }
            std::sort(folder.folders.begin(), folder.folders.end(),
                      [](const EditorAssetFolder &a, const EditorAssetFolder &b) { return a.path < b.path; });
            folder.folders.erase(std::unique(folder.folders.begin(), folder.folders.end(),
                                             [](const EditorAssetFolder &a, const EditorAssetFolder &b) { return a.path == b.path; }),
                                 folder.folders.end());
            return folder;
        }

        std::string mount;
        std::string relative;
        SplitDisplayPath(path, mount, relative);
        folder.mount    = mount;
        folder.writable = MountWritable(mount);
        folder.name     = relative.empty() ? mount : relative.substr(relative.rfind('/') + 1);

        const std::string     prefix = path + "/";
        std::set<std::string> childFolders;
        for (const auto &item : items) {
            if (item.path.rfind(prefix, 0) != 0) {
                continue;
            }
            const std::string rest  = item.path.substr(prefix.size());
            const auto        slash = rest.find('/');
            if (slash == std::string::npos) {
                folder.items.push_back(item);
            } else {
                childFolders.insert(rest.substr(0, slash));
            }
        }

        for (const auto &child : childFolders) {
            EditorAssetFolder sub;
            sub.path     = prefix + child;
            sub.name     = child;
            sub.mount    = mount;
            sub.writable = MountWritable(mount);
            folder.folders.push_back(std::move(sub));
        }

        std::sort(folder.folders.begin(), folder.folders.end(),
                  [](const EditorAssetFolder &a, const EditorAssetFolder &b) { return a.name < b.name; });
        std::sort(folder.items.begin(), folder.items.end(), [](const EditorAssetItem &a, const EditorAssetItem &b) {
            if (a.name != b.name) {
                return a.name < b.name;
            }
            return a.uuid < b.uuid;
        });
        return folder;
    }

    bool EditorAssetCatalog::Find(const Uuid &uuid, EditorAssetItem &out) const
    {
        auto *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return false;
        }
        sky::GeneratedAssetRecord child;
        if (db->GetGenerated(uuid, child)) {
            const auto owner = db->FindAsset(child.owner);
            if (!child.active || !owner) {
                return false;
            }
            const MountInfoMap mountMap = SnapshotMountMap(db);
            out                         = MakeGeneratedItemWithContext(*owner, child, db, mountMap, nullptr);
            return true;
        }
        const auto source = db->FindAsset(uuid);
        if (!source) {
            return false;
        }
        const MountInfoMap mountMap = SnapshotMountMap(db);
        out                         = MakeItemWithContext(*source, db, mountMap, nullptr);
        return true;
    }

    bool EditorAssetCatalog::FindByPath(const std::string &path, EditorAssetItem &out) const
    {
        for (const auto &item : CollectItems()) {
            if (item.path == path) {
                out = item;
                return true;
            }
        }
        return false;
    }

    AssetCookState EditorAssetCatalog::AggregateState(const CookStateMap &states)
    {
        bool anyReady   = false;
        bool anyCooking = false;
        bool anyFailed  = false;
        for (const auto &[bundle, state] : states) {
            switch (state.state) {
            case AssetCookState::Failed: anyFailed = true; break;
            case AssetCookState::Cooking: anyCooking = true; break;
            case AssetCookState::Ready: anyReady = true; break;
            default: break;
            }
        }
        if (anyFailed) {
            return AssetCookState::Failed;
        }
        if (anyCooking) {
            return AssetCookState::Cooking;
        }
        if (anyReady) {
            return AssetCookState::Ready;
        }
        return AssetCookState::NotCooked;
    }

    AssetCookState EditorAssetCatalog::GetCookState(const Uuid &uuid) const
    {
        std::lock_guard lock(stateMutex);
        if (auto iter = cookStates.find(uuid); iter != cookStates.end()) {
            return AggregateState(iter->second);
        }
        return AssetCookState::NotCooked;
    }

    AssetCookState EditorAssetCatalog::GetCookState(const Uuid &uuid, const std::string &bundle) const
    {
        std::lock_guard lock(stateMutex);
        if (auto iter = cookStates.find(uuid); iter != cookStates.end()) {
            if (auto bundleIter = iter->second.find(bundle); bundleIter != iter->second.end()) {
                return bundleIter->second.state;
            }
        }
        return AssetCookState::NotCooked;
    }

    bool EditorAssetCatalog::GetCookError(const Uuid &uuid, std::string &out) const
    {
        std::lock_guard lock(stateMutex);
        if (auto iter = cookStates.find(uuid); iter != cookStates.end()) {
            for (const auto &[bundle, state] : iter->second) {
                if (state.state == AssetCookState::Failed && !state.error.empty()) {
                    out = state.error;
                    return true;
                }
            }
        }
        return false;
    }

    bool EditorAssetCatalog::HasProduct(const Uuid &uuid, const std::string &bundle) const
    {
        auto *manager = sky::AssetManager::Get();
        return manager != nullptr && manager->HasProduct(uuid, bundle);
    }

    std::vector<std::string> EditorAssetCatalog::ResolveTargets(const sky::AssetSourceInfo &source) const
    {
        auto *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return {};
        }
        const auto cookCfg = sky::AssetBuilderManager::Get()->GetCookConfig();
        return cookCfg.GetTargets(db->GetCookJson(source.uuid), cookCfg.GetActivePlatform());
    }

    std::vector<EditorAssetTargetInfo> EditorAssetCatalog::GetTargetInfos(const Uuid &uuid) const
    {
        std::vector<EditorAssetTargetInfo> out;
        auto                              *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return out;
        }
        auto source = db->FindAsset(uuid);
        if (!source) {
            return out;
        }

        CookStateMap states;
        {
            std::lock_guard lock(stateMutex);
            if (auto iter = cookStates.find(uuid); iter != cookStates.end()) {
                states = iter->second;
            }
        }

        const auto cookCfg = sky::AssetBuilderManager::Get()->GetCookConfig();
        for (const auto &target : ResolveTargets(*source)) {
            EditorAssetTargetInfo info;
            const auto            override = cookCfg.GetTargetSettings(db->GetCookJson(uuid), target);
            info.target                    = target;
            info.hasProduct                = HasProduct(uuid, target);
            if (auto iter = states.find(target); iter != states.end()) {
                info.state = iter->second.state;
                info.error = iter->second.error;
            }
            for (const auto &[key, value] : sky::AssetBuilderManager::Get()->GetBuilderSettings(source->ext, target, override)) {
                info.settings.push_back({key, value});
            }
            out.push_back(std::move(info));
        }
        return out;
    }

    std::vector<Uuid> EditorAssetCatalog::GetDependencies(const Uuid &uuid) const
    {
        std::vector<Uuid> deps;
        if (auto *db = sky::AssetDataBase::Get(); db != nullptr) {
            if (auto source = db->FindAsset(uuid); source != nullptr) {
                deps = source->dependencies;
            }
        }
        if (auto *assets = sky::AssetManager::Get(); assets != nullptr) {
            std::vector<sky::AssetCatalogDep> catalogDeps;
            if (assets->GetCatalogDependencies(uuid, catalogDeps)) {
                for (const auto &entry : catalogDeps) {
                    if (entry.uuid && std::find(deps.begin(), deps.end(), entry.uuid) == deps.end()) {
                        deps.push_back(entry.uuid);
                    }
                }
            }
        }
        return deps;
    }

    std::vector<Uuid> EditorAssetCatalog::GetDependents(const Uuid &uuid) const
    {
        // Build the reverse graph on demand (not just on an explicit Refresh).
        if (!graphBuilt.load(std::memory_order_acquire)) {
            RebuildGraph();
        }
        std::lock_guard lock(stateMutex);
        if (auto iter = dependents.find(uuid); iter != dependents.end()) {
            return iter->second;
        }
        return {};
    }

    EditorAssetCookConfig EditorAssetCatalog::GetCookConfig(const Uuid &uuid) const
    {
        EditorAssetCookConfig config;
        auto                 *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return config;
        }

        const auto cookCfg    = sky::AssetBuilderManager::Get()->GetCookConfig();
        config.activePlatform = cookCfg.GetActivePlatform();

        std::string active;
        if (db->GetTarget(uuid, active)) {
            config.activeTarget = active;
        }

        const auto cookJson = db->GetCookJson(uuid);
        config.targets      = cookCfg.GetTargets(cookJson, config.activePlatform);
        if (config.activeTarget.empty() && !config.targets.empty()) {
            config.activeTarget = config.targets.front();
        }
        return config;
    }

    bool EditorAssetCatalog::IsWritable(const std::string &path) const
    {
        EditorAssetItem item;
        return FindByPath(path, item) && item.writable;
    }

    uint64_t EditorAssetCatalog::AllocateCookSessionId()
    {
        return nextCookSessionId.fetch_add(1, std::memory_order_acq_rel);
    }

    EditorAssetCatalog::BuildState *
    EditorAssetCatalog::AcceptCookSessionLocked(const Uuid &uuid, const std::string &bundle, uint64_t sessionId)
    {
        if (sessionId != 0) {
            if (const auto floorIt = minValidSessionId.find(uuid); floorIt != minValidSessionId.end() && sessionId <= floorIt->second) {
                return nullptr;
            }
        }
        BuildState &state = cookStates[uuid][bundle];
        if (sessionId != 0) {
            if (state.sessionId > sessionId) {
                return nullptr;
            }
            state.sessionId = sessionId;
        } else if (state.sessionId != 0) {
            return nullptr;
        }
        return &state;
    }

    void EditorAssetCatalog::BeginCook(const Uuid &uuid, const std::vector<std::string> &targets, uint64_t sessionId)
    {
        bool changed = false;
        {
            std::lock_guard lock(stateMutex);
            for (const auto &target : targets) {
                if (auto *state = AcceptCookSessionLocked(uuid, target, sessionId); state != nullptr) {
                    state->state = AssetCookState::Cooking;
                    state->error.clear();
                    changed = true;
                }
            }
        }
        if (changed) {
            BumpRevision();
        }
        if (sessionId == 0) {
            TrackCook(uuid);
        }
    }

    EditorCookSettings EditorAssetCatalog::GetCookSettings(const Uuid &uuid, const std::string &target) const
    {
        EditorCookSettings out;
        auto              *db = sky::AssetDataBase::Get();
        if (db == nullptr) {
            return out;
        }
        auto source = db->FindAsset(uuid);
        if (!source || source->ext.empty()) {
            return out;
        }

        auto *builders = sky::AssetBuilderManager::Get();
        if (builders->GetBuilderSettingsType(source->ext) == nullptr) {
            return out;
        }
        const auto cookCfg  = builders->GetCookConfig();
        const auto override = cookCfg.GetTargetSettings(db->GetCookJson(uuid), target);

        out.object   = builders->MakeBuilderSettings(source->ext, target, override);
        out.baseline = builders->MakeBuilderBaselineSettings(source->ext, target);
        out.type     = sky::GetTypeNode(out.object);
        return out;
    }

    bool EditorAssetCatalog::ResolveEditableCookSettings(const Uuid &uuid, const std::string &target, Uuid &schema) const
    {
        auto *db     = sky::AssetDataBase::Get();
        auto  source = db != nullptr ? db->FindAsset(uuid) : sky::AssetSourcePtr{};
        if (!source || source->ext.empty()) {
            return false;
        }
        const auto mounts = db->GetMounts();
        const auto mount  = std::find_if(mounts.begin(), mounts.end(), [&source](const auto &entry) { return entry.id == source->mount; });
        if (mount == mounts.end() || !mount->writable) {
            return false;
        }
        const auto targets = ResolveTargets(*source);
        if (std::find(targets.begin(), targets.end(), target) == targets.end()) {
            return false;
        }
        const auto *type = sky::AssetBuilderManager::Get()->GetBuilderSettingsType(source->ext);
        if (type == nullptr) {
            return false;
        }
        schema = type->registeredId;
        return true;
    }

    UndoCommandPtr
    EditorAssetCatalog::MakeCookSettingsPropertyEditCommand(const Uuid &uuid, const std::string &target, const std::string &property, Any value)
    {
        auto settings = GetCookSettings(uuid, target);
        if (!settings.IsValid() || !value || value.Info() == nullptr) {
            return nullptr;
        }
        const auto member = settings.type->members.find(property);
        if (member == settings.type->members.end() || member->second.info == nullptr ||
            !(member->second.info->registeredId == value.Info()->registeredId)) {
            return nullptr;
        }
        PropertyDescriptor descriptor(settings.object.Data(), &member->second, property, "");
        if (!descriptor.SetValue(value)) {
            return nullptr;
        }
        return MakeCookSettingsEditCommand(uuid, target, settings.object);
    }

    UndoCommandPtr EditorAssetCatalog::MakeCookSettingsEditCommand(const Uuid &uuid, const std::string &target, const Any &edited)
    {
        Uuid schema;
        if (!edited || edited.Info() == nullptr || !ResolveEditableCookSettings(uuid, target, schema) || !(schema == edited.Info()->registeredId)) {
            return nullptr;
        }
        auto      *db         = sky::AssetDataBase::Get();
        const auto source     = db->FindAsset(uuid);
        const auto cookConfig = sky::AssetBuilderManager::Get()->GetCookConfig();
        auto       before     = cookConfig.GetTargetSettings(db->GetCookJson(uuid), target);
        auto       after      = sky::AssetBuilderManager::Get()->DiffBuilderSettings(source->ext, target, edited);
        if (before == after) {
            return nullptr;
        }
        return std::make_unique<AssetCookSettingsCommand>(*this, uuid, target, schema, std::move(before), std::move(after));
    }

    bool EditorAssetCatalog::ApplyCookSettings(const Uuid &uuid, const std::string &target, const Any &edited)
    {
        Uuid schema;
        if (!edited || edited.Info() == nullptr || !ResolveEditableCookSettings(uuid, target, schema) || !(schema == edited.Info()->registeredId)) {
            return false;
        }
        auto      *db       = sky::AssetDataBase::Get();
        const auto source   = db->FindAsset(uuid);
        const auto settings = sky::AssetBuilderManager::Get()->DiffBuilderSettings(source->ext, target, edited);
        return ApplyCookSettingsOverride(uuid, target, settings, schema);
    }

    bool EditorAssetCatalog::ApplyCookSettingsOverride(const Uuid                       &uuid,
                                                       const std::string                &target,
                                                       const sky::BuildSettingsOverride &override,
                                                       const Uuid                       &expectedSchema)
    {
        Uuid currentSchema;
        if (!ResolveEditableCookSettings(uuid, target, currentSchema) || !(currentSchema == expectedSchema)) {
            return false; // missing/read-only asset, removed target, or replaced schema: stale commands are inert
        }
        auto *db = sky::AssetDataBase::Get();

        rapidjson::Document cook;
        ParseCook(db->GetCookJson(uuid), cook);
        auto &allocator = cook.GetAllocator();

        if (!cook.HasMember("settings") || !cook["settings"].IsObject()) {
            cook.RemoveMember("settings");
            cook.AddMember("settings", rapidjson::Value(rapidjson::kObjectType), allocator);
        }
        rapidjson::Value &settings = cook["settings"];
        const std::string targetLower = sky::ToLowerAscii(target);
        for (auto it = settings.MemberBegin(); it != settings.MemberEnd();) {
            if (sky::ToLowerAscii(std::string_view(it->name.GetString(), it->name.GetStringLength())) == targetLower) {
                it = settings.EraseMember(it);
            } else {
                ++it;
            }
        }

        if (!override.empty()) {
            rapidjson::Value targetObj(rapidjson::kObjectType);
            for (const auto &[key, value] : override) {
                targetObj.AddMember(rapidjson::StringRef(key.c_str()), rapidjson::Value(value.c_str(), allocator), allocator);
            }
            settings.AddMember(rapidjson::StringRef(target.c_str()), targetObj, allocator);
        }
        if (settings.MemberCount() == 0) {
            cook.RemoveMember("settings");
        }

        if (!db->SetCookJson(uuid, cook.MemberCount() == 0 ? std::string{} : SerializeJson(cook))) {
            return false;
        }
        BumpRevision();
        NotifyObservers();
        return true;
    }

    void EditorAssetCatalog::TrackCook(const Uuid &uuid)
    {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (std::find(trackedCooks.begin(), trackedCooks.end(), uuid) != trackedCooks.end()) {
                return;
            }
            trackedCooks.push_back(uuid);
        }
        sky::AssetEvent::Connect(uuid, listener.get());
    }

    void EditorAssetCatalog::RebuildGraph() const
    {
        sky::AssetDependencyGraph graph;
        if (auto *db = sky::AssetDataBase::Get(); db != nullptr) {
            db->BuildDependencyGraph(graph);
        }
        if (auto *assets = sky::AssetManager::Get(); assets != nullptr) {
            assets->BuildDependencyGraph(graph);
        }

        std::unordered_map<Uuid, std::vector<Uuid>> reverse;
        graph.ForEach([&](const Uuid &id, const std::vector<Uuid> &deps) {
            for (const auto &dep : deps) {
                reverse[dep].push_back(id);
            }
        });
        for (auto &[dep, list] : reverse) {
            std::sort(list.begin(), list.end());
            list.erase(std::unique(list.begin(), list.end()), list.end());
        }

        std::lock_guard lock(stateMutex);
        dependents = std::move(reverse);
        graphBuilt.store(true, std::memory_order_release);
    }

    void EditorAssetCatalog::Refresh()
    {
        RebuildGraph();
        BumpRevision();
        NotifyObservers();
    }

    bool EditorAssetCatalog::RefreshFromDisk(std::string *error)
    {
        bool        ok = true;
        std::string combinedError;

        if (auto *db = sky::AssetDataBase::Get(); db != nullptr) {
            const auto report = db->RebuildCacheFromScan();
            if (!report.Succeeded()) {
                ok = false;
                if (!report.errors.empty()) {
                    combinedError = "Asset scan failed at " + report.errors.front().path.GetStr() + ": " + report.errors.front().code.message();
                } else {
                    combinedError = "Asset scan failed";
                }
            }
        }
        if (auto *builders = sky::AssetBuilderManager::Get(); builders != nullptr) {
            std::string cfgErr;
            if (!builders->ReloadCookConfig(&cfgErr)) {
                ok = false;
                if (!combinedError.empty()) {
                    combinedError += "; ";
                }
                combinedError += cfgErr.empty() ? "Failed to reload cook_targets.jsonc" : cfgErr;
            }
        }
        if (auto *assets = sky::AssetManager::Get(); assets != nullptr) {
            assets->RefreshProductIndex();
        }
        {
            std::lock_guard lock(stateMutex);
            for (auto it = cookStates.begin(); it != cookStates.end();) {
                for (auto tIt = it->second.begin(); tIt != it->second.end();) {
                    if (tIt->second.state != AssetCookState::Cooking) {
                        if (tIt->second.sessionId != 0) {
                            auto &floor = minValidSessionId[it->first];
                            if (tIt->second.sessionId > floor) {
                                floor = tIt->second.sessionId;
                            }
                        }
                        tIt = it->second.erase(tIt);
                    } else {
                        ++tIt;
                    }
                }
                if (it->second.empty()) {
                    it = cookStates.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (error != nullptr) {
            *error = std::move(combinedError);
        }
        Refresh();
        return ok;
    }

    void EditorAssetCatalog::FlushRefresh()
    {
        if (!refreshPending.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        Refresh();
    }

    uint32_t EditorAssetCatalog::AddObserver(Observer observer)
    {
        std::lock_guard lock(observerMutex);
        const uint32_t  id = nextObserverId++;
        observers.emplace(id, std::move(observer));
        return id;
    }

    void EditorAssetCatalog::RemoveObserver(uint32_t id)
    {
        std::lock_guard lock(observerMutex);
        observers.erase(id);
    }

    void EditorAssetCatalog::NotifyObservers()
    {
        std::vector<Observer> snapshot;
        {
            std::lock_guard lock(observerMutex);
            snapshot.reserve(observers.size());
            for (auto &[id, observer] : observers) {
                snapshot.push_back(observer);
            }
        }
        for (auto &observer : snapshot) {
            if (observer) {
                observer();
            }
        }
    }

    void EditorAssetCatalog::OnBuildFinished(const Uuid &uuid, const std::string &bundle, bool success, const std::string &error, uint64_t sessionId)
    {
        {
            std::lock_guard lock(stateMutex);
            auto           *state = AcceptCookSessionLocked(uuid, bundle, sessionId);
            if (state == nullptr) {
                return;
            }
            state->state = success ? AssetCookState::Ready : AssetCookState::Failed;
            state->error = error;
        }
        // Bumped here; views poll GetStateRevision() and re-read on the next paint. Observers are NOT
        // notified here (it would run per completion, and can run off the main thread). Instead mark a
        // pending refresh; the editor tick calls FlushRefresh() once per frame to rescan + notify.
        BumpRevision();
        refreshPending.store(true, std::memory_order_release);
    }

    void EditorAssetCatalog::ResetCookState(const Uuid &uuid)
    {
        const uint64_t floorSession = AllocateCookSessionId();
        {
            std::lock_guard lock(stateMutex);
            cookStates.erase(uuid);
            minValidSessionId[uuid] = floorSession;
        }
        BumpRevision();
    }

    class EditorAssetCatalogBinding : public sky::Singleton<EditorAssetCatalogBinding> {
    public:
        IEditorAssetCatalog *catalog = nullptr;
    };

    IEditorAssetCatalog *GetEditorAssetCatalog()
    {
        if (auto *catalog = EditorAssetCatalogBinding::Get()->catalog; catalog != nullptr) {
            return catalog;
        }
        return EditorAssetCatalog::Get();
    }

    void SetEditorAssetCatalog(IEditorAssetCatalog *catalog)
    {
        EditorAssetCatalogBinding::Get()->catalog = catalog;
    }

} // namespace sky::editor
