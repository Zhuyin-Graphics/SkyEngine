//
// Blind specification tests for Stage B Content AssetTool extensions:
// - CreateContentPackageContributor() (Name, HandlesSourceExtension, HandlesSubsystem,
//   IsAuxiliarySourcePath null FS + NativeFileSystem PeekWorldFileKind, PackageContributorRegistry integration)
// - CreateContentSceneExportCommand() (Name, TriggerToken, Mode, SupportsPostCookChaining,
//   CLI option validation fail-closed, mock ISceneExporter round-trip, AssetToolCommandRegistry integration)
//

#include "CoreTestHelpers.h"

#include <content/assets/ContentAssetToolExtensions.h>
#include <content/assets/WorldSource.h>
#include <content/scene/SceneInterchange.h>
#include <content/scene/SceneLayer.h>
#include <content/scene/SceneStage.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetToolExtensions.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::scene;

namespace {

    namespace fs = std::filesystem;

    struct CapturedExportCall {
        SceneExportOptions       options;
        std::vector<std::string> primPaths;
        std::string              rootLayerPath;
    };

    class MockSceneExporter final : public ISceneExporter {
    public:
        explicit MockSceneExporter(std::string inFormatId) : formatId(std::move(inFormatId))
        {
        }

        std::string FormatId() const override
        {
            return formatId;
        }

        std::string DisplayName() const override
        {
            return "Mock " + formatId;
        }

        std::vector<std::string> Extensions() const override
        {
            return {"." + formatId};
        }

        SceneExportResult ExportStage(const SceneStage &stage, const SceneExportOptions &options) const override
        {
            CapturedExportCall call;
            call.options       = options;
            call.rootLayerPath = stage.GetRootLayerPath();
            for (const auto &prim : stage.CollectPrims()) {
                call.primPaths.push_back(prim.path);
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                calls.push_back(std::move(call));
            }
            return nextResult;
        }

        std::string                             formatId;
        SceneExportResult                       nextResult;
        mutable std::mutex                      mutex;
        mutable std::vector<CapturedExportCall> calls;
    };

    class ScopedExporterRegistration {
    public:
        explicit ScopedExporterRegistration(std::shared_ptr<ISceneExporter> inExporter)
            : formatId(inExporter ? inExporter->FormatId() : std::string{})
        {
            registered = SceneInterchangeRegistry::Get()->RegisterExporter(std::move(inExporter));
        }

        ~ScopedExporterRegistration()
        {
            if (registered && !formatId.empty()) {
                (void)SceneInterchangeRegistry::Get()->UnregisterExporter(formatId);
            }
        }

        ScopedExporterRegistration(const ScopedExporterRegistration &)            = delete;
        ScopedExporterRegistration &operator=(const ScopedExporterRegistration &) = delete;

        bool Registered() const
        {
            return registered;
        }

    private:
        std::string formatId;
        bool        registered = false;
    };

    class ScopedContributorRegistration {
    public:
        explicit ScopedContributorRegistration(std::shared_ptr<IPackageContributor> inContrib) : contrib(std::move(inContrib))
        {
            registered = PackageContributorRegistry::Get()->RegisterContributor(contrib);
        }

        ~ScopedContributorRegistration()
        {
            if (registered && contrib) {
                (void)PackageContributorRegistry::Get()->UnregisterContributor(contrib);
            }
        }

        ScopedContributorRegistration(const ScopedContributorRegistration &)            = delete;
        ScopedContributorRegistration &operator=(const ScopedContributorRegistration &) = delete;

        bool Registered() const
        {
            return registered;
        }

    private:
        std::shared_ptr<IPackageContributor> contrib;
        bool                                 registered = false;
    };

    class ScopedCommandRegistration {
    public:
        explicit ScopedCommandRegistration(std::shared_ptr<IAssetToolCommand> inCmd) : cmd(std::move(inCmd))
        {
            registered = AssetToolCommandRegistry::Get()->RegisterCommand(cmd);
        }

        ~ScopedCommandRegistration()
        {
            if (registered && cmd) {
                (void)AssetToolCommandRegistry::Get()->UnregisterCommand(cmd);
            }
        }

        ScopedCommandRegistration(const ScopedCommandRegistration &)            = delete;
        ScopedCommandRegistration &operator=(const ScopedCommandRegistration &) = delete;

        bool Registered() const
        {
            return registered;
        }

    private:
        std::shared_ptr<IAssetToolCommand> cmd;
        bool                               registered = false;
    };

