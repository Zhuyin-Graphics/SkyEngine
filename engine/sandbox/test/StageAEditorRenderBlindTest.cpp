//
// Blind specification tests for Stage A EditorRenderer::MergeProjectShaderBundle:
// - Uninitialized and post-shutdown failure
// - Null bundle, missing assets/shaders, missing/corrupt manifest, and missing referenced files
// - Transactional rollback on owner collision and missing dependencies (preserving engine bundles)
// - Valid merge, duplicate rejection, and chained project-on-engine/project-on-project dependencies
//

#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheHost.h>
#include <aurora/shader/ShaderCacheService.h>
#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <editor/render/EditorRenderer.h>
#include <framework/interface/Interface.h>
#include <framework/platform/PlatformBase.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::editor;

namespace {

    class HeadlessRenderer final : public IRenderer {
    public:
        PacketSubmitResult TrySubmit(std::unique_ptr<FramePacket> &) override
        {
            return {};
        }

        size_t PollEvents(std::span<RendererEvent> events) override
        {
            if (state == RendererState::STOPPING && !events.empty()) {
                state     = RendererState::STOPPED;
                events[0] = RendererStopped{};
                return 1u;
            }
            return 0u;
        }

        RendererState GetState() const override
        {
            return state;
        }

        RendererInfo GetInfo() const override
        {
            return RendererInfo{.backend = API::VULKAN};
        }

        void RequestShutdown() override
        {
            if (state != RendererState::STOPPED) {
                state = RendererState::STOPPING;
            }
        }

        std::shared_ptr<RenderResourceHost> GetResourceHost() override
        {
            return resourceHost;
        }

    private:
        RendererState                       state        = RendererState::RUNNING;
        std::shared_ptr<RenderResourceHost> resourceHost = RenderResourceHost::Create();
    };

    class HeadlessRendererProvider final : public IRendererProvider {
    public:
        RendererCreateResult Create(const RendererInitInfo &) override
        {
            return std::unique_ptr<IRenderer>(std::make_unique<HeadlessRenderer>());
        }
    };

    class ScopedProviderOverride {
    public:
        explicit ScopedProviderOverride(IRendererProvider &provider) : current(&provider), previous(Interface<IRendererProvider>::Get()->GetApi())
        {
            if (previous != nullptr) {
                Interface<IRendererProvider>::Get()->UnRegister();
            }
            Interface<IRendererProvider>::Get()->Register(provider);
        }

        ~ScopedProviderOverride()
        {
            if (Interface<IRendererProvider>::Get()->GetApi() == current) {
                Interface<IRendererProvider>::Get()->UnRegister();
            }
            if (previous != nullptr) {
                Interface<IRendererProvider>::Get()->Register(*previous);
            }
        }

        ScopedProviderOverride(const ScopedProviderOverride &)            = delete;
        ScopedProviderOverride &operator=(const ScopedProviderOverride &) = delete;

    private:
        IRendererProvider *current  = nullptr;
        IRendererProvider *previous = nullptr;
    };

    class HeadlessUiShaderCompiler final : public IShaderCompiler {
    public:
        ShaderProducerIdentity GetProducerIdentity() const override
        {
            return {"stagea-headless-ui-compiler", "1", 1, ShaderReflection::kProtocolVersion, 0};
        }

        bool Compile(const ShaderCompileDesc &desc, ShaderCompileResult &out) override
        {
            out          = {};
            out.identity = {
                .sourcePath  = desc.sourcePath,
                .sourceEntry = desc.entry,
                .nativeEntry = desc.entry,
                .stage       = desc.stage,
                .sourceHash  = desc.sourceHash,
                .variantHash = desc.variantHash,
                .layoutFp    = desc.layoutFp,
                .schemaFp    = desc.schemaFp,
                .environment = desc.environment,
                .producer    = GetProducerIdentity(),
            };

            ShaderResource image{"image", ShaderResourceType::SAMPLED_IMAGE, 3u, 0u, 1u};
            image.texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4u, false, false};
            image.stages           = ShaderStageFlags(ShaderStageFlagBit::FS);
            image.declarationOwner = "editor/render/Ui";

            ShaderResource sampler{"imageSampler", ShaderResourceType::SAMPLER, 3u, 1u, 1u};
            sampler.sampler          = ShaderSamplerType::REGULAR;
            sampler.stages           = ShaderStageFlags(ShaderStageFlagBit::FS);
            sampler.declarationOwner = "editor/render/Ui";

