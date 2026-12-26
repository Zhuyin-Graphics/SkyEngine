//
// Created on 2026/09/21.
//

#include <builder/navigation/NaviMeshBuilder.h>

#include <navigation/INavigationSystem.h>
#include <navigation/NaviMeshAsset.h>
#include <navigation/NaviMeshGenerator.h>
#include <navigation/NaviMeshSource.h>
#include <navigation/NavigationComponentData.h>
#include <recast/RecastNaviMesh.h>
#include <recast/RecastNaviMeshGenerator.h>

#include <content/assets/WorldAsset.h>
#include <content/assets/WorldSource.h>
#include <content/scene/SceneLayer.h>
#include <content/scene/SceneStage.h>
#include <content/scene/SceneWorldCompiler.h>
#include <core/file/FileSystem.h>
#include <core/name/Name.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>

namespace sky::builder {

    namespace {
        std::string LowerExtension(const std::string &path)
        {
            std::string ext = std::filesystem::path(path).extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return ext;
        }

        bool LoadCookedWorldProduct(const std::string       &sceneRel,
                                    const AssetBuildRequest &request,
                                    WorldAssetData          &outData,
                                    std::string             &error)
        {
            auto *db      = AssetDataBase::Get();
            auto *manager = AssetManager::Get();

            Uuid           sceneUuid;
            AssetSourcePtr sceneInfo = db->FindAsset(FilePath(sceneRel));
            if (sceneInfo && sceneInfo->uuid) {
                sceneUuid = sceneInfo->uuid;
            } else {
                sceneUuid = manager->ResolveAssetPath(sceneRel, AssetLoadPolicy::ProductsOnly);
            }
            if (!sceneUuid) {
                error = "Referenced non-.world scene must be registered or cooked as a World asset";
                return false;
            }

            const ProductBundleKey bundleKey = request.target;
            AssetProductInspection inspection;
            ProductStatus          inspectStatus = manager->InspectProduct(sceneUuid, bundleKey, inspection);
            if (!inspectStatus && !bundleKey.empty()) {
                inspectStatus = manager->InspectProduct(sceneUuid, {}, inspection);
            }
            if (!inspectStatus) {
                error = "Referenced World scene product is unavailable: " + inspectStatus.Describe();
                return false;
            }
            if (inspection.type != AssetTraits<World>::ASSET_TYPE || !inspection.payload) {
                error = "Referenced scene asset is not a cooked World product";
                return false;
            }

            BinaryInputArchive bin(*inspection.payload);
            outData.Load(bin);
            if (!outData.IsLoadValid()) {
                error = "Failed to decode cooked World scene: " + outData.GetLoadError();
                return false;
            }
            return true;
        }

        // Purely data-driven offline geometry provider driven by NaviCookGeometryRegistry.
        class HeadlessCookGeometryProvider final : public ai::INaviGeometryProvider {
        public:
            HeadlessCookGeometryProvider(std::vector<std::pair<Transform, std::vector<WorldCookComponent>>> inActors,
                                         ProductBundleKey                                                   inBundle)
                : actors(std::move(inActors)), bundle(std::move(inBundle))
            {
            }

            bool Collect(const AABB &bounds, ai::INaviGeometrySink &sink) override
            {
                auto &registry = ai::NaviCookGeometryRegistry::Get();
                for (const auto &[worldXf, components] : actors) {
                    for (const auto &comp : components) {
                        std::string error;
                        if (!registry.Collect(comp.componentType, comp.persistentData, worldXf, bounds, bundle, sink, error)) {
                            lastError = std::move(error);
                            return false;
                        }
                    }
                }
                return true;
            }

            const std::string &GetLastError() const
            {
                return lastError;
            }

        private:
            std::vector<std::pair<Transform, std::vector<WorldCookComponent>>> actors;
            ProductBundleKey                                                   bundle;
            std::string                                                        lastError;
        };

