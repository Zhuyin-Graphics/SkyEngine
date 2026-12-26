#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceTypes.h>
#include <aurora/renderer/RendererTypes.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/asset/AssetBulkCodec.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
#include <framework/serialization/BinaryArchive.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    struct TempDirGuard {
        std::filesystem::path root;

        explicit TempDirGuard(const char *prefix)
            : root(std::filesystem::temp_directory_path() / (std::string(prefix) + Uuid::Create().ToString()))
        {
            std::error_code ec;
            std::filesystem::create_directories(root, ec);
        }

        ~TempDirGuard()
        {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }

        TempDirGuard(const TempDirGuard &)            = delete;
        TempDirGuard &operator=(const TempDirGuard &) = delete;
    };

    MeshAssetData MakeValidMeshAssetData(uint64_t &outTotalBulk)
    {
        MeshAssetData data;
        data.version      = MeshAssetData::CURRENT_VERSION;
        data.vertexStride = 32;
        data.vertexCount  = 4;
        data.vertexOffset = 0;
        data.vertexSize   = 128;

        data.attributes = {
            MeshVertexAttributeData{static_cast<uint8_t>(VertexSemantic::POSITION), 0, 0, static_cast<uint32_t>(Format::F_RGB32), 0},
            MeshVertexAttributeData{static_cast<uint8_t>(VertexSemantic::NORMAL), 0, 0, static_cast<uint32_t>(Format::F_RGB32), 12},
            MeshVertexAttributeData{static_cast<uint8_t>(VertexSemantic::UV1), 0, 0, static_cast<uint32_t>(Format::F_RG32), 24},
        };

        data.indexType   = static_cast<uint32_t>(IndexType::U32);
        data.indexCount  = 6;
        data.indexOffset = 128;
        data.indexSize   = 24;

        data.subMeshes.push_back(MeshSubMeshData{0, 6, 0});
        data.materials.push_back(Uuid::CreateWithSeed(101));
        data.materials.push_back(Uuid::CreateWithSeed(102));

        data.bounds.center = Vector3(1.f, 2.f, 3.f);
        data.bounds.extent = Vector3(4.f, 5.f, 6.f);

        MeshLodData lod1;
        lod1.distance    = 25.f;
        lod1.indexOffset = 152;
        lod1.indexSize   = 12;
        lod1.indexCount  = 3;
        lod1.subMeshes.push_back(MeshSubMeshData{0, 3, 0});
        data.extraLods.push_back(lod1);

        MeshLodData lod2;
        lod2.distance    = 60.f;
        lod2.indexOffset = 164;
        lod2.indexSize   = 12;
        lod2.indexCount  = 3;
        lod2.subMeshes.push_back(MeshSubMeshData{0, 3, 0});
        data.extraLods.push_back(lod2);

        outTotalBulk = 176;
        return data;
    }

    std::vector<uint8_t> SerializeMeshData(const MeshAssetData &data)
    {
        OMemoryArchive      mem;
        BinaryOutputArchive out(mem);
        data.Save(out);
        EXPECT_TRUE(out.IsValid());
        const auto *raw = reinterpret_cast<const uint8_t *>(mem.Data());
        return std::vector<uint8_t>(raw, raw + mem.Size());
    }

    bool FindFirstDiffOffset(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, size_t &outOffset)
    {
        const size_t minLen = std::min(a.size(), b.size());
        for (size_t i = 0; i < minLen; ++i) {
            if (a[i] != b[i]) {
                outOffset = i;
                return true;
            }
        }
        return false;
    }

    void ExpectMeshStateUnchanged(const MeshAssetData &actual, const MeshAssetData &expected)
    {
        EXPECT_EQ(actual.version, expected.version);
        EXPECT_EQ(actual.vertexOffset, expected.vertexOffset);
        EXPECT_EQ(actual.vertexSize, expected.vertexSize);
        EXPECT_EQ(actual.vertexStride, expected.vertexStride);
        EXPECT_EQ(actual.vertexCount, expected.vertexCount);
        EXPECT_EQ(actual.indexOffset, expected.indexOffset);
        EXPECT_EQ(actual.indexSize, expected.indexSize);
        EXPECT_EQ(actual.indexCount, expected.indexCount);
        EXPECT_EQ(actual.indexType, expected.indexType);
        EXPECT_EQ(actual.IsLoadValid(), expected.IsLoadValid());
        EXPECT_EQ(actual.skinInput, expected.skinInput);
        EXPECT_EQ(actual.slotBounds.size(), expected.slotBounds.size());
        ASSERT_EQ(actual.attributes.size(), expected.attributes.size());
        for (size_t i = 0; i < actual.attributes.size(); ++i) {
            EXPECT_EQ(actual.attributes[i].semantic, expected.attributes[i].semantic);
            EXPECT_EQ(actual.attributes[i].semanticIndex, expected.attributes[i].semanticIndex);
            EXPECT_EQ(actual.attributes[i].reserved, expected.attributes[i].reserved);
            EXPECT_EQ(actual.attributes[i].format, expected.attributes[i].format);
            EXPECT_EQ(actual.attributes[i].offset, expected.attributes[i].offset);
        }
        ASSERT_EQ(actual.subMeshes.size(), expected.subMeshes.size());
        for (size_t i = 0; i < actual.subMeshes.size(); ++i) {
            EXPECT_EQ(actual.subMeshes[i].indexOffset, expected.subMeshes[i].indexOffset);
            EXPECT_EQ(actual.subMeshes[i].indexCount, expected.subMeshes[i].indexCount);
            EXPECT_EQ(actual.subMeshes[i].materialIndex, expected.subMeshes[i].materialIndex);
        }
        EXPECT_EQ(actual.materials, expected.materials);
        EXPECT_FLOAT_EQ(actual.bounds.center.x, expected.bounds.center.x);
        EXPECT_FLOAT_EQ(actual.bounds.center.y, expected.bounds.center.y);
        EXPECT_FLOAT_EQ(actual.bounds.center.z, expected.bounds.center.z);
        EXPECT_FLOAT_EQ(actual.bounds.extent.x, expected.bounds.extent.x);
        EXPECT_FLOAT_EQ(actual.bounds.extent.y, expected.bounds.extent.y);
        EXPECT_FLOAT_EQ(actual.bounds.extent.z, expected.bounds.extent.z);
        ASSERT_EQ(actual.extraLods.size(), expected.extraLods.size());
        for (size_t i = 0; i < actual.extraLods.size(); ++i) {
            EXPECT_FLOAT_EQ(actual.extraLods[i].distance, expected.extraLods[i].distance);
            EXPECT_EQ(actual.extraLods[i].indexOffset, expected.extraLods[i].indexOffset);
            EXPECT_EQ(actual.extraLods[i].indexSize, expected.extraLods[i].indexSize);
            EXPECT_EQ(actual.extraLods[i].indexCount, expected.extraLods[i].indexCount);
            EXPECT_EQ(actual.extraLods[i].subMeshes.size(), expected.extraLods[i].subMeshes.size());
        }
    }

    MeshAssetData LoadValidBaselineMesh(std::vector<uint8_t> &outValidBytes)
    {
        uint64_t   totalBulk = 0;
        const auto source    = MakeValidMeshAssetData(totalBulk);
        EXPECT_TRUE(static_cast<bool>(source.Validate())) << source.Validate().message;
        outValidBytes = SerializeMeshData(source);

        MeshAssetData      loaded;
        IMemoryArchive     mem(outValidBytes.data(), outValidBytes.size());
        BinaryInputArchive in(mem);
        loaded.Load(in);
        EXPECT_TRUE(in.IsValid());
        EXPECT_TRUE(loaded.IsLoadValid()) << loaded.validation.message;
        return loaded;
    }

    ImageAssetData MakeValidMipChainImage(uint64_t &outTotalBulk)
    {
        ImageAssetData data;
        data.version     = ImageAssetData::CURRENT_VERSION;
        data.format      = PixelFormat::RGBA8_UNORM;
        data.type        = ImageAssetType::TEXTURE_2D;
        data.width       = 4;
        data.height      = 4;
        data.depth       = 1;
        data.mipLevels   = 3;
        data.arrayLayers = 1;
        data.slices      = {
            ImageSliceHeader{0, 64, 0, 0, 0},
            ImageSliceHeader{64, 16, 1, 0, 0},
            ImageSliceHeader{80, 4, 2, 0, 0},
        };
        data.dataSize = 84;
        outTotalBulk  = 84;
        return data;
    }

    std::shared_ptr<const SceneImageResources> ResolveImageBlocking(ISceneResourceSource &source,
                                                                    const Uuid           &id,
                                                                    const RendererInfo   &info,
                                                                    SceneImageUsage       usage)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto result = source.ResolveImage(id, info, usage);
            if (const auto *resolved = std::get_if<std::shared_ptr<const SceneImageResources>>(&result)) {
                return *resolved;
            }
            if (std::holds_alternative<RendererError>(result)) {
                return nullptr;
            }
            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return nullptr;
    }

    std::vector<uint8_t> ExtractLatestTextureMip0Bytes(RenderResourceHost &host, const Uuid &texId)
    {
        std::vector<uint8_t> latest;
        for (const auto &op : host.DrainPendingOps()) {
            if ((op.kind == ResourceOpKind::CREATE_TEXTURE || op.kind == ResourceOpKind::HOT_RELOAD_TEXTURE) && op.assetKey == texId &&
                op.textureData && !op.textureData->mips.empty()) {
                latest = op.textureData->mips.front().bytes;
            }
        }
        return latest;
    }

    ShaderResources MakeEmptyShaderResources()
    {
        ShaderResources shaders;
        shaders.mode    = ShaderResourceMode::DEVELOPMENT;
        shaders.sources = std::make_shared<ShaderFileSystem>();
        return shaders;
    }

    class AuroraTextureBulkSessionFixture : public ::testing::Test {
    protected:
        void SetUp() override
        {
            AssetExecutor::Get()->WaitForAll();
            AssetManager::Get()->ResetRuntimeState();
            BulkIoService::Get()->EvictAllHandles();
        }

        void TearDown() override
        {
            AssetExecutor::Get()->WaitForAll();
            AssetManager::Get()->ResetRuntimeState();
            BulkIoService::Get()->EvictAllHandles();
        }

        std::shared_ptr<Asset<Texture>> PublishAndLoadTexture(const TempDirGuard         &dir,
                                                              const std::string          &bundleKey,
                                                              const Uuid                 &texId,
                                                              PixelFormat                 format,
                                                              uint32_t                    width,
                                                              uint32_t                    height,
                                                              const std::vector<uint8_t> &pixels)
        {
            const auto bundleFs = NativeFileSystem::Create(FilePath(dir.root / bundleKey));
            auto      *manager  = AssetManager::Get();
            manager->MountOrReplaceProductBundle(bundleFs, bundleKey);

            const auto rawBuild = manager->CreateBuildAsset(texId, Name(AssetTraits<Texture>::ASSET_TYPE.data()));
            EXPECT_NE(rawBuild, nullptr);
            if (!rawBuild) {
                return nullptr;
            }
            const auto buildAsset = std::static_pointer_cast<Asset<Texture>>(rawBuild);
            auto      &img        = buildAsset->Data();
            img.version           = ImageAssetData::CURRENT_VERSION;
            img.format            = format;
            img.type              = ImageAssetType::TEXTURE_2D;
            img.width             = width;
            img.height            = height;
            img.depth             = 1;
            img.mipLevels         = 1;
            img.arrayLayers       = 1;
            img.slices            = {ImageSliceHeader{0, static_cast<uint32_t>(pixels.size()), 0, 0, 0}};
            img.dataSize          = pixels.size();
            buildAsset->AddBulk(pixels.data(), pixels.size());

            const auto saveStatus = manager->SaveAsset(buildAsset, bundleKey);
            EXPECT_TRUE(saveStatus) << saveStatus.message;
            if (!saveStatus) {
                return nullptr;
            }

            const auto loaded = manager->LoadAsset<Texture>(texId, AssetLoadPolicy::ProductsOnly);
            EXPECT_NE(loaded, nullptr);
            if (!loaded) {
                return nullptr;
            }
            loaded->BlockUntilLoaded();
            EXPECT_TRUE(loaded->IsLoaded());
            return loaded;
        }
    };

} // namespace

