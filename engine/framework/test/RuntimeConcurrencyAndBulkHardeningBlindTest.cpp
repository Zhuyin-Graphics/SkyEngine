// Blind tests for AssetExecutor, BulkIoService cross-process sessions and shutdown re-entrancy,
// WorldSubSystemRegistry immutable snapshots, AssetBuilderManager atomic mount gate, Archives, and AssetProduct.

#include <core/archive/MemoryStreamArchive.h>
#include <core/archive/StreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/file/PackageWriter.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>

#include <framework/asset/Asset.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookEngine.h>
#include <framework/asset/ISourceCatalog.h>
#include <framework/asset/ProductCodec.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/World.h>
#include <framework/world/WorldSubSystemRegistry.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace sky;

namespace {

    struct ScopedTempDir {
        std::filesystem::path root;

        explicit ScopedTempDir(std::string_view prefix)
        {
            std::error_code ec;
            const auto      base = std::filesystem::temp_directory_path(ec);
            EXPECT_FALSE(ec);
            root = base / (std::string(prefix) + "-" + Uuid::Create().ToString());
            std::filesystem::create_directories(ToNativeFsPath(root), ec);
            EXPECT_FALSE(ec);
        }

        ~ScopedTempDir()
        {
            AssetExecutor::Get()->WaitForAll();
            if (root.empty()) {
                return;
            }
            std::error_code ec;
            std::filesystem::remove_all(ToNativeFsPath(root), ec);
            EXPECT_FALSE(ec);
        }
    };

    bool WriteTextFile(const std::filesystem::path &path, std::string_view text)
    {
        std::error_code ec;
        std::filesystem::create_directories(ToNativeFsPath(path.parent_path()), ec);
        if (ec) {
            return false;
        }
        std::ofstream out(ToNativeFsPath(path), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        return static_cast<bool>(out);
    }

    struct SharedGate {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    open = false;

        void Wait()
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait_for(lock, std::chrono::seconds(10), [this]() { return open; });
        }

        void Open()
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                open = true;
            }
            cv.notify_all();
        }
    };

    // Delays slightly in destructor to widen races against WaitForLoads / WaitForAll return.
    struct DestructorProbe {
        std::shared_ptr<std::atomic<uint32_t>> destroyedCount;
        std::shared_ptr<std::atomic<bool>>     waitReturned;
        std::shared_ptr<std::atomic<uint32_t>> lateDestructions;

        DestructorProbe(std::shared_ptr<std::atomic<uint32_t>> destroyed,
                        std::shared_ptr<std::atomic<bool>>     returned,
                        std::shared_ptr<std::atomic<uint32_t>> late)
            : destroyedCount(std::move(destroyed)), waitReturned(std::move(returned)), lateDestructions(std::move(late))
        {
        }
        DestructorProbe(DestructorProbe &&other) noexcept
            : destroyedCount(std::move(other.destroyedCount)),
              waitReturned(std::move(other.waitReturned)),
              lateDestructions(std::move(other.lateDestructions))
        {
        }
        DestructorProbe(const DestructorProbe &) = delete;

        ~DestructorProbe()
        {
            if (destroyedCount) {
                for (int i = 0; i < 64; ++i) {
                    std::this_thread::yield();
                }
                if (waitReturned && waitReturned->load(std::memory_order_acquire) && lateDestructions) {
                    lateDestructions->fetch_add(1u, std::memory_order_acq_rel);
                }
                destroyedCount->fetch_add(1u, std::memory_order_acq_rel);
            }
        }
    };

    std::vector<uint8_t> MakePatternBytes(size_t count, uint8_t seed)
    {
        std::vector<uint8_t> out(count, 0u);
        for (size_t i = 0; i < count; ++i) {
            out[i] = static_cast<uint8_t>((i * 41u + seed * 17u + 3u) & 0xFFu);
        }
        return out;
    }

    bool WriteProductWithBulk(const FileSystemPtr     &bundleFs,
                              const Uuid              &uuid,
                              std::span<const uint8_t> bulkBytes,
                              AssetProductInspection  &outInspect,
                              std::vector<uint8_t>    *outEncoded = nullptr)
    {
        const std::array<uint8_t, 8> headerPayload{'B', 'L', 'K', 'H', 1u, 2u, 3u, 4u};
        std::vector<uint8_t>         encoded;
        if (!ProductCodec::EncodePayload(uuid, "HardeningBulkAsset", {}, headerPayload, bulkBytes, false, CompressionMethod::LZ4, encoded)) {
            return false;
        }
        if (outEncoded != nullptr) {
            *outEncoded = encoded;
        }
        const auto rel = ProductFilePath(uuid);
        const auto tmp = FilePath(rel.GetStr() + "." + Uuid::Create().ToString() + ".tmp");
        if (!bundleFs->WriteFileExclusive(tmp, encoded) || !bundleFs->ReplaceFileAtomic(tmp, rel)) {
            return false;
        }
        const auto file = bundleFs->OpenFile(rel);
        return file != nullptr && static_cast<bool>(ProductCodec::VerifyFullProduct(file, uuid, outInspect));
    }

    BulkReadResult SyncReadAsync(BulkIoService &service, BulkReadRequest request)
    {
        auto state = std::make_shared<std::pair<std::promise<BulkReadResult>, std::atomic<bool>>>();
        auto fut   = state->first.get_future();
        service.ReadAsync(std::move(request), [state](BulkReadResult res) {
            if (!state->second.exchange(true, std::memory_order_acq_rel)) {
                state->first.set_value(std::move(res));
            }
        });
        if (fut.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
            return BulkReadResult{AssetLoadError::Cancelled, {}};
        }
        return fut.get();
    }

    bool IsLowerHex16(std::string_view s)
    {
        if (s.size() != 16u) {
            return false;
        }
        for (const char ch : s) {
            const bool isDigit = ch >= '0' && ch <= '9';
            const bool isHex   = ch >= 'a' && ch <= 'f';
            if (!isDigit && !isHex) {
                return false;
            }
        }
        return true;
    }

    // Parses `<uuid>.<16hex>.g<id>.bin` and extracts the 16-hex session token.
    bool ParseSessionBulkGenFilename(std::string_view name, const Uuid &expectedUuid, std::string &outSessionHex)
    {
        const std::string prefix = expectedUuid.ToString() + ".";
        if (!name.starts_with(prefix) || !name.ends_with(".bin")) {
            return false;
        }
        const std::string_view rest = name.substr(prefix.size(), name.size() - prefix.size() - 4u);
        const size_t           dot  = rest.find('.');
        if (dot == std::string_view::npos) {
            return false;
        }
        const std::string_view sessionPart = rest.substr(0u, dot);
        const std::string_view genPart     = rest.substr(dot + 1u);
        if (!IsLowerHex16(sessionPart) || genPart.size() < 2u || genPart[0] != 'g') {
            return false;
        }
        for (size_t i = 1u; i < genPart.size(); ++i) {
            if (genPart[i] < '0' || genPart[i] > '9') {
                return false;
            }
        }
        outSessionHex.assign(sessionPart);
        return true;
    }

    struct HardeningSubSystemConfig {
        int32_t limit = 16;
        bool    flag  = true;
    };

    struct HardeningDummySubSystem final : IWorldSubSystem {
        int32_t limit = 0;
        explicit HardeningDummySubSystem(int32_t inLimit) : limit(inLimit)
        {
        }
    };

    enum class HardeningEnumU8 : uint8_t {
        Zero = 0,
        One  = 1,
        Two  = 2,
        END  = 3,
    };

    enum class HardeningEnumOffsetU32 : uint32_t {
        First  = 10,
        Second = 11,
        Third  = 12,
        END    = 13,
    };

    struct HardeningEnumHolder {
        HardeningEnumU8        smallMode  = HardeningEnumU8::One;
        HardeningEnumOffsetU32 offsetMode = HardeningEnumOffsetU32::Second;
    };

    struct HardeningUnorderedAggregate {
        std::unordered_map<std::string, int32_t>                         strToInt;
        std::unordered_map<int32_t, std::string>                         intToStr;
        std::unordered_set<std::string>                                  strSet;
        std::unordered_set<int32_t>                                      intSet;
        std::unordered_map<std::string, std::unordered_set<std::string>> nestedMap;

        bool operator==(const HardeningUnorderedAggregate &) const = default;
    };

    struct ScopedTypeUnregister {
        std::vector<Uuid> ids;

        ~ScopedTypeUnregister()
        {
            auto *ctx = SerializationContext::Get();
            for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
                ctx->Unregister(*it);
            }
        }
    };

    class HardeningProductAsset final : public AssetBase {
    public:
        uint32_t       value = 0u;
        const uint8_t *GetData() const override
        {
            return reinterpret_cast<const uint8_t *>(&value);
        }
    };

    class HardeningProductHandler final : public AssetHandlerBase {
    public:
        std::shared_ptr<AssetBase> CreateAsset() override
        {
            return std::make_shared<HardeningProductAsset>();
        }
        bool Load(IStreamArchive &archive, const AssetPtr &asset) override
        {
            auto &val = std::static_pointer_cast<HardeningProductAsset>(asset)->value;
            return archive.Load(val);
        }
        bool SaveChecked(OStreamArchive &archive, const AssetPtr &asset) override
        {
            const auto val = std::static_pointer_cast<HardeningProductAsset>(asset)->value;
            return archive.Save(val);
        }
    };

    class MountGateSourceCatalog final : public ISourceCatalog {
    public:
        std::unordered_map<Uuid, std::string>        paths;
        std::unordered_map<std::string, Uuid>        reversePaths;
        std::string                                  assetType;

        void Add(const Uuid &id, std::string path)
        {
            reversePaths[path] = id;
            paths[id]          = std::move(path);
        }

        bool ResolvePath(const std::string &path, Uuid &out) const override
        {
            const auto it = reversePaths.find(path);
            if (it == reversePaths.end()) {
                return false;
            }
            out = it->second;
            return true;
        }
        bool Exists(const Uuid &id) const override
        {
            return paths.contains(id);
        }
        bool GetType(const Uuid &id, std::string &out) const override
        {
            if (!paths.contains(id)) {
                return false;
            }
            out = assetType;
            return true;
        }
        bool GetTarget(const Uuid &, std::string &out) const override
        {
            out = "windows";
            return true;
        }
        bool GetSourcePath(const Uuid &id, std::string &out) const override
        {
            const auto it = paths.find(id);
            if (it == paths.end()) {
                return false;
            }
            out = it->second;
            return true;
        }
    };

    class MountGateCookBuilder final : public AssetBuilder {
    public:
        MountGateCookBuilder(AssetManager &amRef, std::string typeName) : am(amRef), assetType(std::move(typeName))
        {
        }

        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> exts{".mgate"};
            return exts;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return assetType;
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            auto asset = std::static_pointer_cast<HardeningProductAsset>(am.CreateBuildAsset(request.assetInfo->uuid, Name(assetType.c_str())));
            if (!asset) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "missing handler";
                return;
            }
            asset->value = 777u;
            if (const auto st = am.SaveAsset(asset, request.target, request.publication); !st) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = st.Describe();
                return;
            }
            result.retCode = AssetBuildRetCode::SUCCESS;
        }

    private:
        AssetManager &am;
        std::string   assetType;
    };

    class FaultInjectingProductFs final : public NativeFileSystem {
    public:
        explicit FaultInjectingProductFs(const FilePath &root) : NativeFileSystem(root)
        {
        }

        mutable std::atomic<uint32_t> writeCalls{0u};
        mutable std::atomic<uint32_t> replaceCalls{0u};
        uint32_t                      failWriteAt = 0u;
        std::string                   failReplaceTargetGeneric;

        void ResetFaults(uint32_t newFailWriteAt = 0u, const FilePath &newFailReplaceTarget = {})
        {
            writeCalls.store(0u, std::memory_order_release);
            replaceCalls.store(0u, std::memory_order_release);
            failWriteAt              = newFailWriteAt;
            failReplaceTargetGeneric = std::filesystem::path(newFailReplaceTarget.GetStr()).generic_string();
        }

        FileOperationStatus WriteFileExclusive(const FilePath &path, std::span<const uint8_t> bytes) const override
        {
            const uint32_t n = writeCalls.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            if (failWriteAt != 0u && n == failWriteAt) {
                return {FileOperationError::IOError, "injected WriteFileExclusive failure"};
            }
            return NativeFileSystem::WriteFileExclusive(path, bytes);
        }

        FileOperationStatus ReplaceFileAtomic(const FilePath &from, const FilePath &to) const override
        {
            replaceCalls.fetch_add(1u, std::memory_order_acq_rel);
            const auto targetGeneric = std::filesystem::path(to.GetStr()).generic_string();
            if (!failReplaceTargetGeneric.empty() && targetGeneric == failReplaceTargetGeneric) {
                return {FileOperationError::IOError, "injected ReplaceFileAtomic failure"};
            }
            return NativeFileSystem::ReplaceFileAtomic(from, to);
        }
    };

} // namespace