        class HeadlessCookNavigationSystem final : public ai::INavigationSystem {
        public:
            HeadlessCookNavigationSystem(CounterPtr<ai::NaviMesh>                      inMesh,
                                         std::vector<ai::NaviModifierVolume>           inModifiers,
                                         std::vector<ai::NaviOffMeshLink>              inLinks,
                                         std::unique_ptr<HeadlessCookGeometryProvider> inProvider)
                : mesh(std::move(inMesh)), modifiers(std::move(inModifiers)), links(std::move(inLinks)), provider(std::move(inProvider))
            {
                if (provider) {
                    providers.push_back(provider.get());
                }
            }

            const CounterPtr<ai::NaviMesh> &GetNaviMesh() const override { return mesh; }
            void                            OnNavMeshChanged() override {}
            bool                            SetupStreaming(const ai::NaviMeshData &) override { return false; }
            void                            SetStreamingEnabled(bool) override {}
            void                            SetStreamingFocus(const Vector3 &) override {}
            bool                            SetStreamingRadii(float, float) override { return false; }
            void                            SetLoadBudget(uint32_t) override {}
            uint32_t                        GetLoadedTileCount() const override { return 0; }
            uint32_t                        GetPendingLoadCount() const override { return 0; }
            void                            AddGeometryProvider(ai::INaviGeometryProvider *p) override
            {
                if (p) {
                    providers.push_back(p);
                }
            }
            void RemoveGeometryProvider(ai::INaviGeometryProvider *p) override
            {
                std::erase(providers, p);
            }
            const std::vector<ai::INaviGeometryProvider *> &GetGeometryProviders() const override { return providers; }
            ai::NaviPathQueryTaskPtr RequestPath(const Vector3 &, const Vector3 &, const ai::NaviQueryFilterPtr &) override { return {}; }
            void                     CancelPath(const ai::NaviPathQueryTaskPtr &) override {}
            void                     SetQueryBudget(uint32_t) override {}
            uint32_t                 GetActiveQueryCount() const override { return 0; }
            std::vector<ai::NaviModifierVolume> GetModifierVolumes() const override { return modifiers; }
            std::vector<ai::NaviOffMeshLink>    GetOffMeshLinks() const override { return links; }
            const HeadlessCookGeometryProvider *GetHeadlessProvider() const { return provider.get(); }

        private:
            CounterPtr<ai::NaviMesh>                      mesh;
            std::vector<ai::NaviModifierVolume>           modifiers;
            std::vector<ai::NaviOffMeshLink>              links;
            std::unique_ptr<HeadlessCookGeometryProvider> provider;
            std::vector<ai::INaviGeometryProvider *>      providers;
        };

        bool BuildHeadlessNavigationWorld(const WorldAssetData   &cookedData,
                                          const ProductBundleKey &bundleKey,
                                          WorldPtr               &outWorld,
                                          std::string            &error)
        {
            WorldCookInput decoded;
            if (!DecodeWorldData(cookedData, decoded, error)) {
                return false;
            }

            const Uuid transformTypeId = MakeComponentTypeId("TransformComponent");
            const Uuid modifierTypeId  = MakeComponentTypeId(ai::kNavModifierVolumeComponentName);
            const Uuid offMeshTypeId   = MakeComponentTypeId(ai::kNavOffMeshLinkComponentName);

            std::unordered_map<Uuid, TransformData> actorTransforms;
            auto                                    collectTransforms = [&](const std::vector<WorldCookActor> &actorList) {
                for (const auto &actor : actorList) {
                    for (const auto &comp : actor.components) {
                        if (comp.componentType == transformTypeId) {
                            if (const auto *td = comp.persistentData.GetAsConst<TransformData>()) {
                                actorTransforms.emplace(actor.uuid, *td);
                            }
                        }
                    }
                }
            };
            collectTransforms(decoded.actors);
            for (const auto &cell : decoded.cells) {
                collectTransforms(cell.actors);
            }

            std::unordered_map<Uuid, Transform> resolvedWorld;
            auto                                resolveTransform = [&](const Uuid &actorId) -> Transform {
                auto cached = resolvedWorld.find(actorId);
                if (cached != resolvedWorld.end()) {
                    return cached->second;
                }
                std::vector<Uuid>        chain;
                std::unordered_set<Uuid> visited;
                Uuid                     current = actorId;
                while (current && visited.insert(current).second) {
                    const auto it = actorTransforms.find(current);
                    if (it == actorTransforms.end()) {
                        break;
                    }
                    chain.push_back(current);
                    current = it->second.parent;
                }
                Transform acc = Transform::GetIdentity();
                for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                    const auto &td = actorTransforms[*it];
                    acc            = acc * td.local;
                    resolvedWorld.emplace(*it, acc);
                }
                const auto finalIt = resolvedWorld.find(actorId);
                return finalIt != resolvedWorld.end() ? finalIt->second : Transform::GetIdentity();
            };

