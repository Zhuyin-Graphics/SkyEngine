#include <core/file/PackageFormat.h>
#include <core/file/PackageWriter.h>
#include <core/thread/ThreadDispatcher.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetIndexFile.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/BulkIoService.h>
#include <framework/asset/ISourceCatalog.h>
#include <framework/platform/BundleFileSystem.h>
#include "PackageTestWriter.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

using namespace sky;

namespace {
    FilePath ProductPath(const Uuid &id)
    {
        const auto text = id.ToString();
        return FilePath(text.substr(0, 2) + "/" + text + ".bin");
    }

    uint64_t ProductChecksum(std::span<const uint8_t> bytes)
    {
        uint64_t checksum = 14695981039346656037ULL;
        for (const auto byte : bytes)
            checksum = (checksum ^ byte) * 1099511628211ULL;
        return checksum;
    }

    template <typename T>
    T HeaderValue(const std::vector<uint8_t> &bytes, size_t offset)
    {
        T value{};
        if (offset <= bytes.size() && sizeof(T) <= bytes.size() - offset)
            std::memcpy(&value, bytes.data() + offset, sizeof(T));
        return value;
    }

    class FailingProductFileSystem : public NativeFileSystem {
    public:
        using NativeFileSystem::NativeFileSystem;
        mutable uint32_t writes           = 0;
        mutable uint32_t replacements     = 0;
        uint32_t         failWrite        = 0;
        uint32_t         failReplace      = 0;
        bool             corruptWrite      = false;
        bool             failFlush         = false;
        bool             failIndex         = false;
        bool             unsupportedWrite  = false;
        bool             failRemoval       = false;
        bool             failRestoreBackup = false;
        FileOperationStatus RemoveFile(const FilePath &path) const override
        {
            return failRemoval && path.Extension() == ".bin" ? FileOperationStatus{FileOperationError::IOError, "injected product cleanup failure"}
                                                             : NativeFileSystem::RemoveFile(path);
        }

        FileOperationStatus WriteFileExclusive(const FilePath &path, std::span<const uint8_t> bytes) const override
        {
            if (unsupportedWrite)
                return {FileOperationError::Unsupported, "injected unsupported write"};
            if (++writes == failWrite)
                return {FileOperationError::IOError, "injected write failure"};
            const auto status = NativeFileSystem::WriteFileExclusive(path, corruptWrite && !bytes.empty() ? bytes.first(bytes.size() - 1) : bytes);
            return status && failFlush ? FileOperationStatus{FileOperationError::IOError, "injected flush failure"} : status;
        }
        FileOperationStatus ReplaceFileAtomic(const FilePath &from, const FilePath &to) const override
        {
            if (failRestoreBackup && from.Extension() == ".bak")
                return {FileOperationError::IOError, "injected backup restore failure"};
            if (++replacements == failReplace || (failIndex && to.FileName() == ASSET_CATALOG_FILENAME))
                return {FileOperationError::IOError, "injected replacement failure"};
            return NativeFileSystem::ReplaceFileAtomic(from, to);
        }
    };

    class ProductTestAsset : public AssetBase {
    public:
        uint32_t       value = 0;
        const uint8_t *GetData() const override
        {
            return reinterpret_cast<const uint8_t *>(&value);
        }
    };

    class ProductTestHandler : public AssetHandlerBase {
    public:
        bool                       failSave        = false;
        bool                       requireBulkAtLeastValue = false;
        uint32_t                   rejectedValue   = std::numeric_limits<uint32_t>::max();
        uint32_t                   failLoadValue   = std::numeric_limits<uint32_t>::max();
        std::shared_ptr<AssetBase> CreateAsset() override
        {
            return std::make_shared<ProductTestAsset>();
        }
        bool Load(IStreamArchive &archive, const AssetPtr &asset) override
        {
            auto &value = std::static_pointer_cast<ProductTestAsset>(asset)->value;
            return archive.Load(value) && value != failLoadValue;
        }
        bool SaveChecked(OStreamArchive &archive, const AssetPtr &asset) override
        {
            const auto value = std::static_pointer_cast<ProductTestAsset>(asset)->value;
            return !failSave && value != rejectedValue && archive.Save(value);
        }
        bool ValidateProductBulk(const AssetBase &asset, uint64_t bulkSize) const override
        {
            if (!requireBulkAtLeastValue) {
                return true;
            }
            const auto &typed = static_cast<const ProductTestAsset &>(asset);
            return bulkSize >= typed.value;
        }
    };

    struct CookGate {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    entered  = false;
        bool                    released = false;

        void EnterAndWait()
        {
            std::unique_lock<std::mutex> lock(mutex);
            entered = true;
            cv.notify_all();
            cv.wait_for(lock, std::chrono::seconds(5), [this] { return released; });
        }

        bool WaitUntilEntered()
        {
            std::unique_lock<std::mutex> lock(mutex);
            return cv.wait_for(lock, std::chrono::seconds(5), [this] { return entered; });
        }

        void Release()
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
            cv.notify_all();
        }
    };

    class ProductTestBuilder final : public AssetBuilder {
    public:
        std::atomic<uint32_t>                                              requests{0};
        std::mutex                                                         mutex;
        Uuid                                                               lastUuid;
        std::function<void(const AssetBuildRequest &, AssetBuildResult &)> onRequest;

        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> exts{".ptest"};
            return exts;
        }
        std::string_view QueryType(const std::string &) const override
        {
            return "ProductTest";
        }
        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            std::function<void(const AssetBuildRequest &, AssetBuildResult &)> fn;
            {
                std::lock_guard<std::mutex> lock(mutex);
                lastUuid = request.assetInfo ? request.assetInfo->uuid : Uuid{};
                fn       = onRequest;
            }
            requests.fetch_add(1, std::memory_order_acq_rel);
            if (fn) {
                fn(request, result);
            } else {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "unhandled test cook";
            }
        }
    };

    struct ScopedProductCookEnv {
        AssetDataBase       *db = AssetDataBase::Get();
        AssetBuilderManager *bm = AssetBuilderManager::Get();
        FileSystemPtr        prevWorkFs;
        NativeFileSystemPtr  prevEngineFs;
        FileSystemPtr        prevLockFs;
        CookConfig           prevCookCfg;
        FileSystemPtr        srcFs;
        ProductTestBuilder  *builder = nullptr;

        explicit ScopedProductCookEnv(const std::filesystem::path &root)
        {
            prevWorkFs   = db->GetWorkSpaceFs();
            prevEngineFs = db->GetEngineFs();
            prevLockFs   = db->GetLockFileSystem();
            prevCookCfg  = bm->GetCookConfig();

            std::error_code ec;
            std::filesystem::create_directories(root / "src", ec);
            std::filesystem::create_directories(root / "locks", ec);
            srcFs = new NativeFileSystem(FilePath(root / "src"));
            db->Reset();
            db->SetEngineFs({});
            db->SetLockFileSystem(new NativeFileSystem(FilePath(root / "locks")));
            db->SetWorkSpaceFs(srcFs);

            CookConfig cfg;
            (void)cfg.Parse(R"({"targets":{"test":{}}})");
            cfg.SetActivePlatform("test");
            bm->SetCookConfig(std::move(cfg));

            builder = new ProductTestBuilder();
            bm->RegisterBuilder(builder);
        }

        ~ScopedProductCookEnv()
        {
            AssetExecutor::Get()->WaitForAll();
            bm->UnRegisterBuilder(builder);
            bm->SetCookConfig(std::move(prevCookCfg));
            db->Reset();
            db->SetLockFileSystem(prevLockFs);
            db->SetEngineFs(prevEngineFs);
            db->SetWorkSpaceFs(prevWorkFs);
        }

        bool AddSource(const Uuid &id, const std::string &name, const GeneratedAssetManifest &gen = {})
        {
            const std::array<uint8_t, 2> bytes{'o', 'k'};
            return static_cast<bool>(db->RestoreAsset("workspace", FilePath(name), id, bytes, {}, gen));
        }
    };

    class DeferredProductCook : public ISourceCatalog {
    public:
        Uuid id;
        bool ResolvePath(const std::string &, Uuid &out) const override
        {
            out = id;
            return true;
        }
        bool Exists(const Uuid &value) const override
        {
            return id == value;
        }
        bool GetType(const Uuid &, std::string &out) const override
        {
            out = "ProductTest";
            return true;
        }
        bool GetTarget(const Uuid &, std::string &out) const override
        {
            out = "test";
            return true;
        }
        bool GetSourcePath(const Uuid &, std::string &out) const override
        {
            out = "deferred.test";
            return true;
        }
    };

    class OverlayProductCatalog final : public DeferredProductCook {
    public:
        Uuid             engine;
        Uuid             project;
        mutable uint32_t lookups = 0;
        bool             ResolvePath(const std::string &path, Uuid &out) const override
        {
            ++lookups;
            if (path != "shapes/cube.glb")
                return false;
            out = id;
            return static_cast<bool>(out);
        }
        bool Exists(const Uuid &value) const override
        {
            ++lookups;
            return value == engine || value == project;
        }
        bool GetType(const Uuid &, std::string &out) const override
        {
            ++lookups;
            out = "ProductTest";
            return true;
        }
        bool GetTarget(const Uuid &, std::string &out) const override
        {
            ++lookups;
            out = "test";
            return true;
        }
        bool GetSourcePath(const Uuid &value, std::string &out) const override
        {
            ++lookups;
            if (!Exists(value))
                return false;
            out = "shapes/cube.glb";
            return true;
        }
    };

    class AssetProductTest : public testing::Test {
    protected:
        void SetUp() override
        {
            std::error_code error;
            root = std::filesystem::temp_directory_path(error) / ("sky-product-" + Uuid::Create().ToString());
            ASSERT_FALSE(error);
            fs    = new FailingProductFileSystem(FilePath(root));
            owner = Uuid::Create();
            mesh  = Uuid::Create();
            skin  = Uuid::Create();
        }
        void TearDown() override
        {
            AssetExecutor::Get()->WaitForAll();
            fs.Reset(nullptr);
            std::error_code error;
            std::filesystem::remove_all(root, error);
            EXPECT_FALSE(error);
        }
        std::shared_ptr<ProductTestAsset> Build(AssetManager &manager, const Uuid &id, uint32_t value, bool bulk = false)
        {
            auto asset = std::static_pointer_cast<ProductTestAsset>(manager.CreateBuildAsset(id, Name("ProductTest")));
            EXPECT_TRUE(asset);
            if (asset) {
                asset->value = value;
                if (bulk)
                    asset->AddBulk(&value, sizeof(value));
            }
            return asset;
        }
        std::vector<uint8_t> ReadProduct(const Uuid &id)
        {
            std::vector<uint8_t> bytes;
            const auto           file = fs->OpenFile(ProductPath(id));
            EXPECT_TRUE(file);
            if (file)
                EXPECT_TRUE(file->ReadBin(bytes));
            return bytes;
        }
        void ReplaceProduct(const Uuid &id, std::span<const uint8_t> bytes)
        {
            const FilePath staged("test-" + id.ToString() + ".tmp");
            ASSERT_TRUE(fs->WriteFileExclusive(staged, bytes));
            ASSERT_TRUE(fs->ReplaceFileAtomic(staged, ProductPath(id)));
        }
        std::filesystem::path                root;
        CounterPtr<FailingProductFileSystem> fs;
        Uuid                                 owner, mesh, skin;
    };
} // namespace