TEST(RuntimeConcurrencyAndBulkHardening, AssetExecutorDependentAsyncMultiParentFanInWithCompletedParentZero)
{
    auto                 *exec  = AssetExecutor::Get();
    constexpr int         ITERS = 200;
    std::atomic<uint32_t> prematureChildRuns{0u};

    for (int iter = 0; iter < ITERS; ++iter) {
        auto gate           = std::make_shared<SharedGate>();
        auto completedCount = std::make_shared<std::atomic<uint32_t>>(0u);
        auto childStarted   = std::make_shared<std::atomic<bool>>(false);

        auto p0 = exec->DependentAsync([completedCount]() { completedCount->fetch_add(1u, std::memory_order_release); });
        ASSERT_EQ(p0.second.wait_for(std::chrono::seconds(10)), std::future_status::ready);

        auto p1 = exec->DependentAsync([gate, completedCount]() {
            gate->Wait();
            completedCount->fetch_add(1u, std::memory_order_release);
        });
        auto p2 = exec->SubmitIoTask([gate, completedCount]() {
            gate->Wait();
            completedCount->fetch_add(1u, std::memory_order_release);
        });
        auto p3 = exec->DependentAsync([gate, completedCount]() {
            gate->Wait();
            completedCount->fetch_add(1u, std::memory_order_release);
        });

        auto child = exec->DependentAsync(
            [completedCount, childStarted, &prematureChildRuns]() {
                childStarted->store(true, std::memory_order_release);
                if (completedCount->load(std::memory_order_acquire) != 4u) {
                    prematureChildRuns.fetch_add(1u, std::memory_order_relaxed);
                }
            },
            std::vector<TaskNodePtr>{p0.first, p1.first, p2.first, p3.first});

        std::this_thread::yield();
        EXPECT_FALSE(childStarted->load(std::memory_order_acquire));

        gate->Open();
        ASSERT_EQ(child.second.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        EXPECT_TRUE(childStarted->load(std::memory_order_acquire));
        EXPECT_EQ(completedCount->load(std::memory_order_acquire), 4u);
    }

    exec->WaitForAll();
    EXPECT_EQ(prematureChildRuns.load(), 0u);
}

TEST(RuntimeConcurrencyAndBulkHardening, AssetExecutorDependentAsyncRacingParentZeroAndNullOrDuplicateDeps)
{
    auto                 *exec  = AssetExecutor::Get();
    constexpr int         ITERS = 150;
    std::atomic<uint32_t> prematureChildRuns{0u};

    for (int iter = 0; iter < ITERS; ++iter) {
        auto slowGate       = std::make_shared<SharedGate>();
        auto completedCount = std::make_shared<std::atomic<uint32_t>>(0u);

        auto p0 = exec->SubmitIoTask([completedCount]() { completedCount->fetch_add(1u, std::memory_order_release); });
        auto p1 = exec->DependentAsync([slowGate, completedCount]() {
            slowGate->Wait();
            completedCount->fetch_add(1u, std::memory_order_release);
        });
        auto p2 = exec->DependentAsync([slowGate, completedCount]() {
            slowGate->Wait();
            completedCount->fetch_add(1u, std::memory_order_release);
        });
        auto p3 = exec->SubmitIoTask([slowGate, completedCount]() {
            slowGate->Wait();
            completedCount->fetch_add(1u, std::memory_order_release);
        });

        auto child = exec->DependentAsync(
            [completedCount, &prematureChildRuns]() {
                if (completedCount->load(std::memory_order_acquire) != 4u) {
                    prematureChildRuns.fetch_add(1u, std::memory_order_relaxed);
                }
            },
            std::vector<TaskNodePtr>{p0.first, nullptr, p1.first, p2.first, p3.first, nullptr});

        slowGate->Open();
        ASSERT_EQ(child.second.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    }

    auto dupGate = std::make_shared<SharedGate>();
    auto dupDone = std::make_shared<std::atomic<uint32_t>>(0u);
    auto parent  = exec->DependentAsync([dupGate, dupDone]() {
        dupGate->Wait();
        dupDone->store(1u, std::memory_order_release);
    });
    auto dupChild = exec->DependentAsync([dupDone]() { EXPECT_EQ(dupDone->load(std::memory_order_acquire), 1u); },
                                         std::vector<TaskNodePtr>{parent.first, parent.first});
    dupGate->Open();
    ASSERT_EQ(dupChild.second.wait_for(std::chrono::seconds(10)), std::future_status::ready);

    exec->WaitForAll();
    EXPECT_EQ(prematureChildRuns.load(), 0u);
}

TEST(RuntimeConcurrencyAndBulkHardening, AssetExecutorDestroysTaskCapturesBeforeWaitReturnsAndTracksRoles)
{
    auto *exec = AssetExecutor::Get();
    EXPECT_EQ(AssetExecutor::CurrentThreadRole(), AssetThreadRole::External);

    constexpr int ITERS = 60;
    for (int iter = 0; iter < ITERS; ++iter) {
        const auto destroyedCount   = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto waitReturned     = std::make_shared<std::atomic<bool>>(false);
        const auto lateDestructions = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto ioRole           = std::make_shared<std::atomic<uint8_t>>(static_cast<uint8_t>(AssetThreadRole::END));
        const auto loaderRole       = std::make_shared<std::atomic<uint8_t>>(static_cast<uint8_t>(AssetThreadRole::END));

        auto pIo    = std::make_shared<DestructorProbe>(DestructorProbe{destroyedCount, waitReturned, lateDestructions});
        auto ioTask = exec->SubmitIoTask([pIo, ioRole]() {
            (void)pIo;
            ioRole->store(static_cast<uint8_t>(AssetExecutor::CurrentThreadRole()), std::memory_order_release);
        });
        pIo.reset();

        auto pLoad = std::make_shared<DestructorProbe>(DestructorProbe{destroyedCount, waitReturned, lateDestructions});
        exec->DependentAsync(
            [pLoad, loaderRole]() {
                (void)pLoad;
                loaderRole->store(static_cast<uint8_t>(AssetExecutor::CurrentThreadRole()), std::memory_order_release);
            },
            std::vector<TaskNodePtr>{ioTask.first});
        pLoad.reset();

        exec->WaitForLoads();
        waitReturned->store(true, std::memory_order_release);

        EXPECT_EQ(destroyedCount->load(std::memory_order_acquire), 2u);
        EXPECT_EQ(lateDestructions->load(std::memory_order_acquire), 0u);
        EXPECT_EQ(static_cast<AssetThreadRole>(ioRole->load(std::memory_order_acquire)), AssetThreadRole::Io);
        EXPECT_EQ(static_cast<AssetThreadRole>(loaderRole->load(std::memory_order_acquire)), AssetThreadRole::Loader);
    }

    for (int iter = 0; iter < 30; ++iter) {
        const auto destroyedCount   = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto waitReturned     = std::make_shared<std::atomic<bool>>(false);
        const auto lateDestructions = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto cookRole         = std::make_shared<std::atomic<uint8_t>>(static_cast<uint8_t>(AssetThreadRole::END));
        const auto innerDrained     = std::make_shared<std::atomic<bool>>(false);

        auto pCook = std::make_shared<DestructorProbe>(DestructorProbe{destroyedCount, waitReturned, lateDestructions});
        exec->PushCookTask("blind-hardening-cook-dtor-" + std::to_string(iter) + "-" + Uuid::Create().ToString(),
                           [exec, pCook, cookRole, innerDrained]() {
                               (void)pCook;
                               cookRole->store(static_cast<uint8_t>(AssetExecutor::CurrentThreadRole()), std::memory_order_release);
                               const auto innerDone = std::make_shared<std::atomic<uint32_t>>(0u);
                               auto       innerProbe =
                                   std::make_shared<DestructorProbe>(DestructorProbe{innerDone, nullptr, nullptr});
                               exec->SubmitIoTask([innerProbe]() { (void)innerProbe; });
                               innerProbe.reset();
                               exec->WaitForLoads();
                               innerDrained->store(innerDone->load(std::memory_order_acquire) == 1u, std::memory_order_release);
                           });
        pCook.reset();

        exec->WaitForAll();
        waitReturned->store(true, std::memory_order_release);

        EXPECT_EQ(destroyedCount->load(std::memory_order_acquire), 1u);
        EXPECT_EQ(lateDestructions->load(std::memory_order_acquire), 0u);
        EXPECT_EQ(static_cast<AssetThreadRole>(cookRole->load(std::memory_order_acquire)), AssetThreadRole::Cook);
        EXPECT_TRUE(innerDrained->load(std::memory_order_acquire));
    }
}

TEST(RuntimeConcurrencyAndBulkHardening, BulkIoServiceHonors64BitGenerationAndSliceBoundsForReadAndReadAsync)
{
    EXPECT_EQ(sizeof(BulkSliceRef::generation), sizeof(uint64_t));

    ScopedTempDir       tmp("sky-bulk-gen64-bounds");
    NativeFileSystemPtr bundleFs = new NativeFileSystem(FilePath(tmp.root));
    const Uuid          assetId  = Uuid::Create();
    const auto          bulk     = MakePatternBytes(1024u, 7u);

    AssetProductInspection insp;
    ASSERT_TRUE(WriteProductWithBulk(bundleFs, assetId, bulk, insp));
    ASSERT_GT(insp.bulkOffset, 0u);
    ASSERT_EQ(insp.bulkSize, bulk.size());

    auto *service = BulkIoService::Get();
    service->ResetCounters();

    const uint64_t highGen = 0x0000000700000042ULL;

    for (const bool useSnapshotApi : {false, true}) {
        SCOPED_TRACE(useSnapshotApi ? "AcquireLooseSnapshot" : "BindProductBulk");
        BulkSliceRef        slice;
        BulkBackingTokenPtr token;
        if (!useSnapshotApi) {
            const auto opened = bundleFs->OpenFile(ProductFilePath(assetId));
            ASSERT_NE(opened, nullptr);
            ASSERT_TRUE(service->BindProductBulk(bundleFs, opened, assetId, insp.bulkOffset, insp.bulkSize, insp.bulkChecksum, highGen, slice, token));
        } else {
            FilePtr snapFile;
            ASSERT_TRUE(service->AcquireLooseSnapshot(bundleFs->GetPath(), ProductFilePath(assetId), assetId, snapFile, token));
            ASSERT_NE(snapFile, nullptr);
            ASSERT_TRUE(service->FinalizeLooseSnapshot(token, insp.bulkOffset, insp.bulkSize, insp.bulkChecksum, highGen, slice));
        }

        ASSERT_NE(token, nullptr);
        ASSERT_TRUE(slice.IsValid());
        EXPECT_EQ(slice.generation, highGen);
        EXPECT_EQ(slice.offset, insp.bulkOffset);
        EXPECT_EQ(slice.size, insp.bulkSize);

        std::vector<uint8_t> out;
        ASSERT_EQ(service->Read(token, slice, 0u, bulk.size(), out), AssetLoadError::None);
        EXPECT_EQ(out, bulk);

        ASSERT_EQ(service->Read(token, slice, 111u, 200u, out), AssetLoadError::None);
        EXPECT_EQ(out, std::vector<uint8_t>(bulk.begin() + 111, bulk.begin() + 311));

        ASSERT_EQ(service->Read(token, slice, bulk.size(), 0u, out), AssetLoadError::None);
        EXPECT_TRUE(out.empty());

        const auto asyncSub = SyncReadAsync(*service, BulkReadRequest{token, slice, 250u, 120u, BulkIoPriority::High, {}});
        ASSERT_TRUE(asyncSub.Succeeded());
        EXPECT_EQ(asyncSub.bytes, std::vector<uint8_t>(bulk.begin() + 250, bulk.begin() + 370));

        BulkSliceRef subSlice = slice;
        subSlice.offset       = slice.offset + 128u;
        subSlice.size         = 256u;
        ASSERT_EQ(service->Read(token, subSlice, 32u, 64u, out), AssetLoadError::None);
        EXPECT_EQ(out, std::vector<uint8_t>(bulk.begin() + 160, bulk.begin() + 224));

        const auto asyncNarrow = SyncReadAsync(*service, BulkReadRequest{token, subSlice, 64u, 48u, BulkIoPriority::Low, {}});
        ASSERT_TRUE(asyncNarrow.Succeeded());
        EXPECT_EQ(asyncNarrow.bytes, std::vector<uint8_t>(bulk.begin() + 192, bulk.begin() + 240));

        EXPECT_NE(service->Read(token, subSlice, 200u, 64u, out), AssetLoadError::None);
        EXPECT_FALSE(SyncReadAsync(*service, BulkReadRequest{token, subSlice, 200u, 64u, BulkIoPriority::Normal, {}}).Succeeded());

        for (const uint64_t badGen : {highGen ^ uint64_t{1u}, highGen ^ (uint64_t{1u} << 32), uint64_t{0u}}) {
            BulkSliceRef badGenSlice = slice;
            badGenSlice.generation   = badGen;
            EXPECT_NE(service->Read(token, badGenSlice, 0u, 32u, out), AssetLoadError::None);
            EXPECT_FALSE(SyncReadAsync(*service, BulkReadRequest{token, badGenSlice, 0u, 32u, BulkIoPriority::Normal, {}}).Succeeded());
        }

        BulkSliceRef beforeBacking = slice;
        beforeBacking.offset       = slice.offset - 1u;
        EXPECT_NE(service->Read(token, beforeBacking, 0u, 16u, out), AssetLoadError::None);
        EXPECT_FALSE(SyncReadAsync(*service, BulkReadRequest{token, beforeBacking, 0u, 16u, BulkIoPriority::Normal, {}}).Succeeded());

        BulkSliceRef pastBacking = slice;
        pastBacking.size         = slice.size + 1u;
        EXPECT_NE(service->Read(token, pastBacking, 0u, pastBacking.size, out), AssetLoadError::None);

        BulkSliceRef overflowSlice = slice;
        overflowSlice.offset       = std::numeric_limits<uint64_t>::max() - 8u;
        overflowSlice.size         = 16u;
        EXPECT_NE(service->Read(token, overflowSlice, 0u, 8u, out), AssetLoadError::None);

        EXPECT_NE(service->Read(token, slice, bulk.size(), 1u, out), AssetLoadError::None);
        EXPECT_NE(service->Read(token, slice, bulk.size() - 10u, 11u, out), AssetLoadError::None);
        EXPECT_NE(service->Read(token, slice, std::numeric_limits<uint64_t>::max() - 4u, 8u, out), AssetLoadError::None);
        EXPECT_FALSE(SyncReadAsync(*service, BulkReadRequest{token, slice, bulk.size() - 4u, 8u, BulkIoPriority::Normal, {}}).Succeeded());

        EXPECT_NE(service->Read(nullptr, slice, 0u, 16u, out), AssetLoadError::None);
        BulkSliceRef wrongBacking = slice;
        wrongBacking.backingId    = slice.backingId + 9999u;
        EXPECT_NE(service->Read(token, wrongBacking, 0u, 16u, out), AssetLoadError::None);
    }
}

TEST(RuntimeConcurrencyAndBulkHardening, BulkIoServiceContainerBackingHonors64BitGenerationAndSubSlices)
{
    ScopedTempDir       tmp("sky-bulk-pkg-backing");
    NativeFileSystemPtr stageFs = new NativeFileSystem(FilePath(tmp.root / "stage"));
    const Uuid          assetId = Uuid::Create();
    const auto          bulk    = MakePatternBytes(2048u, 19u);

    AssetProductInspection insp;
    std::vector<uint8_t>   encoded;
    ASSERT_TRUE(WriteProductWithBulk(stageFs, assetId, bulk, insp, &encoded));

    std::string logicalPath;
    ASSERT_TRUE(NormalizeLogicalPath(ProductFilePath(assetId).GetStr(), logicalPath));

    const auto          pkgOutDir = tmp.root / "pkg";
    PackageWriteOptions opts;
    opts.outputDir = pkgOutDir;
    opts.packageId = "bulk-container-test";
    opts.groups    = {
        {.name    = "base",
         .entries = {{.logicalPath = logicalPath, .memoryBytes = encoded, .useMemory = true}}},
    };
    const auto writeRes = WritePackage(opts);
    ASSERT_TRUE(writeRes.ok) << writeRes.error;

    const FileSystemPtr roFs = new NativeFileSystem(FilePath(pkgOutDir), true);
    const auto          pkg  = PackageFileSystem::Create(
        roFs, {{.name              = "base",
                .expectedPackageId = writeRes.groups[0].packageId,
                .checkPackageId    = true,
                .volumes           = {{writeRes.groups[0].volumes[0].file, writeRes.groups[0].volumes[0].size}}}});
    ASSERT_NE(pkg, nullptr);

    auto               *service = BulkIoService::Get();
    const uint64_t      gen64   = 0x0000000B00000011ULL;
    BulkSliceRef        slice;
    BulkBackingTokenPtr token;
    const auto          opened = pkg->OpenFile(ProductFilePath(assetId));
    ASSERT_NE(opened, nullptr);
    ASSERT_TRUE(service->BindProductBulk(pkg, opened, assetId, insp.bulkOffset, insp.bulkSize, insp.bulkChecksum, gen64, slice, token));
    EXPECT_EQ(slice.generation, gen64);

    BulkSliceRef subSlice = slice;
    subSlice.offset       = slice.offset + 512u;
    subSlice.size         = 512u;
    std::vector<uint8_t> out;
    ASSERT_EQ(service->Read(token, subSlice, 64u, 128u, out), AssetLoadError::None);
    EXPECT_EQ(out, std::vector<uint8_t>(bulk.begin() + 576, bulk.begin() + 704));

    BulkSliceRef badGen = slice;
    badGen.generation   = gen64 ^ (1ULL << 35);
    EXPECT_NE(service->Read(token, badGen, 0u, 64u, out), AssetLoadError::None);
    EXPECT_FALSE(SyncReadAsync(*service, BulkReadRequest{token, badGen, 0u, 64u, BulkIoPriority::Normal, {}}).Succeeded());
}

TEST(RuntimeConcurrencyAndBulkHardening, BulkIoServiceCrossProcessSessionNamingLockLifecycleAndSweepIsolation)
{
    ScopedTempDir       tmp("sky-bulk-session-sweep");
    NativeFileSystemPtr bundleFs    = new NativeFileSystem(FilePath(tmp.root));
    const auto          bulkGenDir  = tmp.root / ".bulk_gen";
    const auto          sessionsDir = bulkGenDir / "sessions";

    const Uuid             id1   = Uuid::Create();
    const Uuid             id2   = Uuid::Create();
    const auto             bulk1 = MakePatternBytes(512u, 11u);
    const auto             bulk2 = MakePatternBytes(768u, 22u);
    AssetProductInspection insp1;
    AssetProductInspection insp2;
    ASSERT_TRUE(WriteProductWithBulk(bundleFs, id1, bulk1, insp1));
    ASSERT_TRUE(WriteProductWithBulk(bundleFs, id2, bulk2, insp2));

    auto *service = BulkIoService::Get();
    service->ResetCounters();

    // 1. Bind two loose backings: verify `<uuid>.<16hex>.g<id>.bin` naming and exclusive session lockfile.
    std::string localSessionHex;
    {
        BulkSliceRef        slice1;
        BulkBackingTokenPtr token1;
        ASSERT_TRUE(service->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(id1)), id1, insp1.bulkOffset, insp1.bulkSize,
                                             insp1.bulkChecksum, 1u, slice1, token1));

        ASSERT_TRUE(std::filesystem::is_directory(bulkGenDir));
        ASSERT_TRUE(std::filesystem::is_directory(sessionsDir));

        std::vector<std::filesystem::path> snapFiles;
        for (const auto &entry : std::filesystem::directory_iterator(bulkGenDir)) {
            if (entry.is_regular_file()) {
                snapFiles.push_back(entry.path());
            }
        }
        ASSERT_EQ(snapFiles.size(), 1u);
        ASSERT_TRUE(ParseSessionBulkGenFilename(snapFiles[0].filename().string(), id1, localSessionHex))
            << "Unexpected snapshot filename: " << snapFiles[0].filename().string();

        const auto localLockPath = sessionsDir / (localSessionHex + ".lock");
        ASSERT_TRUE(std::filesystem::is_regular_file(localLockPath));

        // Active session lockfile must reject competing non-blocking exclusive locks.
        FileLockPtr probeLock;
        const auto  lockRes = bundleFs->AcquireFileLock(FilePath(".bulk_gen/sessions/" + localSessionHex + ".lock"), probeLock);
        EXPECT_EQ(lockRes.error, FileOperationError::Busy);
        EXPECT_EQ(probeLock, nullptr);

        // Second backing in the same bundle shares the session lockfile; releasing token2 keeps lock alive.
        {
            BulkSliceRef        slice2;
            BulkBackingTokenPtr token2;
            ASSERT_TRUE(service->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(id2)), id2, insp2.bulkOffset, insp2.bulkSize,
                                                 insp2.bulkChecksum, 2u, slice2, token2));
            size_t lockCount = 0u;
            for (const auto &entry : std::filesystem::directory_iterator(sessionsDir)) {
                if (entry.is_regular_file() && entry.path().extension() == ".lock") {
                    ++lockCount;
                }
            }
            EXPECT_EQ(lockCount, 1u);
        }
        EXPECT_TRUE(std::filesystem::is_regular_file(localLockPath));

        // 2. Simulate live foreign process session, dead unlocked foreign sessions, and legacy format file.
        const std::string liveForeignHex = (localSessionHex == "deadbeef01234567") ? "cafebabe76543210" : "deadbeef01234567";
        const std::string deadLockedHex  = (localSessionHex == "1122334455667788") ? "2233445566778899" : "1122334455667788";
        const std::string deadNoLockHex  = (localSessionHex == "99aabbccddeeff00") ? "8899aabbccddeeff" : "99aabbccddeeff00";
        const std::string orphanLockHex  = (localSessionHex == "0011223344556677") ? "0123456789abcdef" : "0011223344556677";

        FileLockPtr foreignLiveLock;
        ASSERT_TRUE(static_cast<bool>(
            bundleFs->AcquireFileLock(FilePath(".bulk_gen/sessions/" + liveForeignHex + ".lock"), foreignLiveLock)));
        ASSERT_NE(foreignLiveLock, nullptr);

        const auto liveForeignBin1 = bulkGenDir / (id1.ToString() + "." + liveForeignHex + ".g1.bin");
        const auto liveForeignBin2 = bulkGenDir / (id2.ToString() + "." + liveForeignHex + ".g2.bin");
        const auto deadUnlockedBin = bulkGenDir / (id1.ToString() + "." + deadLockedHex + ".g3.bin");
        const auto deadLockFile    = sessionsDir / (deadLockedHex + ".lock");
        const auto deadNoLockBin   = bulkGenDir / (id1.ToString() + "." + deadNoLockHex + ".g4.bin");
        const auto orphanLockFile  = sessionsDir / (orphanLockHex + ".lock");
        const auto legacyBin       = bulkGenDir / (id1.ToString() + ".g99.bin");

        ASSERT_TRUE(WriteTextFile(liveForeignBin1, "live-foreign-1"));
        ASSERT_TRUE(WriteTextFile(liveForeignBin2, "live-foreign-2"));
        ASSERT_TRUE(WriteTextFile(deadUnlockedBin, "dead-unlocked"));
        ASSERT_TRUE(WriteTextFile(deadLockFile, ""));
        ASSERT_TRUE(WriteTextFile(deadNoLockBin, "dead-no-lock"));
        ASSERT_TRUE(WriteTextFile(orphanLockFile, ""));
        ASSERT_TRUE(WriteTextFile(legacyBin, "legacy-format"));

        // Sweep must skip live locked foreign session and active local session, while reclaiming dead/legacy files.
        service->SweepStaleGenerations(bundleFs->GetPath());

        EXPECT_TRUE(std::filesystem::is_directory(bulkGenDir));
        EXPECT_TRUE(std::filesystem::is_regular_file(liveForeignBin1));
        EXPECT_TRUE(std::filesystem::is_regular_file(liveForeignBin2));
        EXPECT_TRUE(std::filesystem::is_regular_file(sessionsDir / (liveForeignHex + ".lock")));
        EXPECT_TRUE(std::filesystem::is_regular_file(snapFiles[0]));
        EXPECT_TRUE(std::filesystem::is_regular_file(localLockPath));

        EXPECT_FALSE(std::filesystem::exists(deadUnlockedBin));
        EXPECT_FALSE(std::filesystem::exists(deadLockFile));
        EXPECT_FALSE(std::filesystem::exists(deadNoLockBin));
        EXPECT_FALSE(std::filesystem::exists(orphanLockFile));
        EXPECT_FALSE(std::filesystem::exists(legacyBin));

        std::vector<uint8_t> readBack;
        ASSERT_EQ(service->Read(token1, slice1, 0u, bulk1.size(), readBack), AssetLoadError::None);
        EXPECT_EQ(readBack, bulk1);

        // Once foreign live process exits (releases lock), next sweep reclaims its snapshots and lockfile.
        foreignLiveLock.reset();
        service->SweepStaleGenerations(bundleFs->GetPath());
        EXPECT_FALSE(std::filesystem::exists(liveForeignBin1));
        EXPECT_FALSE(std::filesystem::exists(liveForeignBin2));
        EXPECT_FALSE(std::filesystem::exists(sessionsDir / (liveForeignHex + ".lock")));
        EXPECT_TRUE(std::filesystem::is_directory(bulkGenDir));
    }

    // 3. After releasing the LAST owned backing, zero .bin snapshots and zero .lock files remain.
    std::error_code ec;
    size_t          remainingBins = 0u;
    if (std::filesystem::exists(bulkGenDir, ec)) {
        for (const auto &entry : std::filesystem::directory_iterator(bulkGenDir, ec)) {
            if (entry.is_regular_file()) {
                ++remainingBins;
            }
        }
    }
    EXPECT_EQ(remainingBins, 0u);

    size_t remainingLocks = 0u;
    if (std::filesystem::exists(sessionsDir, ec)) {
        for (const auto &entry : std::filesystem::directory_iterator(sessionsDir, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".lock") {
                ++remainingLocks;
            }
        }
    }
    EXPECT_EQ(remainingLocks, 0u);
}

