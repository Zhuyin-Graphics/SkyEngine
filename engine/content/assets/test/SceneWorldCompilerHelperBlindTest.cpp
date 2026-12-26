//
// Created on 2026/12/24.
//

#include <content/scene/SceneWorldCompiler.h>

#include <content/assets/WorldAsset.h>
#include <content/assets/WorldSource.h>
#include <content/scene/SceneLayer.h>
#include <content/scene/SceneStage.h>
#include <content/scene/SceneTypes.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

    namespace scene = sky::scene;

    class ScopedTempDir {
    public:
        explicit ScopedTempDir(std::string_view prefix)
        {
            const std::string suffix = sky::Uuid::Create().ToString();
            dirPath                  = std::filesystem::temp_directory_path() / (std::string(prefix) + "_" + suffix);
            std::error_code ec;
            std::filesystem::create_directories(dirPath, ec);
            const auto canonical = std::filesystem::weakly_canonical(dirPath, ec);
            if (!ec && !canonical.empty()) {
                dirPath = canonical;
            }
        }

        ~ScopedTempDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(dirPath, ec);
        }

        ScopedTempDir(const ScopedTempDir &)            = delete;
        ScopedTempDir &operator=(const ScopedTempDir &) = delete;

        const std::filesystem::path &Path() const
        {
            return dirPath;
        }

    private:
        std::filesystem::path dirPath;
    };

    bool WriteTextFile(const std::filesystem::path &fullPath, std::string_view text)
    {
        std::error_code ec;
        std::filesystem::create_directories(fullPath.parent_path(), ec);
        if (ec) {
            return false;
        }
        std::ofstream stream(fullPath, std::ios::binary | std::ios::trunc);
        if (!stream.is_open()) {
            return false;
        }
        stream.write(text.data(), static_cast<std::streamsize>(text.size()));
        return stream.good();
    }

    std::string MakeFlatWorldJson(std::string_view actorAName, std::string_view actorBName)
    {
        sky::WorldPtr world(sky::World::CreateWorld());
        const bool    hasTransform = static_cast<bool>(sky::TypeInfo<sky::TransformComponent>::RegisteredId());
        const auto   *actorA       = world->CreateActor(std::string(actorAName), hasTransform);
        const auto   *actorB       = world->CreateActor(std::string(actorBName), hasTransform);
        EXPECT_NE(actorA, nullptr);
        EXPECT_NE(actorB, nullptr);

        sky::OMemoryArchive memOut;
        {
            sky::JsonOutputArchive jsonOut(memOut);
            sky::SaveWorldJson(*world, jsonOut);
        }
        memOut.Flush();
        return std::string(memOut.Data(), memOut.Size());
    }

    sky::WorldAssetData MakeSentinelWorldAssetData()
    {
        sky::WorldAssetData data;
        sky::WorldActorAsset sentinelActor;
        sentinelActor.uuid = sky::Uuid::CreateFromString("B2000001-0000-4000-8000-000000000001");
        sentinelActor.name = "SentinelActor";
        data.actors.push_back(std::move(sentinelActor));
        return data;
    }

    void ExpectSentinelWorldAssetUnchanged(const sky::WorldAssetData &data)
    {
        ASSERT_EQ(data.actors.size(), 1u);
        EXPECT_EQ(data.actors[0].uuid, sky::Uuid::CreateFromString("B2000001-0000-4000-8000-000000000001"));
        EXPECT_EQ(data.actors[0].name, "SentinelActor");
        EXPECT_TRUE(data.cells.empty());
        EXPECT_TRUE(data.subSystems.empty());
        EXPECT_TRUE(data.roots.empty());
    }

    bool HasActorNamed(const sky::WorldAssetData &cooked, std::string_view name)
    {
        for (const auto &actor : cooked.actors) {
            if (actor.name == name) {
                return true;
            }
        }
        return false;
    }

} // namespace

