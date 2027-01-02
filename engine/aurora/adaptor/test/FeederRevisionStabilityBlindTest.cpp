//
// Blind TDD tests for AssetResourceFeeder revision stability across RenderSceneBridge syncs.
//

#include "SceneAssetFixtures.h"
#include "ShaderSourcesFixture.h"

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/assets/SkinAsset.h>
#include <aurora/adaptor/components/SkeletalMeshComponent.h>
#include <aurora/adaptor/components/StaticMeshComponent.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/ISkeletalRigSource.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/file/FileSystem.h>
#include <core/math/GeometryGenerator.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/BulkIoService.h>
#include <framework/interface/Interface.h>
#include <framework/world/World.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    constexpr SceneId kMainScene{0u, 1u};
    constexpr SceneId kPreviewScene{0u, 2u};

    template <typename T>
    struct InMemoryTestAsset final : Asset<T> {
        InMemoryTestAsset(const Uuid &id, uint64_t rev, AssetBase::Status st = AssetBase::Status::LOADED)
        {
            this->SetUuid(id);
            this->SetType(Name(AssetTraits<T>::ASSET_TYPE.data()));
            this->revision = rev;
            this->status.store(st, std::memory_order_release);
        }
    };

    class MockMaterialCompiler final : public IShaderCompiler {
    public:
        using IShaderCompiler::GetProducerIdentity;

        ShaderProducerIdentity GetProducerIdentity() const override
        {
            return {"feeder-rev-blind-compiler", "1", 1, ShaderReflection::kProtocolVersion, 0};
        }

        bool Compile(const ShaderCompileDesc &desc, ShaderCompileResult &out) override
        {
            out          = {};
            out.identity = {.sourcePath  = desc.sourcePath,
                            .sourceEntry = desc.entry,
                            .nativeEntry = desc.entry,
                            .stage       = desc.stage,
                            .sourceHash  = desc.sourceHash,
                            .variantHash = desc.variantHash,
                            .layoutFp    = desc.layoutFp,
                            .schemaFp    = desc.schemaFp,
                            .environment = desc.environment,
                            .producer    = GetProducerIdentity()};

            auto &refl        = out.reflection;
            refl.kind         = ShaderReflectionKind::STAGE;
            refl.complete     = true;
            refl.stages       = ShaderStageFlags(desc.stage);
            refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            refl.declarations = {{.name             = "gMat",
                                  .type             = ShaderResourceType::UNIFORM_BUFFER,
                                  .set              = 2,
                                  .binding          = 1,
                                  .stages           = ShaderStageFlags(desc.stage),
                                  .declarationOwner = "fixture/rev"},
                                 {.name             = "albedoTex",
                                  .type             = ShaderResourceType::SAMPLED_IMAGE,
                                  .set              = 2,
                                  .binding          = 2,
                                  .texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4},
                                  .stages           = ShaderStageFlags(desc.stage),
                                  .declarationOwner = "fixture/rev"}};
            refl.declaredBlocks = {
                {"gMat",
                 "MatParams",
                 2,
                 1,
                 16,
                 {{.name = "tint", .size = 16, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::VECTOR, .cols = 4, .alignment = 16}},
                 16}};
            refl.blocks         = refl.declaredBlocks;
            refl.resources      = refl.declarations;
            refl.nativeBindings = {
                {.set = 2, .binding = 1, .stage = desc.stage, .index = 1, .category = ShaderNativeCategory::DESCRIPTOR, .space = 2},
                {.set = 2, .binding = 2, .stage = desc.stage, .index = 2, .category = ShaderNativeCategory::DESCRIPTOR, .space = 2}};
            out.data = {3, 2, 35, 7, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
            return SealShaderArtifact(out, out.errorInfo);
        }
    };

    struct ScopedMockCompiler {
        std::shared_ptr<MockMaterialCompiler>      ownedCompiler = std::make_shared<MockMaterialCompiler>();
        std::shared_ptr<const ShaderCompilerLease> previousOwnedLease;
        IShaderCompiler                           *previousCompiler = nullptr;
        bool                                       previousMemCache = false;

        ScopedMockCompiler()
            : previousOwnedLease(ShaderCompilerFactory::Get().Acquire(false))
            , previousCompiler(ShaderCompilerFactory::Get().GetCompiler())
            , previousMemCache(ShaderCacheService::Get().IsMemoryOnlyCacheEnabled())
        {
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(false);
            if (previousCompiler != nullptr) {
                ShaderCompilerFactory::Get().Unregister(previousCompiler);
                ShaderCompilerFactory::Get().Register(nullptr);
            }
            EXPECT_TRUE(ShaderCompilerFactory::Get().RegisterOwned(ownedCompiler));
        }

        ~ScopedMockCompiler()
        {
            ShaderCompilerFactory::Get().Unregister(ownedCompiler.get());
            if (previousOwnedLease && previousOwnedLease->compiler) {
                (void)ShaderCompilerFactory::Get().RegisterOwned(previousOwnedLease->compiler);
            } else if (previousCompiler != nullptr) {
                ShaderCompilerFactory::Get().Register(previousCompiler);
            }
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(previousMemCache);
        }
    };

    struct ScopedSlangCompiler {
        ShaderCompilerSlang                        compiler;
        std::shared_ptr<const ShaderCompilerLease> previousOwnedLease;
        IShaderCompiler                           *previousCompiler = nullptr;
        bool                                       previousMemCache = false;

        ScopedSlangCompiler()
            : previousOwnedLease(ShaderCompilerFactory::Get().Acquire(false))
            , previousCompiler(ShaderCompilerFactory::Get().GetCompiler())
            , previousMemCache(ShaderCacheService::Get().IsMemoryOnlyCacheEnabled())
        {
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(true);
            ShaderCompilerFactory::Get().Register(&compiler);
        }

        ~ScopedSlangCompiler()
        {
            ShaderCompilerFactory::Get().Register(nullptr);
            if (previousOwnedLease && previousOwnedLease->compiler) {
                (void)ShaderCompilerFactory::Get().RegisterOwned(previousOwnedLease->compiler);
            } else if (previousCompiler != nullptr) {
                ShaderCompilerFactory::Get().Register(previousCompiler);
            }
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(previousMemCache);
        }
    };

    struct ScopedRigSource {
        ISkeletalRigSource *current  = nullptr;
        ISkeletalRigSource *previous = nullptr;

        explicit ScopedRigSource(ISkeletalRigSource &source)
            : current(&source)
            , previous(Interface<ISkeletalRigSource>::Get()->GetApi())
        {
            if (previous != nullptr) {
                Interface<ISkeletalRigSource>::Get()->UnRegister();
            }
            Interface<ISkeletalRigSource>::Get()->Register(source);
        }

        ~ScopedRigSource()
        {
            if (Interface<ISkeletalRigSource>::Get()->GetApi() == current) {
                Interface<ISkeletalRigSource>::Get()->UnRegister();
            }
            if (previous != nullptr) {
                Interface<ISkeletalRigSource>::Get()->Register(*previous);
            }
        }
    };

    struct ControlledRigSource final : ISkeletalRigSource {
        std::map<Uuid, SkeletalRigLayoutResult> rigs;
        uint64_t                                changeSerial = 1u;

        SkeletalRigLayoutResult ResolveRig(const Uuid &id) const override
        {
            if (const auto it = rigs.find(id); it != rigs.end()) {
                return it->second;
            }
            SkeletalRigLayoutResult missing;
            missing.state         = SkeletalPoseState::Error;
            missing.version.asset = id;
            missing.diagnostic    = "Rig missing in test";
            return missing;
        }

        uint64_t GetChangeSerial() const override
        {
            return changeSerial;
        }
    };

    // Counts full vs incremental bridge syncs and mirrors editor geometry generation bumps.
    struct SyncCountingObserver final : ISceneBridgeObserver {
        uint64_t fullSyncs             = 0u;
        uint64_t fullSyncEnds          = 0u;
        uint64_t incSyncs              = 0u;
        uint64_t incSyncEnds           = 0u;
        uint64_t geometryGeneration    = 0u;
        uint64_t lastFullSyncRevision  = 0u;
        uint64_t lastIncSyncRevision   = 0u;
        std::unordered_map<Uuid, std::vector<SceneActorGeometryRecord>> recordsByActor;

        void OnWorldBound(World *) override
        {
            recordsByActor.clear();
        }

        void OnWorldStructureChanged() override
        {
        }

        void OnFullSyncBegin(uint64_t sourceRevision) override
        {
            ++fullSyncs;
            ++geometryGeneration;
            lastFullSyncRevision = sourceRevision;
            recordsByActor.clear();
        }

        void OnFullSyncRecord(SceneActorGeometryRecord record) override
        {
            recordsByActor[record.actor].push_back(std::move(record));
        }

        void OnFullSyncEnd() override
        {
            ++fullSyncEnds;
        }

        void OnIncrementalSyncBegin(uint64_t sourceRevision) override
        {
            ++incSyncs;
            lastIncSyncRevision = sourceRevision;
        }

        void OnIncrementalActorRecords(const Uuid &actor, std::span<SceneActorGeometryRecord> records) override
        {
            if (records.empty()) {
                recordsByActor.erase(actor);
            } else {
                recordsByActor[actor].assign(records.begin(), records.end());
            }
        }

        void OnIncrementalActorRemoved(const Uuid &actor) override
        {
            recordsByActor.erase(actor);
        }

        bool OnIncrementalSyncEnd() override
        {
            ++incSyncEnds;
            return false;
        }
    };

    ShaderResources MakeMockShaderResources()
    {
        auto files = std::make_shared<ShaderFileSystem>();
        files->AddVirtualFile("fixture/RevMat.slang", "fixture");
        files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
        files->AddVirtualFile("fixture/RevMat.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");
        ShaderResources shaders;
        shaders.mode    = ShaderResourceMode::DEVELOPMENT;
        shaders.sources = std::move(files);
        return shaders;
    }

    std::shared_ptr<InMemoryTestAsset<Texture>> MakeTextureAsset(const Uuid &id, uint64_t rev, uint8_t fillByte)
    {
        auto  asset     = std::make_shared<InMemoryTestAsset<Texture>>(id, rev);
        auto &img       = asset->Data();
        img.version     = ImageAssetData::CURRENT_VERSION;
        img.format      = PixelFormat::RGBA8_UNORM;
        img.type        = ImageAssetType::TEXTURE_2D;
        img.width       = 4u;
        img.height      = 4u;
        img.depth       = 1u;
        img.mipLevels   = 1u;
        img.arrayLayers = 1u;
        img.dataSize    = 64u;
        img.slices      = {{.offset = 0u, .size = 64u, .mipLevel = 0u, .layer = 0u, .depth = 0u}};
        std::vector<uint8_t> pixels(64u, fillByte);
        asset->AddBulk(pixels.data(), pixels.size());
        return asset;
    }

    std::shared_ptr<InMemoryTestAsset<Material>> MakeMaterialAsset(const Uuid &id, uint64_t rev, const Uuid &texId, const Vector4 &tint)
    {
        auto  asset  = std::make_shared<InMemoryTestAsset<Material>>(id, rev);
        auto &data   = asset->Data();
        data         = {};
        data.version = MaterialAssetData::CURRENT_VERSION;

        MaterialTechniqueData tech;
        tech.tag                                 = "opaque";
        tech.program.vertex                      = {.relativePath = "fixture/RevMat.slang", .entry = "VSMain"};
        tech.program.fragment                    = {.relativePath = "fixture/RevMat.slang", .entry = "FSMain"};
        tech.aliases                             = {{"tint", "gMat.tint"}};
        tech.renderState.depthStencil.depthTest  = true;
        tech.renderState.depthStencil.depthWrite = true;
        tech.renderState.depthStencil.compareOp  = CompareOp::LESS_OR_EQUAL;
        data.techniques.push_back(std::move(tech));

        data.properties.push_back({"tint", MaterialPropertyType::FLOAT4, tint});
        if (texId) {
            data.properties.push_back({"albedoTex", MaterialPropertyType::TEXTURE2D, texId});
        }
        return asset;
    }

    std::shared_ptr<InMemoryTestAsset<Mesh>> MakeCubeMeshAsset(const Uuid &id, uint64_t rev, float cubeSize, const Uuid &defaultMaterial = {})
    {
        auto                  asset   = std::make_shared<InMemoryTestAsset<Mesh>>(id, rev);
        auto                 &data    = asset->Data();
        const GeometryStreams streams = GenerateCube(cubeSize);
        data                          = {};
        data.version                  = MeshAssetData::CURRENT_VERSION;
        data.vertexCount              = static_cast<uint32_t>(streams.positions.size());
        data.vertexStride             = sizeof(Vector3);
        data.vertexSize               = static_cast<uint64_t>(streams.positions.size()) * sizeof(Vector3);
        data.vertexOffset             = 0u;
        data.vertexData.resize(static_cast<size_t>(data.vertexSize));
        std::memcpy(data.vertexData.data(), streams.positions.data(), static_cast<size_t>(data.vertexSize));

        std::vector<uint16_t> idx16;
        idx16.reserve(streams.indices.size());
        for (const uint32_t idx : streams.indices) {
            idx16.push_back(static_cast<uint16_t>(idx));
        }
        data.indexCount  = static_cast<uint32_t>(idx16.size());
        data.indexType   = static_cast<uint32_t>(IndexType::U16);
        data.indexSize   = static_cast<uint64_t>(idx16.size()) * sizeof(uint16_t);
        data.indexOffset = data.vertexSize;
        data.indexData.resize(static_cast<size_t>(data.indexSize));
        std::memcpy(data.indexData.data(), idx16.data(), static_cast<size_t>(data.indexSize));

        data.attributes.push_back({.semantic      = static_cast<uint8_t>(VertexSemantic::POSITION),
                                   .semanticIndex = 0u,
                                   .reserved      = 0u,
                                   .format        = static_cast<uint32_t>(Format::F_RGB32),
                                   .offset        = 0u});
        data.subMeshes.push_back({.indexOffset = 0u, .indexCount = data.indexCount, .materialIndex = 0u});
        if (defaultMaterial) {
            data.materials.push_back(defaultMaterial);
        }
        const float half = cubeSize * 0.5f;
        data.bounds      = BoundingBoxSphere{{0.f, 0.f, 0.f}, {half, half, half}};

        std::vector<uint8_t> bulk(static_cast<size_t>(data.vertexSize + data.indexSize));
        std::memcpy(bulk.data(), data.vertexData.data(), static_cast<size_t>(data.vertexSize));
        std::memcpy(bulk.data() + data.indexOffset, data.indexData.data(), static_cast<size_t>(data.indexSize));
        asset->AddBulk(bulk.data(), bulk.size());
        return asset;
    }

    std::shared_ptr<InMemoryTestAsset<Mesh>> MakeSkinnedCubeMeshAsset(const Uuid &id, uint64_t rev)
    {
        auto  asset          = std::make_shared<InMemoryTestAsset<Mesh>>(id, rev);
        auto &data           = asset->Data();
        data                 = ScenePrimitiveMesh(ScenePrimitive::CUBE);
        const auto positions = data.vertexData;
        data.skinInput       = {123u, {"root"}};
        data.slotBounds      = {{true, data.bounds.ToAABB()}};
        data.vertexStride    = 32u;
        data.vertexSize      = static_cast<uint64_t>(data.vertexCount) * data.vertexStride;
        data.vertexOffset    = 0u;
        data.vertexData.assign(static_cast<size_t>(data.vertexSize), 0u);
        data.attributes.push_back({static_cast<uint8_t>(VertexSemantic::JOINTS), 0u, 0u, static_cast<uint32_t>(Format::U_RGBA8), 12u});
        data.attributes.push_back({static_cast<uint8_t>(VertexSemantic::WEIGHTS), 0u, 0u, static_cast<uint32_t>(Format::F_RGBA32), 16u});
        for (uint32_t i = 0u; i < data.vertexCount; ++i) {
            auto *vertex = data.vertexData.data() + static_cast<size_t>(i) * data.vertexStride;
            std::memcpy(vertex, positions.data() + static_cast<size_t>(i) * sizeof(Vector3), sizeof(Vector3));
            const float weight = 1.f;
            std::memcpy(vertex + 16, &weight, sizeof(weight));
        }
        data.indexOffset = data.vertexSize;
        std::vector<uint8_t> bulk(static_cast<size_t>(data.vertexSize + data.indexSize));
        std::memcpy(bulk.data(), data.vertexData.data(), static_cast<size_t>(data.vertexSize));
        std::memcpy(bulk.data() + data.indexOffset, data.indexData.data(), static_cast<size_t>(data.indexSize));
        asset->AddBulk(bulk.data(), bulk.size());
        return asset;
    }

    std::shared_ptr<InMemoryTestAsset<Skin>> MakeSkinAsset(const Uuid &id, uint64_t rev, float translateX)
    {
        auto asset                 = std::make_shared<InMemoryTestAsset<Skin>>(id, rev);
        asset->Data().binding.input = {123u, {"root"}};
        Matrix4 ibm                = Matrix4::Identity();
        ibm.v[12]                  = translateX;
        asset->Data().binding.binds = {{ibm, "root", 0u}};
        return asset;
    }

    template <typename T>
    std::vector<T> ExtractCommands(const FramePacket &packet)
    {
        std::vector<T> out;
        for (const auto &cmd : packet.commands) {
            if (const auto *typed = std::get_if<T>(&cmd)) {
                out.push_back(*typed);
            }
        }
        return out;
    }

    FramePacket SyncBridge(RenderSceneBridge &bridge, SceneId scene, uint64_t &sequence)
    {
        FramePacket packet;
        packet.sequence = ++sequence;
        EXPECT_FALSE(bridge.Append(packet, scene).has_value());
        return packet;
    }

    class FeederRevisionStabilityBlindTest : public ::testing::Test {
    protected:
        void SetUp() override
        {
            savedRigSource = Interface<ISkeletalRigSource>::Get()->GetApi();
            AssetExecutor::Get()->WaitForAll();
            ASSERT_TRUE(AssetManager::Get()->ResetRuntimeState());
            BulkIoService::Get()->EvictAllHandles();
        }

        void TearDown() override
        {
            const auto *currentRig = Interface<ISkeletalRigSource>::Get()->GetApi();
            if (currentRig != savedRigSource) {
                if (currentRig != nullptr) {
                    Interface<ISkeletalRigSource>::Get()->UnRegister();
                }
                if (savedRigSource != nullptr) {
                    Interface<ISkeletalRigSource>::Get()->Register(*savedRigSource);
                }
            }
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            BulkIoService::Get()->EvictAllHandles();
        }

        ISkeletalRigSource *savedRigSource = nullptr;
    };

} // namespace