TEST_F(AssetProductTest, MountOrReplaceProductBundleReplacesKeyWithoutDuplication)
{
    AssetManager manager;
    manager.MountOrReplaceProductBundle(fs, "preview");
    EXPECT_EQ(manager.GetBundleFileSystem("preview").Get(), static_cast<IFileSystem *>(fs.Get()));
    NativeFileSystemPtr other = new NativeFileSystem(FilePath(root / "other"));
    manager.MountOrReplaceProductBundle(other, "preview");
    EXPECT_EQ(manager.GetBundleFileSystem("preview").Get(), static_cast<IFileSystem *>(other.Get()));
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler());
    const auto product = Build(manager, mesh, 42);
    ASSERT_TRUE(manager.SaveAsset(product, "preview"));
    AssetProductInspection inspected;
    EXPECT_TRUE(manager.InspectProduct(mesh, "preview", inspected));
}

TEST_F(AssetProductTest, OfflineCodecPublishesFlatProductsWithoutRuntimeHandlerAndLoadsAsynchronously)
{
    AssetManager manager;
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    EXPECT_EQ(manager.CreateBuildAsset(mesh, Name("ProductTest")), nullptr);
    const uint32_t   value = 73;
    const auto      *bytes = reinterpret_cast<const uint8_t *>(&value);
    AssetProductData product{mesh, "ProductTest", {}, {bytes, bytes + sizeof(value)}};
    ASSERT_TRUE(manager.SaveProductData(std::span(&product, 1), "test"));
    const auto published = ReadProduct(mesh);
    ASSERT_GE(published.size(), ASSET_PRODUCT_HEADER_BYTES);
    EXPECT_EQ(HeaderValue<uint32_t>(published, 0), ASSET_PRODUCT_MAGIC);
    EXPECT_EQ(HeaderValue<uint32_t>(published, 4), ASSET_PRODUCT_VERSION);
    EXPECT_EQ(HeaderValue<Uuid>(published, 16), mesh);
    EXPECT_EQ(HeaderValue<uint64_t>(published, 32), published.size() - ASSET_PRODUCT_HEADER_BYTES);
    EXPECT_EQ(HeaderValue<uint64_t>(published, 40), ProductChecksum(std::span(published).subspan(ASSET_PRODUCT_HEADER_BYTES)));
    EXPECT_EQ(HeaderValue<uint64_t>(published, 48), 0u);
    EXPECT_EQ(HeaderValue<uint64_t>(published, 56), 0u);
    AssetProductInspection inspected;
    ASSERT_TRUE(manager.InspectProduct(mesh, "test", inspected));
    EXPECT_EQ(inspected.type, "ProductTest");
    EXPECT_EQ(inspected.bulkSize, 0u);
    uint32_t read = 0;
    ASSERT_TRUE(inspected.payload->Load(read));
    EXPECT_EQ(read, value);

    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    const auto request = manager.LoadAssetAsync(mesh, AssetLoadPolicy::ProductsOnly);
    AssetExecutor::Get()->WaitForAll();
    ASSERT_TRUE(request->IsResolved());
    const auto loaded = request->GetAsset();
    ASSERT_NE(loaded, nullptr);
    loaded->BlockUntilLoaded();
    ASSERT_TRUE(loaded->IsLoaded());
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loaded)->value, value);

    const uint32_t changed = 74;
    std::memcpy(product.payload.data(), &changed, sizeof(changed));
    ASSERT_TRUE(manager.SaveProductData(std::span(&product, 1), "test"));
    const auto currentRequest = manager.LoadAssetAsync(mesh, AssetLoadPolicy::ProductsOnly);
    AssetExecutor::Get()->WaitForAll();
    ASSERT_TRUE(currentRequest->IsResolved());
    const auto current = currentRequest->GetAsset();
    ASSERT_NE(current, nullptr);
    current->BlockUntilLoaded();
    ASSERT_TRUE(current->IsLoaded());
    EXPECT_NE(current->GetInstanceId(), loaded->GetInstanceId());
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(current)->value, changed);
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loaded)->value, value);

    const auto beforeRejected = ReadProduct(mesh);
    product.dependencies      = {mesh};
    EXPECT_EQ(manager.SaveProductData(std::span(&product, 1), "test").error, ProductError::InvalidData);
    EXPECT_EQ(ReadProduct(mesh), beforeRejected);
    const auto missingRequest = manager.LoadAssetAsync(Uuid::Create(), AssetLoadPolicy::ProductsOnly);
    AssetExecutor::Get()->WaitForAll();
    EXPECT_TRUE(missingRequest->IsResolved());
    EXPECT_EQ(missingRequest->GetAsset(), nullptr);
}

TEST_F(AssetProductTest, RuntimeResetPreservesHandlersAndDropsSessionProducts)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.SetWorkFileSystem(fs);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    ASSERT_TRUE(manager.SaveAsset(Build(manager, mesh, 42), "test"));
    const auto first = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(first);
    first->BlockUntilLoaded();
    AssetExecutor::Get()->WaitForAll();
    ASSERT_TRUE(first->IsLoaded());
    const auto serial = manager.GetProductChangeSerial();
    ASSERT_TRUE(manager.ResetRuntimeState());
    EXPECT_EQ(manager.GetWorkSpaceFS(), nullptr);
    EXPECT_EQ(manager.FindAsset(mesh), nullptr);
    EXPECT_FALSE(manager.HasProduct(mesh, "test"));
    EXPECT_GT(manager.GetProductChangeSerial(), serial);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    const auto second = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(second);
    second->BlockUntilLoaded();
    AssetExecutor::Get()->WaitForAll();
    ASSERT_TRUE(second->IsLoaded());
    EXPECT_NE(first, second);
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(second)->value, 42u);
}

TEST_F(AssetProductTest, OfflineCodecValidatesAllMembersBeforeReplacingPublishedProducts)
{
    AssetManager manager;
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    const uint32_t                  value = 19;
    const auto                     *bytes = reinterpret_cast<const uint8_t *>(&value);
    std::array<AssetProductData, 2> products{
        {{mesh, "ProductTest", {}, {bytes, bytes + sizeof(value)}}, {skin, "ProductTest", {}, {bytes, bytes + sizeof(value)}}}};
    ASSERT_TRUE(manager.SaveProductData(std::span(products).first(1), "test"));
    const auto published = ReadProduct(mesh);
    products[0].payload.front() ^= 1;
    for (uint32_t invalid = 0; invalid < 4; ++invalid) {
        SCOPED_TRACE(invalid);
        auto candidate = products;
        if (invalid == 0)
            candidate[1].payload.clear();
        if (invalid == 1)
            candidate[1].uuid = mesh;
        if (invalid == 2)
            candidate[1].dependencies = {owner, owner};
        if (invalid == 3)
            candidate[1].type = std::string("ProductTest\0invalid", 19);
        EXPECT_EQ(manager.SaveProductData(candidate, "test").error, ProductError::InvalidData);
        EXPECT_EQ(ReadProduct(mesh), published);
        EXPECT_FALSE(manager.HasProduct(skin, "test"));
    }
}

TEST_F(AssetProductTest, FlatProductHasVersionIdentityLengthAndChecksum)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    ASSERT_TRUE(manager.SaveAsset(Build(manager, mesh, 42, true), "test"));
    const auto bytes = ReadProduct(mesh);
    ASSERT_GT(bytes.size(), 64u);
    EXPECT_EQ(HeaderValue<uint32_t>(bytes, 0), 0x44525053u);
    EXPECT_EQ(HeaderValue<uint32_t>(bytes, 4), 3u);
    EXPECT_EQ(HeaderValue<uint32_t>(bytes, 8), 0u);
    EXPECT_EQ(HeaderValue<uint32_t>(bytes, 12), 0u);
    EXPECT_EQ(HeaderValue<Uuid>(bytes, 16), mesh);
    const uint64_t headerSize     = HeaderValue<uint64_t>(bytes, 32);
    const uint64_t headerChecksum = HeaderValue<uint64_t>(bytes, 40);
    const uint64_t bulkSize       = HeaderValue<uint64_t>(bytes, 48);
    const uint64_t bulkChecksum   = HeaderValue<uint64_t>(bytes, 56);
    EXPECT_EQ(64u + headerSize + bulkSize, bytes.size());
    EXPECT_EQ(bulkSize, sizeof(uint32_t));
    const auto expectedHeaderChecksum = ProductChecksum(std::span(bytes).subspan(64, headerSize));
    const auto expectedBulkChecksum   = ProductChecksum(std::span(bytes).subspan(64 + headerSize, bulkSize));
    EXPECT_EQ(headerChecksum, expectedHeaderChecksum);
    EXPECT_EQ(bulkChecksum, expectedBulkChecksum);
    AssetProductInspection inspection;
    ASSERT_TRUE(manager.InspectProduct(mesh, "test", inspection));
    EXPECT_EQ(inspection.type, "ProductTest");
    EXPECT_EQ(inspection.formatVersion, 3u);
    EXPECT_EQ(inspection.checksum, headerChecksum);
    EXPECT_EQ(inspection.bulkChecksum, bulkChecksum);
    EXPECT_EQ(inspection.bulkSize, sizeof(uint32_t));
    uint32_t value = 0;
    ASSERT_TRUE(inspection.payload->Load(value));
    EXPECT_EQ(value, 42u);
}

TEST_F(AssetProductTest, InvalidEnvelopeIsRejectedBeforeDeserialization)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    for (uint32_t mutation = 0; mutation < 11; ++mutation) {
        SCOPED_TRACE(mutation);
        const auto id = Uuid::Create();
        ASSERT_TRUE(manager.SaveAsset(Build(manager, id, 7, mutation == 10), "test"));
        auto bytes = ReadProduct(id);
        ASSERT_GT(bytes.size(), 64u);
        if (mutation == 0)
            bytes[0] ^= 1; // bad magic
        if (mutation == 1)
            bytes[4] = 2; // unsupported legacy v2 version
        if (mutation == 2)
            bytes[16] ^= 1; // wrong uuid
        if (mutation == 3)
            std::fill(bytes.begin() + 32, bytes.begin() + 40, 0); // zero headerSize
        if (mutation == 4)
            std::fill(bytes.begin() + 32, bytes.begin() + 40, 0xff); // huge headerSize
        if (mutation == 5)
            bytes[40] ^= 1; // bad header checksum
        if (mutation == 6)
            bytes[64] ^= 1; // corrupted header byte
        if (mutation == 7)
            bytes.resize(63); // truncated prefix
        if (mutation == 8)
            bytes.pop_back(); // truncated body
        if (mutation == 9)
            bytes.push_back(0); // trailing byte
        if (mutation == 10)
            bytes.back() ^= 1; // corrupted bulk byte (caught by full VerifyFullProduct inspection)
        ReplaceProduct(id, bytes);
        AssetProductInspection inspection;
        EXPECT_FALSE(manager.InspectProduct(id, "test", inspection));
        EXPECT_FALSE(inspection.payload);
        if (mutation != 10) {
            EXPECT_EQ(manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly), nullptr);
        }
    }
}