TEST(RuntimeConcurrencyAndBulkHardening, BulkIoServiceConcurrentSweepNeverUnlinksActiveRegistrations)
{
    ScopedTempDir       tmp("sky-bulk-sweep-race");
    NativeFileSystemPtr bundleFs   = new NativeFileSystem(FilePath(tmp.root));
    const auto          bulkGenDir = tmp.root / ".bulk_gen";

    const Uuid             seedId = Uuid::Create();
    const auto             bulk   = MakePatternBytes(512u, 33u);
    AssetProductInspection insp;
    ASSERT_TRUE(WriteProductWithBulk(bundleFs, seedId, bulk, insp));

    auto *service = BulkIoService::Get();
    struct RestoreHandleLimit {
        BulkIoService *svc;
        uint32_t       prev;
        ~RestoreHandleLimit()
        {
            svc->SetMaxOpenHandles(prev);
        }
    } restoreLimit{service, service->GetMaxOpenHandles()};
    service->SetMaxOpenHandles(1u);

    // Capture a real session-scoped .bulk_gen filename, release it, then re-seed it as a dead-session orphan.
    std::filesystem::path orphanPath;
    {
        BulkSliceRef        seedSlice;
        BulkBackingTokenPtr seedToken;
        ASSERT_TRUE(service->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(seedId)), seedId, insp.bulkOffset, insp.bulkSize,
                                             insp.bulkChecksum, 1u, seedSlice, seedToken));
        ASSERT_TRUE(std::filesystem::exists(bulkGenDir));
        for (const auto &entry : std::filesystem::directory_iterator(bulkGenDir)) {
            if (entry.is_regular_file()) {
                orphanPath = entry.path();
                break;
            }
        }
        ASSERT_FALSE(orphanPath.empty());
        std::string sessionHex;
        EXPECT_TRUE(ParseSessionBulkGenFilename(orphanPath.filename().string(), seedId, sessionHex));
    }
    {
        std::ofstream stale(orphanPath, std::ios::binary | std::ios::trunc);
        stale << "stale-orphan";
        ASSERT_TRUE(static_cast<bool>(stale));
    }

    constexpr int            REG_THREADS   = 4;
    constexpr int            SWEEP_THREADS = 2;
    constexpr int            ITERS_PER_REG = 40;
    std::barrier             startGate(REG_THREADS + SWEEP_THREADS);
    std::atomic<bool>        registrationsDone{false};
    std::atomic<uint32_t>    failures{0u};
    std::atomic<uint64_t>    successfulReads{0u};
    std::vector<std::thread> workers;

    for (int t = 0; t < REG_THREADS; ++t) {
        workers.emplace_back([&, t]() {
            startGate.arrive_and_wait();
            std::vector<uint8_t> readBack;
            for (int i = 0; i < ITERS_PER_REG; ++i) {
                const uint64_t      gen = (static_cast<uint64_t>(t + 1) << 32) | static_cast<uint64_t>(i + 1);
                BulkSliceRef        slice;
                BulkBackingTokenPtr token;
                bool                bound = false;
                if ((i & 1) == 0) {
                    bound = service->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(seedId)), seedId, insp.bulkOffset, insp.bulkSize,
                                                     insp.bulkChecksum, gen, slice, token);
                } else {
                    FilePtr snapFile;
                    bound = service->AcquireLooseSnapshot(bundleFs->GetPath(), ProductFilePath(seedId), seedId, snapFile, token) &&
                            service->FinalizeLooseSnapshot(token, insp.bulkOffset, insp.bulkSize, insp.bulkChecksum, gen, slice);
                }
                if (!bound || !token) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    continue;
                }
                if (service->Read(token, slice, 0u, bulk.size(), readBack) != AssetLoadError::None || readBack != bulk) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    continue;
                }
                service->EvictAllHandles();
                std::this_thread::yield();
                if (service->Read(token, slice, 64u, 128u, readBack) != AssetLoadError::None ||
                    readBack != std::vector<uint8_t>(bulk.begin() + 64, bulk.begin() + 192)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    continue;
                }
                successfulReads.fetch_add(1u, std::memory_order_relaxed);
            }
        });
    }

    for (int s = 0; s < SWEEP_THREADS; ++s) {
        workers.emplace_back([&]() {
            startGate.arrive_and_wait();
            while (!registrationsDone.load(std::memory_order_acquire)) {
                service->SweepStaleGenerations(bundleFs->GetPath());
                std::this_thread::yield();
            }
        });
    }

    for (int t = 0; t < REG_THREADS; ++t) {
        workers[static_cast<size_t>(t)].join();
    }
    registrationsDone.store(true, std::memory_order_release);
    for (int s = 0; s < SWEEP_THREADS; ++s) {
        workers[static_cast<size_t>(REG_THREADS + s)].join();
    }

    EXPECT_EQ(failures.load(), 0u);
    EXPECT_EQ(successfulReads.load(), static_cast<uint64_t>(REG_THREADS * ITERS_PER_REG));
    EXPECT_TRUE(std::filesystem::exists(bulkGenDir));

    service->SweepStaleGenerations(bundleFs->GetPath());
    EXPECT_FALSE(std::filesystem::exists(orphanPath));
    EXPECT_TRUE(std::filesystem::exists(bulkGenDir));
}