TEST(AuroraMeshValidateBulkBlindTest, AcceptsValidVertexIndexAndLodSlices)
{
    uint64_t   totalBulk = 0;
    const auto data      = MakeValidMeshAssetData(totalBulk);
    EXPECT_TRUE(data.ValidateBulk(totalBulk));
    EXPECT_TRUE(data.ValidateBulk(totalBulk + 64));
}

TEST(AuroraMeshValidateBulkBlindTest, RejectsZeroByteAndOneByteTruncatedBulk)
{
    uint64_t   totalBulk = 0;
    const auto data      = MakeValidMeshAssetData(totalBulk);
    EXPECT_FALSE(data.ValidateBulk(0));
    EXPECT_FALSE(data.ValidateBulk(totalBulk - 1));
    EXPECT_FALSE(data.ValidateBulk(data.vertexSize - 1));
    EXPECT_FALSE(data.ValidateBulk(data.indexOffset + data.indexSize - 1));
}

TEST(AuroraMeshValidateBulkBlindTest, RejectsVertexAndIndexSliceOutOfBounds)
{
    uint64_t totalBulk = 0;
    {
        auto data         = MakeValidMeshAssetData(totalBulk);
        data.extraLods.clear();
        data.vertexOffset = 100;
        data.vertexSize   = 60;
        EXPECT_FALSE(data.ValidateBulk(159));
        EXPECT_TRUE(data.ValidateBulk(160));
    }
    {
        auto data        = MakeValidMeshAssetData(totalBulk);
        data.extraLods.clear();
        data.indexOffset = 128;
        data.indexSize   = 32;
        EXPECT_FALSE(data.ValidateBulk(159));
        EXPECT_TRUE(data.ValidateBulk(160));
    }
}