TEST_F(AssetProductTest, CheckedSaveFailuresNeverReplaceAnExistingProduct)
{
    AssetManager manager;
    auto        *handler = new ProductTestHandler;
    manager.RegisterAssetHandler("ProductTest", handler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    for (uint32_t failure = 0; failure < 5; ++failure) {
        SCOPED_TRACE(failure);
        const auto id = Uuid::Create();
        ASSERT_TRUE(manager.SaveAsset(Build(manager, id, 7), "test"));
        const auto original = ReadProduct(id);
        const auto serial   = manager.GetProductChangeSerial();
        if (failure == 0)
            handler->failSave = true;
        if (failure == 1)
            fs->failWrite = fs->writes + 1;
        if (failure == 2)
            fs->failFlush = true;
        if (failure == 3)
            fs->corruptWrite = true;
        if (failure == 4)
            fs->failReplace = fs->replacements + 1;
        EXPECT_FALSE(manager.SaveAsset(Build(manager, id, 8), "test"));
        handler->failSave = false;
        fs->failWrite     = 0;
        fs->failFlush = fs->corruptWrite = false;
        fs->failReplace                  = 0;
        EXPECT_EQ(ReadProduct(id), original);
        EXPECT_EQ(manager.GetProductChangeSerial(), serial);
    }
}

TEST_F(AssetProductTest, BatchEncodingFailureDoesNotTouchAnyDestination)
{
    AssetManager manager;
    auto        *handler = new ProductTestHandler;
    manager.RegisterAssetHandler("ProductTest", handler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    ASSERT_TRUE(manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 11), Build(manager, skin, 22)}, "test"));
    const auto first       = ReadProduct(mesh);
    const auto second      = ReadProduct(skin);
    const auto writes      = fs->writes;
    handler->rejectedValue = 44;
    EXPECT_FALSE(manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 33), Build(manager, skin, 44)}, "test"));
    EXPECT_EQ(fs->writes, writes);
    EXPECT_EQ(ReadProduct(mesh), first);
    EXPECT_EQ(ReadProduct(skin), second);
}

TEST_F(AssetProductTest, FreshBatchStagingFailureLeavesNoLoadableMembers)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    fs->failWrite = 2;
    EXPECT_FALSE(manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 11), Build(manager, skin, 22)}, "test"));
    for (const auto &id : {mesh, skin}) {
        EXPECT_FALSE(fs->FileExist(ProductPath(id)));
        EXPECT_EQ(manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly), nullptr);
    }
}

TEST_F(AssetProductTest, PartialBatchReplacementFailureRestoresPriorProducts)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    ASSERT_TRUE(manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 11), Build(manager, skin, 22)}, "test"));
    const auto meshV1 = ReadProduct(mesh);
    const auto skinV1 = ReadProduct(skin);

    fs->failReplace    = fs->replacements + 2;
    const auto partial = manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 33), Build(manager, skin, 44)}, "test");
    fs->failReplace    = 0;
    EXPECT_FALSE(partial);
    EXPECT_EQ(partial.state, AssetCommitState::NotCommitted);
    EXPECT_EQ(partial.stage, "replace-product");
    EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
    EXPECT_EQ(ReadProduct(mesh), meshV1);
    EXPECT_EQ(ReadProduct(skin), skinV1);

    const auto loadedMesh = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    const auto loadedSkin = manager.LoadAsset(skin, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(loadedMesh && loadedSkin);
    loadedMesh->BlockUntilLoaded();
    loadedSkin->BlockUntilLoaded();
    ASSERT_TRUE(loadedMesh->IsLoaded() && loadedSkin->IsLoaded());
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loadedMesh)->value, 11u);
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loadedSkin)->value, 22u);
}

TEST_F(AssetProductTest, FreshBatchPartialReplacementFailureLeavesNoMembers)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    fs->failReplace    = fs->replacements + 2;
    const auto partial = manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 33), Build(manager, skin, 44)}, "test");
    fs->failReplace    = 0;
    EXPECT_FALSE(partial);
    EXPECT_EQ(partial.state, AssetCommitState::NotCommitted);
    EXPECT_EQ(partial.stage, "replace-product");
    EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
    for (const auto &id : {mesh, skin}) {
        EXPECT_FALSE(fs->FileExist(ProductPath(id)));
        EXPECT_EQ(manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly), nullptr);
        AssetProductInspection inspection;
        EXPECT_FALSE(manager.InspectProduct(id, "test", inspection));
    }
}

TEST_F(AssetProductTest, GeneratedBatchKeepsSourcePathBoundToItsPrimaryProduct)
{
    class GeneratedPathCatalog final : public DeferredProductCook {
    public:
        Uuid child;
        bool Exists(const Uuid &value) const override
        {
            return value == id || value == child;
        }
        bool GetOwner(const Uuid &value, Uuid &out) const override
        {
            if (!Exists(value))
                return false;
            out = id;
            return true;
        }
        bool GetSourcePath(const Uuid &value, std::string &out) const override
        {
            if (!Exists(value))
                return false;
            out = "models/character.model";
            return true;
        }
    } catalog;
    catalog.id    = owner;
    catalog.child = skin;
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.SetSourceCatalog(&catalog);
    ASSERT_TRUE(manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, owner, 11), Build(manager, skin, 22)}, "test"));
    AssetCatalog catalogFile;
    ASSERT_TRUE(AssetCatalog::Load(fs, catalogFile));
    EXPECT_EQ(catalogFile.FindPath("models/character.model"), owner);
    EXPECT_EQ(catalogFile.PathCount(), 1u);
    EXPECT_EQ(catalogFile.AssetCount(), 2u);
    EXPECT_EQ(manager.ResolveProductPath("models/character.model"), owner);
    const auto loaded = manager.LoadAssetFromPath("models/character.model", AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(loaded);
    loaded->BlockUntilLoaded();
    ASSERT_TRUE(loaded->IsLoaded());
    EXPECT_EQ(loaded->GetUuid(), owner);
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loaded)->value, 11u);
}

TEST_F(AssetProductTest, IndexFailureRetainsValidatedProductsAndRecookRepairsIndex)
{
    DeferredProductCook catalog;
    catalog.id = mesh;
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.SetSourceCatalog(&catalog);
    fs->failIndex = true;
    const auto result = manager.SaveAsset(Build(manager, mesh, 12), "test");
    EXPECT_FALSE(result);
    EXPECT_EQ(result.state, AssetCommitState::CommittedNeedsRepair);
    EXPECT_EQ(result.stage, "publish-product-catalog");
    EXPECT_TRUE(fs->FileExist(ProductPath(mesh)));
    const auto loaded = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loaded, nullptr);
    loaded->BlockUntilLoaded();
    ASSERT_TRUE(loaded->IsLoaded());
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loaded)->value, 12U);
    fs->failIndex       = false;
    const auto repaired = manager.SaveAsset(Build(manager, mesh, 12), "test");
    EXPECT_TRUE(repaired);
    EXPECT_EQ(repaired.state, AssetCommitState::Committed);
    EXPECT_TRUE(fs->FileExist(ASSET_CATALOG_FILENAME));
}

TEST_F(AssetProductTest, UnsupportedAtomicStorageReturnsFailure)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    fs->unsupportedWrite = true;
    EXPECT_EQ(manager.SaveAsset(Build(manager, mesh, 12), "test").error, ProductError::Unsupported);
    EXPECT_FALSE(fs->FileExist(ProductPath(mesh)));
}

TEST_F(AssetProductTest, ReloadCreatesANewInstanceAndRetainedBulkStaysBoundToItsBytes)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    ASSERT_TRUE(manager.SaveAsset(Build(manager, mesh, 11, true), "test"));
    const auto old = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(old);
    old->BlockUntilLoaded();
    ASSERT_TRUE(old->IsLoaded());
    const auto instance = old->GetInstanceId();
    const auto revision = old->GetRevision();
    ASSERT_TRUE(instance);
    EXPECT_NE(revision, 0u);
    ASSERT_TRUE(manager.SaveAsset(Build(manager, mesh, 22, true), "test"));
    const auto current = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(current);
    current->BlockUntilLoaded();
    ASSERT_TRUE(current->IsLoaded());
    EXPECT_NE(current.get(), old.get());
    EXPECT_NE(current->GetInstanceId(), instance);
    EXPECT_EQ(old->GetInstanceId(), instance);
    EXPECT_EQ(old->GetRevision(), revision);
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(old)->value, 11u);
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(current)->value, 22u);
    const auto oldBulk = old->ReadBulk(0, sizeof(uint32_t));
    const auto newBulk = current->ReadBulk(0, sizeof(uint32_t));
    ASSERT_EQ(oldBulk.size(), sizeof(uint32_t));
    ASSERT_EQ(newBulk.size(), sizeof(uint32_t));
    EXPECT_EQ(oldBulk.front(), 11u);
    EXPECT_EQ(newBulk.front(), 22u);
}