            auto &refl        = out.reflection;
            refl.kind         = ShaderReflectionKind::STAGE;
            refl.complete     = true;
            refl.stages       = ShaderStageFlags(desc.stage);
            refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            refl.declarations = {image, sampler};
            if (desc.stage == ShaderStageFlagBit::FS) {
                refl.resources      = {image, sampler};
                refl.nativeBindings = {
                    {.set      = 3u,
                     .binding  = 0u,
                     .stage    = ShaderStageFlagBit::FS,
                     .index    = 0u,
                     .category = ShaderNativeCategory::DESCRIPTOR,
                     .space    = 3u},
                    {.set      = 3u,
                     .binding  = 1u,
                     .stage    = ShaderStageFlagBit::FS,
                     .index    = 1u,
                     .category = ShaderNativeCategory::DESCRIPTOR,
                     .space    = 3u},
                };
            }
            out.data = {3, 2, 35, 7, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
            return SealShaderArtifact(out, out.errorInfo);
        }
    };

    class ScopedCompilerOverride {
    public:
        ScopedCompilerOverride()
            : owned(std::make_shared<HeadlessUiShaderCompiler>())
            , previousLease(ShaderCompilerFactory::Get().Acquire(false))
            , previousRaw(ShaderCompilerFactory::Get().GetCompiler())
        {
            ShaderCacheService::Get().ResetForTesting();
            if (previousRaw != nullptr) {
                ShaderCompilerFactory::Get().Unregister(previousRaw);
                ShaderCompilerFactory::Get().Register(nullptr);
            }
            EXPECT_TRUE(ShaderCompilerFactory::Get().RegisterOwned(owned));
        }

        ~ScopedCompilerOverride()
        {
            ShaderCompilerFactory::Get().Unregister(owned.get());
            if (previousLease && previousLease->compiler) {
                (void)ShaderCompilerFactory::Get().RegisterOwned(previousLease->compiler);
            } else if (previousRaw != nullptr) {
                ShaderCompilerFactory::Get().Register(previousRaw);
            }
            ShaderCacheService::Get().ResetForTesting();
        }

        ScopedCompilerOverride(const ScopedCompilerOverride &)            = delete;
        ScopedCompilerOverride &operator=(const ScopedCompilerOverride &) = delete;

    private:
        std::shared_ptr<HeadlessUiShaderCompiler>  owned;
        std::shared_ptr<const ShaderCompilerLease> previousLease;
        IShaderCompiler                           *previousRaw = nullptr;
    };

    struct TempDir {
        std::filesystem::path root;

        explicit TempDir(const char *prefix)
        {
            std::error_code ec;
            root = std::filesystem::temp_directory_path(ec) / (std::string(prefix) + Uuid::Create().ToString());
            EXPECT_FALSE(ec);
            std::filesystem::create_directories(root, ec);
            EXPECT_FALSE(ec);
        }

        ~TempDir()
        {
            if (!root.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
            }
        }

        bool WriteFile(const std::filesystem::path &relPath, std::string_view content) const
        {
            const auto      full = root / relPath;
            std::error_code ec;
            std::filesystem::create_directories(full.parent_path(), ec);
            if (ec) {
                return false;
            }
            std::ofstream out(full, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                return false;
            }
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            return static_cast<bool>(out);
        }
    };

    struct ScopedPlatformInit {
        bool owned = false;

        ScopedPlatformInit()
        {
            if (Platform::Get()->GetImpl() == nullptr) {
                owned = Platform::Get()->Init({});
            }
        }

        ~ScopedPlatformInit()
        {
            if (owned) {
                Platform::Get()->Shutdown();
            }
        }

        ScopedPlatformInit(const ScopedPlatformInit &)            = delete;
        ScopedPlatformInit &operator=(const ScopedPlatformInit &) = delete;
    };

    struct ScopedRendererShutdown {
        EditorRenderer &renderer;

        explicit ScopedRendererShutdown(EditorRenderer &r) : renderer(r)
        {
        }

        ~ScopedRendererShutdown()
        {
            renderer.Shutdown();
        }

        ScopedRendererShutdown(const ScopedRendererShutdown &)            = delete;
        ScopedRendererShutdown &operator=(const ScopedRendererShutdown &) = delete;
    };