    std::string MakeFlatWorldJson(std::string_view actorName)
    {
        WorldPtr    world(World::CreateWorld());
        const bool  hasTransform = static_cast<bool>(TypeInfo<TransformComponent>::RegisteredId());
        const auto *actor        = world->CreateActor(std::string(actorName), hasTransform);
        EXPECT_NE(actor, nullptr);

        OMemoryArchive memOut;
        {
            JsonOutputArchive jsonOut(memOut);
            SaveWorldJson(*world, jsonOut);
        }
        memOut.Flush();
        return std::string(memOut.Data(), memOut.Size());
    }

} // namespace

TEST(StageBContentHookBlindTest, PackageContributorMetadataAndNullFsAuxiliaryClassification)
{
    const auto contributor = sky::content::CreateContentPackageContributor();
    ASSERT_NE(contributor, nullptr);

    EXPECT_EQ(contributor->Name(), "content.scene");
    EXPECT_TRUE(contributor->HandlesSourceExtension(".world"));
    EXPECT_FALSE(contributor->HandlesSourceExtension(".png"));
    EXPECT_FALSE(contributor->HandlesSourceExtension(".mat"));
    EXPECT_FALSE(contributor->HandlesSourceExtension(""));
    EXPECT_FALSE(contributor->HandlesSubsystem("products/shaders"));
    EXPECT_FALSE(contributor->HandlesSubsystem(""));

    const FileSystemPtr nullFs{};

    // Auxiliary path conventions must be identified even without a filesystem handle.
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "layers/town/base.layer.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "scenes/layers/town/base.layer.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "prefabs/crate.prefab.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "scenes/prefabs/house.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "payloads/chunk_0.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "scenes/payloads/region.payload.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "cells/cell_0_0.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "scenes/cells/sector_a.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "scenes/override.layer.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "scenes/chair.prefab.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(nullFs, "scenes/zone.payload.world"));

    // Primary scene paths and unrelated paths must NOT be classified as auxiliary.
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(nullFs, "main.world"));
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(nullFs, "scenes/town.world"));
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(nullFs, "levels/chapter1/arena.world"));
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(nullFs, "textures/albedo.png"));
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(nullFs, ""));
}

TEST(StageBContentHookBlindTest, PackageContributorNativeFsPeekAndRegistryIntegration)
{
    const auto contributor = sky::content::CreateContentPackageContributor();
    ASSERT_NE(contributor, nullptr);

    const sky_test::ScopedTempDir tmp("stageb_content_contrib_peek");
    const auto                    assetsFs = NativeFileSystem::Create(FilePath(tmp.root));
    ASSERT_NE(assetsFs, nullptr);

    // 1. Primary layered assembly root + its generated sublayer.
    std::unique_ptr<SceneStage> assemblyStage;
    const fs::path              assemblyPath = tmp.root / "scenes/assembly.world";
    ASSERT_TRUE(static_cast<bool>(SceneStage::Create(assemblyPath.string(), assemblyStage, true)));
    ASSERT_TRUE(static_cast<bool>(assemblyStage->Save()));

    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(assetsFs, "scenes/assembly.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(assetsFs, "scenes/layers/assembly/base.layer.world"));

    // 2. Primary flat legacy JSON world.
    ASSERT_TRUE(sky_test::WriteTextFile(tmp.root / "scenes/legacy_flat.world", MakeFlatWorldJson("FlatActor")));
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(assetsFs, "scenes/legacy_flat.world"));

    // 3. Disguised LAYERED_SUBLAYER placed at a non-auxiliary path must be caught via PeekWorldFileKind.
    const auto sublayerData = MakeEmptySubLayer();
    ASSERT_TRUE(static_cast<bool>(
        SaveSceneLayerFileAtomic((tmp.root / "scenes/disguised_sublayer.world").string(), sublayerData)));
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(FileSystemPtr{}, "scenes/disguised_sublayer.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(assetsFs, "scenes/disguised_sublayer.world"));

    // 4. Disguised LAYERED_PREFAB placed at a non-auxiliary path must be caught via PeekWorldFileKind.
    const auto prefabData = MakeEmptyPrefabLayer("/World");
    ASSERT_TRUE(static_cast<bool>(
        SaveSceneLayerFileAtomic((tmp.root / "scenes/disguised_prefab.world").string(), prefabData)));
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(FileSystemPtr{}, "scenes/disguised_prefab.world"));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(assetsFs, "scenes/disguised_prefab.world"));

    // 5. Missing primary path returns false; auxiliary convention path returns true even with flat JSON.
    EXPECT_FALSE(contributor->IsAuxiliarySourcePath(assetsFs, "scenes/does_not_exist.world"));
    ASSERT_TRUE(sky_test::WriteTextFile(tmp.root / "scenes/cells/flat_cell.world", MakeFlatWorldJson("CellActor")));
    EXPECT_TRUE(contributor->IsAuxiliarySourcePath(assetsFs, "scenes/cells/flat_cell.world"));

    // 6. Registry integration (register, query, dispatch, RAII unregister).
    ScopedContributorRegistration reg(contributor);
    ASSERT_TRUE(reg.Registered());
    auto *registry = PackageContributorRegistry::Get();
    EXPECT_EQ(registry->FindContributor("content.scene"), contributor);
    EXPECT_TRUE(registry->HasSourceExtensionHandler(".world"));
    EXPECT_FALSE(registry->HasSourceExtensionHandler(".png"));
    EXPECT_TRUE(registry->IsAuxiliarySourcePath(assetsFs, "scenes/disguised_sublayer.world"));
    EXPECT_FALSE(registry->IsAuxiliarySourcePath(assetsFs, "scenes/assembly.world"));
}