TEST_F(FeederRevisionStabilityBlindTest, InvalidateReloadProducesExactlyOneFullSyncAndPreservesObserverGeneration)
{
    ScopedMockCompiler compilerScope;
    const auto         host = RenderResourceHost::Create();

    const Uuid texId  = Uuid::Create();
    const Uuid matId  = Uuid::Create();
    const Uuid meshId = Uuid::Create();

    std::mutex                         storeMutex;
    std::unordered_map<Uuid, AssetPtr> store;
    store[texId]  = MakeTextureAsset(texId, 1u, 0x30u);
    store[matId]  = MakeMaterialAsset(matId, 1u, texId, Vector4{0.8f, 0.2f, 0.2f, 1.f});
    store[meshId] = MakeCubeMeshAsset(meshId, 1u, 1.0f, matId);

    const auto feeder = std::make_shared<AssetResourceFeeder>(
        host, MakeMockShaderResources(),
        [&](const Uuid &id) -> AssetPtr {
            std::lock_guard<std::mutex> lock(storeMutex);
            const auto                  it = store.find(id);
            return it != store.end() ? it->second : AssetPtr{};
        });

    WorldPtr world = World::CreateWorld();
    Actor   *actor = world->CreateActor("StaticBox");
    auto    *comp  = actor->AddComponent<StaticMeshComponent>();
    ASSERT_NE(comp, nullptr);
    comp->SetMeshUuid(meshId);
    comp->SetMaterialUuid(matId);

    const RendererInfo   info{.backend = API::VULKAN};
    RenderSceneBridge    bridge(info, feeder);
    SyncCountingObserver observer;
    bridge.SetObserver(&observer);
    bridge.SetWorld(world.Get());

    uint64_t sequence = 0u;

    // Frame 1: initial full sync populates entity and geometry tracker.
    const auto frame1 = SyncBridge(bridge, kMainScene, sequence);
    ASSERT_EQ(ExtractCommands<CreateRenderEntity>(frame1).size(), 1u);
    EXPECT_EQ(observer.fullSyncs, 1u);
    EXPECT_EQ(observer.fullSyncEnds, 1u);
    EXPECT_EQ(observer.incSyncs, 0u);
    ASSERT_EQ(observer.recordsByActor[actor->GetUuid()].size(), 1u);
    EXPECT_EQ(observer.recordsByActor[actor->GetUuid()][0].state, SceneActorGeometryState::READY);

    // Frame 2: steady state must run incremental sync with zero actors evaluated.
    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(observer.fullSyncs, 1u);
    EXPECT_EQ(observer.incSyncs, 1u);
    EXPECT_EQ(observer.incSyncEnds, 1u);
    EXPECT_EQ(bridge.LastAppendEvaluatedActorCount(), 0u);

    // Case 1: Mesh invalidation triggers exactly one full sync on Frame 3 and stays stable on Frame 4+.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[meshId] = MakeCubeMeshAsset(meshId, 2u, 2.0f, matId);
    }
    const uint64_t revBeforeMeshInv = feeder->Revision();
    feeder->Invalidate(meshId);
    const uint64_t revAfterMeshInv = feeder->Revision();
    EXPECT_GT(revAfterMeshInv, revBeforeMeshInv);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMeshInv);
    EXPECT_EQ(observer.fullSyncs, 2u);
    EXPECT_EQ(observer.geometryGeneration, 2u);
    EXPECT_EQ(observer.incSyncs, 1u);
    EXPECT_EQ(observer.lastFullSyncRevision, revAfterMeshInv);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMeshInv);
    EXPECT_EQ(observer.fullSyncs, 2u);
    EXPECT_EQ(observer.geometryGeneration, 2u);
    EXPECT_EQ(observer.incSyncs, 2u);
    EXPECT_EQ(observer.lastIncSyncRevision, revAfterMeshInv);

    // Frame 5 confirms steady state persists without deferred phantom syncs.
    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(observer.fullSyncs, 2u);
    EXPECT_EQ(observer.incSyncs, 3u);

    // Case 2: Material invalidation produces exactly one full sync and zero phantom Frame N+1 full sync.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[matId] = MakeMaterialAsset(matId, 2u, texId, Vector4{0.2f, 0.9f, 0.3f, 1.f});
    }
    feeder->Invalidate(matId);
    const uint64_t revAfterMatInv = feeder->Revision();
    EXPECT_GT(revAfterMatInv, revAfterMeshInv);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMatInv);
    EXPECT_EQ(observer.fullSyncs, 3u);
    EXPECT_EQ(observer.geometryGeneration, 3u);
    EXPECT_EQ(observer.incSyncs, 3u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMatInv);
    EXPECT_EQ(observer.fullSyncs, 3u);
    EXPECT_EQ(observer.geometryGeneration, 3u);
    EXPECT_EQ(observer.incSyncs, 4u);

    // Case 3: Texture invalidation produces exactly one full sync and zero phantom Frame N+1 full sync.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[texId] = MakeTextureAsset(texId, 2u, 0xCCu);
    }
    feeder->Invalidate(texId);
    const uint64_t revAfterTexInv = feeder->Revision();
    EXPECT_GT(revAfterTexInv, revAfterMatInv);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterTexInv);
    EXPECT_EQ(observer.fullSyncs, 4u);
    EXPECT_EQ(observer.geometryGeneration, 4u);
    EXPECT_EQ(observer.incSyncs, 4u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterTexInv);
    EXPECT_EQ(observer.fullSyncs, 4u);
    EXPECT_EQ(observer.geometryGeneration, 4u);
    EXPECT_EQ(observer.incSyncs, 5u);

    bridge.SetObserver(nullptr);
}