    FileSystemPtr MakeOnDiskBundle(const TempDir &dir, const std::string &subDir, const std::map<std::string, std::string> &files)
    {
        const auto      bundleRoot = dir.root / subDir;
        std::error_code ec;
        std::filesystem::create_directories(bundleRoot, ec);
        EXPECT_FALSE(ec);
        for (const auto &[rel, content] : files) {
            EXPECT_TRUE(dir.WriteFile(std::filesystem::path(subDir) / rel, content));
        }
        return new NativeFileSystem(FilePath(bundleRoot), true);
    }

} // namespace

TEST(StageAEditorRenderBlindTest, MergeProjectShaderBundleFailsClosedBeforeInitAndAfterShutdown)
{
    ScopedPlatformInit platformScope;
    ASSERT_NE(Platform::Get()->GetImpl(), nullptr);

    TempDir                  tmp("stagea_edrender_uninit_");
    HeadlessRendererProvider provider;
    ScopedProviderOverride   providerScope(provider);
    ScopedCompilerOverride   compilerScope;

    const FileSystemPtr validProjectBundle =
        MakeOnDiskBundle(tmp, "proj_valid",
                         {
                             {"assets/shaders/shader-sources.json",
                              R"({"version":1,"modules":[{"owner":"proj/fx","dependencies":[],"includeRoots":[],"files":["proj/fx/Glow.slang"]}]})"},
                             {"assets/shaders/proj/fx/Glow.slang", "float glow() { return 1.0; }\n"},
                         });

    EditorRenderer         renderer;
    ScopedRendererShutdown shutdownGuard(renderer);
    std::string            error;

    EXPECT_FALSE(renderer.MergeProjectShaderBundle(nullptr, error));
    EXPECT_FALSE(error.empty());

    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(validProjectBundle, error));
    EXPECT_FALSE(error.empty());

    // Initialize headlessly, shut down, and confirm post-shutdown MergeProjectShaderBundle fails closed again.
    const FileSystemPtr engineBundle = MakeOnDiskBundle(
        tmp, "engine_base",
        {
            {"assets/shaders/shader-sources.json",
             R"({"version":1,"modules":[{"owner":"engine/core","dependencies":[],"includeRoots":[],"files":["engine/core/Common.slang"]}]})"},
            {"assets/shaders/engine/core/Common.slang", "float commonVal() { return 0.5; }\n"},
        });

    renderer.ConfigureShaderCache(ShaderCacheHostConfig{.disabled = true});
    ASSERT_TRUE(renderer.Init("StageABlind", 640u, 360u, API::VULKAN, false, VulkanConfig{}, engineBundle));

    renderer.Shutdown();

    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(validProjectBundle, error));
    EXPECT_FALSE(error.empty());
}