TEST(AuroraMeshValidateBulkBlindTest, RejectsExtraLodTruncatedOrPastEnd)
{
    uint64_t totalBulk = 0;
    auto     data      = MakeValidMeshAssetData(totalBulk);
    ASSERT_EQ(data.extraLods.size(), 2u);

    data.extraLods[1].indexOffset = 164;
    data.extraLods[1].indexSize   = 13;
    EXPECT_FALSE(data.ValidateBulk(totalBulk));

    // Zero-size slice with offset strictly past totalBulkSize still violates BulkSliceFits.
    data.extraLods[1].indexOffset = totalBulk + 1;
    data.extraLods[1].indexSize   = 0;
    EXPECT_FALSE(data.ValidateBulk(totalBulk));
}

TEST(AuroraMeshValidateBulkBlindTest, RejectsUint64OffsetPlusSizeOverflowAcrossAllSlices)
{
    const uint64_t kMax      = std::numeric_limits<uint64_t>::max();
    uint64_t       totalBulk = 0;
    {
        auto data         = MakeValidMeshAssetData(totalBulk);
        data.vertexOffset = kMax - 15u;
        data.vertexSize   = 32u;
        EXPECT_FALSE(data.ValidateBulk(kMax));
        EXPECT_FALSE(data.ValidateBulk(1024u));
    }
    {
        auto data        = MakeValidMeshAssetData(totalBulk);
        data.indexOffset = kMax - 7u;
        data.indexSize   = 16u;
        EXPECT_FALSE(data.ValidateBulk(kMax));
        EXPECT_FALSE(data.ValidateBulk(1024u));
    }
    {
        auto data                     = MakeValidMeshAssetData(totalBulk);
        data.extraLods[0].indexOffset = kMax - 3u;
        data.extraLods[0].indexSize   = 12u;
        EXPECT_FALSE(data.ValidateBulk(kMax));
        EXPECT_FALSE(data.ValidateBulk(1024u));
    }
}

