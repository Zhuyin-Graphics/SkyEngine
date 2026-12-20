//
// Deterministic edge-case tests for single-asset loading, explicit closure loading,
// terminal publication ordering, reverse-dependency pruning, and AsyncAssetSlot contracts.
//

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <core/file/FileSystem.h>
#include <core/thread/ThreadDispatcher.h>
#include <filesystem>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/ICookRunner.h>
#include <framework/asset/ISourceCatalog.h>
#include <framework/world/AsyncAssetSlot.h>
#include <gtest/gtest.h>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace sky;

namespace {

    struct SyncGate {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    entered  = false;
        bool                    released = false;

        void NotifyEnteredAndWait()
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

    struct SemanticsPayloadData {
        uint32_t value = 0;
    };

    struct SemanticsPayload : public RefObject {};

    struct OtherPayloadData {
        uint32_t tag = 0;
    };

    struct OtherPayload : public RefObject {};

} // namespace

namespace sky {
    template <>
    struct AssetTraits<SemanticsPayload> {
        using DataType                                = SemanticsPayloadData;
        static constexpr std::string_view ASSET_TYPE  = "SemanticsAsset";
        static constexpr SerializeType SERIALIZE_TYPE = SerializeType::BIN;
    };

    template <>
    struct AssetTraits<OtherPayload> {
        using DataType                                = OtherPayloadData;
        static constexpr std::string_view ASSET_TYPE  = "OtherSemanticsAsset";
        static constexpr SerializeType SERIALIZE_TYPE = SerializeType::BIN;
    };
} // namespace sky

namespace {

    class ControlledSemanticsHandler final : public AssetHandlerBase {
    public:
        std::mutex                                  mutex;
        std::unordered_map<Uuid, uint32_t>          decodeCounts;
        std::unordered_set<Uuid>                    failUuids;
        std::unordered_map<Uuid, std::shared_ptr<SyncGate>> decodeGates;
        std::atomic<bool>                           failAll{false};

        AssetPtr CreateAsset() override
        {
            return std::make_shared<Asset<SemanticsPayload>>();
        }

        bool SaveChecked(OStreamArchive &archive, const AssetPtr &asset) override
        {
            const uint32_t val = std::static_pointer_cast<Asset<SemanticsPayload>>(asset)->Data().value;
            archive.GetStream().write(reinterpret_cast<const char *>(&val), sizeof(val));
            return archive.GetStream().good();
        }

        bool Load(IStreamArchive &archive, const AssetPtr &asset) override
        {
            uint32_t val = 0;
            archive.GetStream().read(reinterpret_cast<char *>(&val), sizeof(val));
            if (archive.GetStream().gcount() != static_cast<std::streamsize>(sizeof(val))) {
                return false;
            }
            const Uuid id = asset->GetUuid();
            std::shared_ptr<SyncGate> gate;
            bool                      shouldFail = failAll.load(std::memory_order_acquire);
            if (id) {
                std::lock_guard<std::mutex> lock(mutex);
                ++decodeCounts[id];
                if (const auto it = decodeGates.find(id); it != decodeGates.end()) {
                    gate = it->second;
                }
                shouldFail = shouldFail || failUuids.contains(id);
            }
            if (gate) {
                gate->NotifyEnteredAndWait();
                std::lock_guard<std::mutex> lock(mutex);
                shouldFail = failAll.load(std::memory_order_acquire) || failUuids.contains(id);
            }
            if (shouldFail) {
                return false;
            }
            std::static_pointer_cast<Asset<SemanticsPayload>>(asset)->Data().value = val;
            return true;
        }

        uint32_t DecodeCount(const Uuid &id)
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto                  it = decodeCounts.find(id);
            return it != decodeCounts.end() ? it->second : 0u;
        }
    };

    class OtherSemanticsHandler final : public AssetHandlerBase {
    public:
        AssetPtr CreateAsset() override
        {
            return std::make_shared<Asset<OtherPayload>>();
        }
        bool SaveChecked(OStreamArchive &archive, const AssetPtr &asset) override
        {
            const uint32_t val = std::static_pointer_cast<Asset<OtherPayload>>(asset)->Data().tag;
            archive.GetStream().write(reinterpret_cast<const char *>(&val), sizeof(val));
            return archive.GetStream().good();
        }
        bool Load(IStreamArchive &archive, const AssetPtr &asset) override
        {
            uint32_t val = 0;
            archive.GetStream().read(reinterpret_cast<char *>(&val), sizeof(val));
            if (archive.GetStream().gcount() != static_cast<std::streamsize>(sizeof(val))) {
                return false;
            }
            std::static_pointer_cast<Asset<OtherPayload>>(asset)->Data().tag = val;
            return true;
        }
    };

    class ControlledCookCatalog final : public ICookRunner, public ISourceCatalog {
    public:
        std::mutex                                         mutex;
        std::unordered_map<Uuid, std::string>              types;
        std::unordered_set<Uuid>                           inactiveGenerated;
        std::function<void(const AssetBuildResult &)>      complete;
        std::vector<CookJob>                               jobs;
        bool                                               rejectRequest = false;
        std::function<void(const CookJob &)>               onRequest;