            std::vector<ai::NaviModifierVolume>                                modifiers;
            std::vector<ai::NaviOffMeshLink>                                   links;
            std::vector<std::pair<Transform, std::vector<WorldCookComponent>>> cookActors;
            size_t                                                             totalActors = decoded.actors.size();
            for (const auto &cell : decoded.cells) {
                totalActors += cell.actors.size();
            }
            cookActors.reserve(totalActors);

            auto consumeActors = [&](std::vector<WorldCookActor> &actorList) {
                for (auto &actor : actorList) {
                    const Transform worldXf = resolveTransform(actor.uuid);
                    for (const auto &comp : actor.components) {
                        if (comp.componentType == modifierTypeId) {
                            if (const auto *mod = comp.persistentData.GetAsConst<ai::NavModifierVolumeData>(); mod && mod->enabled) {
                                const AABB             local(-mod->halfExtents, mod->halfExtents);
                                ai::NaviModifierVolume vol;
                                vol.bounds = AABB::Transform(local, worldXf.ToMatrix());
                                vol.area   = mod->area;
                                modifiers.push_back(vol);
                            }
                        } else if (comp.componentType == offMeshTypeId) {
                            if (const auto *linkData = comp.persistentData.GetAsConst<ai::NavOffMeshLinkData>();
                                linkData && linkData->enabled) {
                                ai::NaviOffMeshLink link;
                                link.start         = worldXf.Translate(linkData->startOffset);
                                link.end           = worldXf.Translate(linkData->endOffset);
                                link.radius        = linkData->radius;
                                link.bidirectional = linkData->bidirectional;
                                link.area          = linkData->area;
                                link.flags         = ai::DefaultPolyFlagsForArea(linkData->area);
                                links.push_back(link);
                            }
                        }
                    }
                    cookActors.emplace_back(worldXf, std::move(actor.components));
                }
            };
            consumeActors(decoded.actors);
            for (auto &cell : decoded.cells) {
                consumeActors(cell.actors);
            }

            outWorld                      = World::CreateWorld();
            CounterPtr<ai::NaviMesh> mesh = new ai::RecastNaviMesh();
            auto provider                 = std::make_unique<HeadlessCookGeometryProvider>(std::move(cookActors), bundleKey);
            auto navSys =
                std::make_unique<HeadlessCookNavigationSystem>(std::move(mesh), std::move(modifiers), std::move(links), std::move(provider));
            outWorld->AddSubSystem(Name(ai::INavigationSystem::NAME.data()), navSys.release());
            return true;
        }

        bool ResolveScenePathInWorkspace(const FilePath &workspaceRoot, const std::string &sceneRel, FilePath &outPath, std::string &error)
        {
            if (sceneRel.empty()) {
                error = "Navigation source requires a non-empty scene path";
                return false;
            }
            const std::filesystem::path rel(sceneRel);
            if (rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) {
                error = "Navigation scene path must be workspace-relative";
                return false;
            }
            std::error_code ec;
            const auto      base = std::filesystem::weakly_canonical(std::filesystem::path(workspaceRoot.GetStr()), ec);
            if (ec) {
                error = "Failed to canonicalize workspace root";
                return false;
            }
            const auto candidate = std::filesystem::weakly_canonical(base / rel, ec);
            if (ec) {
                error = "Failed to canonicalize navigation scene path";
                return false;
            }
            const auto relativeBack = std::filesystem::relative(candidate, base, ec);
            if (ec || relativeBack.empty() || relativeBack.is_absolute() || *relativeBack.begin() == "..") {
                error = "Navigation scene path escapes the workspace root";
                return false;
            }
            outPath = FilePath(candidate.string());
            return true;
        }