TEST(StageBContentHookBlindTest, SceneExportCommandMetadataAndFailClosedCliValidation)
{
    const auto command = sky::content::CreateContentSceneExportCommand();
    ASSERT_NE(command, nullptr);

    EXPECT_EQ(command->Name(), "export-scene");
    EXPECT_EQ(command->TriggerToken(), "--export-scene");
    EXPECT_EQ(command->Mode(), AssetToolCommandMode::FULL_DEVELOP);
    EXPECT_FALSE(command->SupportsPostCookChaining());

    const sky_test::ScopedTempDir tmp("stageb_content_export_err");
    const fs::path                validScene = tmp.root / "scenes/valid.world";
    {
        std::unique_ptr<SceneStage> stage;
        ASSERT_TRUE(static_cast<bool>(SceneStage::Create(validScene.string(), stage, true)));
        ASSERT_TRUE(static_cast<bool>(stage->Save()));
    }

    // 1. Empty args / missing --export-scene.
    {
        AssetToolCommandContext ctx;
        const auto              st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 2. Missing value after --export-scene.
    {
        AssetToolCommandContext ctx;
        ctx.args      = {"--export-scene"};
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 3. Missing --output.
    {
        AssetToolCommandContext ctx;
        ctx.args      = {"--export-scene", validScene.string(), "--format", "usd"};
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 4. Unrecognized CLI flag fails closed.
    {
        AssetToolCommandContext ctx;
        ctx.args      = {
            "--export-scene",
            validScene.string(),
            "--output",
            (tmp.root / "out.usda").string(),
            "--unknown-scene-flag",
        };
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 5. Unknown exporter format fails closed.
    {
        AssetToolCommandContext ctx;
        ctx.args      = {
            "--export-scene",
            validScene.string(),
            "--output",
            (tmp.root / "out.custom").string(),
            "--format",
            "nonexistent_stageb_format",
        };
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 6. Default "usd" format fails closed when no "usd" exporter is registered.
    if (!SceneInterchangeRegistry::Get()->FindExporter("usd")) {
        AssetToolCommandContext ctx;
        ctx.args      = {"--export-scene", validScene.string(), "--output", (tmp.root / "out.usda").string()};
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 7. Nonexistent or corrupt scene file fails closed without invoking exporter.
    auto mockFmt           = std::make_shared<MockSceneExporter>("stageb_missing_scene_fmt");
    mockFmt->nextResult.ok = true;
    ScopedExporterRegistration reg(mockFmt);
    ASSERT_TRUE(reg.Registered());
    {
        AssetToolCommandContext ctx;
        ctx.args      = {
            "--export-scene",
            (tmp.root / "scenes/missing.world").string(),
            "--output",
            (tmp.root / "out.fmt").string(),
            "--format",
            "stageb_missing_scene_fmt",
        };
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
        EXPECT_TRUE(mockFmt->calls.empty());
    }

    const fs::path corruptScene = tmp.root / "scenes/corrupt.world";
    ASSERT_TRUE(sky_test::WriteTextFile(corruptScene, "{not-valid-scene-json"));
    {
        AssetToolCommandContext ctx;
        ctx.args      = {
            "--export-scene",
            corruptScene.string(),
            "--output",
            (tmp.root / "out2.fmt").string(),
            "--format",
            "stageb_missing_scene_fmt",
        };
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
        EXPECT_TRUE(mockFmt->calls.empty());
    }
}

TEST(StageBContentHookBlindTest, SceneExportCommandRoundTripsMockExporterFlagsAndRegistryDispatch)
{
    const auto command = sky::content::CreateContentSceneExportCommand();
    ASSERT_NE(command, nullptr);

    const sky_test::ScopedTempDir tmp("stageb_content_export_ok");
    const fs::path                scenePath = tmp.root / "assets/scenes/demo.world";
    {
        std::unique_ptr<SceneStage> stage;
        ASSERT_TRUE(static_cast<bool>(SceneStage::Create(scenePath.string(), stage, true)));
        std::string heroPath;
        ASSERT_TRUE(static_cast<bool>(stage->CreatePrim("", "Hero", "Actor", Uuid::Create(), heroPath)));
        ASSERT_EQ(heroPath, "/World/Hero");
        ASSERT_TRUE(static_cast<bool>(stage->SetTranslate(heroPath, Vector3(4.0F, 5.0F, 6.0F))));
        ASSERT_TRUE(static_cast<bool>(stage->Save()));
    }

    // 1. Default format (omitting --format) resolves to "usd" with default flags.
    ASSERT_EQ(SceneInterchangeRegistry::Get()->FindExporter("usd"), nullptr);
    auto mockUsd                     = std::make_shared<MockSceneExporter>("usd");
    mockUsd->nextResult.ok           = true;
    mockUsd->nextResult.writtenFiles = {"demo.usda", "layers/demo/base.usda"};
    mockUsd->nextResult.warnings     = {"missing optional thumbnail"};
    ScopedExporterRegistration regUsd(mockUsd);
    ASSERT_TRUE(regUsd.Registered());

    {
        const fs::path          outUsd = tmp.root / "export/demo.usda";
        AssetToolCommandContext ctx;
        ctx.projectDir = tmp.root;
        ctx.args       = {
            "--export-scene",
            scenePath.string(),
            "--output",
            outUsd.string(),
            "--project",
            tmp.root.string(),
        };

        const auto st = command->Execute(ctx);
        EXPECT_TRUE(static_cast<bool>(st)) << st.Describe();

        ASSERT_EQ(mockUsd->calls.size(), 1u);
        const auto &captured = mockUsd->calls[0];
        EXPECT_EQ(captured.options.outputPath, outUsd.string());
        EXPECT_EQ(captured.options.projectDirectory, tmp.root.string());
        EXPECT_EQ(captured.options.mode, SceneExportMode::LAYERED);
        EXPECT_TRUE(captured.options.exportMeshes);
        EXPECT_TRUE(captured.options.exportMaterials);
        EXPECT_FALSE(captured.options.exportCustomComponents);
        EXPECT_NE(std::find(captured.primPaths.begin(), captured.primPaths.end(), "/World/Hero"),
                  captured.primPaths.end());
    }

    // 2. Explicit custom --format with --flatten, --no-meshes, --no-materials, --include-custom-components.
    auto mockCustom                     = std::make_shared<MockSceneExporter>("stageb_custom_fmt");
    mockCustom->nextResult.ok           = true;
    mockCustom->nextResult.writtenFiles = {"flat.custom"};
    mockCustom->nextResult.warnings     = {"note"};
    ScopedExporterRegistration regCustom(mockCustom);
    ASSERT_TRUE(regCustom.Registered());

    {
        const fs::path          outCustom = tmp.root / "export/flat.custom";
        AssetToolCommandContext ctx;
        ctx.projectDir = tmp.root;
        ctx.args       = {
            "--export-scene",
            scenePath.string(),
            "--format",
            "stageb_custom_fmt",
            "--output",
            outCustom.string(),
            "--project",
            tmp.root.string(),
            "--flatten",
            "--no-meshes",
            "--no-materials",
            "--include-custom-components",
        };

        const auto st = command->Execute(ctx);
        EXPECT_TRUE(static_cast<bool>(st)) << st.Describe();
        ASSERT_EQ(mockCustom->calls.size(), 1u);
        const auto &captured = mockCustom->calls[0];
        EXPECT_EQ(captured.options.outputPath, outCustom.string());
        EXPECT_EQ(captured.options.projectDirectory, tmp.root.string());
        EXPECT_EQ(captured.options.mode, SceneExportMode::FLATTENED);
        EXPECT_FALSE(captured.options.exportMeshes);
        EXPECT_FALSE(captured.options.exportMaterials);
        EXPECT_TRUE(captured.options.exportCustomComponents);
    }

    // 3. Exporter failure propagates as failed ProductStatus with error text.
    mockCustom->nextResult.ok       = false;
    mockCustom->nextResult.error    = "simulated write failure";
    mockCustom->nextResult.warnings = {"partial warning"};
    {
        AssetToolCommandContext ctx;
        ctx.args = {
            "--export-scene",
            scenePath.string(),
            "--format",
            "stageb_custom_fmt",
            "--output",
            (tmp.root / "export/fail.custom").string(),
        };
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_NE(st.message.find("simulated write failure"), std::string::npos);
    }

    // 4. AssetToolCommandRegistry registration & trigger dispatch integration.
    ScopedCommandRegistration regCmd(command);
    ASSERT_TRUE(regCmd.Registered());
    auto *cmdRegistry = AssetToolCommandRegistry::Get();
    EXPECT_EQ(cmdRegistry->FindCommand("export-scene"), command);
    EXPECT_EQ(cmdRegistry->FindByTrigger("--export-scene"), command);
}