        void SetCompletion(std::function<void(const AssetBuildResult &)> cb) override
        {
            std::lock_guard<std::mutex> lock(mutex);
            complete = std::move(cb);
        }
        bool Request(const CookJob &job) override
        {
            std::function<void(const CookJob &)> hook;
            {
                std::lock_guard<std::mutex> lock(mutex);
                jobs.push_back(job);
                hook = onRequest;
                if (rejectRequest) {
                    return false;
                }
            }
            if (hook) {
                hook(job);
            }
            return true;
        }
        void Drain() override
        {
        }
        void Finish(const AssetBuildResult &res)
        {
            std::function<void(const AssetBuildResult &)> cb;
            {
                std::lock_guard<std::mutex> lock(mutex);
                cb = complete;
            }
            if (cb) {
                cb(res);
            }
        }
        bool ResolvePath(const std::string &, Uuid &) const override
        {
            return false;
        }
        bool Exists(const Uuid &id) const override
        {
            std::lock_guard<std::mutex> lock(const_cast<std::mutex &>(mutex));
            return types.contains(id);
        }
        bool GetType(const Uuid &id, std::string &out) const override
        {
            std::lock_guard<std::mutex> lock(const_cast<std::mutex &>(mutex));
            const auto                  it = types.find(id);
            if (it == types.end()) {
                return false;
            }
            out = it->second;
            return true;
        }
        bool GetTarget(const Uuid &, std::string &out) const override
        {
            out = "test";
            return true;
        }
        bool GetSourcePath(const Uuid &id, std::string &out) const override
        {
            if (!Exists(id)) {
                return false;
            }
            out = "semantics/" + id.ToString() + ".src";
            return true;
        }
        bool GetOwner(const Uuid &id, Uuid &out) const override
        {
            if (!Exists(id)) {
                return false;
            }
            out = id;
            return true;
        }
        bool GetGenerated(const Uuid &id, GeneratedAssetRecord &out) const override
        {
            std::lock_guard<std::mutex> lock(const_cast<std::mutex &>(mutex));
            if (!inactiveGenerated.contains(id)) {
                return false;
            }
            out.uuid   = id;
            out.active = false;
            return true;
        }
        bool RefreshOwner(const Uuid &) override
        {
            return true;
        }
    };

    class AssetDependencySemanticsTest : public ::testing::Test {
    protected:
        std::filesystem::path       root;
        NativeFileSystemPtr         fs;
        ControlledSemanticsHandler *handler = nullptr;

        void SetUp() override
        {
            root = std::filesystem::temp_directory_path() / ("sky_asset_semantics_" + Uuid::Create().ToString());
            std::filesystem::create_directories(root);
            fs = new NativeFileSystem(FilePath(root.string()));
            ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
        }

        void TearDown() override
        {
            AssetExecutor::Get()->WaitForAll();
            ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
            fs.Reset(nullptr);
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }

        void SetupManager(AssetManager &manager)
        {
            handler = new ControlledSemanticsHandler();
            manager.RegisterAssetHandler(AssetTraits<SemanticsPayload>::ASSET_TYPE, handler);
            manager.RegisterAssetHandler(AssetTraits<OtherPayload>::ASSET_TYPE, new OtherSemanticsHandler());
            manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
        }

        AssetPtr MakeProduct(AssetManager &manager, const Uuid &id, uint32_t value, std::initializer_list<Uuid> deps = {})
        {
            auto asset = manager.CreateBuildAsset(id, Name(std::string(AssetTraits<SemanticsPayload>::ASSET_TYPE).c_str()));
            EXPECT_NE(asset, nullptr);
            std::static_pointer_cast<Asset<SemanticsPayload>>(asset)->Data().value = value;
            for (const auto &dep : deps) {
                asset->AddDependencies(dep);
            }
            return asset;
        }
    };

} // namespace

TEST_F(AssetDependencySemanticsTest, SingleAssetFastFailAndSlowFailProduceIdenticalTerminalState)
{
    class EventProbe final : public IAssetEvent {
    public:
        uint32_t          loadedCalls   = 0;
        uint32_t          finishedCalls = 0;
        AssetBase::Status status        = AssetBase::Status::INITIAL;
        AssetLoadError    error         = AssetLoadError::None;
        void              OnAssetLoaded() override
        {
            ++loadedCalls;
        }
        void OnAssetLoadFinished(AssetBase::Status s, AssetLoadError e) override
        {
            ++finishedCalls;
            status = s;
            error  = e;
        }
    };

    for (const bool slowPath : {false, true}) {
        SCOPED_TRACE(slowPath ? "slow-path" : "fast-path");
        AssetManager manager;
        SetupManager(manager);
        const Uuid id = Uuid::Create();
        ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 42), "test"));

        auto gate = std::make_shared<SyncGate>();
        {
            std::lock_guard<std::mutex> lock(handler->mutex);
            handler->failUuids.insert(id);
            if (slowPath) {
                handler->decodeGates[id] = gate;
            }
        }

        EventProbe               probe;
        EventBinder<IAssetEvent> binding;
        binding.Bind(&probe, id);

        const auto asset = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(asset, nullptr);
        if (slowPath) {
            ASSERT_TRUE(gate->WaitUntilEntered());
            EXPECT_EQ(asset->GetStatus(), AssetBase::Status::LOADING);
            gate->Release();
        }

        const auto waitHandle = asset->GetWaitHandle();
        ASSERT_TRUE(waitHandle.valid());
        ASSERT_EQ(waitHandle.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        AssetExecutor::Get()->WaitForAll();

        EXPECT_EQ(asset->GetStatus(), AssetBase::Status::FAILED);
        EXPECT_EQ(asset->GetLoadError(), AssetLoadError::DecodeFailed);
        ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
        EXPECT_EQ(probe.loadedCalls, 1u);
        EXPECT_EQ(probe.finishedCalls, 1u);
        EXPECT_EQ(probe.status, AssetBase::Status::FAILED);
        EXPECT_EQ(probe.error, AssetLoadError::DecodeFailed);
    }
}