TEST(RuntimeConcurrencyAndBulkHardening, BulkIoServiceReadAsyncCancellationAndServiceTeardownDrain)
{
    ScopedTempDir       tmp("sky-bulk-cancel-teardown");
    NativeFileSystemPtr bundleFs = new NativeFileSystem(FilePath(tmp.root));

    std::vector<Uuid>                   ids;
    std::vector<std::vector<uint8_t>>   bulks;
    std::vector<AssetProductInspection> insps;
    for (int i = 0; i < 4; ++i) {
        ids.push_back(Uuid::Create());
        bulks.push_back(MakePatternBytes(4096u, static_cast<uint8_t>(i + 1)));
        insps.emplace_back();
        ASSERT_TRUE(WriteProductWithBulk(bundleFs, ids.back(), bulks.back(), insps.back()));
    }

    {
        auto               *service = BulkIoService::Get();
        service->ResetCounters();
        BulkSliceRef        slice;
        BulkBackingTokenPtr token;
        ASSERT_TRUE(service->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(ids[0])), ids[0], insps[0].bulkOffset, insps[0].bulkSize,
                                             insps[0].bulkChecksum, 100ULL, slice, token));

        const auto preCancelled = std::make_shared<BulkReadToken>();
        preCancelled->Cancel();
        const auto cancelRes = SyncReadAsync(*service, BulkReadRequest{token, slice, 0u, 256u, BulkIoPriority::High, preCancelled});
        EXPECT_EQ(cancelRes.error, AssetLoadError::Cancelled);
        EXPECT_TRUE(cancelRes.bytes.empty());
        EXPECT_GE(service->GetStats().cancelledReads, 1u);

        constexpr uint32_t COUNT = 64u;
        struct BatchSync {
            std::mutex              mutex;
            std::condition_variable cv;
            uint32_t                settled  = 0u;
            uint32_t                badBytes = 0u;
        };
        const auto                    sync = std::make_shared<BatchSync>();
        std::vector<BulkReadTokenPtr> cancelTokens;
        cancelTokens.reserve(COUNT);

        for (uint32_t i = 0; i < COUNT; ++i) {
            auto ct = std::make_shared<BulkReadToken>();
            cancelTokens.push_back(ct);
            const auto prio = static_cast<BulkIoPriority>(i % 3u);
            service->ReadAsync(BulkReadRequest{token, slice, 0u, bulks[0].size(), prio, ct}, [sync, expected = bulks[0]](BulkReadResult res) {
                std::lock_guard<std::mutex> lock(sync->mutex);
                if (res.error == AssetLoadError::None) {
                    if (res.bytes != expected) {
                        ++sync->badBytes;
                    }
                } else if (res.error == AssetLoadError::Cancelled) {
                    if (!res.bytes.empty()) {
                        ++sync->badBytes;
                    }
                } else {
                    ++sync->badBytes;
                }
                ++sync->settled;
                if (sync->settled == COUNT) {
                    sync->cv.notify_all();
                }
            });
            if ((i & 1u) == 0u) {
                ct->Cancel();
            }
        }

        std::unique_lock<std::mutex> lock(sync->mutex);
        ASSERT_TRUE(sync->cv.wait_for(lock, std::chrono::seconds(10), [&]() { return sync->settled == COUNT; }));
        EXPECT_EQ(sync->badBytes, 0u);
    }

    for (int cycle = 0; cycle < 5; ++cycle) {
        auto *service = BulkIoService::Get();
        service->SetMaxOpenHandles(2u);

        std::vector<BulkSliceRef>        slices(4);
        std::vector<BulkBackingTokenPtr> tokens(4);
        for (size_t i = 0; i < 4u; ++i) {
            const uint64_t gen = (static_cast<uint64_t>(cycle + 1) << 32) | static_cast<uint64_t>(i + 1);
            ASSERT_TRUE(service->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(ids[i])), ids[i], insps[i].bulkOffset,
                                                 insps[i].bulkSize, insps[i].bulkChecksum, gen, slices[i], tokens[i]));
        }

        const auto settledAfterDestroy = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto destroyed           = std::make_shared<std::atomic<bool>>(false);
        const auto settled             = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto badPayloads         = std::make_shared<std::atomic<uint32_t>>(0u);

        constexpr uint32_t BURST = 48u;
        for (uint32_t i = 0; i < BURST; ++i) {
            const size_t idx = i % 4u;
            service->ReadAsync(
                BulkReadRequest{tokens[idx], slices[idx], 0u, bulks[idx].size(), static_cast<BulkIoPriority>(i % 3u), {}},
                [destroyed, settledAfterDestroy, settled, badPayloads, expected = bulks[idx]](BulkReadResult res) {
                    if (destroyed->load(std::memory_order_acquire)) {
                        settledAfterDestroy->fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (res.error == AssetLoadError::None && res.bytes != expected) {
                        badPayloads->fetch_add(1u, std::memory_order_relaxed);
                    }
                    settled->fetch_add(1u, std::memory_order_acq_rel);
                });
        }

        tokens.clear();
        BulkIoService::Destroy();
        destroyed->store(true, std::memory_order_release);

        EXPECT_EQ(settled->load(std::memory_order_acquire), BURST);
        EXPECT_EQ(settledAfterDestroy->load(std::memory_order_acquire), 0u);
        EXPECT_EQ(badPayloads->load(std::memory_order_acquire), 0u);

        auto               *fresh = BulkIoService::Get();
        BulkSliceRef        verifySlice;
        BulkBackingTokenPtr verifyToken;
        ASSERT_TRUE(fresh->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(ids[0])), ids[0], insps[0].bulkOffset, insps[0].bulkSize,
                                           insps[0].bulkChecksum, 777ULL, verifySlice, verifyToken));
        const auto verifyRes = SyncReadAsync(*fresh, BulkReadRequest{verifyToken, verifySlice, 0u, 128u, BulkIoPriority::Normal, {}});
        ASSERT_TRUE(verifyRes.Succeeded());
        EXPECT_EQ(verifyRes.bytes, std::vector<uint8_t>(bulks[0].begin(), bulks[0].begin() + 128));
    }

    BulkIoService::Get()->SetMaxOpenHandles(BulkIoService::DEFAULT_MAX_OPEN_HANDLES);
    BulkIoService::Get()->ResetCounters();
}