TEST_F(AssetProductTest, ClosureWaitsForOnDemandDependencyWithoutBlockingLoader)
{
    ScopedProductCookEnv env(root / "cook-env");
    ASSERT_TRUE(env.AddSource(skin, "skin.ptest"));

    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.SetSourceCatalog(env.db);
    auto asset = manager.CreateBuildAsset(mesh, Name("ProductTest"));
    asset->AddDependencies(skin);
    ASSERT_TRUE(manager.SaveAsset(asset, "test"));

    // Single-asset load decodes mesh immediately without forcing an on-demand cook of skin.
    const auto meshOnly = manager.LoadAsset(mesh);
    ASSERT_NE(meshOnly, nullptr);
    meshOnly->BlockUntilLoaded();
    EXPECT_TRUE(meshOnly->IsLoaded());
    EXPECT_EQ(env.builder->requests.load(), 0U);

    CookGate gate;
    env.builder->onRequest = [&](const AssetBuildRequest &, AssetBuildResult &res) {
        gate.EnterAndWait();
        const auto child = manager.CreateBuildAsset(skin, Name("ProductTest"));
        if (!manager.SaveAsset(child, "test")) {
            res.retCode = AssetBuildRetCode::FAILED;
            return;
        }
        res.retCode = AssetBuildRetCode::SUCCESS;
    };

    // Explicit async closure load requests skin on demand on cookPool without blocking loaderPool.
    const auto closureReq = manager.LoadAssetClosureAsync(mesh, AssetLoadPolicy::AllowCook);
    ASSERT_NE(closureReq, nullptr);
    ASSERT_TRUE(gate.WaitUntilEntered());
    EXPECT_EQ(env.builder->requests.load(), 1U);
    EXPECT_FALSE(closureReq->IsResolved());
    EXPECT_FALSE(manager.ResetRuntimeState());

    gate.Release();
    ASSERT_EQ(closureReq->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(closureReq->IsResolved());
    EXPECT_TRUE(closureReq->GetResult().Succeeded());
    EXPECT_NE(closureReq->GetResult().Find(skin), nullptr);
    manager.SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetProductTest, AsyncDecodeFailureNotifiesExactlyOnceAndClosureReportsFailedDependency)
{
    class LoadedProbe final : public IAssetEvent {
    public:
        uint32_t          loadedCalls   = 0;
        uint32_t          finishedCalls = 0;
        AssetBase::Status lastStatus    = AssetBase::Status::INITIAL;
        AssetLoadError    lastError     = AssetLoadError::None;
        void              OnAssetLoaded() override
        {
            ++loadedCalls;
        }
        void OnAssetLoadFinished(AssetBase::Status status, AssetLoadError error) override
        {
            ++finishedCalls;
            lastStatus = status;
            lastError  = error;
        }
    };
    for (uint32_t onDemand = 0; onDemand < 2; ++onDemand) {
        SCOPED_TRACE(onDemand);
        const auto           parentId     = Uuid::Create();
        const auto           dependencyId = Uuid::Create();
        ScopedProductCookEnv env(root / ("decode-env-" + std::to_string(onDemand)));
        AssetManager         manager;
        auto                *handler = new ProductTestHandler;
        manager.RegisterAssetHandler("ProductTest", handler);
        manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
        const auto depProduct    = Build(manager, dependencyId, 22);
        const auto parentProduct = Build(manager, parentId, 11);
        parentProduct->AddDependencies(dependencyId);
        ASSERT_TRUE(manager.SaveAsset(parentProduct, "test"));

        CookGate gate;
        if (onDemand) {
            ASSERT_TRUE(env.AddSource(dependencyId, "dep.ptest"));
            env.builder->onRequest = [&](const AssetBuildRequest &, AssetBuildResult &res) {
                gate.EnterAndWait();
                if (!manager.SaveAsset(depProduct, "test")) {
                    res.retCode = AssetBuildRetCode::FAILED;
                    return;
                }
                handler->failLoadValue = 22;
                res.retCode            = AssetBuildRetCode::SUCCESS;
            };
            manager.SetSourceCatalog(env.db);
        } else {
            ASSERT_TRUE(manager.SaveAsset(depProduct, "test"));
            handler->failLoadValue = 22;
        }

        LoadedProbe              probe;
        EventBinder<IAssetEvent> subscription;
        subscription.Bind(&probe, dependencyId);

        const auto closureReq =
            manager.LoadAssetClosureAsync(parentId, onDemand ? AssetLoadPolicy::AllowCook : AssetLoadPolicy::ProductsOnly);
        ASSERT_TRUE(closureReq);
        if (onDemand) {
            ASSERT_TRUE(gate.WaitUntilEntered());
            EXPECT_EQ(env.builder->requests.load(), 1u);
            gate.Release();
        }
        ASSERT_EQ(closureReq->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
        AssetExecutor::Get()->WaitForAll();

        const auto &closure = closureReq->GetResult();
        ASSERT_NE(closure.root, nullptr);
        EXPECT_TRUE(closure.root->IsLoaded());
        EXPECT_FALSE(closure.Succeeded());
        ASSERT_EQ(closure.failures.size(), 1u);
        EXPECT_EQ(closure.failures[0].uuid, dependencyId);
        EXPECT_EQ(closure.failures[0].error, AssetLoadError::DecodeFailed);

        const auto dependency = closure.Find(dependencyId);
        ASSERT_TRUE(dependency);
        EXPECT_EQ(dependency->GetStatus(), AssetBase::Status::FAILED);
        EXPECT_EQ(dependency->GetLoadError(), AssetLoadError::DecodeFailed);
        EXPECT_EQ(probe.loadedCalls, 0u);
        EXPECT_EQ(probe.finishedCalls, 0u);
        ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
        EXPECT_EQ(probe.loadedCalls, 1u);
        EXPECT_EQ(probe.finishedCalls, 1u);
        EXPECT_EQ(probe.lastStatus, AssetBase::Status::FAILED);
        EXPECT_EQ(probe.lastError, AssetLoadError::DecodeFailed);
        ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
        EXPECT_EQ(probe.loadedCalls, 1u);
        EXPECT_EQ(probe.finishedCalls, 1u);
        manager.SetSourceCatalog(nullptr);
    }
}

TEST_F(AssetProductTest, ProductOnlyLoadsNeverConsultSourcesOrCookMissingDependencies)
{
    struct SourceProbe final : DeferredProductCook {
        mutable uint32_t queries = 0;
        bool             Exists(const Uuid &value) const override
        {
            ++queries;
            return DeferredProductCook::Exists(value);
        }
        bool GetGenerated(const Uuid &, GeneratedAssetRecord &) const override
        {
            ++queries;
            return false;
        }
    } probeCatalog;
    probeCatalog.id = skin;
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.SetSourceCatalog(&probeCatalog);
    EXPECT_EQ(manager.LoadAsset(skin, AssetLoadPolicy::ProductsOnly), nullptr);
    auto parent = manager.CreateBuildAsset(mesh, Name("ProductTest"));
    parent->AddDependencies(skin);
    ASSERT_TRUE(manager.SaveAsset(parent, "test"));
    probeCatalog.queries = 0;

    // Single-asset load succeeds without touching missing child or source catalog.
    const auto meshOnly = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(meshOnly, nullptr);
    meshOnly->BlockUntilLoaded();
    EXPECT_TRUE(meshOnly->IsLoaded());
    EXPECT_EQ(probeCatalog.queries, 0u);

    // Explicit closure in ProductsOnly reports missing dependency without cooking or querying sources.
    const auto unavailable = manager.LoadAssetClosure(mesh, AssetLoadPolicy::ProductsOnly);
    EXPECT_FALSE(unavailable.Succeeded());
    ASSERT_EQ(unavailable.failures.size(), 1u);
    EXPECT_EQ(unavailable.failures[0].uuid, skin);
    EXPECT_EQ(unavailable.failures[0].error, AssetLoadError::MissingProduct);
    EXPECT_EQ(probeCatalog.queries, 0u);

    manager.SetSourceCatalog(nullptr);
    const auto child = manager.CreateBuildAsset(skin, Name("ProductTest"));
    ASSERT_TRUE(manager.SaveAsset(child, "test"));
    const auto recovered = manager.LoadAssetClosure(mesh, AssetLoadPolicy::ProductsOnly);
    EXPECT_TRUE(recovered.Succeeded());
    ASSERT_NE(recovered.Find(skin), nullptr);
    EXPECT_TRUE(recovered.Find(skin)->IsLoaded());
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetProductTest, GeneratedChildrenShareOwnerCookAndAllReachTerminalState)
{
    const Uuid           missing = Uuid::Create();
    ScopedProductCookEnv env(root / "gen-env");
    GeneratedAssetManifest gen;
    gen.records = {
        GeneratedAssetRecord{mesh, owner, "mesh_0", "ProductTest", true},
        GeneratedAssetRecord{skin, owner, "skin_0", "ProductTest", true},
        GeneratedAssetRecord{missing, owner, "missing_0", "ProductTest", true},
    };
    ASSERT_TRUE(env.AddSource(owner, "owner.ptest", gen));

    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.SetSourceCatalog(env.db);

    CookGate gate;
    env.builder->onRequest = [&](const AssetBuildRequest &, AssetBuildResult &res) {
        gate.EnterAndWait();
        auto firstBuild = manager.CreateBuildAsset(mesh, Name("ProductTest"));
        firstBuild->AddDependencies(skin);
        const auto secondBuild = manager.CreateBuildAsset(skin, Name("ProductTest"));
        if (!manager.SaveProducts(std::array<AssetPtr, 2>{firstBuild, secondBuild}, "test")) {
            res.retCode = AssetBuildRetCode::FAILED;
            return;
        }
        res.retCode = AssetBuildRetCode::SUCCESS;
    };

    const auto first  = manager.LoadAsset(mesh);
    const auto second = manager.LoadAsset(skin);
    const auto absent = manager.LoadAsset(missing);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(absent, nullptr);
    ASSERT_TRUE(gate.WaitUntilEntered());
    EXPECT_EQ(env.builder->requests.load(), 1U);
    {
        std::lock_guard<std::mutex> lock(env.builder->mutex);
        EXPECT_EQ(env.builder->lastUuid, owner);
    }

    gate.Release();
    ASSERT_EQ(first->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_EQ(second->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_EQ(absent->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(first->IsLoaded());
    EXPECT_TRUE(second->IsLoaded());
    EXPECT_EQ(absent->GetStatus(), AssetBase::Status::FAILED);
    EXPECT_NE(first->GetInstanceId(), second->GetInstanceId());
    manager.SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetProductTest, FailedOnDemandCookAllowsCleanRetryToSucceed)
{
    ScopedProductCookEnv env(root / "retry-env");
    ASSERT_TRUE(env.AddSource(mesh, "mesh.ptest"));

    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.SetSourceCatalog(env.db);

    std::atomic<bool> shouldSucceed{false};
    env.builder->onRequest = [&](const AssetBuildRequest &, AssetBuildResult &res) {
        if (!shouldSucceed.load(std::memory_order_acquire)) {
            res.retCode = AssetBuildRetCode::FAILED;
            res.error   = "first failed";
            return;
        }
        const auto product = manager.CreateBuildAsset(mesh, Name("ProductTest"));
        if (!manager.SaveAsset(product, "test")) {
            res.retCode = AssetBuildRetCode::FAILED;
            return;
        }
        res.retCode = AssetBuildRetCode::SUCCESS;
    };

    const auto first = manager.LoadAsset(mesh);
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(first->GetStatus(), AssetBase::Status::FAILED);

    shouldSucceed.store(true, std::memory_order_release);
    const auto second = manager.LoadAsset(mesh);
    ASSERT_NE(second, nullptr);
    EXPECT_NE(first.get(), second.get());
    ASSERT_EQ(second->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(second->IsLoaded());
    manager.SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetProductTest, PublishingShadowedSourceCannotReplaceOverlayPathInEitherOrder)
{
    for (const bool projectFirst : {false, true}) {
        const FileSystemPtr   files = new NativeFileSystem(FilePath(root / (projectFirst ? "project-first" : "engine-first")));
        OverlayProductCatalog catalog;
        catalog.engine  = mesh;
        catalog.project = owner;
        catalog.id      = owner;
        AssetManager manager;
        manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
        manager.AddAssetProductBundle(new AssetProductBundle(files, "test"));
        manager.SetSourceCatalog(&catalog);
        const auto engineProduct  = Build(manager, mesh, 11);
        const auto projectProduct = Build(manager, owner, 22);
        ASSERT_TRUE(manager.SaveAsset(projectFirst ? projectProduct : engineProduct, "test"));
        EXPECT_EQ(manager.ResolveProductPath("shapes/cube.glb"), projectFirst ? owner : Uuid{});
        ASSERT_TRUE(manager.SaveAsset(projectFirst ? engineProduct : projectProduct, "test"));
        EXPECT_EQ(manager.ResolveProductPath("shapes/cube.glb"), owner);
        AssetCatalog catalogFile;
        ASSERT_TRUE(AssetCatalog::Load(files, catalogFile));
        EXPECT_EQ(catalogFile.FindPath("shapes/cube.glb"), owner);
        catalog.lookups = 0;
        for (const auto &[id, value] : {std::pair{mesh, 11u}, std::pair{owner, 22u}}) {
            const auto loaded = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
            ASSERT_TRUE(loaded);
            loaded->BlockUntilLoaded();
            ASSERT_TRUE(loaded->IsLoaded());
            EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loaded)->value, value);
        }
        EXPECT_EQ(manager.ResolveAssetPath("shapes/cube.glb", AssetLoadPolicy::ProductsOnly), owner);
        EXPECT_EQ(catalog.lookups, 0u);
    }
}

TEST_F(AssetProductTest, AllowCookResolvesUncookedOverlayBeforeStalePublishedPath)
{
    OverlayProductCatalog catalog;
    catalog.engine  = mesh;
    catalog.project = owner;
    catalog.id      = mesh;
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.SetSourceCatalog(&catalog);
    ASSERT_TRUE(manager.SaveAsset(Build(manager, mesh, 11), "test"));
    EXPECT_EQ(manager.ResolveProductPath("shapes/cube.glb"), mesh);
    catalog.id = owner;
    EXPECT_EQ(manager.ResolveAssetPath("shapes/cube.glb", AssetLoadPolicy::AllowCook), owner);
    EXPECT_FALSE(manager.HasProduct(owner, "test"));
    catalog.lookups = 0;
    EXPECT_EQ(manager.ResolveAssetPath("shapes/cube.glb", AssetLoadPolicy::ProductsOnly), mesh);
    EXPECT_EQ(catalog.lookups, 0u);
    ASSERT_TRUE(manager.SaveAsset(Build(manager, mesh, 33), "test"));
    catalog.lookups = 0;
    EXPECT_FALSE(manager.ResolveAssetPath("shapes/cube.glb", AssetLoadPolicy::ProductsOnly));
    EXPECT_EQ(manager.LoadAsset(owner, AssetLoadPolicy::ProductsOnly), nullptr);
    const auto engineProduct = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(engineProduct);
    engineProduct->BlockUntilLoaded();
    EXPECT_TRUE(engineProduct->IsLoaded());
    EXPECT_EQ(catalog.lookups, 0u);
    AssetCatalog catalogFile;
    ASSERT_TRUE(AssetCatalog::Load(fs, catalogFile));
    EXPECT_FALSE(catalogFile.FindPath("shapes/cube.glb"));
}

TEST_F(AssetProductTest, PartialReplacementAndFailedCompensationReportResidualProducts)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    fs->failReplace   = fs->replacements + 2;
    fs->failRemoval   = true;
    const auto result = manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 33), Build(manager, skin, 44)}, "test");
    fs->failReplace   = 0;
    fs->failRemoval   = false;
    EXPECT_FALSE(result);
    EXPECT_EQ(result.state, AssetCommitState::RollbackFailed);
    ASSERT_EQ(result.recovery.size(), 1U);
    for (const auto &issue : result.recovery) {
        EXPECT_EQ(issue.stage, "remove-product-file");
        EXPECT_TRUE(issue.path.Exist());
    }
    EXPECT_NE(result.Describe().find("rollback failed"), std::string::npos);
}