TEST_F(AssetDependencySemanticsTest, SingleAssetParentLoadsIndependentlyOfMissingOrBrokenReferences)
{
    AssetManager manager;
    SetupManager(manager);

    const Uuid parentId  = Uuid::Create();
    const Uuid missingId = Uuid::Create();
    const Uuid brokenId  = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, brokenId, 99), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, parentId, 123, {missingId, brokenId}), "test"));
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->failUuids.insert(brokenId);
    }

    const auto parent = manager.LoadAsset<SemanticsPayload>(parentId, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(parent, nullptr);
    parent->BlockUntilLoaded();
    ASSERT_TRUE(parent->IsLoaded());
    EXPECT_EQ(parent->GetLoadError(), AssetLoadError::None);
    EXPECT_EQ(parent->Data().value, 123u);
    ASSERT_EQ(parent->GetDependencies().size(), 2u);
    EXPECT_EQ(parent->GetDependencies()[0], missingId);
    EXPECT_EQ(parent->GetDependencies()[1], brokenId);
    // Single-asset load never implicitly loaded or pinned referenced children.
    EXPECT_EQ(handler->DecodeCount(brokenId), 0u);
    EXPECT_EQ(manager.FindAsset(brokenId), nullptr);
}

TEST_F(AssetDependencySemanticsTest, ClosureMultiDepFirstFailsWhileSecondBlockedWaitsCleanlyAndReportsExactNode)
{
    AssetManager manager;
    SetupManager(manager);

    const Uuid rootId = Uuid::Create();
    const Uuid dep1Id = Uuid::Create();
    const Uuid dep2Id = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, dep1Id, 1), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, dep2Id, 2), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, rootId, 10, {dep1Id, dep2Id}), "test"));

    auto dep2Gate = std::make_shared<SyncGate>();
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->failUuids.insert(dep1Id);
        handler->decodeGates[dep2Id] = dep2Gate;
    }

    const auto req = manager.LoadAssetClosureAsync(rootId, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(dep2Gate->WaitUntilEntered());
    // While dep2 is still decoding, closure must not prematurely report resolved.
    EXPECT_FALSE(req->IsResolved());
    dep2Gate->Release();

    ASSERT_EQ(req->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(req->IsResolved());
    const auto &closure = req->GetResult();
    EXPECT_FALSE(closure.Succeeded());
    EXPECT_FALSE(closure.hasCycle);
    ASSERT_NE(closure.root, nullptr);
    EXPECT_TRUE(closure.root->IsLoaded());
    ASSERT_NE(closure.Find(dep2Id), nullptr);
    EXPECT_TRUE(closure.Find(dep2Id)->IsLoaded());
    ASSERT_NE(closure.Find(dep1Id), nullptr);
    EXPECT_EQ(closure.Find(dep1Id)->GetStatus(), AssetBase::Status::FAILED);
    ASSERT_EQ(closure.failures.size(), 1u);
    EXPECT_EQ(closure.failures[0].uuid, dep1Id);
    EXPECT_EQ(closure.failures[0].error, AssetLoadError::DecodeFailed);
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetDependencySemanticsTest, CallerDropsAssetMidDecodeCompletesBarrierWithoutLeakOrCrash)
{
    AssetManager manager;
    SetupManager(manager);

    const Uuid id = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 77), "test"));
    auto gate = std::make_shared<SyncGate>();
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->decodeGates[id] = gate;
    }

    std::shared_future<void> waitHandle;
    {
        auto dropped = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(dropped, nullptr);
        waitHandle = dropped->GetWaitHandle();
        ASSERT_TRUE(gate->WaitUntilEntered());
    }
    // Loader worker retains a temporary ref during handler->Load; releasing the gate completes the barrier
    // and deterministically expires the weak cache entry before waiters wake.
    gate->Release();
    ASSERT_EQ(waitHandle.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(manager.FindAsset(id), nullptr);
    AssetExecutor::Get()->WaitForAll();

    // Subsequent reload succeeds with a fresh instance.
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->decodeGates.erase(id);
    }
    const auto fresh = manager.LoadAsset<SemanticsPayload>(id, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(fresh, nullptr);
    fresh->BlockUntilLoaded();
    ASSERT_TRUE(fresh->IsLoaded());
    EXPECT_EQ(fresh->Data().value, 77u);
}

TEST_F(AssetDependencySemanticsTest, WeakCacheExpiresOnReleaseForLoadedAndFailedAndReloadCreatesFreshInstance)
{
    AssetManager manager;
    SetupManager(manager);

    const Uuid id = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 55), "test"));
    Uuid firstInstance;
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->failUuids.insert(id);
    }
    {
        const auto failed = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(failed, nullptr);
        failed->BlockUntilLoaded();
        EXPECT_EQ(failed->GetStatus(), AssetBase::Status::FAILED);
        firstInstance = failed->GetInstanceId();
        EXPECT_EQ(manager.FindAsset(id).get(), failed.get());
    }
    EXPECT_EQ(manager.FindAsset(id), nullptr);

    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->failUuids.erase(id);
    }
    Uuid secondInstance;
    {
        const auto loaded = manager.LoadAsset<SemanticsPayload>(id, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded, nullptr);
        loaded->BlockUntilLoaded();
        ASSERT_TRUE(loaded->IsLoaded());
        EXPECT_EQ(loaded->Data().value, 55u);
        secondInstance = loaded->GetInstanceId();
        EXPECT_NE(secondInstance, firstInstance);
    }
    EXPECT_EQ(manager.FindAsset(id), nullptr);
}