TEST(SceneWorldCompilerHelperBlindTest, PeekWorldFileKindClassifiesAllKindsAndEdgeCases)
{
    ScopedTempDir tempDir("sky_scene_peek_blind");
    const auto    fs = sky::NativeFileSystem::Create(sky::FilePath(tempDir.Path()));
    ASSERT_NE(fs, nullptr);

    // Null filesystem and missing files resolve to UNKNOWN safely.
    EXPECT_EQ(scene::PeekWorldFileKind(sky::FileSystemPtr{}, sky::FilePath("scenes/any.world")), scene::WorldFileKind::UNKNOWN);
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/missing.world")), scene::WorldFileKind::UNKNOWN);

    // Flat JSON .world resolves to UNKNOWN (non-layered primary world).
    const std::string flatJson = MakeFlatWorldJson("FlatOne", "FlatTwo");
    ASSERT_TRUE(WriteTextFile(tempDir.Path() / "scenes/flat.world", flatJson));
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/flat.world")), scene::WorldFileKind::UNKNOWN);

    // Layered assembly root + generated base.layer.world.
    const auto                       assemblyAbs = (tempDir.Path() / "scenes/layered.world").string();
    std::unique_ptr<scene::SceneStage> stage;
    const auto                         createStatus = scene::SceneStage::Create(assemblyAbs, stage, true);
    ASSERT_TRUE(static_cast<bool>(createStatus)) << createStatus.message;
    ASSERT_TRUE(static_cast<bool>(stage->Save()));
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/layered.world")), scene::WorldFileKind::LAYERED_ASSEMBLY);
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/layers/layered/base.layer.world")),
              scene::WorldFileKind::LAYERED_SUBLAYER);

    // Prefab layer file.
    const auto                       prefabAbs = (tempDir.Path() / "scenes/prefabs/crate.prefab.world").string();
    std::unique_ptr<scene::SceneStage> prefabStage;
    ASSERT_TRUE(static_cast<bool>(scene::SceneStage::CreatePrefab(prefabAbs, "Crate", prefabStage)));
    ASSERT_TRUE(static_cast<bool>(prefabStage->Save()));
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/prefabs/crate.prefab.world")),
              scene::WorldFileKind::LAYERED_PREFAB);

    // Auxiliary sublayers: .layer.world, .payload.world, payloads/*, and cells/*.
    const auto sublayerData = scene::MakeEmptySubLayer();
    ASSERT_TRUE(static_cast<bool>(
        scene::SaveSceneLayerFileAtomic((tempDir.Path() / "scenes/extra.layer.world").string(), sublayerData)));
    ASSERT_TRUE(static_cast<bool>(
        scene::SaveSceneLayerFileAtomic((tempDir.Path() / "scenes/region.payload.world").string(), sublayerData)));
    ASSERT_TRUE(static_cast<bool>(
        scene::SaveSceneLayerFileAtomic((tempDir.Path() / "scenes/payloads/props.world").string(), sublayerData)));
    ASSERT_TRUE(static_cast<bool>(
        scene::SaveSceneLayerFileAtomic((tempDir.Path() / "scenes/cells/cell_0_0.world").string(), sublayerData)));

    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/extra.layer.world")), scene::WorldFileKind::LAYERED_SUBLAYER);
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/region.payload.world")), scene::WorldFileKind::LAYERED_PREFAB);
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/payloads/props.world")), scene::WorldFileKind::LAYERED_SUBLAYER);
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/cells/cell_0_0.world")), scene::WorldFileKind::LAYERED_SUBLAYER);

    // Auxiliary path conventions still classify as auxiliary even with flat JSON contents.
    ASSERT_TRUE(WriteTextFile(tempDir.Path() / "scenes/cells/flat_cell.world", flatJson));
    ASSERT_TRUE(WriteTextFile(tempDir.Path() / "scenes/payloads/flat_payload.world", flatJson));
    ASSERT_TRUE(WriteTextFile(tempDir.Path() / "scenes/flat_inline.payload.world", flatJson));

    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/cells/flat_cell.world")),
              scene::WorldFileKind::LAYERED_SUBLAYER);
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/payloads/flat_payload.world")),
              scene::WorldFileKind::LAYERED_SUBLAYER);
    EXPECT_EQ(scene::PeekWorldFileKind(fs, sky::FilePath("scenes/flat_inline.payload.world")),
              scene::WorldFileKind::LAYERED_PREFAB);
}