TEST_F(AssetProductTest, PartialReplacementAndFailedBackupRestoreReportsRecoveryAndRecoversOnMount)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    ASSERT_TRUE(manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 11), Build(manager, skin, 22)}, "test"));
    const auto meshV1 = ReadProduct(mesh);
    const auto skinV1 = ReadProduct(skin);

    fs->failReplace       = fs->replacements + 2;
    fs->failRestoreBackup = true;
    const auto result     = manager.SaveProducts(std::array<AssetPtr, 2>{Build(manager, mesh, 33), Build(manager, skin, 44)}, "test");
    fs->failReplace       = 0;
    fs->failRestoreBackup = false;
    EXPECT_FALSE(result);
    EXPECT_EQ(result.state, AssetCommitState::RollbackFailed);
    ASSERT_EQ(result.recovery.size(), 1U);
    EXPECT_EQ(result.recovery[0].stage, "restore-product-backup");
    EXPECT_TRUE(result.recovery[0].path.Exist());
    EXPECT_TRUE(fs->FileExist(FilePath("product.txn")));

    // Re-mounting the bundle on a fresh manager recovers pending product.txn and restores exact v1 bytes.
    AssetManager recovered;
    recovered.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    recovered.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
    EXPECT_EQ(ReadProduct(mesh), meshV1);
    EXPECT_EQ(ReadProduct(skin), skinV1);
    const auto loadedMesh = recovered.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    const auto loadedSkin = recovered.LoadAsset(skin, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(loadedMesh && loadedSkin);
    loadedMesh->BlockUntilLoaded();
    loadedSkin->BlockUntilLoaded();
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loadedMesh)->value, 11u);
    EXPECT_EQ(std::static_pointer_cast<ProductTestAsset>(loadedSkin)->value, 22u);
}

TEST_F(AssetProductTest, StalePublicationGuardDoesNotReplaceExistingProductBytes)
{
    class StaleGuard final : public AssetPublicationGuard {
        ProductStatus Acquire(std::unique_ptr<AssetPublicationScope> &) const override
        {
            return {ProductError::Stale, "superseded cook input"};
        }
    };
    AssetManager manager;
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    ASSERT_TRUE(manager.SaveAsset(Build(manager, mesh, 1), "test"));
    const auto before       = ReadProduct(mesh);
    const auto replacements = fs->replacements;
    EXPECT_EQ(manager.SaveAsset(Build(manager, mesh, 2), "test", std::make_shared<StaleGuard>()).error, ProductError::Stale);
    EXPECT_EQ(fs->replacements, replacements);
    EXPECT_EQ(ReadProduct(mesh), before);
}

TEST_F(AssetProductTest, OlderWorkerCatalogCannotStealANewerProjectProductMapping)
{
    OverlayProductCatalog catalog;
    catalog.engine  = mesh;
    catalog.project = owner;
    catalog.id      = owner;
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    manager.SetSourceCatalog(&catalog);
    ASSERT_TRUE(manager.SaveAsset(Build(manager, owner, 22), "test"));
    catalog.project = {};
    catalog.id      = mesh;
    ASSERT_TRUE(manager.SaveAsset(Build(manager, mesh, 11), "test"));
    EXPECT_EQ(manager.ResolveProductPath("shapes/cube.glb"), owner);
    EXPECT_TRUE(manager.HasProduct(mesh, "test"));
    EXPECT_TRUE(manager.HasProduct(owner, "test"));
}

TEST_F(AssetProductTest, BinaryCatalogRoundTripsLookupDepsPruningAndRejectsCorruption)
{
    const auto idA = Uuid::Create();
    const auto idB = Uuid::Create();
    const auto idC = Uuid::Create();
    AssetCatalog catalog;
    AssetCatalogEntry entryA;
    entryA.uuid            = idA;
    entryA.type            = "AuroraImage";
    entryA.path            = "textures/albedo.png";
    entryA.headerSize      = 128;
    entryA.bulkSize        = 4096;
    entryA.contentChecksum = 0x123456789ABCDEF0ULL;
    entryA.dependencies    = {{idB, 0u}, {idC, ASSET_DEP_FLAG_SOFT}};
    catalog.Upsert(entryA);

    AssetCatalogEntry entryB;
    entryB.uuid       = idB;
    entryB.type       = "AuroraMesh";
    entryB.path       = "models/hero.gltf";
    entryB.headerSize = 256;
    catalog.Upsert(entryB);

    // Moving idA to a new path replaces its previous path cleanly.
    ASSERT_TRUE(catalog.SetPath(idA, "textures/renamed_albedo.png"));
    EXPECT_FALSE(catalog.FindPath("textures/albedo.png"));
    EXPECT_EQ(catalog.FindPath("textures/renamed_albedo.png"), idA);
    EXPECT_EQ(catalog.FindPath("models/hero.gltf"), idB);
    EXPECT_EQ(catalog.AssetCount(), 2u);
    EXPECT_EQ(catalog.PathCount(), 2u);
    EXPECT_EQ(catalog.TypeCount(), 2u);
    EXPECT_EQ(catalog.DepCount(), 2u);

    ASSERT_TRUE(AssetCatalog::SaveAtomic(fs, catalog));
    AssetCatalog loaded;
    bool         existed = false;
    ASSERT_TRUE(AssetCatalog::Load(fs, loaded, &existed));
    EXPECT_TRUE(existed);
    EXPECT_EQ(loaded.AssetCount(), 2u);
    EXPECT_EQ(loaded.PathCount(), 2u);
    EXPECT_EQ(loaded.FindPath("textures/renamed_albedo.png"), idA);
    EXPECT_EQ(loaded.FindPath("models/hero.gltf"), idB);
    EXPECT_FALSE(loaded.FindPath("textures/albedo.png"));

    AssetCatalogEntryView viewA;
    ASSERT_TRUE(loaded.FindUuid(idA, viewA));
    EXPECT_EQ(viewA.type, "AuroraImage");
    EXPECT_EQ(viewA.path, "textures/renamed_albedo.png");
    EXPECT_EQ(viewA.headerSize, 128u);
    EXPECT_EQ(viewA.bulkSize, 4096u);
    EXPECT_EQ(viewA.contentChecksum, 0x123456789ABCDEF0ULL);
    EXPECT_EQ(viewA.depCount, 2u);

    std::vector<AssetCatalogDep> depsA;
    ASSERT_TRUE(loaded.GetDependencies(idA, depsA));
    ASSERT_EQ(depsA.size(), 2u);
    EXPECT_EQ(depsA[0].uuid, idB);
    EXPECT_EQ(depsA[0].flags, 0u);
    EXPECT_EQ(depsA[1].uuid, idC);
    EXPECT_EQ(depsA[1].flags, ASSET_DEP_FLAG_SOFT);

    // Pruning retains only kept UUIDs and updates tables consistently.
    EXPECT_EQ(loaded.PruneToUuids({idA}), 1u);
    EXPECT_EQ(loaded.AssetCount(), 1u);
    EXPECT_FALSE(loaded.FindPath("models/hero.gltf"));
    EXPECT_EQ(loaded.FindPath("textures/renamed_albedo.png"), idA);

    // Corrupting checksum, magic, or legacy SPDI magic must fail parsing cleanly.
    std::vector<uint8_t> raw;
    ASSERT_TRUE(loaded.Serialize(raw));
    ASSERT_GT(raw.size(), ASSET_CATALOG_HEADER_BYTES);
    auto badMagic = raw;
    badMagic[0] ^= 1;
    AssetCatalog parsed;
    EXPECT_FALSE(parsed.Parse(badMagic));
    auto badChecksum = raw;
    badChecksum.back() ^= 1;
    EXPECT_FALSE(parsed.Parse(badChecksum));
}