TEST_F(FeederRevisionStabilityBlindTest, DirtyReloadFailureEraseDoesNotBumpRevision)
{
    ScopedMockCompiler compilerScope;
    const auto         host = RenderResourceHost::Create();

    const Uuid texId  = Uuid::Create();
    const Uuid matId  = Uuid::Create();
    const Uuid meshId = Uuid::Create();

    std::mutex                         storeMutex;
    std::unordered_map<Uuid, AssetPtr> store;
    store[texId]  = MakeTextureAsset(texId, 1u, 0x44u);
    store[matId]  = MakeMaterialAsset(matId, 1u, texId, Vector4{0.5f, 0.5f, 0.9f, 1.f});
    store[meshId] = MakeCubeMeshAsset(meshId, 1u, 1.0f, matId);

    const auto feeder = std::make_shared<AssetResourceFeeder>(
        host, MakeMockShaderResources(),
        [&](const Uuid &id) -> AssetPtr {
            std::lock_guard<std::mutex> lock(storeMutex);
            const auto                  it = store.find(id);
            return it != store.end() ? it->second : AssetPtr{};
        });

    WorldPtr world = World::CreateWorld();
    Actor   *actor = world->CreateActor("FailureEraseBox");
    auto    *comp  = actor->AddComponent<StaticMeshComponent>();
    ASSERT_NE(comp, nullptr);
    comp->SetMeshUuid(meshId);
    comp->SetMaterialUuid(matId);

    const RendererInfo   info{.backend = API::VULKAN};
    RenderSceneBridge    bridge(info, feeder);
    SyncCountingObserver observer;
    bridge.SetObserver(&observer);
    bridge.SetWorld(world.Get());

    uint64_t sequence = 0u;
    (void)SyncBridge(bridge, kMainScene, sequence);
    ASSERT_EQ(observer.fullSyncs, 1u);
    (void)SyncBridge(bridge, kMainScene, sequence);
    ASSERT_EQ(observer.incSyncs, 1u);

    // Subcase A: Break mesh loader so dirty sceneMeshCache entry fails and is erased.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store.erase(meshId);
    }
    feeder->Invalidate(meshId);
    const uint64_t revAfterMeshBreak = feeder->Revision();

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMeshBreak);
    EXPECT_EQ(observer.fullSyncs, 2u);
    EXPECT_EQ(observer.incSyncs, 1u);
    EXPECT_FALSE(bridge.GetIssues().empty());

    // Frame N+1 and N+2 must stay incremental with zero phantom full sync loop.
    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMeshBreak);
    EXPECT_EQ(observer.fullSyncs, 2u);
    EXPECT_EQ(observer.incSyncs, 2u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMeshBreak);
    EXPECT_EQ(observer.fullSyncs, 2u);
    EXPECT_EQ(observer.incSyncs, 3u);

    // Recover mesh, then break material loader so dirty geometry re-resolve fails via material error.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[meshId] = MakeCubeMeshAsset(meshId, 2u, 1.5f, matId);
    }
    feeder->Invalidate(meshId);
    const uint64_t revAfterRecover = feeder->Revision();
    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterRecover);
    EXPECT_EQ(observer.fullSyncs, 3u);
    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(observer.fullSyncs, 3u);
    EXPECT_EQ(observer.incSyncs, 4u);

    // Subcase B: Break material loader and invalidate matId.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store.erase(matId);
    }
    feeder->Invalidate(matId);
    const uint64_t revAfterMatBreak = feeder->Revision();

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMatBreak);
    EXPECT_EQ(observer.fullSyncs, 4u);
    EXPECT_EQ(observer.incSyncs, 4u);
    EXPECT_FALSE(bridge.GetIssues().empty());

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMatBreak);
    EXPECT_EQ(observer.fullSyncs, 4u);
    EXPECT_EQ(observer.incSyncs, 5u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterMatBreak);
    EXPECT_EQ(observer.fullSyncs, 4u);
    EXPECT_EQ(observer.incSyncs, 6u);

    bridge.SetObserver(nullptr);
}