TEST_F(AssetDependencySemanticsTest, RetryInsideCompletionCallbackHasReadyWaitHandleAndNoDeadlock)
{
    class RetryOnFinishProbe final : public IAssetEvent {
    public:
        AssetManager                 *manager = nullptr;
        ControlledSemanticsHandler   *handler = nullptr;
        Uuid                          id;
        AssetPtr                      failedRef;
        AssetPtr                      retried;
        bool                          waitWasReady = false;
        uint32_t                      calls        = 0;

        void OnAssetLoadFinished(AssetBase::Status status, AssetLoadError error) override
        {
            ++calls;
            if (calls == 1u) {
                EXPECT_EQ(status, AssetBase::Status::FAILED);
                EXPECT_EQ(error, AssetLoadError::DecodeFailed);
                waitWasReady = failedRef->GetWaitHandle().wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                {
                    std::lock_guard<std::mutex> lock(handler->mutex);
                    handler->failUuids.erase(id);
                }
                retried = manager->LoadAsset(id, AssetLoadPolicy::ProductsOnly);
            }
        }
    };

    AssetManager manager;
    SetupManager(manager);
    const Uuid id = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 88), "test"));
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->failUuids.insert(id);
    }

    RetryOnFinishProbe       probe;
    probe.manager = &manager;
    probe.handler = handler;
    probe.id      = id;
    EventBinder<IAssetEvent> binding;
    binding.Bind(&probe, id);

    probe.failedRef = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(probe.failedRef, nullptr);
    probe.failedRef->BlockUntilLoaded();
    AssetExecutor::Get()->WaitForAll();

    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
    EXPECT_EQ(probe.calls, 1u);
    EXPECT_TRUE(probe.waitWasReady);
    ASSERT_NE(probe.retried, nullptr);
    EXPECT_NE(probe.retried->GetInstanceId(), probe.failedRef->GetInstanceId());
    probe.retried->BlockUntilLoaded();
    ASSERT_TRUE(probe.retried->IsLoaded());
    EXPECT_EQ(std::static_pointer_cast<Asset<SemanticsPayload>>(probe.retried)->Data().value, 88u);
    AssetExecutor::Get()->WaitForAll();
    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
    EXPECT_EQ(probe.calls, 2u);
}

TEST_F(AssetDependencySemanticsTest, ConcurrentLoadSameUuidCoalescesIntoSingleDecode)
{
    AssetManager manager;
    SetupManager(manager);

    const Uuid id = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 314), "test"));
    auto gate = std::make_shared<SyncGate>();
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->decodeGates[id] = gate;
    }

    constexpr size_t      kThreads = 16;
    std::vector<AssetPtr> results(kThreads);
    std::atomic<size_t>   readyCount{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (size_t i = 0; i < kThreads; ++i) {
        workers.emplace_back([&, i]() {
            readyCount.fetch_add(1, std::memory_order_acq_rel);
            while (readyCount.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            results[i] = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
        });
    }

    ASSERT_TRUE(gate->WaitUntilEntered());
    gate->Release();
    for (auto &t : workers) {
        t.join();
    }
    AssetExecutor::Get()->WaitForAll();

    ASSERT_NE(results[0], nullptr);
    for (size_t i = 0; i < kThreads; ++i) {
        ASSERT_NE(results[i], nullptr);
        results[i]->BlockUntilLoaded();
        EXPECT_TRUE(results[i]->IsLoaded());
        EXPECT_EQ(results[i]->GetInstanceId(), results[0]->GetInstanceId());
    }
    EXPECT_EQ(handler->DecodeCount(id), 1u);
}

TEST_F(AssetDependencySemanticsTest, ConcurrentRetryAfterFailureCoalescesCleanly)
{
    AssetManager manager;
    SetupManager(manager);

    const Uuid id = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 271), "test"));
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->failUuids.insert(id);
    }
    const auto failed = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(failed, nullptr);
    failed->BlockUntilLoaded();
    ASSERT_EQ(failed->GetStatus(), AssetBase::Status::FAILED);

    auto gate = std::make_shared<SyncGate>();
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->failUuids.erase(id);
        handler->decodeGates[id] = gate;
    }

    constexpr size_t         kThreads = 8;
    std::vector<AssetPtr>    results(kThreads);
    std::atomic<size_t>      readyCount{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (size_t i = 0; i < kThreads; ++i) {
        workers.emplace_back([&, i]() {
            readyCount.fetch_add(1, std::memory_order_acq_rel);
            while (readyCount.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            results[i] = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
        });
    }

    ASSERT_TRUE(gate->WaitUntilEntered());
    gate->Release();
    for (auto &t : workers) {
        t.join();
    }
    AssetExecutor::Get()->WaitForAll();

    ASSERT_NE(results[0], nullptr);
    EXPECT_NE(results[0]->GetInstanceId(), failed->GetInstanceId());
    for (size_t i = 0; i < kThreads; ++i) {
        ASSERT_NE(results[i], nullptr);
        results[i]->BlockUntilLoaded();
        EXPECT_TRUE(results[i]->IsLoaded());
        EXPECT_EQ(results[i]->GetInstanceId(), results[0]->GetInstanceId());
    }
    EXPECT_EQ(handler->DecodeCount(id), 2u);
}

TEST_F(AssetDependencySemanticsTest, ClosureCycleDetectionSelfTwoNodeThreeNodeAndConcurrent)
{
    AssetManager manager;
    SetupManager(manager);

    // Self-dependency is rejected by ProductCodec at publication time.
    const Uuid idS = Uuid::Create();
    EXPECT_FALSE(manager.SaveAsset(MakeProduct(manager, idS, 1, {idS}), "test"));

    // 2-node cycle: A <-> B
    const Uuid idA = Uuid::Create();
    const Uuid idB = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idA, 2, {idB}), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idB, 3, {idA}), "test"));
    {
        const auto res = manager.LoadAssetClosure(idA, AssetLoadPolicy::ProductsOnly);
        EXPECT_FALSE(res.Succeeded());
        EXPECT_TRUE(res.hasCycle);
        EXPECT_EQ(res.failures.front().error, AssetLoadError::DependencyCycle);
    }

    // 3-node cycle under concurrent multi-threaded entry from X, Y, Z.
    const Uuid idX = Uuid::Create();
    const Uuid idY = Uuid::Create();
    const Uuid idZ = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idX, 4, {idY}), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idY, 5, {idZ}), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idZ, 6, {idX}), "test"));

    const std::array<Uuid, 3>       roots{idX, idY, idZ};
    std::vector<AssetClosureResult> concurrent(3);
    std::vector<std::thread>        threads;
    for (size_t i = 0; i < 3; ++i) {
        threads.emplace_back([&, i]() { concurrent[i] = manager.LoadAssetClosure(roots[i], AssetLoadPolicy::ProductsOnly); });
    }
    for (auto &t : threads) {
        t.join();
    }
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_FALSE(concurrent[i].Succeeded());
        EXPECT_TRUE(concurrent[i].hasCycle);
        ASSERT_FALSE(concurrent[i].failures.empty());
        EXPECT_EQ(concurrent[i].failures.front().error, AssetLoadError::DependencyCycle);
    }
}

