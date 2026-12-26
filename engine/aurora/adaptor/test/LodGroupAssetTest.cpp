//
// LodGroupAssetData round-trip and version-guard tests.
//

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/LodGroupAsset.h>
#include <aurora/adaptor/components/LodGroupComponent.h>

#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/world/World.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <limits>

using namespace sky;

namespace {

    void RoundTrip(const aurora::LodGroupAssetData &in, aurora::LodGroupAssetData &out)
    {
        OMemoryArchive     outArchive;
        BinaryOutputArchive writer(outArchive);
        in.Save(writer);

        IMemoryArchive    inArchive(outArchive.Data(), outArchive.Size());
        BinaryInputArchive reader(inArchive);
        out.Load(reader);
    }

    aurora::LodGroupAssetData MakeData()
    {
        aurora::LodGroupAssetData data;
        data.levels.push_back(aurora::LodGroupLevelData{1.0f, Uuid::CreateWithSeed(1)});
        data.levels.push_back(aurora::LodGroupLevelData{0.5f, Uuid::CreateWithSeed(2)});
        data.levels.push_back(aurora::LodGroupLevelData{0.25f, Uuid::CreateWithSeed(3)});
        return data;
    }

} // namespace

TEST(LodGroupAssetTest, RoundTripLevelsAndVersion)
{
    const auto in = MakeData();

    aurora::LodGroupAssetData out;
    RoundTrip(in, out);

    EXPECT_EQ(out.version, aurora::LodGroupAssetData::CURRENT_VERSION);
    ASSERT_EQ(out.levels.size(), 3u);
    for (size_t i = 0; i < in.levels.size(); ++i) {
        EXPECT_FLOAT_EQ(out.levels[i].screenSize, in.levels[i].screenSize);
        EXPECT_EQ(out.levels[i].mesh, in.levels[i].mesh);
    }
}

TEST(LodGroupAssetTest, VersionMismatchRejected)
{
    aurora::LodGroupAssetData in = MakeData();
    in.version                   = aurora::LodGroupAssetData::CURRENT_VERSION + 1;

    aurora::LodGroupAssetData out;
    RoundTrip(in, out);

    // Load rejects a mismatched version and clears the payload.
    EXPECT_TRUE(out.levels.empty());
}

TEST(LodGroupAssetTest, RejectsOversizedCountAndNonFiniteScreenSizeWithoutClobbering)
{
    // Oversized level count rejected without clobbering existing data.
    {
        OMemoryArchive      outArchive;
        BinaryOutputArchive writer(outArchive);
        writer.SaveValue(aurora::LodGroupAssetData::CURRENT_VERSION);
        writer.SaveValue(uint32_t{100000});

        auto               existing = MakeData();
        IMemoryArchive     inArchive(outArchive.Data(), outArchive.Size());
        BinaryInputArchive reader(inArchive);
        existing.Load(reader);
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(existing.levels.size(), 3u);
    }

    // Non-finite screenSize rejected without clobbering existing data.
    {
        OMemoryArchive      outArchive;
        BinaryOutputArchive writer(outArchive);
        writer.SaveValue(aurora::LodGroupAssetData::CURRENT_VERSION);
        writer.SaveValue(uint32_t{1});
        writer.SaveValue(std::numeric_limits<float>::quiet_NaN());
        writer.SaveValue(Uuid::CreateWithSeed(9).ToString());

        auto               existing = MakeData();
        IMemoryArchive     inArchive(outArchive.Data(), outArchive.Size());
        BinaryInputArchive reader(inArchive);
        existing.Load(reader);
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(existing.levels.size(), 3u);
    }
}