TEST(AuroraMeshValidateBulkBlindTest, AssetHandlerValidateProductBulkDelegatesToMeshValidateBulk)
{
    uint64_t                 totalBulk = 0;
    Asset<Mesh>              asset;
    asset.Data() = MakeValidMeshAssetData(totalBulk);
    const AssetHandler<Mesh> handler;

    EXPECT_TRUE(handler.ValidateProductBulk(asset, totalBulk));
    EXPECT_FALSE(handler.ValidateProductBulk(asset, totalBulk - 1));
    EXPECT_FALSE(handler.ValidateProductBulk(asset, 0));
}

TEST(AuroraMeshLoadStagingBlindTest, DefaultConstructedMeshHasIsLoadValidFalseAndRemainsFalseAfterFailedLoad)
{
    std::vector<uint8_t> validBytes;
    const auto           baseline = LoadValidBaselineMesh(validBytes);
    ASSERT_TRUE(baseline.IsLoadValid());
    ASSERT_GT(validBytes.size(), 16u);

    MeshAssetData fresh;
    EXPECT_FALSE(fresh.IsLoadValid());
    EXPECT_EQ(fresh.vertexCount, 0u);
    EXPECT_TRUE(fresh.attributes.empty());
    EXPECT_TRUE(fresh.subMeshes.empty());
    EXPECT_TRUE(fresh.materials.empty());
    EXPECT_TRUE(fresh.extraLods.empty());

    // Empty stream leaves fresh default object invalid and untouched.
    {
        const std::vector<uint8_t> emptyBytes;
        IMemoryArchive             mem(emptyBytes.data(), emptyBytes.size());
        BinaryInputArchive         in(mem);
        fresh.Load(in);
        EXPECT_FALSE(in.IsValid());
        EXPECT_FALSE(fresh.IsLoadValid());
        EXPECT_EQ(fresh.vertexCount, 0u);
    }

    // Unsupported version leaves fresh default object invalid and untouched.
    {
        auto           badVerBytes = validBytes;
        const uint32_t badVer      = MeshAssetData::CURRENT_VERSION + 1u;
        std::memcpy(badVerBytes.data(), &badVer, sizeof(uint32_t));
        IMemoryArchive     mem(badVerBytes.data(), badVerBytes.size());
        BinaryInputArchive in(mem);
        fresh.Load(in);
        EXPECT_FALSE(in.IsValid());
        EXPECT_FALSE(fresh.IsLoadValid());
        EXPECT_EQ(fresh.vertexCount, 0u);
        EXPECT_TRUE(fresh.attributes.empty());
        EXPECT_TRUE(fresh.subMeshes.empty());
        EXPECT_TRUE(fresh.materials.empty());
        EXPECT_TRUE(fresh.extraLods.empty());
    }

    // Truncated stream leaves fresh default object invalid and untouched.
    {
        IMemoryArchive     mem(validBytes.data(), validBytes.size() / 2u);
        BinaryInputArchive in(mem);
        fresh.Load(in);
        EXPECT_FALSE(in.IsValid());
        EXPECT_FALSE(fresh.IsLoadValid());
        EXPECT_EQ(fresh.vertexCount, 0u);
        EXPECT_TRUE(fresh.attributes.empty());
        EXPECT_TRUE(fresh.subMeshes.empty());
        EXPECT_TRUE(fresh.materials.empty());
        EXPECT_TRUE(fresh.extraLods.empty());
    }

    // Garbage stream leaves fresh default object invalid and untouched.
    {
        const std::vector<uint8_t> garbage(128u, 0xFFu);
        IMemoryArchive             mem(garbage.data(), garbage.size());
        BinaryInputArchive         in(mem);
        fresh.Load(in);
        EXPECT_FALSE(in.IsValid());
        EXPECT_FALSE(fresh.IsLoadValid());
        EXPECT_EQ(fresh.vertexCount, 0u);
    }
}