TEST_F(AssetDependencySemanticsTest, ClosureDiamondGraphLoadsSharedLeafOnceForSuccessAndFailure)
{
    for (const bool failLeaf : {false, true}) {
        SCOPED_TRACE(failLeaf ? "leaf-fail" : "leaf-ok");
        AssetManager manager;
        SetupManager(manager);

        const Uuid idA = Uuid::Create();
        const Uuid idB = Uuid::Create();
        const Uuid idC = Uuid::Create();
        const Uuid idD = Uuid::Create();
        ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idD, 40), "test"));
        ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idB, 20, {idD}), "test"));
        ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idC, 30, {idD}), "test"));
        ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idA, 10, {idB, idC}), "test"));

        if (failLeaf) {
            std::lock_guard<std::mutex> lock(handler->mutex);
            handler->failUuids.insert(idD);
        }

        const auto res = manager.LoadAssetClosure(idA, AssetLoadPolicy::ProductsOnly);
        EXPECT_FALSE(res.hasCycle);
        EXPECT_EQ(handler->DecodeCount(idD), 1u);
        ASSERT_NE(res.Find(idA), nullptr);
        ASSERT_NE(res.Find(idB), nullptr);
        ASSERT_NE(res.Find(idC), nullptr);
        ASSERT_NE(res.Find(idD), nullptr);
        if (failLeaf) {
            EXPECT_FALSE(res.Succeeded());
            ASSERT_EQ(res.failures.size(), 1u);
            EXPECT_EQ(res.failures[0].uuid, idD);
            EXPECT_EQ(res.failures[0].error, AssetLoadError::DecodeFailed);
        } else {
            EXPECT_TRUE(res.Succeeded());
            EXPECT_TRUE(res.failures.empty());
        }
    }
}