TEST(RuntimeConcurrencyAndBulkHardening, BulkIoServiceReadAsyncShutdownAndCancelCallbacksCanReenterWithoutDeadlock)
{
    ScopedTempDir       tmp("sky-bulk-shutdown-reenter");
    NativeFileSystemPtr bundleFs = new NativeFileSystem(FilePath(tmp.root));

    const Uuid             assetId = Uuid::Create();
    const auto             bulk    = MakePatternBytes(8192u, 55u);
    AssetProductInspection insp;
    ASSERT_TRUE(WriteProductWithBulk(bundleFs, assetId, bulk, insp));

    // 1. Pre-cancelled ReadAsync callback re-entering GetStats() and ReadAsync() must not deadlock.
    {
        auto               *service = BulkIoService::Get();
        BulkSliceRef        slice;
        BulkBackingTokenPtr token;
        ASSERT_TRUE(service->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(assetId)), assetId, insp.bulkOffset, insp.bulkSize,
                                             insp.bulkChecksum, 10ULL, slice, token));

        const auto cancelTok  = std::make_shared<BulkReadToken>();
        cancelTok->Cancel();
        std::atomic<bool> outerDone{false};
        std::atomic<bool> innerDone{false};
        AssetLoadError    innerErr = AssetLoadError::None;

        service->ReadAsync(BulkReadRequest{token, slice, 0u, 128u, BulkIoPriority::High, cancelTok},
                           [service, token, slice, cancelTok, &outerDone, &innerDone, &innerErr](BulkReadResult res) {
                               EXPECT_EQ(res.error, AssetLoadError::Cancelled);
                               const auto stats = service->GetStats();
                               EXPECT_GE(stats.cancelledReads, 1u);
                               service->ReadAsync(BulkReadRequest{token, slice, 0u, 64u, BulkIoPriority::Low, cancelTok},
                                                  [&innerDone, &innerErr](BulkReadResult nested) {
                                                      innerErr = nested.error;
                                                      innerDone.store(true, std::memory_order_release);
                                                  });
                               outerDone.store(true, std::memory_order_release);
                           });

        EXPECT_TRUE(outerDone.load(std::memory_order_acquire));
        EXPECT_TRUE(innerDone.load(std::memory_order_acquire));
        EXPECT_EQ(innerErr, AssetLoadError::Cancelled);
    }

    // 2. Shutdown callbacks re-entering GetStats() and ReadAsync() on the shutting-down service must never deadlock.
    for (int cycle = 0; cycle < 4; ++cycle) {
        auto               *service = BulkIoService::Get();
        BulkSliceRef        slice;
        BulkBackingTokenPtr token;
        ASSERT_TRUE(service->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(assetId)), assetId, insp.bulkOffset, insp.bulkSize,
                                             insp.bulkChecksum, static_cast<uint64_t>(cycle + 100), slice, token));

        constexpr uint32_t BURST = 96u;
        const auto         settled         = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto         reenterGuard    = std::make_shared<std::atomic<bool>>(false);
        const auto         nestedCancelled = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto         nestedInvalid   = std::make_shared<std::atomic<uint32_t>>(0u);

        for (uint32_t i = 0; i < BURST; ++i) {
            service->ReadAsync(
                BulkReadRequest{token, slice, 0u, bulk.size(), static_cast<BulkIoPriority>(i % 3u), {}},
                [service, slice, settled, reenterGuard, nestedCancelled, nestedInvalid](BulkReadResult res) {
                    (void)service->GetStats();
                    if (res.error == AssetLoadError::Cancelled && !reenterGuard->exchange(true, std::memory_order_acq_rel)) {
                        service->ReadAsync(BulkReadRequest{nullptr, slice, 0u, 32u, BulkIoPriority::Normal, {}},
                                           [nestedCancelled, nestedInvalid](BulkReadResult nested) {
                                               if (nested.error == AssetLoadError::Cancelled) {
                                                   nestedCancelled->fetch_add(1u, std::memory_order_acq_rel);
                                               } else {
                                                   nestedInvalid->fetch_add(1u, std::memory_order_acq_rel);
                                               }
                                           });
                    }
                    settled->fetch_add(1u, std::memory_order_acq_rel);
                });
        }

        token.reset();
        BulkIoService::Destroy();

        EXPECT_EQ(settled->load(std::memory_order_acquire), BURST);
        EXPECT_EQ(nestedInvalid->load(std::memory_order_acquire), 0u);
        if (reenterGuard->load(std::memory_order_acquire)) {
            EXPECT_EQ(nestedCancelled->load(std::memory_order_acquire), 1u);
        }
    }

    // Verify fresh singleton works cleanly after re-entrant shutdown cycles.
    auto               *fresh = BulkIoService::Get();
    BulkSliceRef        okSlice;
    BulkBackingTokenPtr okToken;
    ASSERT_TRUE(fresh->BindProductBulk(bundleFs, bundleFs->OpenFile(ProductFilePath(assetId)), assetId, insp.bulkOffset, insp.bulkSize,
                                       insp.bulkChecksum, 999ULL, okSlice, okToken));
    const auto res = SyncReadAsync(*fresh, BulkReadRequest{okToken, okSlice, 0u, 64u, BulkIoPriority::Normal, {}});
    ASSERT_TRUE(res.Succeeded());
    EXPECT_EQ(res.bytes, std::vector<uint8_t>(bulk.begin(), bulk.begin() + 64));
}