TEST(AuroraMeshLoadStagingBlindTest, UnsupportedVersionAndEmptyStreamPreservePreExistingValidMesh)
{
    std::vector<uint8_t> validBytes;
    const auto           baseline = LoadValidBaselineMesh(validBytes);
    ASSERT_TRUE(baseline.IsLoadValid());
    ASSERT_GE(validBytes.size(), sizeof(uint32_t));

    // Empty stream.
    {
        auto                       target = baseline;
        const std::vector<uint8_t> emptyBytes;
        IMemoryArchive             mem(emptyBytes.data(), emptyBytes.size());
        BinaryInputArchive         in(mem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid());
        ExpectMeshStateUnchanged(target, baseline);
    }

    // Unsupported past and future versions.
    for (const uint32_t badVer : {0u, 1u, 6u, 8u, 99u, std::numeric_limits<uint32_t>::max()}) {
        auto patched = validBytes;
        std::memcpy(patched.data(), &badVer, sizeof(uint32_t));

        auto               target = baseline;
        IMemoryArchive     mem(patched.data(), patched.size());
        BinaryInputArchive in(mem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid()) << "version=" << badVer;
        ExpectMeshStateUnchanged(target, baseline);
    }
}

TEST(AuroraMeshLoadStagingBlindTest, TruncatedStreamsAtEveryStagePreservePreExistingValidMesh)
{
    std::vector<uint8_t> validBytes;
    const auto           baseline = LoadValidBaselineMesh(validBytes);
    ASSERT_TRUE(baseline.IsLoadValid());
    ASSERT_GT(validBytes.size(), 32u);

    std::vector<size_t> cuts = {1u, 3u, 4u, 8u, 16u, 32u, validBytes.size() / 4u, validBytes.size() / 2u,
                                (validBytes.size() * 3u) / 4u, validBytes.size() - 4u, validBytes.size() - 1u};
    for (size_t step = 0; step < validBytes.size(); step += std::max<size_t>(1u, validBytes.size() / 16u)) {
        cuts.push_back(step);
    }

    for (const size_t cut : cuts) {
        if (cut >= validBytes.size()) {
            continue;
        }
        auto               target = baseline;
        IMemoryArchive     mem(validBytes.data(), cut);
        BinaryInputArchive in(mem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid()) << "cut=" << cut;
        ExpectMeshStateUnchanged(target, baseline);
    }
}

TEST(AuroraMeshLoadStagingBlindTest, OversizedCountsAndInvalidPayloadsPreservePreExistingValidMesh)
{
    std::vector<uint8_t> validBytes;
    const auto           baseline = LoadValidBaselineMesh(validBytes);
    ASSERT_TRUE(baseline.IsLoadValid());

    const uint32_t kHugeCount = 0x7FFFFFFFu;

    // Differential serialization locates each array count field without assuming internal wire offsets.
    const auto patchArrayCountAndVerify = [&](MeshAssetData clearedCopy, const char *label) {
        const auto altBytes = SerializeMeshData(clearedCopy);
        size_t     diffOff  = 0;
        ASSERT_TRUE(FindFirstDiffOffset(validBytes, altBytes, diffOff)) << label;
        ASSERT_LE(diffOff + sizeof(uint32_t), altBytes.size()) << label;

        auto patched = altBytes;
        std::memcpy(patched.data() + diffOff, &kHugeCount, sizeof(uint32_t));

        auto               target = baseline;
        IMemoryArchive     mem(patched.data(), patched.size());
        BinaryInputArchive in(mem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid()) << label;
        ExpectMeshStateUnchanged(target, baseline);

        // Fresh target must also stay invalid and unallocated on OOM count.
        MeshAssetData      fresh;
        IMemoryArchive     freshMem(patched.data(), patched.size());
        BinaryInputArchive freshIn(freshMem);
        fresh.Load(freshIn);
        EXPECT_FALSE(freshIn.IsValid()) << label;
        EXPECT_FALSE(fresh.IsLoadValid()) << label;
    };

    {
        auto copy = baseline;
        copy.attributes.clear();
        patchArrayCountAndVerify(std::move(copy), "attributes_count");
    }
    {
        auto copy = baseline;
        copy.subMeshes.clear();
        patchArrayCountAndVerify(std::move(copy), "subMeshes_count");
    }
    {
        auto copy = baseline;
        copy.materials.clear();
        patchArrayCountAndVerify(std::move(copy), "materials_count");
    }
    {
        auto copy = baseline;
        copy.extraLods.clear();
        patchArrayCountAndVerify(std::move(copy), "extraLods_count");
    }

    // Payload with > MAX_EXTRA_LODS extra LOD entries must fail without mutating *this.
    {
        auto tooManyLods = baseline;
        tooManyLods.extraLods.resize(MeshAssetData::MAX_EXTRA_LODS + 1u, baseline.extraLods[0]);
        const auto         bytes  = SerializeMeshData(tooManyLods);
        auto               target = baseline;
        IMemoryArchive     mem(bytes.data(), bytes.size());
        BinaryInputArchive in(mem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid());
        ExpectMeshStateUnchanged(target, baseline);
    }

    // Payload failing MeshAssetData::Validate() (duplicate skin slot and mismatched slotBounds) preserves *this.
    {
        auto badSkin = baseline;
        badSkin.skinInput.slots = {"Root", "Root"};
        badSkin.slotBounds.resize(1u);
        ASSERT_FALSE(static_cast<bool>(badSkin.Validate()));
        const auto         bytes  = SerializeMeshData(badSkin);
        auto               target = baseline;
        IMemoryArchive     mem(bytes.data(), bytes.size());
        BinaryInputArchive in(mem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid());
        ExpectMeshStateUnchanged(target, baseline);
    }

    // All-0xFF garbage buffer preserves pre-existing valid mesh.
    {
        const std::vector<uint8_t> garbage(256u, 0xFFu);
        auto                       target = baseline;
        IMemoryArchive             mem(garbage.data(), garbage.size());
        BinaryInputArchive         in(mem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid());
        ExpectMeshStateUnchanged(target, baseline);
    }
}