TEST_F(AssetDependencySemanticsTest, StructuredErrorTaxonomyDistinguishesAllFailureModes)
{
    AssetManager manager;
    SetupManager(manager);
    ControlledCookCatalog catalog;
    manager.SetSourceCatalog(&catalog);
    manager.SetCookRunner(&catalog);

    // 1. InvalidUuid
    AssetLoadError err = AssetLoadError::None;
    EXPECT_EQ(manager.LoadAsset(Uuid{}, AssetLoadPolicy::ProductsOnly, &err), nullptr);
    EXPECT_EQ(err, AssetLoadError::InvalidUuid);

    // 2. MissingProduct
    const Uuid missingId = Uuid::Create();
    EXPECT_EQ(manager.LoadAsset(missingId, AssetLoadPolicy::ProductsOnly, &err), nullptr);
    EXPECT_EQ(err, AssetLoadError::MissingProduct);

    // 3. InactiveGeneratedProduct
    const Uuid inactiveId = Uuid::Create();
    catalog.inactiveGenerated.insert(inactiveId);
    EXPECT_EQ(manager.LoadAsset(inactiveId, AssetLoadPolicy::AllowCook, &err), nullptr);
    EXPECT_EQ(err, AssetLoadError::InactiveGeneratedProduct);

    // 4. CorruptProduct
    const Uuid corruptId = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, corruptId, 9), "test"));
    const FilePath binPath = ProductFilePath(corruptId);
    {
        std::vector<uint8_t> bytes;
        const auto           file = fs->OpenFile(binPath);
        ASSERT_NE(file, nullptr);
        ASSERT_TRUE(file->ReadBin(bytes));
        bytes.back() ^= 0xFFu;
        ASSERT_TRUE(fs->RemoveFile(binPath));
        ASSERT_TRUE(fs->WriteFileExclusive(binPath, bytes));
    }
    EXPECT_EQ(manager.LoadAsset(corruptId, AssetLoadPolicy::ProductsOnly, &err), nullptr);
    EXPECT_EQ(err, AssetLoadError::CorruptProduct);

    // 5. MissingHandler (raw saved product with unregistered type)
    const Uuid unknownTypeId = Uuid::Create();
    AssetProductData raw;
    raw.uuid    = unknownTypeId;
    raw.type    = "UnregisteredAssetType";
    raw.payload = {1, 2, 3, 4};
    ASSERT_TRUE(manager.SaveProductData(std::array<AssetProductData, 1>{raw}, "test"));
    EXPECT_EQ(manager.LoadAsset(unknownTypeId, AssetLoadPolicy::ProductsOnly, &err), nullptr);
    EXPECT_EQ(err, AssetLoadError::MissingHandler);

    // 6. CookFailed (cook runner rejects request synchronously)
    const Uuid cookFailId = Uuid::Create();
    catalog.types[cookFailId] = std::string(AssetTraits<SemanticsPayload>::ASSET_TYPE);
    catalog.rejectRequest     = true;
    const auto cookFailed     = manager.LoadAsset(cookFailId, AssetLoadPolicy::AllowCook, &err);
    ASSERT_NE(cookFailed, nullptr);
    cookFailed->BlockUntilLoaded();
    EXPECT_EQ(cookFailed->GetStatus(), AssetBase::Status::FAILED);
    EXPECT_EQ(cookFailed->GetLoadError(), AssetLoadError::CookFailed);

    // 7. TypeMismatch on cook completion (product written with OtherPayload instead of SemanticsPayload)
    catalog.rejectRequest     = false;
    const Uuid mismatchId     = Uuid::Create();
    catalog.types[mismatchId] = std::string(AssetTraits<SemanticsPayload>::ASSET_TYPE);
    const auto mismatchAsset  = manager.LoadAsset(mismatchId, AssetLoadPolicy::AllowCook);
    ASSERT_NE(mismatchAsset, nullptr);
    ASSERT_FALSE(catalog.jobs.empty());
    const Uuid reqId = catalog.jobs.back().requestId;
    const auto wrong = manager.CreateBuildAsset(mismatchId, Name(std::string(AssetTraits<OtherPayload>::ASSET_TYPE).c_str()));
    ASSERT_TRUE(manager.SaveAsset(wrong, "test"));
    catalog.Finish({mismatchId, "test", AssetBuildRetCode::SUCCESS, {}, reqId});
    mismatchAsset->BlockUntilLoaded();
    EXPECT_EQ(mismatchAsset->GetStatus(), AssetBase::Status::FAILED);
    EXPECT_EQ(mismatchAsset->GetLoadError(), AssetLoadError::TypeMismatch);

    manager.SetCookRunner(nullptr);
    manager.SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetDependencySemanticsTest, OnDemandCookAndConcurrentProductSaveRaceResolvesCleanly)
{
    AssetManager manager;
    SetupManager(manager);
    ControlledCookCatalog catalog;
    const Uuid            id = Uuid::Create();
    catalog.types[id]        = std::string(AssetTraits<SemanticsPayload>::ASSET_TYPE);
    manager.SetSourceCatalog(&catalog);
    manager.SetCookRunner(&catalog);

    // Synchronous cook callback inside Request() must not deadlock per-UUID slot lock.
    catalog.onRequest = [&](const CookJob &job) {
        ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 555), "test"));
        catalog.Finish({job.uuid, job.target, AssetBuildRetCode::SUCCESS, {}, job.requestId});
    };

    const auto loaded = manager.LoadAsset<SemanticsPayload>(id, AssetLoadPolicy::AllowCook);
    ASSERT_NE(loaded, nullptr);
    loaded->BlockUntilLoaded();
    ASSERT_TRUE(loaded->IsLoaded());
    EXPECT_EQ(loaded->Data().value, 555u);

    manager.SetCookRunner(nullptr);
    manager.SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
}

TEST_F(AssetDependencySemanticsTest, HotReloadDependencyChangeAndDeletionPruneStaleReverseDeps)
{
    AssetManager manager;
    SetupManager(manager);

    const Uuid idA = Uuid::Create();
    const Uuid idB = Uuid::Create();
    const Uuid idC = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idB, 1), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idC, 2), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idA, 10, {idB}), "test"));

    const auto a1 = manager.LoadAsset(idA, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(a1, nullptr);
    a1->BlockUntilLoaded();
    ASSERT_TRUE(a1->IsLoaded());

    // Update A so it now depends on C instead of B.
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idA, 11, {idC}), "test"));
    const auto a2 = manager.LoadAsset(idA, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(a2, nullptr);
    a2->BlockUntilLoaded();
    ASSERT_TRUE(a2->IsLoaded());

    // Republishing B must NO LONGER invalidate A.
    uint64_t serial = manager.GetProductChangeSerial();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idB, 100), "test"));
    EXPECT_EQ(manager.FindAsset(idA).get(), a2.get());
    std::vector<Uuid> changed;
    ASSERT_TRUE(manager.ConsumeProductChanges(serial, changed));
    EXPECT_EQ(std::find(changed.begin(), changed.end(), idA), changed.end());
    EXPECT_NE(std::find(changed.begin(), changed.end(), idB), changed.end());

    // Republishing C MUST invalidate A.
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idC, 200), "test"));
    EXPECT_EQ(manager.FindAsset(idA), nullptr);
    ASSERT_TRUE(manager.ConsumeProductChanges(serial, changed));
    EXPECT_NE(std::find(changed.begin(), changed.end(), idA), changed.end());

    // Deleting A prunes its C -> A edge so subsequent updates to C do not emit deleted A.
    manager.RemoveProductsFromWritableBundles(std::array<Uuid, 1>{idA});
    serial = manager.GetProductChangeSerial();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, idC, 300), "test"));
    ASSERT_TRUE(manager.ConsumeProductChanges(serial, changed));
    EXPECT_EQ(std::find(changed.begin(), changed.end(), idA), changed.end());
}