        void CollectUpstreamProductsFromWorld(const WorldAssetData &cookedData, const Uuid &selfUuid, std::vector<Uuid> &outProducts)
        {
            WorldCookInput decoded;
            std::string    decodeErr;
            if (!DecodeWorldData(cookedData, decoded, decodeErr)) {
                return;
            }
            auto                    &geoRegistry = ai::NaviCookGeometryRegistry::Get();
            std::unordered_set<Uuid> seen(outProducts.begin(), outProducts.end());
            auto                     collectFromActors = [&](const std::vector<WorldCookActor> &actors) {
                for (const auto &actor : actors) {
                    for (const auto &comp : actor.components) {
                        std::vector<Uuid> found;
                        geoRegistry.CollectCookInputs(comp.componentType, comp.persistentData, found);
                        for (const Uuid &id : found) {
                            if (id && id != selfUuid && seen.insert(id).second) {
                                outProducts.push_back(id);
                            }
                        }
                    }
                }
            };
            collectFromActors(decoded.actors);
            for (const auto &cell : decoded.cells) {
                collectFromActors(cell.actors);
            }
        }
    } // namespace

    std::string_view NaviMeshBuilder::QueryType(const std::string &) const
    {
        return AssetTraits<ai::NaviMesh>::ASSET_TYPE;
    }

    ProductStatus NaviMeshBuilder::GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const
    {
        if (!view.filesystem) {
            return {ProductError::InvalidData, "Navigation build input view has no filesystem"};
        }
        auto file = view.primaryFile ? view.primaryFile : view.filesystem->OpenFile(view.logicalPath);
        if (!file) {
            return {ProductError::NotFound, "Navigation source file cannot be opened"};
        }
        auto archive = file->ReadAsArchive();
        if (!archive || !archive->IsOpen()) {
            return {ProductError::IOError, "Navigation source archive cannot be opened"};
        }
        ai::NaviMeshSourceData source;
        JsonInputArchive       json(*archive);
        json.LoadValueObject(source);
        if (!json.GetError().empty() || source.scene.empty()) {
            return {ProductError::InvalidData, json.GetError().empty() ? "Navigation source requires a scene path" : json.GetError()};
        }
        FilePath    scenePath;
        std::string error;
        if (!ResolveScenePathInWorkspace(view.filesystem->GetPath(), source.scene, scenePath, error)) {
            return {ProductError::InvalidData, std::move(error)};
        }
        std::string normalizedScene;
        if (!NormalizeLogicalPath(source.scene, normalizedScene)) {
            return {ProductError::InvalidData, "Invalid navigation scene path"};
        }
        if (LowerExtension(normalizedScene) == ".world") {
            out.auxiliaryFiles.emplace_back(normalizedScene);
            const FilePath sceneRel(normalizedScene);
            if (scene::PeekWorldFileKind(view.filesystem, sceneRel) == scene::WorldFileKind::LAYERED_ASSEMBLY) {
                std::vector<FilePath> auxPaths;
                if (const auto status = scene::CollectLayeredWorldAuxiliaryPaths(view.filesystem, sceneRel, auxPaths); !status) {
                    return status;
                }
                out.auxiliaryFiles.insert(out.auxiliaryFiles.end(), auxPaths.begin(), auxPaths.end());
            }
            WorldAssetData compiled;
            std::string    compileErr;
            if (scene::CompileWorldSource(view.filesystem, sceneRel, scenePath.GetStr(), compiled, compileErr)) {
                CollectUpstreamProductsFromWorld(compiled, view.uuid, out.upstreamProducts);
            }
        } else {
            AssetDataBase *db = view.database ? view.database : AssetDataBase::Get();
            if (db) {
                if (const auto sceneInfo = db->FindAsset(FilePath(normalizedScene)); sceneInfo && sceneInfo->uuid && sceneInfo->uuid != view.uuid) {
                    out.upstreamProducts.push_back(sceneInfo->uuid);
                }
            }
        }
        return {};
    }

    void NaviMeshBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();
        if (!request.assetInfo || !request.file) {
            result.error = "Navigation cook requires an identified source file";
            return;
        }
        ai::NaviMeshSourceData source;
        {
            auto archive = request.file->ReadAsArchive();
            if (!archive || !archive->IsOpen()) {
                result.error = "Failed to open navigation source file";
                return;
            }
            JsonInputArchive json(*archive);
            json.LoadValueObject(source);
            if (!json.GetError().empty()) {
                result.error = json.GetError();
                return;
            }
        }

        if (source.exportMode >= static_cast<uint32_t>(ai::NaviMeshExportMode::END)) {
            result.error = "Invalid navigation exportMode";
            return;
        }
        if (source.maxTiles == 0 || source.maxTiles > (1U << 20)) {
            result.error = "Invalid navigation maxTiles";
            return;
        }

        const auto workspaceFs = AssetDataBase::Get()->GetWorkSpaceFs();
        if (!workspaceFs) {
            result.error = "Workspace filesystem is unavailable";
            return;
        }

        FilePath scenePath;
        if (!ResolveScenePathInWorkspace(workspaceFs->GetPath(), source.scene, scenePath, result.error)) {
            return;
        }
        std::string normalizedScene;
        if (!NormalizeLogicalPath(source.scene, normalizedScene)) {
            result.error = "Invalid navigation source scene path";
            return;
        }

        WorldAssetData    cookedData;
        const std::string sceneExt = LowerExtension(normalizedScene);
        if (sceneExt == ".world") {
            if (!scene::CompileWorldSource(workspaceFs, FilePath(normalizedScene), scenePath.GetStr(), cookedData, result.error)) {
                return;
            }
        } else {
            if (!LoadCookedWorldProduct(normalizedScene, request, cookedData, result.error)) {
                return;
            }
        }

        const ProductBundleKey bundleKey = request.target;
        WorldPtr               world;
        if (!BuildHeadlessNavigationWorld(cookedData, bundleKey, world, result.error)) {
            return;
        }

        auto *navSys = static_cast<HeadlessCookNavigationSystem *>(world->GetSubSystem(Name(ai::INavigationSystem::NAME.data())));
        if (navSys == nullptr || navSys->GetNaviMesh() == nullptr) {
            result.error = "Headless navigation world subsystem is unavailable";
            return;
        }
        auto navMesh = navSys->GetNaviMesh();

        ai::NaviAgentConfig agent;
        agent.height   = source.agentHeight;
        agent.radius   = source.agentRadius;
        agent.maxSlope = source.agentMaxSlope;
        agent.maxClimb = source.agentMaxClimb;

        ai::NaviMeshResolution resolution;
        resolution.cellSize   = source.cellSize;
        resolution.cellHeight = source.cellHeight;
        resolution.tileSize   = source.tileSize;

        AABB bounds;
        bounds.min = Vector3(source.boundsMinX, source.boundsMinY, source.boundsMinZ);
        bounds.max = Vector3(source.boundsMaxX, source.boundsMaxY, source.boundsMaxZ);

        navMesh->SetAgentConfig(agent);
        navMesh->SetResolution(resolution);
        navMesh->SetBounds(bounds);
        navMesh->SetMaxSimplificationError(source.maxSimplificationError);
        navMesh->SetMaxTiles(source.maxTiles);

        CounterPtr<ai::NaviMeshGenerator> generator = new ai::RecastNaviMeshGenerator();
        generator->SetExportMode(static_cast<ai::NaviMeshExportMode>(source.exportMode));
        generator->Setup(world);
        generator->StartAsync();
        generator->Wait();
        if (!generator->HasSucceeded()) {
            const auto *provider = navSys->GetHeadlessProvider();
            result.error         = (provider && !provider->GetLastError().empty()) ? provider->GetLastError() : std::string(generator->GetError());
            return;
        }

        ai::NaviMeshData data;
        generator->CollectTiles(data);

        std::vector<uint8_t> bulk;
        if (!ai::PackNaviMeshBulk(data, bulk)) {
            result.error = "Failed to pack navigation mesh bulk payloads";
            return;
        }

        const auto asset = CreateProduct<ai::NaviMesh>(request, result);
        if (!asset) {
            return;
        }
        asset->Data() = std::move(data);
        if (!bulk.empty()) {
            asset->AddBulk(bulk.data(), bulk.size());
        }
        FinishProduct(asset, request, result);
    }

} // namespace sky::builder