TEST(LodGroupComponentTest, ProductsOnlyLifecycleAndErrorStates)
{
    struct TempBundleGuard {
        std::filesystem::path root;
        ~TempBundleGuard()
        {
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            if (!root.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
            }
        }
    } guard;

    std::error_code ec;
    guard.root = std::filesystem::temp_directory_path(ec) / ("sky-lodgroup-comp-" + Uuid::Create().ToString());
    ASSERT_FALSE(ec);
    NativeFileSystemPtr fs      = new NativeFileSystem(FilePath(guard.root));
    auto               *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    manager->AddAssetProductBundle(new AssetProductBundle(fs, "lodgroup-test"));

    const Uuid missingId     = Uuid::Create();
    const Uuid wrongTypeId   = Uuid::Create();
    const Uuid lodId         = Uuid::Create();
    const Uuid missingMeshId = Uuid::Create();

    {
        auto tex = std::static_pointer_cast<Asset<aurora::Texture>>(
            manager->CreateBuildAsset(wrongTypeId, Name(AssetTraits<aurora::Texture>::ASSET_TYPE.data())));
        ASSERT_NE(tex, nullptr);
        tex->Data().width    = 1;
        tex->Data().height   = 1;
        tex->Data().format   = aurora::PixelFormat::RGBA8_UNORM;
        tex->Data().dataSize = 4;
        tex->Data().slices   = {{0, 4, 0}};
        const std::vector<uint8_t> px{255, 255, 255, 255};
        tex->AddBulk(px.data(), px.size());
        ASSERT_TRUE(manager->SaveAsset(tex, "lodgroup-test"));
    }

    {
        auto lod = std::static_pointer_cast<Asset<aurora::LodGroup>>(
            manager->CreateBuildAsset(lodId, Name(AssetTraits<aurora::LodGroup>::ASSET_TYPE.data())));
        ASSERT_NE(lod, nullptr);
        lod->Data().levels.push_back({0.5f, missingMeshId});
        lod->AddDependencies(missingMeshId);
        ASSERT_TRUE(manager->SaveAsset(lod, "lodgroup-test"));
    }

    WorldPtr world = World::CreateWorld();
    auto    *comp  = world->CreateActor()->AddComponent<aurora::LodGroupComponent>();
    ASSERT_NE(comp, nullptr);
    EXPECT_EQ(comp->GetLoadPolicy(), AssetLoadPolicy::ProductsOnly);

    comp->SetLodGroupUuid(missingId);
    EXPECT_TRUE(comp->HasLodGroupFailed());
    EXPECT_EQ(comp->GetLodGroupLoadError(), AssetLoadError::MissingProduct);
    EXPECT_FALSE(comp->IsLodGroupLoaded());
    EXPECT_EQ(comp->GetLodGroupAsset(), nullptr);

    comp->SetLodGroupUuid(wrongTypeId);
    EXPECT_TRUE(comp->HasLodGroupFailed());
    EXPECT_EQ(comp->GetLodGroupLoadError(), AssetLoadError::TypeMismatch);
    EXPECT_EQ(comp->GetLodGroupAsset(), nullptr);

    // Valid LodGroup whose declared level mesh is absent must still load cleanly.
    comp->SetLodGroupUuid(lodId);
    ASSERT_NE(comp->GetLodGroupAsset(), nullptr);
    comp->GetLodGroupAsset()->BlockUntilLoaded();
    EXPECT_TRUE(comp->IsLodGroupLoaded());
    EXPECT_FALSE(comp->HasLodGroupFailed());
    EXPECT_EQ(comp->GetLodGroupLoadError(), AssetLoadError::None);
    ASSERT_EQ(comp->GetLodGroupAsset()->Data().levels.size(), 1u);
    EXPECT_EQ(comp->GetLodGroupAsset()->Data().levels[0].mesh, missingMeshId);

    // Deserialization and data edits trigger asset refresh without requiring SetLodGroupUuid().
    auto *deserialized = world->CreateActor()->AddComponent<aurora::LodGroupComponent>();
    ASSERT_NE(deserialized, nullptr);
    static_cast<aurora::LodGroupComponentData *>(deserialized->GetPersistentData())->lodGroup = TaggedAssetRef<"AuroraLodGroup">(lodId);
    deserialized->OnSerialized();
    ASSERT_NE(deserialized->GetLodGroupAsset(), nullptr);
    deserialized->GetLodGroupAsset()->BlockUntilLoaded();
    EXPECT_TRUE(deserialized->IsLodGroupLoaded());

    auto *edited = world->CreateActor()->AddComponent<aurora::LodGroupComponent>();
    ASSERT_NE(edited, nullptr);
    ASSERT_TRUE(edited->EditData([&](aurora::LodGroupComponentData &d) { d.lodGroup = TaggedAssetRef<"AuroraLodGroup">(lodId); }, "lodGroup"));
    ASSERT_NE(edited->GetLodGroupAsset(), nullptr);
    edited->GetLodGroupAsset()->BlockUntilLoaded();
    EXPECT_TRUE(edited->IsLodGroupLoaded());
}