TEST(AuroraMeshLoadStagingBlindTest, ValidLoadCleanlyReplacesPreExistingMeshState)
{
    std::vector<uint8_t> validBytesA;
    const auto           meshA = LoadValidBaselineMesh(validBytesA);
    ASSERT_EQ(meshA.extraLods.size(), 2u);

    MeshAssetData meshB;
    meshB.version      = MeshAssetData::CURRENT_VERSION;
    meshB.vertexStride = 12;
    meshB.vertexCount  = 3;
    meshB.vertexOffset = 0;
    meshB.vertexSize   = 36;
    meshB.attributes   = {
        MeshVertexAttributeData{static_cast<uint8_t>(VertexSemantic::POSITION), 0, 0, static_cast<uint32_t>(Format::F_RGB32), 0},
    };
    meshB.indexType   = static_cast<uint32_t>(IndexType::U16);
    meshB.indexCount  = 3;
    meshB.indexOffset = 36;
    meshB.indexSize   = 6;
    meshB.subMeshes   = {MeshSubMeshData{0, 3, 0}};
    meshB.materials   = {Uuid::CreateWithSeed(555)};
    const auto bytesB = SerializeMeshData(meshB);

    auto               target = meshA;
    IMemoryArchive     mem(bytesB.data(), bytesB.size());
    BinaryInputArchive in(mem);
    target.Load(in);

    EXPECT_TRUE(in.IsValid());
    EXPECT_TRUE(target.IsLoadValid()) << target.validation.message;
    EXPECT_EQ(target.vertexCount, 3u);
    EXPECT_EQ(target.vertexStride, 12u);
    ASSERT_EQ(target.attributes.size(), 1u);
    ASSERT_EQ(target.materials.size(), 1u);
    EXPECT_EQ(target.materials[0], meshB.materials[0]);
    EXPECT_TRUE(target.extraLods.empty());
}

TEST(AuroraImageValidateBulkBlindTest, AcceptsValidMipChainAndCubeSlices)
{
    uint64_t   totalBulk = 0;
    const auto mip2d     = MakeValidMipChainImage(totalBulk);
    EXPECT_TRUE(mip2d.ValidateBulk(totalBulk));
    EXPECT_TRUE(mip2d.ValidateBulk(totalBulk + 32));

    ImageAssetData cube;
    cube.version     = ImageAssetData::CURRENT_VERSION;
    cube.format      = PixelFormat::RGBA8_UNORM;
    cube.type        = ImageAssetType::TEXTURE_CUBE;
    cube.width       = 2;
    cube.height      = 2;
    cube.depth       = 1;
    cube.mipLevels   = 2;
    cube.arrayLayers = 6;
    uint32_t offset  = 0;
    for (uint32_t face = 0; face < 6; ++face) {
        cube.slices.push_back(ImageSliceHeader{offset, 16, 0, face, 0});
        offset += 16;
        cube.slices.push_back(ImageSliceHeader{offset, 4, 1, face, 0});
        offset += 4;
    }
    cube.dataSize = offset;
    EXPECT_TRUE(cube.ValidateBulk(offset));
    EXPECT_FALSE(cube.ValidateBulk(offset - 1));
    EXPECT_FALSE(cube.ValidateBulk(0));
}

TEST(AuroraImageValidateBulkBlindTest, RejectsZeroByteAndMipSliceTruncatedBulk)
{
    uint64_t   totalBulk = 0;
    const auto data      = MakeValidMipChainImage(totalBulk);
    EXPECT_FALSE(data.ValidateBulk(0));
    EXPECT_FALSE(data.ValidateBulk(totalBulk - 1));
    EXPECT_FALSE(data.ValidateBulk(64));

    auto pastEnd                 = data;
    pastEnd.slices.back().offset = static_cast<uint32_t>(totalBulk + 1);
    pastEnd.slices.back().size   = 0;
    EXPECT_FALSE(pastEnd.ValidateBulk(totalBulk));
}