TEST_F(AssetProductTest, SprdV3CompressionThresholdDepFlagsBulkValidationAndCatalogGraph)
{
    AssetManager manager;
    auto        *handler = new ProductTestHandler();
    manager.RegisterAssetHandler("ProductTest", handler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    // 1. Default LZ4 compression compresses >256B compressible headers and falls back for incompressible data.
    const Uuid          compressibleId   = Uuid::Create();
    const Uuid          incompressibleId = Uuid::Create();
    std::vector<uint8_t> compressiblePayload(2048, 0x5Au);
    std::vector<uint8_t> encodedCompressed;
    ASSERT_TRUE(ProductCodec::EncodePayload(compressibleId, "RawBlob", {}, compressiblePayload, {}, true, CompressionMethod::LZ4,
                                            encodedCompressed));
    EXPECT_EQ(HeaderValue<uint32_t>(encodedCompressed, 4), ASSET_PRODUCT_VERSION);
    EXPECT_EQ(HeaderValue<uint32_t>(encodedCompressed, 8), ASSET_PRODUCT_FLAG_HEADER_COMPRESSED);
    EXPECT_LT(HeaderValue<uint64_t>(encodedCompressed, 32), compressiblePayload.size());

    std::vector<uint8_t> pseudoRandom(512);
    uint32_t             rng = 0x12345678u;
    for (auto &byte : pseudoRandom) {
        rng  = rng * 1664525u + 1013904223u;
        byte = static_cast<uint8_t>((rng >> 24) & 0xFFu);
    }
    std::vector<uint8_t> encodedIncompressible;
    ASSERT_TRUE(ProductCodec::EncodePayload(incompressibleId, "RawBlob", {}, pseudoRandom, {}, true, CompressionMethod::LZ4,
                                            encodedIncompressible));
    EXPECT_EQ(HeaderValue<uint32_t>(encodedIncompressible, 8), 0u);
    EXPECT_EQ(HeaderValue<uint32_t>(encodedIncompressible, 12), 0u);

    // 2. Headers exceeding MAX_HEADER_BYTES (16 MiB) are rejected.
    EXPECT_EQ(ProductCodec::MAX_HEADER_BYTES, 16ULL * 1024ULL * 1024ULL);
    std::vector<uint8_t> oversized(ProductCodec::MAX_HEADER_BYTES + 1, 0u);
    std::vector<uint8_t> oversizedOut;
    EXPECT_EQ(ProductCodec::EncodePayload(Uuid::Create(), "RawBlob", {}, oversized, {}, false, CompressionMethod::LZ4, oversizedOut).error,
              ProductError::InvalidData);

    // 3. Per-dependency depFlags round-trip through SPRD v3, AssetCatalog, and catalog-backed BuildDependencyGraph.
    auto prodA = Build(manager, owner, 10, true);
    prodA->AddDependencies(mesh, false);
    prodA->AddDependencies(skin, true);
    ASSERT_TRUE(manager.SaveAsset(prodA, "test"));

    AssetProductInspection insp;
    ASSERT_TRUE(manager.InspectProduct(owner, "test", insp));
    ASSERT_EQ(insp.dependencies.size(), 2u);
    ASSERT_EQ(insp.dependencyFlags.size(), 2u);
    EXPECT_EQ(insp.dependencies[0], mesh);
    EXPECT_EQ(insp.dependencyFlags[0], 0u);
    EXPECT_EQ(insp.dependencies[1], skin);
    EXPECT_EQ(insp.dependencyFlags[1], ASSET_DEP_FLAG_SOFT);

    AssetCatalogEntry catEntry;
    ASSERT_TRUE(manager.FindCatalogEntry(owner, catEntry));
    EXPECT_EQ(catEntry.type, "ProductTest");
    EXPECT_EQ(catEntry.bulkSize, sizeof(uint32_t));
    std::vector<AssetCatalogDep> catDeps;
    ASSERT_TRUE(manager.GetCatalogDependencies(owner, catDeps));
    ASSERT_EQ(catDeps.size(), 2u);
    EXPECT_EQ(catDeps[0].flags, 0u);
    EXPECT_EQ(catDeps[1].flags, ASSET_DEP_FLAG_SOFT);

    // Fresh AssetManager builds runtime dependency graph straight from catalog.bin without loading any .bin file.
    AssetManager coldManager;
    coldManager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    AssetDependencyGraph graph;
    coldManager.BuildDependencyGraph(graph);
    EXPECT_EQ(graph.Dependencies(owner).size(), 2u);

    // Reserved depFlags are rejected by ProductCodec.
    std::vector<uint8_t> badDepFlagOut;
    const std::array<Uuid, 1>    depArr{mesh};
    const std::array<uint8_t, 1> badFlags{0x02u};
    EXPECT_EQ(ProductCodec::EncodePayload(owner, "RawBlob", depArr, pseudoRandom, {}, false, CompressionMethod::LZ4, badDepFlagOut, badFlags).error,
              ProductError::InvalidData);

    // 4. SaveProductData bulk + ValidateProductBulk enforcement at save, inspect, and load.
    handler->requireBulkAtLeastValue = true;
    auto badBulk                     = Build(manager, Uuid::Create(), 64, false);
    EXPECT_EQ(manager.SaveAsset(badBulk, "test").error, ProductError::InvalidData);

    const Uuid       bulkDataId = Uuid::Create();
    const uint32_t   reqBulk    = 16;
    const auto      *reqBytes   = reinterpret_cast<const uint8_t *>(&reqBulk);
    AssetProductData rawWithBulk{bulkDataId, "ProductTest", {}, {reqBytes, reqBytes + sizeof(reqBulk)}, std::vector<uint8_t>(16, 0xAB), {}};
    ASSERT_TRUE(manager.SaveProductData(std::span(&rawWithBulk, 1), "test"));
    AssetProductInspection bulkInsp;
    ASSERT_TRUE(manager.InspectProduct(bulkDataId, "test", bulkInsp));
    EXPECT_EQ(bulkInsp.bulkSize, 16u);

    // Writing a product with insufficient bulk via SaveProductData must fail InspectProduct and LoadAsset.
    const Uuid       badDataId = Uuid::Create();
    AssetProductData rawBadBulk{badDataId, "ProductTest", {}, {reqBytes, reqBytes + sizeof(reqBulk)}, std::vector<uint8_t>(4, 0xAB), {}};
    ASSERT_TRUE(manager.SaveProductData(std::span(&rawBadBulk, 1), "test"));
    AssetProductInspection badInsp;
    EXPECT_EQ(manager.InspectProduct(badDataId, "test", badInsp).error, ProductError::InvalidData);
    const auto badLoaded = manager.LoadAsset(badDataId, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(badLoaded, nullptr);
    badLoaded->BlockUntilLoaded();
    EXPECT_EQ(badLoaded->GetStatus(), AssetBase::Status::FAILED);
    EXPECT_EQ(badLoaded->GetLoadError(), AssetLoadError::DecodeFailed);
}

TEST_F(AssetProductTest, LazyAndAsyncBulkReadsWorkWithoutEagerFullBulkLoad)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    auto build = Build(manager, mesh, 77, false);
    std::vector<uint8_t> payload(64 * 1024);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
    }
    build->AddBulk(payload.data(), payload.size());
    ASSERT_TRUE(manager.SaveAsset(build, "test"));

    const auto loaded = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loaded, nullptr);
    loaded->BlockUntilLoaded();
    ASSERT_TRUE(loaded->IsLoaded());
    EXPECT_TRUE(loaded->HasBulk());
    EXPECT_EQ(loaded->GetBulkSize(), payload.size());

    // Positional sync range read.
    const auto slice = loaded->ReadBulk(1234, 512);
    ASSERT_EQ(slice.size(), 512u);
    EXPECT_EQ(std::memcmp(slice.data(), payload.data() + 1234, 512u), 0);

    // Concurrent async range reads via ioPool.
    constexpr size_t kReads = 8;
    std::promise<std::vector<uint8_t>> promises[kReads];
    std::future<std::vector<uint8_t>>  futures[kReads];
    for (size_t i = 0; i < kReads; ++i) {
        futures[i] = promises[i].get_future();
        loaded->ReadBulkAsync(i * 4096, 1024, [p = &promises[i]](std::vector<uint8_t> bytes) { p->set_value(std::move(bytes)); });
    }
    for (size_t i = 0; i < kReads; ++i) {
        ASSERT_EQ(futures[i].wait_for(std::chrono::seconds(5)), std::future_status::ready);
        const auto bytes = futures[i].get();
        ASSERT_EQ(bytes.size(), 1024u);
        EXPECT_EQ(std::memcmp(bytes.data(), payload.data() + i * 4096, 1024u), 0);
    }

    // Releasing bulk drops CPU handle cleanly.
    loaded->ReleaseBulk();
    EXPECT_FALSE(loaded->HasBulk());
    EXPECT_TRUE(loaded->ReadBulk(0, 16).empty());
}