TEST(SceneWorldCompilerHelperBlindTest, CompileWorldSourceFlatAndLayeredSuccess)
{
    ScopedTempDir tempDir("sky_scene_compile_ok_blind");
    const auto    fs = sky::NativeFileSystem::Create(sky::FilePath(tempDir.Path()));
    ASSERT_NE(fs, nullptr);

    // Flat JSON world compiles with explicit hint and with empty hint.
    const std::string flatJson = MakeFlatWorldJson("FlatAlpha", "FlatBeta");
    const auto        flatAbs  = tempDir.Path() / "scenes/flat_demo.world";
    ASSERT_TRUE(WriteTextFile(flatAbs, flatJson));

    {
        sky::WorldAssetData cooked = MakeSentinelWorldAssetData();
        std::string         err    = "stale_error";
        ASSERT_TRUE(scene::CompileWorldSource(fs, sky::FilePath("scenes/flat_demo.world"), flatAbs.string(), cooked, err))
            << err;
        EXPECT_TRUE(HasActorNamed(cooked, "FlatAlpha"));
        EXPECT_TRUE(HasActorNamed(cooked, "FlatBeta"));
        std::string valErr;
        EXPECT_TRUE(cooked.Validate(valErr)) << valErr;
    }

    {
        sky::WorldAssetData cooked = MakeSentinelWorldAssetData();
        std::string         err;
        ASSERT_TRUE(scene::CompileWorldSource(fs, sky::FilePath("scenes/flat_demo.world"), {}, cooked, err)) << err;
        EXPECT_TRUE(HasActorNamed(cooked, "FlatAlpha"));
        EXPECT_TRUE(HasActorNamed(cooked, "FlatBeta"));
    }

    // Layered assembly with an additional sublayer compiles all composed actors.
    const auto                       layeredAbs = tempDir.Path() / "scenes/layered_demo.world";
    std::unique_ptr<scene::SceneStage> stage;
    const auto                         createStatus = scene::SceneStage::Create(layeredAbs.string(), stage, true);
    ASSERT_TRUE(static_cast<bool>(createStatus)) << createStatus.message;

    std::string heroPath;
    ASSERT_TRUE(static_cast<bool>(
        stage->CreatePrim("/World", "LayeredHero", "Actor", sky::Uuid::CreateWithSeed(301u), heroPath)));

    const auto addSubStatus = stage->AddSubLayer("layers/layered_demo/extra.layer.world", true);
    ASSERT_TRUE(static_cast<bool>(addSubStatus)) << addSubStatus.message;
    std::string extraLayerPath;
    for (const auto &layerPath : stage->GetLocalLayerPaths()) {
        if (layerPath.find("extra.layer.world") != std::string::npos) {
            extraLayerPath = layerPath;
            break;
        }
    }
    ASSERT_FALSE(extraLayerPath.empty());
    ASSERT_TRUE(static_cast<bool>(stage->SetEditTargetLayer(extraLayerPath)));

    std::string propPath;
    ASSERT_TRUE(static_cast<bool>(
        stage->CreatePrim("/World", "LayeredProp", "Actor", sky::Uuid::CreateWithSeed(302u), propPath)));
    ASSERT_TRUE(static_cast<bool>(stage->Save()));

    {
        sky::WorldAssetData cooked = MakeSentinelWorldAssetData();
        std::string         err;
        ASSERT_TRUE(
            scene::CompileWorldSource(fs, sky::FilePath("scenes/layered_demo.world"), layeredAbs.string(), cooked, err))
            << err;
        EXPECT_TRUE(HasActorNamed(cooked, "LayeredHero"));
        EXPECT_TRUE(HasActorNamed(cooked, "LayeredProp"));
        std::string valErr;
        EXPECT_TRUE(cooked.Validate(valErr)) << valErr;
    }

    {
        sky::WorldAssetData cooked = MakeSentinelWorldAssetData();
        std::string         err;
        ASSERT_TRUE(scene::CompileWorldSource(fs, sky::FilePath("scenes/layered_demo.world"), {}, cooked, err)) << err;
        EXPECT_TRUE(HasActorNamed(cooked, "LayeredHero"));
        EXPECT_TRUE(HasActorNamed(cooked, "LayeredProp"));
    }
}