TEST(AuroraImageValidateBulkBlindTest, RejectsOverflowingSliceOffsetsAnd32BitWraparound)
{
    const uint32_t kMax32 = std::numeric_limits<uint32_t>::max();
    ImageAssetData data;
    data.version     = ImageAssetData::CURRENT_VERSION;
    data.format      = PixelFormat::RGBA8_UNORM;
    data.type        = ImageAssetType::TEXTURE_2D;
    data.width       = 2;
    data.height      = 2;
    data.mipLevels   = 1;
    data.arrayLayers = 1;
    // If summed in uint32_t, (kMax32 - 15) + 32 wraps to 16 and would falsely fit in 4096.
    data.slices   = {ImageSliceHeader{kMax32 - 15u, 32u, 0, 0, 0}};
    data.dataSize = 32;

    EXPECT_FALSE(data.ValidateBulk(4096ull));
    EXPECT_FALSE(data.ValidateBulk(static_cast<uint64_t>(kMax32)));
    EXPECT_FALSE(data.ValidateBulk(static_cast<uint64_t>(kMax32) + 16ull));
    EXPECT_TRUE(data.ValidateBulk(static_cast<uint64_t>(kMax32) + 17ull));
}

TEST(AuroraImageValidateBulkBlindTest, AssetHandlerValidateProductBulkDelegatesToImageValidateBulk)
{
    uint64_t                    totalBulk = 0;
    Asset<Texture>              asset;
    asset.Data() = MakeValidMipChainImage(totalBulk);
    const AssetHandler<Texture> handler;

    EXPECT_TRUE(handler.ValidateProductBulk(asset, totalBulk));
    EXPECT_FALSE(handler.ValidateProductBulk(asset, totalBulk - 1));
    EXPECT_FALSE(handler.ValidateProductBulk(asset, 0));
}

TEST_F(AuroraTextureBulkSessionFixture, ResidentEventPreservesSharedTextureBulkForSiblingAndInvalidateSync)
{
    const TempDirGuard         dir("sky_aurora_resident_sync_");
    const Uuid                 texId  = Uuid::Create();
    const std::vector<uint8_t> pixels = {
        0x11, 0x22, 0x33, 0xFF, 0x44, 0x55, 0x66, 0xFF,
        0x77, 0x88, 0x99, 0xFF, 0xAA, 0xBB, 0xCC, 0xFF,
    };

    {
        const auto sharedTex = PublishAndLoadTexture(dir, "bundle_sync", texId, PixelFormat::RGBA8_UNORM, 2, 2, pixels);
        ASSERT_NE(sharedTex, nullptr);
        ASSERT_TRUE(sharedTex->HasBulk());
        ASSERT_EQ(sharedTex->GetBulkSize(), pixels.size());
        ASSERT_EQ(sharedTex->ReadBulk(0, pixels.size()), pixels);

        const auto loader = [sharedTex, texId](const Uuid &id) -> AssetPtr {
            return id == texId ? sharedTex : nullptr;
        };

        const auto hostPrimary   = RenderResourceHost::Create();
        const auto hostPreview   = RenderResourceHost::Create();
        const auto sourcePrimary = std::make_shared<AssetResourceFeeder>(
            hostPrimary, MakeEmptyShaderResources(), loader, nullptr, SceneMaterialCompilation::Synchronous);
        const auto sourcePreview = std::make_shared<AssetResourceFeeder>(
            hostPreview, MakeEmptyShaderResources(), loader, nullptr, SceneMaterialCompilation::Synchronous);
        ASSERT_NE(sourcePrimary, nullptr);
        ASSERT_NE(sourcePreview, nullptr);

        RendererInfo infoPrimary;
        infoPrimary.backend = API::VULKAN;

        const auto primaryRes = ResolveImageBlocking(*sourcePrimary, texId, infoPrimary, SceneImageUsage::MATERIAL);
        ASSERT_NE(primaryRes, nullptr);
        EXPECT_TRUE(primaryRes->texture.IsValid());
        EXPECT_EQ(ExtractLatestTextureMip0Bytes(*hostPrimary, texId), pixels);

        RenderSceneBridge    bridge(infoPrimary, sourcePrimary);
        ResourceStateChanged residentEvent;
        residentEvent.resource         = primaryRes->resource;
        residentEvent.state            = ResidencyState::RESIDENT;
        residentEvent.submissionSerial = 1;
        bridge.OnEvent(RendererEvent{residentEvent});
        sourcePrimary->OnResourceResident(primaryRes->resource);

        // Process-shared Asset<Texture> bulk must remain readable after GPU residency receipts.
        EXPECT_TRUE(sharedTex->HasBulk());
        EXPECT_EQ(sharedTex->GetBulkSize(), pixels.size());
        EXPECT_EQ(sharedTex->ReadBulk(0, pixels.size()), pixels);

        // Sibling viewport sharing the same Asset<Texture> must resolve cleanly.
        const auto previewRes = ResolveImageBlocking(*sourcePreview, texId, infoPrimary, SceneImageUsage::MATERIAL);
        ASSERT_NE(previewRes, nullptr);
        EXPECT_TRUE(previewRes->texture.IsValid());
        EXPECT_EQ(ExtractLatestTextureMip0Bytes(*hostPreview, texId), pixels);

        // Explicit Invalidate + re-resolve on the original source must still read intact bulk bytes.
        sourcePrimary->Invalidate(texId);
        const auto reloadedRes = ResolveImageBlocking(*sourcePrimary, texId, infoPrimary, SceneImageUsage::MATERIAL);
        ASSERT_NE(reloadedRes, nullptr);
        EXPECT_TRUE(reloadedRes->texture.IsValid());
        EXPECT_EQ(ExtractLatestTextureMip0Bytes(*hostPrimary, texId), pixels);

        // Resolving for a second backend must also re-read the shared Asset<Texture> bulk without error.
        RendererInfo infoSecond;
        infoSecond.backend    = API::DX12;
        const auto secondRes  = ResolveImageBlocking(*sourcePrimary, texId, infoSecond, SceneImageUsage::MATERIAL);
        ASSERT_NE(secondRes, nullptr);
        EXPECT_TRUE(secondRes->texture.IsValid());
        EXPECT_EQ(ExtractLatestTextureMip0Bytes(*hostPrimary, texId), pixels);
    }
}