TEST_F(AssetProductTest, OnDemandCookCycleFailsWithoutDeadlock)
{
    const auto           idA = Uuid::Create();
    const auto           idB = Uuid::Create();
    ScopedProductCookEnv env(root / "cycle-env");
    ASSERT_TRUE(env.AddSource(idA, "a.ptest"));

    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    // Pre-save B depending on A.
    auto prodB = Build(manager, idB, 2);
    prodB->AddDependencies(idA);
    ASSERT_TRUE(manager.SaveAsset(prodB, "test"));

    // A is missing and will be cooked on-demand to depend on B (forming cycle A -> B -> A).
    env.builder->onRequest = [&](const AssetBuildRequest &, AssetBuildResult &res) {
        auto prodA = Build(manager, idA, 1);
        prodA->AddDependencies(idB);
        if (!manager.SaveAsset(prodA, "test")) {
            res.retCode = AssetBuildRetCode::FAILED;
            return;
        }
        res.retCode = AssetBuildRetCode::SUCCESS;
    };
    manager.SetSourceCatalog(env.db);
    const auto closureReq = manager.LoadAssetClosureAsync(idA, AssetLoadPolicy::AllowCook);
    ASSERT_NE(closureReq, nullptr);

    ASSERT_EQ(closureReq->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(closureReq->IsResolved());
    const auto &closure = closureReq->GetResult();
    EXPECT_FALSE(closure.Succeeded());
    EXPECT_TRUE(closure.hasCycle);
    ASSERT_FALSE(closure.failures.empty());
    EXPECT_EQ(closure.failures.front().error, AssetLoadError::DependencyCycle);
    manager.SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetProductTest, TargetedHotReloadPreservesUnrelatedAssetsAndRecordsChangeFeed)
{
    const auto idA = Uuid::Create();
    const auto idB = Uuid::Create();

    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
    ASSERT_TRUE(manager.SaveAsset(Build(manager, idA, 10), "test"));
    ASSERT_TRUE(manager.SaveAsset(Build(manager, idB, 20), "test"));

    const auto loadedA = manager.LoadAsset(idA, AssetLoadPolicy::ProductsOnly);
    const auto loadedB = manager.LoadAsset(idB, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(loadedA && loadedB);
    loadedA->BlockUntilLoaded();
    loadedB->BlockUntilLoaded();

    uint64_t serial = manager.GetProductChangeSerial();
    ASSERT_TRUE(manager.SaveAsset(Build(manager, idA, 11), "test"));

    // Unrelated asset B stays cached (same pointer); A is invalidated.
    EXPECT_EQ(manager.FindAsset(idB).get(), loadedB.get());
    EXPECT_EQ(manager.FindAsset(idA), nullptr);

    // RefreshProductIndex also preserves unrelated cached asset B.
    manager.RefreshProductIndex();
    EXPECT_EQ(manager.FindAsset(idB).get(), loadedB.get());

    std::vector<Uuid> changed;
    ASSERT_TRUE(manager.ConsumeProductChanges(serial, changed));
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_EQ(changed[0], idA);
    EXPECT_EQ(serial, manager.GetProductChangeSerial());
}

TEST_F(AssetProductTest, BulkIoServiceBoundedLruFdPoolAndImmutableGenerationSurvival)
{
    auto *bulkIo = BulkIoService::Get();
    struct LimitGuard {
        BulkIoService *svc;
        uint32_t       prev;
        ~LimitGuard()
        {
            svc->SetMaxOpenHandles(prev);
        }
    } limitGuard{bulkIo, bulkIo->GetMaxOpenHandles()};
    bulkIo->SetMaxOpenHandles(8u);
    bulkIo->ResetCounters();

    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    constexpr size_t kAssetCount = 100;
    constexpr size_t kPayloadLen = 4096;
    std::vector<Uuid> ids(kAssetCount);
    for (size_t i = 0; i < kAssetCount; ++i) {
        ids[i] = Uuid::Create();
        auto prod = Build(manager, ids[i], static_cast<uint32_t>(i));
        std::vector<uint8_t> payload(kPayloadLen, static_cast<uint8_t>(i & 0xFFu));
        payload[0] = static_cast<uint8_t>((i * 7u + 3u) & 0xFFu);
        prod->AddBulk(payload.data(), payload.size());
        ASSERT_TRUE(manager.SaveAsset(prod, "test"));
    }

    std::vector<AssetPtr> loaded(kAssetCount);
    for (size_t i = 0; i < kAssetCount; ++i) {
        loaded[i] = manager.LoadAsset(ids[i], AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded[i], nullptr);
    }
    for (const auto &asset : loaded) {
        asset->BlockUntilLoaded();
        ASSERT_TRUE(asset->IsLoaded());
        EXPECT_TRUE(asset->HasBulk());
    }

    // Loose FDs are opened lazily, so zero handles are open right after header loads.
    EXPECT_EQ(bulkIo->GetStats().openLooseHandles, 0u);
    const auto genDir = root / ".bulk_gen";
    EXPECT_TRUE(std::filesystem::is_directory(genDir));

    // Reading all 100 loose bulk backings keeps open OS handles strictly <= maxOpenHandles (8).
    for (size_t i = 0; i < kAssetCount; ++i) {
        const auto bytes = loaded[i]->ReadBulk(0, kPayloadLen);
        ASSERT_EQ(bytes.size(), kPayloadLen);
        EXPECT_EQ(bytes[0], static_cast<uint8_t>((i * 7u + 3u) & 0xFFu));
        EXPECT_EQ(bytes[kPayloadLen - 1], static_cast<uint8_t>(i & 0xFFu));
        EXPECT_LE(bulkIo->GetStats().openLooseHandles, 8u);
    }
    EXPECT_GT(bulkIo->GetStats().lruEvictions, 0u);

    // Overwrite asset 0 and delete asset 1 while v1 handles remain live: immutable .bulk_gen links survive cleanly.
    {
        auto prodV2 = Build(manager, ids[0], 9999u);
        std::vector<uint8_t> v2Bytes(kPayloadLen, 0xEEu);
        prodV2->AddBulk(v2Bytes.data(), v2Bytes.size());
        ASSERT_TRUE(manager.SaveAsset(prodV2, "test"));
    }
    const std::array<Uuid, 1> toDelete{ids[1]};
    manager.RemoveProductsFromWritableBundles(toDelete);

    const auto v1Bytes0 = loaded[0]->ReadBulk(0, kPayloadLen);
    ASSERT_EQ(v1Bytes0.size(), kPayloadLen);
    EXPECT_EQ(v1Bytes0[0], 3u);
    const auto v1Bytes1 = loaded[1]->ReadBulk(0, kPayloadLen);
    ASSERT_EQ(v1Bytes1.size(), kPayloadLen);
    EXPECT_EQ(v1Bytes1[0], 10u);

    const auto v2Loaded = manager.LoadAsset(ids[0], AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(v2Loaded, nullptr);
    v2Loaded->BlockUntilLoaded();
    ASSERT_TRUE(v2Loaded->IsLoaded());
    const auto v2Bytes = v2Loaded->ReadBulk(0, kPayloadLen);
    ASSERT_EQ(v2Bytes.size(), kPayloadLen);
    EXPECT_EQ(v2Bytes[0], 0xEEu);

    // Releasing half via ReleaseBulk() and dropping the rest unlinks all .bulk_gen files.
    for (size_t i = 0; i < kAssetCount / 2; ++i) {
        loaded[i]->ReleaseBulk();
        EXPECT_FALSE(loaded[i]->HasBulk());
    }
    loaded.clear();
    EXPECT_TRUE(v2Loaded->HasBulk());
    const auto countGenFiles = [&]() {
        size_t          count = 0;
        std::error_code ec;
        if (std::filesystem::is_directory(genDir, ec)) {
            for (const auto &entry : std::filesystem::directory_iterator(genDir, ec)) {
                if (entry.is_regular_file(ec)) {
                    ++count;
                }
            }
        }
        return count;
    };
    EXPECT_EQ(countGenFiles(), 1u);
    v2Loaded->ReleaseBulk();
    EXPECT_EQ(countGenFiles(), 0u);
}

TEST_F(AssetProductTest, BulkIoServiceCancellablePriorityReadAsync)
{
    auto *bulkIo = BulkIoService::Get();
    bulkIo->ResetCounters();

    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    const Uuid           id = Uuid::Create();
    std::vector<uint8_t> payload(8192);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i * 13u + 5u) & 0xFFu);
    }
    auto prod = Build(manager, id, 42u);
    prod->AddBulk(payload.data(), payload.size());
    ASSERT_TRUE(manager.SaveAsset(prod, "test"));

    auto loaded = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loaded, nullptr);
    loaded->BlockUntilLoaded();
    ASSERT_TRUE(loaded->IsLoaded());

    // Pre-cancelled read short-circuits with empty bytes and increments cancelledReads.
    auto                             cancelledToken = std::make_shared<BulkReadToken>();
    cancelledToken->Cancel();
    std::promise<std::vector<uint8_t>> cancelPromise;
    auto                               cancelFuture = cancelPromise.get_future();
    loaded->ReadBulkAsync(
        0, 2048, [&cancelPromise](std::vector<uint8_t> bytes) { cancelPromise.set_value(std::move(bytes)); }, cancelledToken,
        BulkIoPriority::Low);
    ASSERT_EQ(cancelFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(cancelFuture.get().empty());
    EXPECT_GE(bulkIo->GetStats().cancelledReads, 1u);

    // High-priority read returns exact payload.
    auto                               activeToken = std::make_shared<BulkReadToken>();
    std::promise<std::vector<uint8_t>> okPromise;
    auto                               okFuture = okPromise.get_future();
    loaded->ReadBulkAsync(
        1024, 2048, [&okPromise](std::vector<uint8_t> bytes) { okPromise.set_value(std::move(bytes)); }, activeToken, BulkIoPriority::High);
    ASSERT_EQ(okFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const auto bytes = okFuture.get();
    ASSERT_EQ(bytes.size(), 2048u);
    EXPECT_EQ(std::memcmp(bytes.data(), payload.data() + 1024, 2048u), 0);
}

TEST_F(AssetProductTest, PackageFileSystemConcurrentImmutableRangeReads)
{
    AssetManager writer;
    writer.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    writer.AddAssetProductBundle(new AssetProductBundle(fs, "src"));

    constexpr size_t                     kCount = 8;
    std::vector<Uuid>                    ids(kCount);
    std::vector<std::vector<uint8_t>>    payloads(kCount);
    std::vector<sky_test::PackageEntrySpec> entries;
    for (size_t i = 0; i < kCount; ++i) {
        ids[i] = Uuid::Create();
        payloads[i].resize(4096);
        for (size_t b = 0; b < payloads[i].size(); ++b) {
            payloads[i][b] = static_cast<uint8_t>((i * 31u + b * 7u) & 0xFFu);
        }
        auto prod = Build(writer, ids[i], static_cast<uint32_t>(100 + i));
        prod->AddBulk(payloads[i].data(), payloads[i].size());
        ASSERT_TRUE(writer.SaveAsset(prod, "src"));

        const auto           rel  = ProductPath(ids[i]);
        const auto           file = fs->OpenFile(rel);
        std::vector<uint8_t> raw;
        ASSERT_TRUE(file && file->ReadBin(raw));
        std::string relLogical;
        ASSERT_TRUE(NormalizeLogicalPath(rel.GetStr(), relLogical));
        entries.push_back({.path = relLogical, .payload = std::string(reinterpret_cast<const char *>(raw.data()), raw.size())});
    }

    const auto pkgDir = root / "pkg";
    std::filesystem::create_directories(pkgDir);
    sky_test::WritePackageVolume(pkgDir / "bundle001.pkg", entries);

    CounterPtr<PackageFileSystem> pkgFs =
        new PackageFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(pkgDir.string()))), "bundle001.pkg");
    ASSERT_TRUE(pkgFs->IsValid());

    auto *bulkIo = BulkIoService::Get();
    const uint64_t looseBefore = bulkIo->GetStats().activeLooseBackings;

    AssetManager reader;
    reader.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    reader.AddAssetProductBundle(new AssetProductBundle(pkgFs, "pkg"));

    std::vector<AssetPtr> loaded(kCount);
    for (size_t i = 0; i < kCount; ++i) {
        loaded[i] = reader.LoadAsset(ids[i], AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded[i], nullptr);
        loaded[i]->BlockUntilLoaded();
        ASSERT_TRUE(loaded[i]->IsLoaded());
    }
    // Container backings never create loose FD pool entries.
    EXPECT_EQ(bulkIo->GetStats().activeLooseBackings, looseBefore);

    std::atomic<bool>        mismatch{false};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            for (size_t iter = 0; iter < 80; ++iter) {
                const size_t idx    = (t + iter) % kCount;
                const size_t offset = ((iter * 137u + t * 53u) % 2048u);
                const size_t len    = 1024u;
                const auto   slice  = loaded[idx]->ReadBulk(offset, len);
                if (slice.size() != len || std::memcmp(slice.data(), payloads[idx].data() + offset, len) != 0) {
                    mismatch.store(true, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto &t : threads) {
        t.join();
    }
    EXPECT_FALSE(mismatch.load());
}

TEST_F(AssetProductTest, AntiPoisoningConcurrentLoadVsPublishStress)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    const Uuid id = Uuid::Create();
    const auto makeVersion = [&](uint32_t ver) {
        auto                 prod = Build(manager, id, ver);
        std::vector<uint8_t> bulk(2048, static_cast<uint8_t>(ver & 0xFFu));
        prod->AddBulk(bulk.data(), bulk.size());
        return prod;
    };
    ASSERT_TRUE(manager.SaveAsset(makeVersion(1u), "test"));

    std::atomic<bool>        stop{false};
    std::atomic<bool>        tornRead{false};
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                auto raw = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
                if (!raw) {
                    continue;
                }
                raw->BlockUntilLoaded();
                if (!raw->IsLoaded()) {
                    continue;
                }
                const auto     asset = std::static_pointer_cast<ProductTestAsset>(raw);
                const uint32_t ver   = asset->value;
                const auto     bulk  = asset->ReadBulk(0, 2048);
                if (bulk.size() != 2048u || bulk[0] != static_cast<uint8_t>(ver & 0xFFu) ||
                    bulk[2047] != static_cast<uint8_t>(ver & 0xFFu)) {
                    tornRead.store(true, std::memory_order_relaxed);
                }
            }
        });
    }

    constexpr uint32_t kFinalVersion = 30u;
    for (uint32_t ver = 2u; ver <= kFinalVersion; ++ver) {
        ASSERT_TRUE(manager.SaveAsset(makeVersion(ver), "test"));
    }
    stop.store(true, std::memory_order_release);
    for (auto &t : readers) {
        t.join();
    }
    AssetExecutor::Get()->WaitForAll();
    EXPECT_FALSE(tornRead.load());

    // Final cache state must never remain poisoned with an older version.
    auto finalRaw = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(finalRaw, nullptr);
    finalRaw->BlockUntilLoaded();
    ASSERT_TRUE(finalRaw->IsLoaded());
    const auto finalAsset = std::static_pointer_cast<ProductTestAsset>(finalRaw);
    EXPECT_EQ(finalAsset->value, kFinalVersion);
    const auto finalBulk = finalAsset->ReadBulk(0, 2048);
    ASSERT_EQ(finalBulk.size(), 2048u);
    EXPECT_EQ(finalBulk[0], static_cast<uint8_t>(kFinalVersion & 0xFFu));
}