TEST(SceneWorldCompilerHelperBlindTest, CompileWorldSourceRejectsAuxiliaryInvalidAndMissingFailClosed)
{
    ScopedTempDir tempDir("sky_scene_compile_err_blind");
    const auto    fs = sky::NativeFileSystem::Create(sky::FilePath(tempDir.Path()));
    ASSERT_NE(fs, nullptr);

    // Null filesystem and missing file preserve caller output.
    {
        sky::WorldAssetData cooked = MakeSentinelWorldAssetData();
        std::string         err;
        EXPECT_FALSE(scene::CompileWorldSource(sky::FileSystemPtr{}, sky::FilePath("scenes/any.world"), {}, cooked, err));
        EXPECT_FALSE(err.empty());
        ExpectSentinelWorldAssetUnchanged(cooked);

        err.clear();
        EXPECT_FALSE(scene::CompileWorldSource(fs, sky::FilePath("scenes/missing.world"), {}, cooked, err));
        EXPECT_FALSE(err.empty());
        ExpectSentinelWorldAssetUnchanged(cooked);
    }

    // Auxiliary paths (.layer.world, .prefab.world, .payload.world, payloads/, cells/) must fail closed.
    const auto sublayerData = scene::MakeEmptySubLayer();
    const auto prefabData   = scene::MakeEmptyPrefabLayer();
    const std::vector<std::pair<std::string, scene::SceneLayerData>> kAuxFiles = {
        {"scenes/layers/demo/base.layer.world", sublayerData},
        {"scenes/prefabs/tree.prefab.world", prefabData},
        {"scenes/chunk.payload.world", sublayerData},
        {"scenes/payloads/decor.world", sublayerData},
        {"scenes/cells/cell_0_0.world", sublayerData},
    };
    for (const auto &[relPath, layerData] : kAuxFiles) {
        const auto absPath = tempDir.Path() / relPath;
        ASSERT_TRUE(static_cast<bool>(scene::SaveSceneLayerFileAtomic(absPath.string(), layerData)));

        sky::WorldAssetData cooked = MakeSentinelWorldAssetData();
        std::string         err;
        EXPECT_FALSE(scene::CompileWorldSource(fs, sky::FilePath(relPath), absPath.string(), cooked, err)) << relPath;
        EXPECT_FALSE(err.empty()) << relPath;
        ExpectSentinelWorldAssetUnchanged(cooked);
    }

    // Corrupt JSON fails closed without clobbering outCooked.
    const auto brokenAbs = tempDir.Path() / "scenes/broken.world";
    ASSERT_TRUE(WriteTextFile(brokenAbs, "{ broken json"));
    {
        sky::WorldAssetData cooked = MakeSentinelWorldAssetData();
        std::string         err;
        EXPECT_FALSE(scene::CompileWorldSource(fs, sky::FilePath("scenes/broken.world"), brokenAbs.string(), cooked, err));
        EXPECT_FALSE(err.empty());
        ExpectSentinelWorldAssetUnchanged(cooked);
    }

    // Layered assembly referencing a missing sublayer fails closed without clobbering outCooked.
    const auto missingSubAssemblyAbs = tempDir.Path() / "scenes/missing_sub.world";
    const auto brokenAssembly        = scene::MakeAssemblyRootLayer("layers/missing_sub/does_not_exist.layer.world");
    ASSERT_TRUE(static_cast<bool>(scene::SaveSceneLayerFileAtomic(missingSubAssemblyAbs.string(), brokenAssembly)));
    {
        sky::WorldAssetData cooked = MakeSentinelWorldAssetData();
        std::string         err;
        EXPECT_FALSE(scene::CompileWorldSource(
            fs, sky::FilePath("scenes/missing_sub.world"), missingSubAssemblyAbs.string(), cooked, err));
        EXPECT_FALSE(err.empty());
        ExpectSentinelWorldAssetUnchanged(cooked);
    }
}