TEST_F(AuroraTextureBulkSessionFixture, ResidentEventPreservesSharedTextureBulkInAsyncModeAndMultiUsage)
{
    const TempDirGuard dir("sky_aurora_resident_async_");
    const Uuid         texId = Uuid::Create();
    // 2x2 RGBA16_SFLOAT (32 bytes) supports both MATERIAL and ENVIRONMENT 2D LUT usages.
    std::vector<uint8_t> pixels(32);
    for (size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = static_cast<uint8_t>((i * 19u + 7u) & 0xFFu);
    }

    {
        const auto sharedTex = PublishAndLoadTexture(dir, "bundle_async", texId, PixelFormat::RGBA16_SFLOAT, 2, 2, pixels);
        ASSERT_NE(sharedTex, nullptr);
        ASSERT_TRUE(sharedTex->HasBulk());

        const auto loader = [sharedTex, texId](const Uuid &id) -> AssetPtr {
            return id == texId ? sharedTex : nullptr;
        };

        const auto hostA   = RenderResourceHost::Create();
        const auto hostB   = RenderResourceHost::Create();
        const auto sourceA = std::make_shared<AssetResourceFeeder>(
            hostA, MakeEmptyShaderResources(), loader, nullptr, SceneMaterialCompilation::Asynchronous);
        const auto sourceB = std::make_shared<AssetResourceFeeder>(
            hostB, MakeEmptyShaderResources(), loader, nullptr, SceneMaterialCompilation::Asynchronous);
        ASSERT_NE(sourceA, nullptr);
        ASSERT_NE(sourceB, nullptr);

        RendererInfo info;
        info.backend = API::VULKAN;

        const bool envUsageSupported = std::holds_alternative<DecodedTextureData>(
            ConvertSceneTextureData(*sharedTex, info, SceneImageUsage::ENVIRONMENT));

        const auto resA = ResolveImageBlocking(*sourceA, texId, info, SceneImageUsage::MATERIAL);
        ASSERT_NE(resA, nullptr);
        EXPECT_TRUE(resA->texture.IsValid());
        EXPECT_EQ(ExtractLatestTextureMip0Bytes(*hostA, texId), pixels);

        RenderSceneBridge bridge(info, sourceA);
        bridge.OnEvent(RendererEvent{ResourceStateChanged{resA->resource, ResidencyState::RESIDENT, 1, {}}});

        EXPECT_TRUE(sharedTex->HasBulk());
        EXPECT_EQ(sharedTex->GetBulkSize(), pixels.size());
        EXPECT_EQ(sharedTex->ReadBulk(0, pixels.size()), pixels);

        const auto resB = ResolveImageBlocking(*sourceB, texId, info, SceneImageUsage::MATERIAL);
        ASSERT_NE(resB, nullptr);
        EXPECT_TRUE(resB->texture.IsValid());
        EXPECT_EQ(ExtractLatestTextureMip0Bytes(*hostB, texId), pixels);

        if (envUsageSupported) {
            const auto envRes = ResolveImageBlocking(*sourceA, texId, info, SceneImageUsage::ENVIRONMENT);
            ASSERT_NE(envRes, nullptr);
            EXPECT_TRUE(envRes->texture.IsValid());
            EXPECT_EQ(ExtractLatestTextureMip0Bytes(*hostA, texId), pixels);
        }

        sourceA->Invalidate(texId);
        const auto reResolved = ResolveImageBlocking(*sourceA, texId, info, SceneImageUsage::MATERIAL);
        ASSERT_NE(reResolved, nullptr);
        EXPECT_TRUE(reResolved->texture.IsValid());
        EXPECT_EQ(ExtractLatestTextureMip0Bytes(*hostA, texId), pixels);

        AssetExecutor::Get()->WaitForAll();
    }
}