TEST_F(AssetDependencySemanticsTest, HotReloadWhileOldDecodeInFlightPreservesGenerationIsolation)
{
    AssetManager manager;
    SetupManager(manager);

    const Uuid id = Uuid::Create();
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 101), "test"));

    auto gateV1 = std::make_shared<SyncGate>();
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->decodeGates[id] = gateV1;
    }

    const auto v1 = manager.LoadAsset<SemanticsPayload>(id, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(v1, nullptr);
    ASSERT_TRUE(gateV1->WaitUntilEntered());

    // Publish v2 while v1 is still mid-decode.
    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->decodeGates.erase(id);
    }
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, id, 202), "test"));
    const auto v2 = manager.LoadAsset<SemanticsPayload>(id, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(v2, nullptr);
    v2->BlockUntilLoaded();
    ASSERT_TRUE(v2->IsLoaded());
    EXPECT_EQ(v2->Data().value, 202u);

    // Release v1 decode; v1 finishes with its own payload without overwriting v2 in the cache.
    gateV1->Release();
    v1->BlockUntilLoaded();
    ASSERT_TRUE(v1->IsLoaded());
    EXPECT_EQ(v1->Data().value, 101u);
    EXPECT_NE(v1->GetInstanceId(), v2->GetInstanceId());
    EXPECT_EQ(manager.FindAsset(id).get(), v2.get());
}

TEST_F(AssetDependencySemanticsTest, AsyncAssetSlotDefaultsToProductsOnlyChecksTypesAndPreservesErrors)
{
    auto *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    auto *localHandler = new ControlledSemanticsHandler();
    manager->RegisterAssetHandler(AssetTraits<SemanticsPayload>::ASSET_TYPE, localHandler);
    manager->RegisterAssetHandler(AssetTraits<OtherPayload>::ASSET_TYPE, new OtherSemanticsHandler());
    manager->AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    ControlledCookCatalog catalog;
    const Uuid            missingId = Uuid::Create();
    catalog.types[missingId]        = std::string(AssetTraits<SemanticsPayload>::ASSET_TYPE);
    manager->SetSourceCatalog(&catalog);
    manager->SetCookRunner(&catalog);

    // Default ProductsOnly must fail without triggering a cook.
    AsyncAssetSlot<SemanticsPayload> slot;
    EXPECT_EQ(slot.GetLoadPolicy(), AssetLoadPolicy::ProductsOnly);
    std::string error;
    auto        prep = slot.Prepare(missingId, error);
    const auto  deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (prep == ComponentPreparation::Preparing && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        prep = slot.Poll(missingId, error);
    }
    EXPECT_EQ(prep, ComponentPreparation::Failed);
    EXPECT_TRUE(slot.HasFailed());
    EXPECT_EQ(slot.GetLastError(), AssetLoadError::MissingProduct);
    EXPECT_FALSE(slot.GetLastErrorMessage().empty());
    EXPECT_TRUE(catalog.jobs.empty());

    // Type mismatch is explicitly caught and preserved by ConsumeIfReady.
    const Uuid wrongTypeId = Uuid::Create();
    const auto wrongAsset  = manager->CreateBuildAsset(wrongTypeId, Name(std::string(AssetTraits<OtherPayload>::ASSET_TYPE).c_str()));
    ASSERT_TRUE(manager->SaveAsset(wrongAsset, "test"));
    slot.Reset();
    slot.Request(wrongTypeId);
    std::string consumeErr;
    const auto  typeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (slot.HasPending() && std::chrono::steady_clock::now() < typeDeadline) {
        (void)slot.ConsumeIfReady([](const AsyncAssetSlot<SemanticsPayload>::Ptr &) {}, &consumeErr);
        std::this_thread::yield();
    }
    EXPECT_TRUE(slot.HasFailed());
    EXPECT_EQ(slot.GetLastError(), AssetLoadError::TypeMismatch);
    EXPECT_FALSE(consumeErr.empty());

    // Valid product resolves cleanly and invokes onLoaded once.
    const Uuid validId = Uuid::Create();
    ASSERT_TRUE(manager->SaveAsset(MakeProduct(*manager, validId, 909), "test"));
    slot.Reset();
    slot.Request(validId);
    uint32_t observedValue = 0;
    uint32_t invoked       = 0;
    const auto validDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (slot.HasPending() && std::chrono::steady_clock::now() < validDeadline) {
        slot.ConsumeIfReady([&](const AsyncAssetSlot<SemanticsPayload>::Ptr &loaded) {
            ++invoked;
            observedValue = loaded->Data().value;
        });
        std::this_thread::yield();
    }
    EXPECT_FALSE(slot.HasFailed());
    EXPECT_EQ(invoked, 1u);
    EXPECT_EQ(observedValue, 909u);

    manager->SetCookRunner(nullptr);
    manager->SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
    ASSERT_TRUE(manager->ResetRuntimeState());
}