TEST(RuntimeConcurrencyAndBulkHardening, WorldSubSystemRegistryImmutableSnapshotsSurviveUnregisterAndConcurrentClear)
{
    auto &registry = WorldSubSystemRegistry::Get();
    registry.Clear();

    static_assert(std::is_same_v<WorldSubSystemRegistrationPtr, std::shared_ptr<const WorldSubSystemRegistration>>);
    static_assert(std::is_same_v<decltype(registry.GetRegistration(Name{})), WorldSubSystemRegistrationPtr>);
    static_assert(std::is_same_v<decltype(registry.GetPersistentSchema(Name{}, true)), WorldSubSystemRegistrationPtr>);

    struct CleanupRegistry {
        WorldSubSystemRegistry &reg;
        ~CleanupRegistry()
        {
            reg.Clear();
        }
    } cleanup{registry};

    const std::string runTag = Uuid::Create().ToString();

    // 1. Single-threaded snapshot survival across Unregister and Clear (zero UAF).
    {
        const Name snapName(("HardeningSnapSurvive_" + runTag).c_str());
        const auto invocations = std::make_shared<std::atomic<int>>(0);
        ASSERT_TRUE(registry.Register(
            snapName,
            WorldSubSystemRegistration{
                [invocations](World &, const Any &cfg) -> std::unique_ptr<IWorldSubSystem> {
                    invocations->fetch_add(1, std::memory_order_acq_rel);
                    const auto *typed = cfg.GetAsConst<HardeningSubSystemConfig>();
                    return std::make_unique<HardeningDummySubSystem>(typed != nullptr ? typed->limit : 7);
                },
                TypeInfo<HardeningSubSystemConfig>::RtInfo(),
                []() { return Any(HardeningSubSystemConfig{77, true}); },
                [](const Any &cfg, std::string &err) {
                    const auto *typed = cfg.GetAsConst<HardeningSubSystemConfig>();
                    if (typed == nullptr || typed->limit <= 0) {
                        err = "invalid config";
                        return false;
                    }
                    return true;
                },
            }));

        const WorldSubSystemRegistrationPtr heldReg    = registry.GetRegistration(snapName);
        const WorldSubSystemRegistrationPtr heldSchema = registry.GetPersistentSchema(snapName, true);
        ASSERT_NE(heldReg, nullptr);
        ASSERT_NE(heldSchema, nullptr);

        registry.Unregister(snapName);
        registry.Clear();
        EXPECT_EQ(registry.GetRegistration(snapName), nullptr);
        EXPECT_FALSE(registry.IsRegistered(snapName));

        // Held snapshots must remain completely valid after registry removal.
        const Any   defCfg = heldReg->makeDefaultConfig();
        std::string err;
        ASSERT_TRUE(heldReg->validate(defCfg, err)) << err;
        WorldPtr world = World::CreateWorld();
        auto     sys   = heldReg->factory(*world, defCfg);
        ASSERT_NE(sys, nullptr);
        EXPECT_EQ(static_cast<HardeningDummySubSystem *>(sys.get())->limit, 77);
        EXPECT_EQ(invocations->load(std::memory_order_acquire), 1);

        EXPECT_TRUE(heldSchema->validate(heldSchema->makeDefaultConfig(), err));
    }

    // 2. Concurrent readers calling GetRegistration/GetPersistentSchema while writers Register/Unregister/Clear.
    std::vector<Name> stableSchemas;
    for (int i = 0; i < 4; ++i) {
        const Name name(("HardeningStableSchema_" + runTag + "_" + std::to_string(i)).c_str());
        if ((i & 1) == 0) {
            ASSERT_TRUE(registry.RegisterConfiglessPersistentSchema(name));
        } else {
            ASSERT_TRUE(registry.RegisterPersistentSchema<HardeningSubSystemConfig>(
                name,
                [](const HardeningSubSystemConfig &cfg, std::string &err) {
                    if (cfg.limit <= 0) {
                        err = "limit must be positive";
                        return false;
                    }
                    return true;
                },
                true));
        }
        stableSchemas.push_back(name);
    }

    constexpr int         READERS        = 4;
    constexpr int         RUNTIME_WRITER = 2;
    constexpr int         SCHEMA_WRITER  = 2;
    constexpr int         WRITE_ITERS    = 80;
    std::barrier          startGate(READERS + RUNTIME_WRITER + SCHEMA_WRITER);
    std::atomic<bool>     writersDone{false};
    std::atomic<uint32_t> errors{0u};

    std::vector<std::thread> threads;
    for (int r = 0; r < READERS; ++r) {
        threads.emplace_back([&, r]() {
            WorldPtr world = World::CreateWorld();
            startGate.arrive_and_wait();
            int iter = 0;
            while (!writersDone.load(std::memory_order_acquire) || iter < 32) {
                ++iter;
                const auto                         &schemaName = stableSchemas[static_cast<size_t>((r + iter) % static_cast<int>(stableSchemas.size()))];
                const WorldSubSystemRegistrationPtr schemaNoFb = registry.GetPersistentSchema(schemaName, false);
                const WorldSubSystemRegistrationPtr schemaFb   = registry.GetPersistentSchema(schemaName, true);
                if (!schemaNoFb || !schemaFb) {
                    errors.fetch_add(1u, std::memory_order_relaxed);
                } else if (schemaNoFb->makeDefaultConfig && schemaNoFb->validate) {
                    std::string err;
                    const Any   def = schemaNoFb->makeDefaultConfig();
                    if (!schemaNoFb->validate(def, err)) {
                        errors.fetch_add(1u, std::memory_order_relaxed);
                    }
                }

                const Name                          transientName(("HardeningTransient_" + runTag + "_" + std::to_string(iter % 8)).c_str());
                const WorldSubSystemRegistrationPtr snap = registry.GetRegistration(transientName);
                // Yield while holding the shared_ptr snapshot so writers race Unregister/Clear before we invoke it.
                std::this_thread::yield();
                if (snap && snap->factory) {
                    auto inst = snap->factory(*world, Any{});
                    if (!inst) {
                        errors.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                const WorldSubSystemRegistrationPtr transientSchema = registry.GetPersistentSchema(transientName, true);
                if (transientSchema && transientSchema->makeDefaultConfig && transientSchema->validate) {
                    std::string err;
                    if (!transientSchema->validate(transientSchema->makeDefaultConfig(), err)) {
                        errors.fetch_add(1u, std::memory_order_relaxed);
                    }
                }

                (void)registry.GetNames();
                (void)registry.Create(transientName, *world, Any{});

                const Name missingName(("HardeningMissing_" + runTag).c_str());
                if (registry.GetPersistentSchema(missingName, true) != nullptr) {
                    errors.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }

    for (int w = 0; w < RUNTIME_WRITER; ++w) {
        threads.emplace_back([&, w]() {
            startGate.arrive_and_wait();
            for (int i = 0; i < WRITE_ITERS; ++i) {
                const Name name(("HardeningTransient_" + runTag + "_" + std::to_string(w * 4 + (i % 4))).c_str());
                (void)registry.Register(
                    name, WorldSubSystemRegistration{
                              [i](World &, const Any &) -> std::unique_ptr<IWorldSubSystem> { return std::make_unique<HardeningDummySubSystem>(i); },
                              nullptr,
                              [i]() { return Any(HardeningSubSystemConfig{i + 1, true}); },
                              [](const Any &, std::string &) { return true; }});
                std::this_thread::yield();
                registry.Unregister(name);
                if (w == 0 && (i % 13) == 12) {
                    registry.Clear();
                }
            }
        });
    }

    for (int w = 0; w < SCHEMA_WRITER; ++w) {
        threads.emplace_back([&, w]() {
            startGate.arrive_and_wait();
            for (int i = 0; i < WRITE_ITERS; ++i) {
                const Name name(("HardeningDynSchema_" + runTag + "_" + std::to_string(w) + "_" + std::to_string(i)).c_str());
                if (!registry.RegisterConfiglessPersistentSchema(name)) {
                    errors.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }

    for (int i = READERS; i < READERS + RUNTIME_WRITER + SCHEMA_WRITER; ++i) {
        threads[static_cast<size_t>(i)].join();
    }
    writersDone.store(true, std::memory_order_release);
    for (int i = 0; i < READERS; ++i) {
        threads[static_cast<size_t>(i)].join();
    }

    EXPECT_EQ(errors.load(), 0u);
}

TEST(RuntimeConcurrencyAndBulkHardening, AssetBuilderManagerAtomicMountGateIsolatesForeignTargetsAndUnmountsPreviousHost)
{
    ScopedTempDir tmp("sky-mount-gate");
    const auto    projectDir = tmp.root / "project";
    const auto    assetsDir  = projectDir / "assets";
    const auto    cfgDir     = projectDir / "configs";
    std::error_code ec;
    std::filesystem::create_directories(assetsDir, ec);
    std::filesystem::create_directories(cfgDir, ec);
    ASSERT_FALSE(ec);

    ASSERT_TRUE(WriteTextFile(cfgDir / "cook_targets.jsonc", R"({
      "targets": {
        "windows": {},
        "macos": {},
        "android": {}
      }
    })"));

    const std::string assetType = "MountGateAsset_" + Uuid::Create().ToString();

    // Declare local AssetManager BEFORE local AssetBuilderManager so builders destroy first.
    AssetManager        localAssets;
    AssetBuilderManager localBuilders;

    localAssets.RegisterAssetHandler(assetType, new HardeningProductHandler());
    MountGateSourceCatalog srcCatalog;
    srcCatalog.assetType = assetType;
    const Uuid idWin     = Uuid::Create();
    const Uuid idAnd     = Uuid::Create();
    srcCatalog.Add(idWin, "items/win.asset");
    srcCatalog.Add(idAnd, "items/android.asset");
    localAssets.SetSourceCatalog(&srcCatalog);

    NativeFileSystemPtr workFs = new NativeFileSystem(FilePath(projectDir));
    std::string         err;
    ASSERT_TRUE(localBuilders.SetWorkSpaceFs(workFs, &err)) << err;
    localBuilders.SetActivePlatform("windows");

    // 1. Ensure both host ("windows") and foreign ("android") target output filesystems via atomic mount gate.
    const auto winFs = localBuilders.EnsureTargetOutputFs("windows", localAssets);
    const auto andFs = localBuilders.EnsureTargetOutputFs("android", localAssets);
    ASSERT_NE(winFs, nullptr);
    ASSERT_NE(andFs, nullptr);
    EXPECT_NE(winFs.Get(), andFs.Get());
    EXPECT_EQ(localBuilders.GetTargetOutputFs("windows").Get(), winFs.Get());
    EXPECT_EQ(localBuilders.GetTargetOutputFs("android").Get(), andFs.Get());

    const auto makeAsset = [&](const Uuid &id, uint32_t value) {
        auto asset = std::static_pointer_cast<HardeningProductAsset>(localAssets.CreateBuildAsset(id, Name(assetType.c_str())));
        EXPECT_NE(asset, nullptr);
        if (asset) {
            asset->value = value;
        }
        return asset;
    };

    ASSERT_TRUE(localAssets.SaveAsset(makeAsset(idWin, 101u), "windows"));
    ASSERT_TRUE(localAssets.SaveAsset(makeAsset(idAnd, 202u), "android"));

    // Host target ("windows") is visible to runtime LoadAsset and ResolveProductPath.
    {
        const auto loadedWin = localAssets.LoadAsset(idWin, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loadedWin, nullptr);
        loadedWin->BlockUntilLoaded();
        ASSERT_TRUE(loadedWin->IsLoaded());
        EXPECT_EQ(std::static_pointer_cast<HardeningProductAsset>(loadedWin)->value, 101u);
    }
    EXPECT_EQ(localAssets.ResolveProductPath("items/win.asset"), idWin);

    // Foreign target ("android") is NOT visible to runtime LoadAsset/ResolveProductPath,
    // while explicit-key HasProduct/InspectProduct/GetBundleFileSystem succeed cleanly.
    EXPECT_EQ(localAssets.LoadAsset(idAnd, AssetLoadPolicy::ProductsOnly), nullptr);
    EXPECT_FALSE(static_cast<bool>(localAssets.ResolveProductPath("items/android.asset")));
    EXPECT_TRUE(localAssets.HasProduct(idAnd, "android"));
    EXPECT_NE(localAssets.GetBundleFileSystem("android"), nullptr);
    AssetProductInspection andInsp;
    ASSERT_TRUE(localAssets.InspectProduct(idAnd, "android", andInsp));

    // 2. Switching SetActivePlatform to "android" unmounts old host "windows" from runtime bundles and mounts "android".
    localBuilders.SetActivePlatform("android");

    EXPECT_EQ(localAssets.LoadAsset(idWin, AssetLoadPolicy::ProductsOnly), nullptr);
    EXPECT_FALSE(static_cast<bool>(localAssets.ResolveProductPath("items/win.asset")));
    EXPECT_TRUE(localAssets.HasProduct(idWin, "windows"));
    AssetProductInspection winInsp;
    ASSERT_TRUE(localAssets.InspectProduct(idWin, "windows", winInsp));

    {
        const auto loadedAnd = localAssets.LoadAsset(idAnd, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loadedAnd, nullptr);
        loadedAnd->BlockUntilLoaded();
        ASSERT_TRUE(loadedAnd->IsLoaded());
        EXPECT_EQ(std::static_pointer_cast<HardeningProductAsset>(loadedAnd)->value, 202u);
    }
    EXPECT_EQ(localAssets.ResolveProductPath("items/android.asset"), idAnd);

    // 3. Explicit UnmountProductBundle removes runtime visibility cleanly.
    localAssets.UnmountProductBundle("android");
    EXPECT_EQ(localAssets.LoadAsset(idAnd, AssetLoadPolicy::ProductsOnly), nullptr);
    EXPECT_FALSE(static_cast<bool>(localAssets.ResolveProductPath("items/android.asset")));

    // 4. Verify SetActivePlatform also atomically switches and unmounts old host on singleton AssetManager::Get().
    {
        auto *globalAm = AssetManager::Get();
        struct RestoreGlobalAm {
            AssetManager *am;
            FileSystemPtr prevWork;
            ~RestoreGlobalAm()
            {
                AssetExecutor::Get()->WaitForAll();
                am->ResetRuntimeState();
                am->SetWorkFileSystem(prevWork);
            }
        } restoreGlobal{globalAm, globalAm->GetWorkSpaceFS()};

        globalAm->ResetRuntimeState();
        globalAm->RegisterAssetHandler(assetType, new HardeningProductHandler());
        globalAm->SetSourceCatalog(&srcCatalog);

        AssetBuilderManager globalBuilders;
        ASSERT_TRUE(globalBuilders.SetWorkSpaceFs(workFs, &err)) << err;
        globalBuilders.SetActivePlatform("windows");
        ASSERT_NE(globalBuilders.EnsureTargetOutputFs("windows", *globalAm), nullptr);
        ASSERT_NE(globalBuilders.EnsureTargetOutputFs("android", *globalAm), nullptr);

        EXPECT_EQ(globalAm->ResolveProductPath("items/win.asset"), idWin);
        EXPECT_FALSE(static_cast<bool>(globalAm->ResolveProductPath("items/android.asset")));

        globalBuilders.SetActivePlatform("android");
        EXPECT_FALSE(static_cast<bool>(globalAm->ResolveProductPath("items/win.asset")));
        EXPECT_EQ(globalAm->LoadAsset(idWin, AssetLoadPolicy::ProductsOnly), nullptr);
        EXPECT_EQ(globalAm->ResolveProductPath("items/android.asset"), idAnd);
        EXPECT_TRUE(globalAm->HasProduct(idWin, "windows"));
    }

    // 5. CookEngine with options.outputFs for a foreign target ("macos" while active platform is "android")
    // MUST NOT mount the foreign outputFs into runtime AssetManager bundles.
    AssetDataBase db;
    db.SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
    db.SetWorkSpaceFs(new NativeFileSystem(FilePath(assetsDir)));
    ASSERT_TRUE(WriteTextFile(assetsDir / "foreign_item.mgate", "payload"));
    const auto foreignSrc = db.RegisterAsset(FilePath("foreign_item.mgate"), false);
    ASSERT_NE(foreignSrc, nullptr);

    localAssets.SetSourceCatalog(&db);
    localBuilders.RegisterBuilder(new MountGateCookBuilder(localAssets, assetType));

    NativeFileSystemPtr customForeignOut = NativeFileSystem::Create(FilePath(tmp.root / "custom_macos_out"));
    CookEngine          cookEngine(db, localBuilders, localAssets, localBuilders.GetAssetDdc());
    CookSessionOptions  cookOpts;
    cookOpts.target     = "macos";
    cookOpts.outputFs   = customForeignOut;
    cookOpts.emitEvents = false;

    const auto cookRep = cookEngine.Run(cookOpts);
    ASSERT_TRUE(cookRep.Succeeded()) << (cookRep.errors.empty() ? "" : cookRep.errors.front());
    EXPECT_TRUE(customForeignOut->FileExist(ProductFilePath(foreignSrc->uuid)));
    EXPECT_TRUE(localAssets.HasProduct(foreignSrc->uuid, "macos"));
    AssetProductInspection macInsp;
    ASSERT_TRUE(localAssets.InspectProduct(foreignSrc->uuid, "macos", macInsp));

    // Foreign cooked output must stay invisible to runtime LoadAsset and ResolveProductPath.
    EXPECT_EQ(localAssets.LoadAsset(foreignSrc->uuid, AssetLoadPolicy::ProductsOnly), nullptr);
    EXPECT_FALSE(static_cast<bool>(localAssets.ResolveProductPath("foreign_item.mgate")));

    // Contrast: cooking the ACTIVE host target ("android") with options.outputFs DOES mount into runtime bundles.
    NativeFileSystemPtr customHostOut = NativeFileSystem::Create(FilePath(tmp.root / "custom_android_out"));
    cookOpts.target                   = "android";
    cookOpts.outputFs                 = customHostOut;
    const auto hostCookRep            = cookEngine.Run(cookOpts);
    ASSERT_TRUE(hostCookRep.Succeeded()) << (hostCookRep.errors.empty() ? "" : hostCookRep.errors.front());
    const auto loadedHost = localAssets.LoadAsset(foreignSrc->uuid, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loadedHost, nullptr);
    loadedHost->BlockUntilLoaded();
    ASSERT_TRUE(loadedHost->IsLoaded());
    EXPECT_EQ(std::static_pointer_cast<HardeningProductAsset>(loadedHost)->value, 777u);
    EXPECT_EQ(localAssets.ResolveProductPath("foreign_item.mgate"), foreignSrc->uuid);
}

TEST(RuntimeConcurrencyAndBulkHardening, BinaryAndJsonArchivesSerializeUnorderedContainersDeterministically)
{
    ScopedTypeUnregister unregister;
    auto                *ctx = SerializationContext::Get();
    ctx->Register<HardeningUnorderedAggregate>("HardeningUnorderedAggregate")
        .Member<&HardeningUnorderedAggregate::strToInt>("strToInt")
        .Member<&HardeningUnorderedAggregate::intToStr>("intToStr")
        .Member<&HardeningUnorderedAggregate::strSet>("strSet")
        .Member<&HardeningUnorderedAggregate::intSet>("intSet")
        .Member<&HardeningUnorderedAggregate::nestedMap>("nestedMap");
    unregister.ids.push_back(TypeInfo<HardeningUnorderedAggregate>::RegisteredId());

    HardeningUnorderedAggregate a;
    HardeningUnorderedAggregate b;
    a.strToInt.reserve(1u);
    b.strToInt.reserve(257u);
    a.intToStr.reserve(1u);
    b.intToStr.reserve(257u);
    a.strSet.reserve(1u);
    b.strSet.reserve(257u);
    a.intSet.reserve(1u);
    b.intSet.reserve(257u);
    a.nestedMap.reserve(1u);
    b.nestedMap.reserve(257u);

    std::vector<int32_t>     ints;
    std::vector<std::string> keys;
    for (int32_t i = -16; i < 24; ++i) {
        ints.push_back(i);
        keys.push_back("k_" + std::to_string(100 + i) + "_" + std::to_string((i * 17) & 31));
    }

    for (size_t i = 0; i < ints.size(); ++i) {
        a.strToInt.emplace(keys[i], ints[i] * 3);
        a.intToStr.emplace(ints[i], keys[i]);
        a.strSet.insert(keys[i]);
        a.intSet.insert(ints[i]);
    }
    for (size_t i = ints.size(); i-- > 0;) {
        b.strToInt.emplace(keys[i], ints[i] * 3);
        b.intToStr.emplace(ints[i], keys[i]);
        b.strSet.insert(keys[i]);
        b.intSet.insert(ints[i]);
    }

    const std::vector<std::string> outerKeys = {"zeta", "alpha", "mu", "beta", "omega", "gamma"};
    const std::vector<std::string> innerVals = {"v9", "v1", "v5", "v2", "v8", "v0", "v4"};
    for (const auto &ok : outerKeys) {
        std::unordered_set<std::string> s;
        s.reserve(1u);
        for (const auto &iv : innerVals) {
            s.insert(ok + ":" + iv);
        }
        a.nestedMap.emplace(ok, std::move(s));
    }
    for (auto it = outerKeys.rbegin(); it != outerKeys.rend(); ++it) {
        std::unordered_set<std::string> s;
        s.reserve(131u);
        for (auto vit = innerVals.rbegin(); vit != innerVals.rend(); ++vit) {
            s.insert(*it + ":" + *vit);
        }
        b.nestedMap.emplace(*it, std::move(s));
    }
    ASSERT_EQ(a, b);

    const auto serializeBin = [](const HardeningUnorderedAggregate &val) {
        OMemoryArchive      mem;
        BinaryOutputArchive out(mem);
        out.SaveObject(&val, TypeInfo<HardeningUnorderedAggregate>::RegisteredId());
        EXPECT_TRUE(out.IsValid());
        return std::vector<uint8_t>(reinterpret_cast<const uint8_t *>(mem.Data()), reinterpret_cast<const uint8_t *>(mem.Data()) + mem.Size());
    };
    const auto binA = serializeBin(a);
    const auto binB = serializeBin(b);
    EXPECT_EQ(binA, binB);

    HardeningUnorderedAggregate binDecoded;
    {
        IMemoryArchive     mem(binA.data(), binA.size());
        BinaryInputArchive in(mem);
        in.LoadObject(&binDecoded, TypeInfo<HardeningUnorderedAggregate>::RegisteredId());
        ASSERT_TRUE(in.IsValid());
    }
    EXPECT_EQ(binDecoded, a);

    const auto serializeJson = [](const HardeningUnorderedAggregate &val) {
        std::ostringstream oss;
        OStreamArchive     os(oss);
        JsonOutputArchive  out(os);
        out.SaveValueObject(val);
        return oss.str();
    };
    const auto jsonA = serializeJson(a);
    const auto jsonB = serializeJson(b);
    EXPECT_EQ(jsonA, jsonB);

    HardeningUnorderedAggregate jsonDecoded;
    {
        std::istringstream iss(jsonA);
        IStreamArchive     is(iss);
        JsonInputArchive   in(is);
        in.LoadValueObject(jsonDecoded);
        ASSERT_TRUE(in.GetError().empty()) << in.GetError();
    }
    EXPECT_EQ(jsonDecoded, a);

    HardeningUnorderedAggregate emptyVal;
    const auto                  emptyBin  = serializeBin(emptyVal);
    const auto                  emptyJson = serializeJson(emptyVal);
    HardeningUnorderedAggregate emptyBinOut;
    {
        IMemoryArchive     mem(emptyBin.data(), emptyBin.size());
        BinaryInputArchive in(mem);
        in.LoadObject(&emptyBinOut, TypeInfo<HardeningUnorderedAggregate>::RegisteredId());
        ASSERT_TRUE(in.IsValid());
    }
    EXPECT_EQ(emptyBinOut, emptyVal);
    HardeningUnorderedAggregate emptyJsonOut;
    {
        std::istringstream iss(emptyJson);
        IStreamArchive     is(iss);
        JsonInputArchive   in(is);
        in.LoadValueObject(emptyJsonOut);
        ASSERT_TRUE(in.GetError().empty()) << in.GetError();
    }
    EXPECT_EQ(emptyJsonOut, emptyVal);
}

TEST(RuntimeConcurrencyAndBulkHardening, JsonInputArchiveLoadKeyValueRejectsInvalidEnumRangeWithoutMutatingOutput)
{
    ScopedTypeUnregister unregister;
    auto                *ctx = SerializationContext::Get();
    ctx->Register<HardeningEnumU8>("HardeningEnumU8")
        .Enum(HardeningEnumU8::Zero, "Zero")
        .Enum(HardeningEnumU8::One, "One")
        .Enum(HardeningEnumU8::Two, "Two")
        .EnumRange(HardeningEnumU8::Zero, HardeningEnumU8::END);
    unregister.ids.push_back(TypeInfo<HardeningEnumU8>::RegisteredId());

    ctx->Register<HardeningEnumOffsetU32>("HardeningEnumOffsetU32")
        .Enum(HardeningEnumOffsetU32::First, "First")
        .Enum(HardeningEnumOffsetU32::Second, "Second")
        .Enum(HardeningEnumOffsetU32::Third, "Third")
        .EnumRange(HardeningEnumOffsetU32::First, HardeningEnumOffsetU32::END);
    unregister.ids.push_back(TypeInfo<HardeningEnumOffsetU32>::RegisteredId());

    ctx->Register<HardeningEnumHolder>("HardeningEnumHolder")
        .Member<&HardeningEnumHolder::smallMode>("smallMode")
        .Member<&HardeningEnumHolder::offsetMode>("offsetMode");
    unregister.ids.push_back(TypeInfo<HardeningEnumHolder>::RegisteredId());

    {
        std::istringstream     iss(R"({"small":2,"offset":10})");
        IStreamArchive         is(iss);
        JsonInputArchive       ar(is);
        HardeningEnumU8        smallVal = HardeningEnumU8::Zero;
        HardeningEnumOffsetU32 offVal   = HardeningEnumOffsetU32::Third;
        ar.LoadKeyValue("small", smallVal);
        ar.LoadKeyValue("offset", offVal);
        EXPECT_TRUE(ar.GetError().empty()) << ar.GetError();
        EXPECT_EQ(smallVal, HardeningEnumU8::Two);
        EXPECT_EQ(offVal, HardeningEnumOffsetU32::First);
    }

    const std::vector<std::string> invalidSmallJson = {
        "3", "4", "255", "256", "257", "512", "4294967296", "18446744073709551615", "-1", "-256", "\"One\"", "true", "1.5", "null", "[]", "{}",
    };
    for (const auto &lit : invalidSmallJson) {
        SCOPED_TRACE("small:" + lit);
        std::istringstream iss("{\"small\":" + lit + "}");
        IStreamArchive     is(iss);
        JsonInputArchive   ar(is);
        HardeningEnumU8    val = HardeningEnumU8::One;
        ar.LoadKeyValue("small", val);
        EXPECT_FALSE(ar.GetError().empty());
        EXPECT_EQ(val, HardeningEnumU8::One);

        std::istringstream  structIss("{\"smallMode\":" + lit + ",\"offsetMode\":11}");
        IStreamArchive      structIs(structIss);
        JsonInputArchive    structAr(structIs);
        HardeningEnumHolder holder{HardeningEnumU8::Two, HardeningEnumOffsetU32::Third};
        structAr.LoadValueObject(holder);
        EXPECT_FALSE(structAr.GetError().empty());
        EXPECT_EQ(holder.smallMode, HardeningEnumU8::Two);
    }

    const std::vector<std::string> invalidOffsetJson = {
        "0", "9", "13", "14", "4294967295", "4294967306", "18446744073709551615", "-1", "\"First\"", "false", "10.5", "null",
    };
    for (const auto &lit : invalidOffsetJson) {
        SCOPED_TRACE("offset:" + lit);
        std::istringstream     iss("{\"offset\":" + lit + "}");
        IStreamArchive         is(iss);
        JsonInputArchive       ar(is);
        HardeningEnumOffsetU32 val = HardeningEnumOffsetU32::Second;
        ar.LoadKeyValue("offset", val);
        EXPECT_FALSE(ar.GetError().empty());
        EXPECT_EQ(val, HardeningEnumOffsetU32::Second);
    }
}

TEST(RuntimeConcurrencyAndBulkHardening, AssetProductSaveProductsPartialFailureRestoresExactPreExistingSiblings)
{
    ScopedTempDir                       tmp("sky-product-partial-restore");
    CounterPtr<FaultInjectingProductFs> fs = new FaultInjectingProductFs(FilePath(tmp.root));

    AssetManager manager;
    manager.RegisterAssetHandler("HardeningProdAsset", new HardeningProductHandler());
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    const auto makeAsset = [&](const Uuid &id, uint32_t value) {
        auto asset = std::static_pointer_cast<HardeningProductAsset>(manager.CreateBuildAsset(id, Name("HardeningProdAsset")));
        EXPECT_NE(asset, nullptr);
        if (asset) {
            asset->value = value;
        }
        return asset;
    };

    const Uuid idA = Uuid::CreateFromString("10000000-0000-4000-8000-000000000001");
    const Uuid idB = Uuid::CreateFromString("20000000-0000-4000-8000-000000000002");
    const Uuid idC = Uuid::CreateFromString("30000000-0000-4000-8000-000000000003");

    ASSERT_TRUE(manager.SaveAsset(makeAsset(idA, 101u), "test"));
    std::vector<uint8_t> origBytesA;
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(idA))->ReadBin(origBytesA));

    // Batch {A_v2 (pre-existing), B_new (new)} fails on B's ReplaceFileAtomic: A restored to exact v1 bytes, NotCommitted.
    fs->ResetFaults(0u, ProductFilePath(idB));
    const std::array<AssetPtr, 2> twoBatch{makeAsset(idA, 202u), makeAsset(idB, 303u)};
    const auto                    failTwo = manager.SaveProducts(twoBatch, "test");
    EXPECT_FALSE(static_cast<bool>(failTwo));
    EXPECT_EQ(failTwo.state, AssetCommitState::NotCommitted);
    EXPECT_TRUE(fs->FileExist(ProductFilePath(idA)));
    EXPECT_FALSE(fs->FileExist(ProductFilePath(idB)));
    std::vector<uint8_t> afterTwoA;
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(idA))->ReadBin(afterTwoA));
    EXPECT_EQ(afterTwoA, origBytesA);

    // Batch {A_v3 (pre-existing), B_new (new), C_new (new)} fails on C's ReplaceFileAtomic:
    // pre-existing A is restored to exact v1 bytes, while newly created B is removed.
    fs->ResetFaults(0u, ProductFilePath(idC));
    const std::array<AssetPtr, 3> threeBatch{makeAsset(idA, 404u), makeAsset(idB, 505u), makeAsset(idC, 606u)};
    const auto                    failThree = manager.SaveProducts(threeBatch, "test");
    EXPECT_FALSE(static_cast<bool>(failThree));
    EXPECT_EQ(failThree.state, AssetCommitState::NotCommitted);
    EXPECT_TRUE(fs->FileExist(ProductFilePath(idA)));
    EXPECT_FALSE(fs->FileExist(ProductFilePath(idB)));
    EXPECT_FALSE(fs->FileExist(ProductFilePath(idC)));
    std::vector<uint8_t> afterThreeA;
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(idA))->ReadBin(afterThreeA));
    EXPECT_EQ(afterThreeA, origBytesA);

    const auto loadedA = manager.LoadAsset(idA, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loadedA, nullptr);
    loadedA->BlockUntilLoaded();
    ASSERT_TRUE(loadedA->IsLoaded());
    EXPECT_EQ(std::static_pointer_cast<HardeningProductAsset>(loadedA)->value, 101u);

    fs->ResetFaults();
    AssetExecutor::Get()->WaitForAll();
}

TEST(RuntimeConcurrencyAndBulkHardening, AssetProductSaveProductDataRestoresPreExistingAndRollsBackFreshSiblings)
{
    ScopedTempDir                       tmp("sky-productdata-partial-restore");
    CounterPtr<FaultInjectingProductFs> fs = new FaultInjectingProductFs(FilePath(tmp.root));

    AssetManager manager;
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    const auto makeData = [](const Uuid &id, uint32_t value) {
        std::vector<uint8_t> payload(sizeof(uint32_t), 0u);
        std::memcpy(payload.data(), &value, sizeof(uint32_t));
        return AssetProductData{id, "HardeningProdAsset", {}, std::move(payload), {}, {}};
    };

    const Uuid idA = Uuid::CreateFromString("10000000-0000-4000-8000-000000000011");
    const Uuid idB = Uuid::CreateFromString("20000000-0000-4000-8000-000000000022");
    const Uuid idC = Uuid::CreateFromString("30000000-0000-4000-8000-000000000033");

    const std::array<AssetProductData, 2> seedBatch{makeData(idA, 11u), makeData(idB, 22u)};
    ASSERT_TRUE(manager.SaveProductData(seedBatch, "test"));

    std::vector<uint8_t> origBytesA;
    std::vector<uint8_t> origBytesB;
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(idA))->ReadBin(origBytesA));
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(idB))->ReadBin(origBytesB));

    // Staging write failure on B before any replacement leaves pre-existing A byte-identical.
    fs->ResetFaults(2u, {});
    const std::array<AssetProductData, 2> writeFailBatch{makeData(idA, 99u), makeData(idC, 33u)};
    const auto                            writeFail = manager.SaveProductData(writeFailBatch, "test");
    EXPECT_FALSE(static_cast<bool>(writeFail));
    EXPECT_EQ(writeFail.state, AssetCommitState::NotCommitted);
    std::vector<uint8_t> afterWriteFailA;
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(idA))->ReadBin(afterWriteFailA));
    EXPECT_EQ(afterWriteFailA, origBytesA);
    EXPECT_FALSE(fs->FileExist(ProductFilePath(idC)));

    // Replace failure on C in {A (pre-existing), B (pre-existing), C (new)} restores BOTH A and B to exact v1 bytes.
    fs->ResetFaults(0u, ProductFilePath(idC));
    const std::array<AssetProductData, 3> replaceFailBatch{makeData(idA, 111u), makeData(idB, 222u), makeData(idC, 333u)};
    const auto                            repFail = manager.SaveProductData(replaceFailBatch, "test");
    EXPECT_FALSE(static_cast<bool>(repFail));
    EXPECT_EQ(repFail.state, AssetCommitState::NotCommitted);
    EXPECT_TRUE(fs->FileExist(ProductFilePath(idA)));
    EXPECT_TRUE(fs->FileExist(ProductFilePath(idB)));
    EXPECT_FALSE(fs->FileExist(ProductFilePath(idC)));

    std::vector<uint8_t> restoredA;
    std::vector<uint8_t> restoredB;
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(idA))->ReadBin(restoredA));
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(idB))->ReadBin(restoredB));
    EXPECT_EQ(restoredA, origBytesA);
    EXPECT_EQ(restoredB, origBytesB);

    // All-fresh batch {X_new, Y_new} failing on Y's ReplaceFileAtomic cleans up newly committed X.
    const Uuid idX = Uuid::CreateFromString("40000000-0000-4000-8000-000000000044");
    const Uuid idY = Uuid::CreateFromString("50000000-0000-4000-8000-000000000055");
    fs->ResetFaults(0u, ProductFilePath(idY));
    const std::array<AssetProductData, 2> freshBatch{makeData(idX, 777u), makeData(idY, 888u)};
    const auto                            freshFail = manager.SaveProductData(freshBatch, "test");
    EXPECT_FALSE(static_cast<bool>(freshFail));
    EXPECT_EQ(freshFail.state, AssetCommitState::NotCommitted);
    EXPECT_FALSE(fs->FileExist(ProductFilePath(idX)));
    EXPECT_FALSE(fs->FileExist(ProductFilePath(idY)));

    fs->ResetFaults();
}