TEST_F(FeederRevisionStabilityBlindTest, SkeletalDirtyReloadAndFailureEraseKeepRevisionStable)
{
    ScopedSlangCompiler compilerScope;
    ControlledRigSource rigSource;
    ScopedRigSource     rigReg(rigSource);

    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    const Uuid meshId        = Uuid::Create();
    const Uuid skinId        = Uuid::Create();
    const Uuid rigId         = Uuid::Create();
    const Uuid initialRigGen = Uuid::Create();

    SkeletalRigLayoutResult rigLayout;
    rigLayout.state                        = SkeletalPoseState::Ready;
    rigLayout.version                      = {rigId, initialRigGen, 1u, 777u};
    rigLayout.targetLayout.signature       = 777u;
    rigLayout.targetLayout.paths           = {"root"};
    rigLayout.targetLayout.referenceModels = {Matrix4::Identity()};
    rigSource.rigs[rigId]                  = rigLayout;

    std::mutex                         storeMutex;
    std::unordered_map<Uuid, AssetPtr> store;
    store[meshId] = MakeSkinnedCubeMeshAsset(meshId, 1u);
    store[skinId] = MakeSkinAsset(skinId, 1u, 0.f);

    const auto feeder = CreateTestSceneAssetSource(files, [&](const Uuid &id) -> AssetPtr {
        std::lock_guard<std::mutex> lock(storeMutex);
        const auto                  it = store.find(id);
        return it != store.end() ? it->second : AssetPtr{};
    });

    WorldPtr world = World::CreateWorld();
    Actor   *actor = world->CreateActor("SkinnedActor");
    auto    *skel  = actor->AddComponent<SkeletalMeshComponent>();
    ASSERT_NE(skel, nullptr);
    skel->SetMeshUuid(meshId);
    skel->SetSkinUuid(skinId);
    skel->SetSkeletonUuid(rigId);

    const RendererInfo   info{.backend = API::VULKAN, .inflightFrames = 1u};
    RenderSceneBridge    bridge(info, feeder);
    SyncCountingObserver observer;
    bridge.SetObserver(&observer);
    bridge.SetWorld(world.Get());

    uint64_t   sequence = 0u;
    const auto frame1   = SyncBridge(bridge, kMainScene, sequence);
    ASSERT_EQ(ExtractCommands<CreateRenderEntity>(frame1).size(), 1u);
    EXPECT_EQ(observer.fullSyncs, 1u);
    EXPECT_EQ(observer.incSyncs, 0u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(observer.fullSyncs, 1u);
    EXPECT_EQ(observer.incSyncs, 1u);

    // Subcase A: Dirty skeletal reload via Invalidate(skinId).
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[skinId] = MakeSkinAsset(skinId, 2u, 1.5f);
    }
    feeder->Invalidate(skinId);
    const uint64_t revAfterSkinInv = feeder->Revision();

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterSkinInv);
    EXPECT_EQ(observer.fullSyncs, 2u);
    EXPECT_EQ(observer.incSyncs, 1u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterSkinInv);
    EXPECT_EQ(observer.fullSyncs, 2u);
    EXPECT_EQ(observer.incSyncs, 2u);

    // Subcase B: Dirty skeletal reload via ISkeletalRigSource change serial bump.
    auto updatedRig                                       = rigLayout;
    updatedRig.version.generation                         = Uuid::Create();
    updatedRig.version.revision                           = 2u;
    updatedRig.targetLayout.referenceModels.front().v[12] = -2.0f;
    rigSource.rigs[rigId]                                 = updatedRig;
    ++rigSource.changeSerial;
    const uint64_t revAfterRigBump = feeder->Revision();
    EXPECT_GT(revAfterRigBump, revAfterSkinInv);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterRigBump);
    EXPECT_EQ(observer.fullSyncs, 3u);
    EXPECT_EQ(observer.incSyncs, 2u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterRigBump);
    EXPECT_EQ(observer.fullSyncs, 3u);
    EXPECT_EQ(observer.incSyncs, 3u);

    // Subcase C: Failed dirty skeletal reload (missing skin) erases skeletalCache entry without bumping Revision.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store.erase(skinId);
    }
    feeder->Invalidate(skinId);
    const uint64_t revAfterSkinErase = feeder->Revision();

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterSkinErase);
    EXPECT_EQ(observer.fullSyncs, 4u);
    EXPECT_EQ(observer.incSyncs, 3u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterSkinErase);
    EXPECT_EQ(observer.fullSyncs, 4u);
    EXPECT_EQ(observer.incSyncs, 4u);

    // Subcase D: Restore skin then break rig layout via rig serial bump; failure erase keeps Revision stable.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[skinId] = MakeSkinAsset(skinId, 3u, 0.5f);
    }
    feeder->Invalidate(skinId);
    (void)SyncBridge(bridge, kMainScene, sequence);
    ASSERT_EQ(observer.fullSyncs, 5u);
    (void)SyncBridge(bridge, kMainScene, sequence);
    ASSERT_EQ(observer.incSyncs, 5u);

    rigSource.rigs.erase(rigId);
    ++rigSource.changeSerial;
    const uint64_t revAfterRigFail = feeder->Revision();

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterRigFail);
    EXPECT_EQ(observer.fullSyncs, 6u);
    EXPECT_EQ(observer.incSyncs, 5u);

    (void)SyncBridge(bridge, kMainScene, sequence);
    EXPECT_EQ(feeder->Revision(), revAfterRigFail);
    EXPECT_EQ(observer.fullSyncs, 6u);
    EXPECT_EQ(observer.incSyncs, 6u);

    bridge.SetObserver(nullptr);
}