TEST(SceneWorldCompilerHelperBlindTest, CollectLayeredWorldAuxiliaryPathsNormalizedMountRelative)
{
    ScopedTempDir tempDir("sky_scene_aux_ok_blind");
    const auto    fs = sky::NativeFileSystem::Create(sky::FilePath(tempDir.Path()));
    ASSERT_NE(fs, nullptr);

    const auto assemblyAbs = tempDir.Path() / "scenes/demo.world";
    const auto prefabAbs   = tempDir.Path() / "scenes/prefabs/bench.prefab.world";
    const auto payloadAbs  = tempDir.Path() / "scenes/payloads/decor.payload.world";

    std::unique_ptr<scene::SceneStage> prefabStage;
    ASSERT_TRUE(static_cast<bool>(scene::SceneStage::CreatePrefab(prefabAbs.string(), "Bench", prefabStage)));
    ASSERT_TRUE(static_cast<bool>(prefabStage->Save()));

    std::unique_ptr<scene::SceneStage> payloadStage;
    ASSERT_TRUE(static_cast<bool>(scene::SceneStage::CreatePrefab(payloadAbs.string(), "Decor", payloadStage)));
    ASSERT_TRUE(static_cast<bool>(payloadStage->Save()));

    std::unique_ptr<scene::SceneStage> stage;
    ASSERT_TRUE(static_cast<bool>(scene::SceneStage::Create(assemblyAbs.string(), stage, true)));
    ASSERT_TRUE(static_cast<bool>(stage->AddSubLayer("layers/demo/extra.layer.world", true)));

    const auto        editLayerDir = std::filesystem::path(stage->GetEditTargetLayerPath()).parent_path();
    const std::string prefabRel    = std::filesystem::relative(prefabAbs, editLayerDir).generic_string();
    const std::string payloadRel   = std::filesystem::relative(payloadAbs, editLayerDir).generic_string();

    std::string benchInstPath;
    ASSERT_TRUE(static_cast<bool>(
        stage->CreatePrim("/World", "BenchInst", "Actor", sky::Uuid::CreateWithSeed(401u), benchInstPath)));
    ASSERT_TRUE(static_cast<bool>(stage->AddReference(benchInstPath, prefabRel)));

    std::string decorNodePath;
    ASSERT_TRUE(static_cast<bool>(
        stage->CreatePrim("/World", "DecorNode", "Actor", sky::Uuid::CreateWithSeed(402u), decorNodePath)));
    ASSERT_TRUE(static_cast<bool>(stage->AddPayload(decorNodePath, payloadRel)));
    ASSERT_TRUE(static_cast<bool>(stage->Save()));

    std::vector<sky::FilePath> auxPaths;
    const auto                 status =
        scene::CollectLayeredWorldAuxiliaryPaths(fs, sky::FilePath("scenes/demo.world"), auxPaths);
    ASSERT_TRUE(static_cast<bool>(status)) << status.message;

    std::set<std::string> found;
    for (const auto &aux : auxPaths) {
        std::string normalized;
        // FilePath::GetStr() uses native separators ('\\' on Windows); canonicalize before comparing logical paths.
        EXPECT_TRUE(sky::NormalizeLogicalPath(aux.GetStr(), normalized)) << aux.GetStr();
        EXPECT_FALSE(normalized.empty());
        EXPECT_EQ(normalized.find('\\'), std::string::npos);
        EXPECT_NE(normalized.front(), '/');
        EXPECT_EQ(normalized.find(".."), std::string::npos);
        EXPECT_EQ(normalized.find(':'), std::string::npos);
        EXPECT_NE(normalized, "scenes/demo.world");
        EXPECT_TRUE(found.insert(normalized).second) << "duplicate auxiliary path: " << normalized;
    }

    EXPECT_EQ(found.count("scenes/layers/demo/base.layer.world"), 1u);
    EXPECT_EQ(found.count("scenes/layers/demo/extra.layer.world"), 1u);
    EXPECT_EQ(found.count("scenes/prefabs/bench.prefab.world"), 1u);
    EXPECT_EQ(found.count("scenes/payloads/decor.payload.world"), 1u);
}