TEST_F(AssetDependencySemanticsTest, StressConcurrentLoadFailRetryReloadAndCancel)
{
    AssetManager manager;
    SetupManager(manager);

    constexpr size_t  kAssets = 7;
    std::vector<Uuid> ids(kAssets);
    for (size_t i = 0; i < kAssets; ++i) {
        ids[i] = Uuid::Create();
    }
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, ids[0], 1, {ids[1], ids[2]}), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, ids[1], 2, {ids[3]}), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, ids[2], 3, {ids[3], ids[4]}), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, ids[3], 4), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, ids[4], 5), "test"));
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, ids[5], 6, {ids[6]}), "test")); // 2-node cycle
    ASSERT_TRUE(manager.SaveAsset(MakeProduct(manager, ids[6], 7, {ids[5]}), "test"));

    constexpr size_t         kThreads = 8;
    constexpr size_t         kIters   = 40;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (size_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            std::mt19937 rng(static_cast<uint32_t>(1000u + t * 37u));
            for (size_t iter = 0; iter < kIters; ++iter) {
                const uint32_t op  = rng() % 5u;
                const Uuid     id  = ids[rng() % kAssets];
                if (op == 0u) {
                    const auto a = manager.LoadAsset(id, AssetLoadPolicy::ProductsOnly);
                    if (a && (rng() % 2u == 0u)) {
                        a->BlockUntilLoaded();
                    }
                } else if (op == 1u) {
                    const auto req = manager.LoadAssetAsync(id, AssetLoadPolicy::ProductsOnly);
                    if (req && (rng() % 2u == 0u)) {
                        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                        while (!req->IsResolved() && std::chrono::steady_clock::now() < deadline) {
                            std::this_thread::yield();
                        }
                    }
                } else if (op == 2u) {
                    const auto res = manager.LoadAssetClosure(id, AssetLoadPolicy::ProductsOnly);
                    if (id == ids[5] || id == ids[6]) {
                        EXPECT_TRUE(res.hasCycle || !res.Succeeded());
                    }
                } else if (op == 3u) {
                    std::lock_guard<std::mutex> lock(handler->mutex);
                    if (handler->failUuids.contains(ids[3])) {
                        handler->failUuids.erase(ids[3]);
                    } else {
                        handler->failUuids.insert(ids[3]);
                    }
                } else {
                    (void)manager.SaveAsset(MakeProduct(manager, ids[4], static_cast<uint32_t>(50 + iter)), "test");
                }
            }
        });
    }
    for (auto &t : threads) {
        t.join();
    }
    AssetExecutor::Get()->WaitForAll();
    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);

    {
        std::lock_guard<std::mutex> lock(handler->mutex);
        handler->failUuids.clear();
    }
    const auto finalClosure = manager.LoadAssetClosure(ids[0], AssetLoadPolicy::ProductsOnly);
    EXPECT_TRUE(finalClosure.Succeeded());
}

TEST_F(AssetDependencySemanticsTest, TypedAssetRefBridgesAssetTraitsAndLoadsThroughManagerAndSlot)
{
    static_assert(HasAssetType<SemanticsPayload>);
    static_assert(AssetRef<SemanticsPayload>::AssetType() == AssetTraits<SemanticsPayload>::ASSET_TYPE);
    static_assert(!std::is_assignable_v<AssetRef<SemanticsPayload> &, const AssetRef<OtherPayload> &>);
    static_assert(std::is_constructible_v<AssetRef<SemanticsPayload>, const TaggedAssetRef<"SemanticsAsset"> &>);

    auto *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    manager->RegisterAssetHandler(AssetTraits<SemanticsPayload>::ASSET_TYPE, new ControlledSemanticsHandler());
    manager->AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    const Uuid                            id = Uuid::Create();
    const AssetRef<SemanticsPayload>      ref(id);
    const TaggedAssetRef<"SemanticsAsset"> tagRef(id);
    EXPECT_EQ(TypeInfo<AssetRef<SemanticsPayload>>::RegisteredId(), TypeInfo<TaggedAssetRef<"SemanticsAsset">>::RegisteredId());

    ASSERT_TRUE(manager->SaveAsset(MakeProduct(*manager, id, 4242), "test"));

    // Typed AssetManager::LoadAsset(AssetRef<T>) and FindAsset(AssetRef<T>)
    const auto loaded = manager->LoadAsset(ref, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loaded, nullptr);
    loaded->BlockUntilLoaded();
    EXPECT_TRUE(loaded->IsLoaded());
    EXPECT_EQ(loaded->Data().value, 4242u);

    const auto cached = manager->FindAsset(ref);
    ASSERT_NE(cached, nullptr);
    EXPECT_EQ(cached.get(), loaded.get());

    // Typed AsyncAssetSlot<T> accepts both AssetRef<T> and matching TaggedAssetRef<"...">
    AsyncAssetSlot<SemanticsPayload> slot;
    std::string                      error;
    EXPECT_EQ(slot.Prepare(tagRef, error), ComponentPreparation::Ready) << error;
    uint32_t observed = 0;
    EXPECT_TRUE(slot.ConsumeIfReady([&](const AsyncAssetSlot<SemanticsPayload>::Ptr &asset) { observed = asset->Data().value; }));
    EXPECT_EQ(observed, 4242u);

    AssetExecutor::Get()->WaitForAll();
    ASSERT_TRUE(manager->ResetRuntimeState());
}