TEST(StageAEditorRenderBlindTest, MergeProjectShaderBundleValidatesMergesAndRollsBackTransactionally)
{
    ScopedPlatformInit platformScope;
    ASSERT_NE(Platform::Get()->GetImpl(), nullptr);

    TempDir                  tmp("stagea_edrender_merge_");
    HeadlessRendererProvider provider;
    ScopedProviderOverride   providerScope(provider);
    ScopedCompilerOverride   compilerScope;

    const FileSystemPtr engineBundle = MakeOnDiskBundle(
        tmp, "engine_bundle",
        {
            {"assets/shaders/shader-sources.json",
             R"({"version":1,"modules":[{"owner":"engine/core","dependencies":[],"includeRoots":[],"files":["engine/core/Common.slang"]}]})"},
            {"assets/shaders/engine/core/Common.slang", "float engineFn() { return 1.0; }\n"},
        });

    EditorRenderer         renderer;
    ScopedRendererShutdown shutdownGuard(renderer);
    renderer.ConfigureShaderCache(ShaderCacheHostConfig{.disabled = true});
    ASSERT_TRUE(renderer.Init("StageABlindMerge", 640u, 360u, API::VULKAN, false, VulkanConfig{}, engineBundle));

    std::string error;

    // 1. Null bundle fails closed.
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(nullptr, error));
    EXPECT_FALSE(error.empty());

    // 2. Bundle missing assets/shaders fails closed.
    const FileSystemPtr noShadersDirBundle = MakeOnDiskBundle(tmp, "no_shaders_dir", {{"README.txt", "no shaders"}});
    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(noShadersDirBundle, error));
    EXPECT_FALSE(error.empty());

    // 3. Bundle with assets/shaders directory but missing shader-sources.json fails closed.
    const FileSystemPtr missingManifestBundle = MakeOnDiskBundle(tmp, "missing_manifest", {{"assets/shaders/proj/A.slang", "float a;"}});
    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(missingManifestBundle, error));
    EXPECT_FALSE(error.empty());

    // 4. Bundle with corrupt JSON manifest fails closed.
    const FileSystemPtr corruptManifestBundle = MakeOnDiskBundle(tmp, "corrupt_manifest", {{"assets/shaders/shader-sources.json", "{corrupt_json"}});
    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(corruptManifestBundle, error));
    EXPECT_FALSE(error.empty());

    // 5. Bundle listing a missing shader file fails closed.
    const FileSystemPtr missingFileBundle = MakeOnDiskBundle(
        tmp, "missing_file",
        {
            {"assets/shaders/shader-sources.json",
             R"({"version":1,"modules":[{"owner":"proj/missing","dependencies":[],"includeRoots":[],"files":["proj/missing/Absent.slang"]}]})"},
        });
    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(missingFileBundle, error));
    EXPECT_FALSE(error.empty());

    // 6. Conflicting bundle (first module new "proj/rollback", second collides with "engine/core")
    //    MUST fail AND roll back "proj/rollback" while preserving "engine/core".
    const FileSystemPtr conflictingBundle =
        MakeOnDiskBundle(tmp, "conflicting_bundle",
                         {
                             {"assets/shaders/shader-sources.json",
                              R"({"version":1,"modules":[)"
                              R"({"owner":"proj/rollback","dependencies":[],"includeRoots":[],"files":["proj/rollback/Probe.slang"]},)"
                              R"({"owner":"engine/core","dependencies":[],"includeRoots":[],"files":["engine/core/Override.slang"]}]})"},
                             {"assets/shaders/proj/rollback/Probe.slang", "float probe() { return 1.0; }\n"},
                             {"assets/shaders/engine/core/Override.slang", "float bad() { return 0.0; }\n"},
                         });
    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(conflictingBundle, error));
    EXPECT_FALSE(error.empty());

    // 7. Missing dependency bundle MUST fail AND roll back cleanly.
    const FileSystemPtr missingDepBundle = MakeOnDiskBundle(
        tmp, "missing_dep_bundle",
        {
            {"assets/shaders/shader-sources.json",
             R"({"version":1,"modules":[{"owner":"proj/baddep","dependencies":["nonexistent/base"],"includeRoots":[],"files":["proj/baddep/Bad.slang"]}]})"},
            {"assets/shaders/proj/baddep/Bad.slang", "float baddep() { return 0.0; }\n"},
        });
    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(missingDepBundle, error));
    EXPECT_FALSE(error.empty());

    // 8. Valid merge of "proj/rollback" depending on "engine/core":
    //    succeeds ONLY if (a) rollback did not leak "proj/rollback" and (b) "engine/core" stayed intact!
    const FileSystemPtr validBundle1 = MakeOnDiskBundle(
        tmp, "valid_bundle_1",
        {
            {"assets/shaders/shader-sources.json",
             R"({"version":1,"modules":[{"owner":"proj/rollback","dependencies":["engine/core"],"includeRoots":[],"files":["proj/rollback/Ok.slang"]}]})"},
            {"assets/shaders/proj/rollback/Ok.slang", "float ok() { return 2.0; }\n"},
        });
    error.clear();
    EXPECT_TRUE(renderer.MergeProjectShaderBundle(validBundle1, error)) << error;
    EXPECT_TRUE(error.empty());

    // 9. Re-merging the same project owner collides and fails closed (proves validBundle1 is live in shared ShaderFileSystem).
    error.clear();
    EXPECT_FALSE(renderer.MergeProjectShaderBundle(validBundle1, error));
    EXPECT_FALSE(error.empty());

    // 10. Merging a second project bundle depending on BOTH "engine/core" AND "proj/rollback" succeeds.
    const FileSystemPtr validBundle2 = MakeOnDiskBundle(
        tmp, "valid_bundle_2",
        {
            {"assets/shaders/shader-sources.json",
             R"({"version":1,"modules":[{"owner":"proj/ext","dependencies":["engine/core","proj/rollback"],"includeRoots":[],"files":["proj/ext/Ext.slang"]}]})"},
            {"assets/shaders/proj/ext/Ext.slang", "float ext() { return 3.0; }\n"},
        });
    error.clear();
    EXPECT_TRUE(renderer.MergeProjectShaderBundle(validBundle2, error)) << error;
    EXPECT_TRUE(error.empty());

    renderer.Shutdown();
}