TEST_F(AssetProductTest, NonBlockingClosureAsyncSaturationAndCancellation)
{
    AssetManager manager;
    manager.RegisterAssetHandler("ProductTest", new ProductTestHandler);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    // Build a 16-node layered diamond graph and fire 16 concurrent LoadAssetClosureAsync requests.
    std::vector<Uuid> ids(16);
    for (auto &id : ids) {
        id = Uuid::Create();
    }
    for (int i = 15; i >= 0; --i) {
        auto prod = Build(manager, ids[static_cast<size_t>(i)], static_cast<uint32_t>(i));
        if (i < 12) {
            prod->AddDependencies(ids[static_cast<size_t>(i + 1)]);
            prod->AddDependencies(ids[static_cast<size_t>(std::min(15, i + 4))]);
        }
        ASSERT_TRUE(manager.SaveAsset(prod, "test"));
    }

    std::vector<std::shared_ptr<AssetClosureRequest>> requests;
    requests.reserve(16);
    for (size_t i = 0; i < 16; ++i) {
        requests.push_back(manager.LoadAssetClosureAsync(ids[0], AssetLoadPolicy::ProductsOnly));
    }
    for (const auto &req : requests) {
        ASSERT_NE(req, nullptr);
        ASSERT_EQ(req->GetWaitHandle().wait_for(std::chrono::seconds(10)), std::future_status::ready);
        EXPECT_TRUE(req->IsResolved());
        EXPECT_TRUE(req->GetResult().Succeeded());
        EXPECT_EQ(req->GetResult().assets.size(), 16u);
    }

    // Immediate cancellation settles cleanly with AssetLoadError::Cancelled.
    const auto cancelReq = manager.LoadAssetClosureAsync(ids[0], AssetLoadPolicy::ProductsOnly);
    cancelReq->Cancel();
    ASSERT_EQ(cancelReq->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(cancelReq->IsResolved());
    const auto &cancelResult = cancelReq->GetResult();
    if (!cancelResult.Succeeded()) {
        ASSERT_FALSE(cancelResult.failures.empty());
        EXPECT_EQ(cancelResult.failures.front().error, AssetLoadError::Cancelled);
    }
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetProductTest, PackagedSkyPgk2AndReadOnlyLooseBundleLoadAndBulkRead)
{
    const auto stageRoot   = root / "stage";
    const auto productsDir = stageRoot / "products";
    const auto configsDir  = stageRoot / "configs";
    std::filesystem::create_directories(productsDir);
    std::filesystem::create_directories(configsDir);
    {
        std::ofstream cfg(configsDir / "modules_game.json", std::ios::binary);
        cfg << "{\"modules\":[]}\n";
    }

    // Author a 2-asset dependency chain (parent -> child with 4096-byte bulk payload) into stage/products/.
    const Uuid           parentId = Uuid::Create();
    const Uuid           childId  = Uuid::Create();
    std::vector<uint8_t> expectedBulk(4096u);
    for (size_t i = 0; i < expectedBulk.size(); ++i) {
        expectedBulk[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
    }

    {
        AssetManager writerMgr;
        writerMgr.RegisterAssetHandler("ProductTest", new ProductTestHandler);
        FileSystemPtr prodFs = new NativeFileSystem(FilePath(productsDir));
        writerMgr.AddAssetProductBundle(new AssetProductBundle(prodFs, "stage"));

        auto child = Build(writerMgr, childId, 9001u);
        child->AddBulk(expectedBulk.data(), expectedBulk.size());
        ASSERT_TRUE(writerMgr.SaveAsset(child, "stage"));

        auto parent = Build(writerMgr, parentId, 1001u);
        parent->AddDependencies(childId);
        ASSERT_TRUE(writerMgr.SaveAsset(parent, "stage"));

        AssetProductInspection pInsp;
        AssetProductInspection cInsp;
        ASSERT_TRUE(writerMgr.InspectProduct(parentId, "stage", pInsp));
        ASSERT_TRUE(writerMgr.InspectProduct(childId, "stage", cInsp));

        AssetCatalogEntry pEntry;
        pEntry.uuid            = parentId;
        pEntry.type            = "ProductTest";
        pEntry.path            = "scenes/demo.product";
        pEntry.chunkId         = 0u;
        pEntry.headerSize      = pInsp.headerSize;
        pEntry.bulkSize        = pInsp.bulkSize;
        pEntry.contentChecksum = pInsp.checksum;
        pEntry.dependencies.push_back({childId, 0u});

        AssetCatalogEntry cEntry;
        cEntry.uuid            = childId;
        cEntry.type            = "ProductTest";
        cEntry.path            = "dlc/bulk.product";
        cEntry.chunkId         = 1u;
        cEntry.headerSize      = cInsp.headerSize;
        cEntry.bulkSize        = cInsp.bulkSize;
        cEntry.contentChecksum = cInsp.checksum;

        const std::array<AssetCatalogEntry, 2> catalogEntries = {pEntry, cEntry};
        const AssetCatalog                     catalog        = AssetCatalog::FromEntries(catalogEntries);
        ASSERT_TRUE(AssetCatalog::SaveAtomic(prodFs, catalog));
    }

    // 1. Loose read-only bundle must stream bulk without creating .bulk_gen/.
    {
        FileSystemPtr roBase   = new NativeFileSystem(FilePath(stageRoot), true);
        FileSystemPtr bundleFs = CreateBundleFileSystem(roBase);
        ASSERT_NE(bundleFs, nullptr);
        EXPECT_TRUE(bundleFs->IsReadOnly());

        AssetManager runtimeMgr;
        runtimeMgr.RegisterAssetHandler("ProductTest", new ProductTestHandler);
        runtimeMgr.AddAssetProductBundle(new AssetProductBundle(bundleFs->CreateSubSystem("products", false), "products"));

        const auto loaded = runtimeMgr.LoadAsset(childId, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded, nullptr);
        loaded->BlockUntilLoaded();
        ASSERT_TRUE(loaded->IsLoaded());

        std::promise<std::vector<uint8_t>> asyncPromise;
        auto                               asyncFuture = asyncPromise.get_future();
        loaded->ReadBulkAsync(123u, 512u, [&asyncPromise](std::vector<uint8_t> bytes) { asyncPromise.set_value(std::move(bytes)); });
        ASSERT_EQ(asyncFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        const auto slice = asyncFuture.get();
        ASSERT_EQ(slice.size(), 512u);
        EXPECT_EQ(std::memcmp(slice.data(), expectedBulk.data() + 123u, 512u), 0);
        EXPECT_FALSE(std::filesystem::exists(productsDir / ".bulk_gen"));
    }

    // 2. Pack into multi-group/multi-volume SKYPGK2 container, mount via CreateBundleFileSystem, and stream bulk async.
    const auto                     pkgOutDir = root / "pkg_out";
    std::vector<PackageWriteEntry> allEntries;
    std::string                    collectErr;
    ASSERT_TRUE(CollectDirectoryPackageEntries(stageRoot, {"configs", "products"}, allEntries, collectErr)) << collectErr;

    std::string childRelLogical;
    ASSERT_TRUE(NormalizeLogicalPath(ProductPath(childId).GetStr(), childRelLogical));
    const std::string childLogical = "products/" + childRelLogical;
    PackageWriteGroup baseGroup{"base", {}};
    PackageWriteGroup dlcGroup{"dlc_pack", {}};
    for (auto &entry : allEntries) {
        if (entry.logicalPath == childLogical) {
            dlcGroup.entries.push_back(std::move(entry));
        } else {
            baseGroup.entries.push_back(std::move(entry));
        }
    }

    PackageWriteOptions writeOpts;
    writeOpts.outputDir        = pkgOutDir;
    writeOpts.packageId        = "com.skyengine.e2e";
    writeOpts.volumeLimitBytes = 2048u;
    writeOpts.groups           = {std::move(baseGroup), std::move(dlcGroup)};
    const auto written         = WritePackage(writeOpts);
    ASSERT_TRUE(written.ok) << written.error;
    ASSERT_TRUE(std::filesystem::is_regular_file(pkgOutDir / PKG_META_FILENAME));
    EXPECT_EQ(written.groups.size(), 2u);

    {
        FileSystemPtr roPkgBase = new NativeFileSystem(FilePath(pkgOutDir), true);
        FileSystemPtr bundleFs  = CreateBundleFileSystem(roPkgBase);
        ASSERT_NE(bundleFs, nullptr);
        EXPECT_TRUE(bundleFs->IsReadOnly());

        AssetManager runtimeMgr;
        runtimeMgr.RegisterAssetHandler("ProductTest", new ProductTestHandler);
        const auto pkgProductsFs = bundleFs->CreateSubSystem("products", false);
        ASSERT_NE(pkgProductsFs, nullptr);
        runtimeMgr.AddAssetProductBundle(new AssetProductBundle(pkgProductsFs, "products"));

        const auto closureReq = runtimeMgr.LoadAssetClosureAsync(parentId, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(closureReq, nullptr);
        ASSERT_EQ(closureReq->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
        ASSERT_TRUE(closureReq->GetResult().Succeeded());
        ASSERT_EQ(closureReq->GetResult().assets.size(), 2u);

        const auto childAsset = std::static_pointer_cast<ProductTestAsset>(runtimeMgr.LoadAsset(childId, AssetLoadPolicy::ProductsOnly));
        ASSERT_NE(childAsset, nullptr);
        childAsset->BlockUntilLoaded();
        EXPECT_EQ(childAsset->value, 9001u);

        const auto syncBulk = childAsset->ReadBulk(0u, expectedBulk.size());
        EXPECT_EQ(syncBulk, expectedBulk);

        std::promise<std::vector<uint8_t>> asyncPromise;
        auto                               asyncFuture = asyncPromise.get_future();
        childAsset->ReadBulkAsync(1024u, 768u, [&asyncPromise](std::vector<uint8_t> bytes) { asyncPromise.set_value(std::move(bytes)); });
        ASSERT_EQ(asyncFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        const auto asyncSlice = asyncFuture.get();
        ASSERT_EQ(asyncSlice.size(), 768u);
        EXPECT_EQ(std::memcmp(asyncSlice.data(), expectedBulk.data() + 1024u, 768u), 0);
        EXPECT_FALSE(std::filesystem::exists(pkgOutDir / ".bulk_gen"));
    }
    AssetExecutor::Get()->WaitForAll();
}