TEST_F(FeederRevisionStabilityBlindTest, MultipleBridgesSharingFeederEachSyncOnceWithoutPhantomLoop)
{
    ScopedMockCompiler compilerScope;
    const auto         host = RenderResourceHost::Create();

    const Uuid texId  = Uuid::Create();
    const Uuid matId  = Uuid::Create();
    const Uuid meshId = Uuid::Create();

    std::mutex                         storeMutex;
    std::unordered_map<Uuid, AssetPtr> store;
    store[texId]  = MakeTextureAsset(texId, 1u, 0x18u);
    store[matId]  = MakeMaterialAsset(matId, 1u, texId, Vector4{0.9f, 0.7f, 0.1f, 1.f});
    store[meshId] = MakeCubeMeshAsset(meshId, 1u, 1.0f, matId);

    const auto feeder = std::make_shared<AssetResourceFeeder>(
        host, MakeMockShaderResources(),
        [&](const Uuid &id) -> AssetPtr {
            std::lock_guard<std::mutex> lock(storeMutex);
            const auto                  it = store.find(id);
            return it != store.end() ? it->second : AssetPtr{};
        });

    WorldPtr worldMain    = World::CreateWorld();
    WorldPtr worldPreview = World::CreateWorld();

    auto *mainActor = worldMain->CreateActor("MainViewportActor");
    auto *mainComp  = mainActor->AddComponent<StaticMeshComponent>();
    ASSERT_NE(mainComp, nullptr);
    mainComp->SetMeshUuid(meshId);
    mainComp->SetMaterialUuid(matId);

    auto *previewActor = worldPreview->CreateActor("PreviewViewportActor");
    auto *previewComp  = previewActor->AddComponent<StaticMeshComponent>();
    ASSERT_NE(previewComp, nullptr);
    previewComp->SetMeshUuid(meshId);
    previewComp->SetMaterialUuid(matId);

    const RendererInfo   info{.backend = API::VULKAN};
    RenderSceneBridge    bridgeMain(info, feeder);
    RenderSceneBridge    bridgePreview(info, feeder);
    SyncCountingObserver obsMain;
    SyncCountingObserver obsPreview;
    bridgeMain.SetObserver(&obsMain);
    bridgePreview.SetObserver(&obsPreview);
    bridgeMain.SetWorld(worldMain.Get());
    bridgePreview.SetWorld(worldPreview.Get());

    uint64_t seqMain    = 0u;
    uint64_t seqPreview = 0u;

    // Initial full sync + steady-state incremental sync for both bridges.
    (void)SyncBridge(bridgeMain, kMainScene, seqMain);
    (void)SyncBridge(bridgeMain, kMainScene, seqMain);
    ASSERT_EQ(obsMain.fullSyncs, 1u);
    ASSERT_EQ(obsMain.incSyncs, 1u);

    (void)SyncBridge(bridgePreview, kPreviewScene, seqPreview);
    (void)SyncBridge(bridgePreview, kPreviewScene, seqPreview);
    ASSERT_EQ(obsPreview.fullSyncs, 1u);
    ASSERT_EQ(obsPreview.incSyncs, 1u);

    // Mutate meshId and invalidate once on the shared feeder.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[meshId] = MakeCubeMeshAsset(meshId, 2u, 3.0f, matId);
    }
    feeder->Invalidate(meshId);
    const uint64_t revV2 = feeder->Revision();

    // Bridge 1 consumes the dirty cache on Frame N (1 full sync) and runs incremental on Frame N+1.
    (void)SyncBridge(bridgeMain, kMainScene, seqMain);
    EXPECT_EQ(feeder->Revision(), revV2);
    EXPECT_EQ(obsMain.fullSyncs, 2u);
    EXPECT_EQ(obsMain.incSyncs, 1u);
    EXPECT_EQ(obsMain.lastFullSyncRevision, revV2);

    (void)SyncBridge(bridgeMain, kMainScene, seqMain);
    EXPECT_EQ(feeder->Revision(), revV2);
    EXPECT_EQ(obsMain.fullSyncs, 2u);
    EXPECT_EQ(obsMain.incSyncs, 2u);
    EXPECT_EQ(obsMain.lastIncSyncRevision, revV2);

    // Bridge 2 has not synced yet; it must still observe revV2 and execute exactly one full sync.
    EXPECT_EQ(obsPreview.fullSyncs, 1u);
    (void)SyncBridge(bridgePreview, kPreviewScene, seqPreview);
    EXPECT_EQ(feeder->Revision(), revV2);
    EXPECT_EQ(obsPreview.fullSyncs, 2u);
    EXPECT_EQ(obsPreview.incSyncs, 1u);
    EXPECT_EQ(obsPreview.lastFullSyncRevision, revV2);

    // Bridge 2 Frame N+1 runs incremental, and Bridge 1 remains unaffected.
    (void)SyncBridge(bridgePreview, kPreviewScene, seqPreview);
    EXPECT_EQ(feeder->Revision(), revV2);
    EXPECT_EQ(obsPreview.fullSyncs, 2u);
    EXPECT_EQ(obsPreview.incSyncs, 2u);
    EXPECT_EQ(obsPreview.lastIncSyncRevision, revV2);

    (void)SyncBridge(bridgeMain, kMainScene, seqMain);
    EXPECT_EQ(obsMain.fullSyncs, 2u);
    EXPECT_EQ(obsMain.incSyncs, 3u);

    // Failure-erase path across shared feeder: each bridge observes exactly one full sync, zero phantom loops.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store.erase(meshId);
    }
    feeder->Invalidate(meshId);
    const uint64_t revFail = feeder->Revision();
    EXPECT_GT(revFail, revV2);

    (void)SyncBridge(bridgeMain, kMainScene, seqMain);
    EXPECT_EQ(feeder->Revision(), revFail);
    EXPECT_EQ(obsMain.fullSyncs, 3u);
    (void)SyncBridge(bridgeMain, kMainScene, seqMain);
    EXPECT_EQ(feeder->Revision(), revFail);
    EXPECT_EQ(obsMain.fullSyncs, 3u);
    EXPECT_EQ(obsMain.incSyncs, 4u);

    (void)SyncBridge(bridgePreview, kPreviewScene, seqPreview);
    EXPECT_EQ(feeder->Revision(), revFail);
    EXPECT_EQ(obsPreview.fullSyncs, 3u);
    (void)SyncBridge(bridgePreview, kPreviewScene, seqPreview);
    EXPECT_EQ(feeder->Revision(), revFail);
    EXPECT_EQ(obsPreview.fullSyncs, 3u);
    EXPECT_EQ(obsPreview.incSyncs, 3u);

    bridgeMain.SetObserver(nullptr);
    bridgePreview.SetObserver(nullptr);
}