TEST(SceneWorldCompilerHelperBlindTest, CollectLayeredWorldAuxiliaryPathsRejectsEscapesAndInvalidInputs)
{
    ScopedTempDir outerDir("sky_scene_aux_escape_blind");
    const auto    mountRoot    = outerDir.Path() / "proj";
    const auto    siblingTrap  = outerDir.Path() / "proj_other";
    const auto    outsideRoot  = outerDir.Path() / "outside";

    const auto mountFs = sky::NativeFileSystem::Create(sky::FilePath(mountRoot));
    ASSERT_NE(mountFs, nullptr);

    const std::vector<sky::FilePath> kSentinel = {sky::FilePath("sentinel/keep.world")};

    // Null filesystem and missing file preserve outAuxPaths.
    {
        auto       out = kSentinel;
        const auto st  = scene::CollectLayeredWorldAuxiliaryPaths(sky::FileSystemPtr{}, sky::FilePath("scenes/a.world"), out);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(out, kSentinel);

        out            = kSentinel;
        const auto st2 = scene::CollectLayeredWorldAuxiliaryPaths(mountFs, sky::FilePath("scenes/missing.world"), out);
        EXPECT_FALSE(static_cast<bool>(st2));
        EXPECT_EQ(out, kSentinel);
    }

    // Create valid sublayer & prefab files OUTSIDE the mount root, plus a sibling-prefix directory trap.
    const auto outsideLayer  = outsideRoot / "secret.layer.world";
    const auto siblingLayer  = siblingTrap / "evil.layer.world";
    const auto outsidePrefab = outsideRoot / "evil.prefab.world";
    ASSERT_TRUE(static_cast<bool>(scene::SaveSceneLayerFileAtomic(outsideLayer.string(), scene::MakeEmptySubLayer())));
    ASSERT_TRUE(static_cast<bool>(scene::SaveSceneLayerFileAtomic(siblingLayer.string(), scene::MakeEmptySubLayer())));

    std::unique_ptr<scene::SceneStage> outsidePrefabStage;
    ASSERT_TRUE(
        static_cast<bool>(scene::SceneStage::CreatePrefab(outsidePrefab.string(), "Outside", outsidePrefabStage)));
    ASSERT_TRUE(static_cast<bool>(outsidePrefabStage->Save()));

    // Case 1: sublayer escapes mount root via ../../outside/secret.layer.world.
    {
        const auto assemblyAbs = mountRoot / "scenes/escape_sublayer.world";
        const auto escapeLayer = scene::MakeAssemblyRootLayer("../../outside/secret.layer.world");
        ASSERT_TRUE(static_cast<bool>(scene::SaveSceneLayerFileAtomic(assemblyAbs.string(), escapeLayer)));

        auto       out = kSentinel;
        const auto st  = scene::CollectLayeredWorldAuxiliaryPaths(mountFs, sky::FilePath("scenes/escape_sublayer.world"), out);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(out, kSentinel);
    }

    // Case 2: sublayer escapes into sibling directory sharing the mount path string prefix (proj vs proj_other).
    {
        const auto assemblyAbs  = mountRoot / "scenes/escape_sibling.world";
        const auto siblingEntry = scene::MakeAssemblyRootLayer("../../proj_other/evil.layer.world");
        ASSERT_TRUE(static_cast<bool>(scene::SaveSceneLayerFileAtomic(assemblyAbs.string(), siblingEntry)));

        auto       out = kSentinel;
        const auto st  = scene::CollectLayeredWorldAuxiliaryPaths(mountFs, sky::FilePath("scenes/escape_sibling.world"), out);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(out, kSentinel);
    }

    // Case 3: referenced prefab escapes mount root.
    {
        const auto                         assemblyAbs = mountRoot / "scenes/escape_prefab.world";
        std::unique_ptr<scene::SceneStage> stage;
        ASSERT_TRUE(static_cast<bool>(scene::SceneStage::Create(assemblyAbs.string(), stage, true)));

        const auto        editDir = std::filesystem::path(stage->GetEditTargetLayerPath()).parent_path();
        const std::string relBad  = std::filesystem::relative(outsidePrefab, editDir).generic_string();
        std::string       instPath;
        ASSERT_TRUE(static_cast<bool>(
            stage->CreatePrim("/World", "EscapedRef", "Actor", sky::Uuid::CreateWithSeed(403u), instPath)));
        ASSERT_TRUE(static_cast<bool>(stage->AddReference(instPath, relBad)));
        ASSERT_TRUE(static_cast<bool>(stage->Save()));

        auto       out = kSentinel;
        const auto st  = scene::CollectLayeredWorldAuxiliaryPaths(mountFs, sky::FilePath("scenes/escape_prefab.world"), out);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(out, kSentinel);
    }
}
