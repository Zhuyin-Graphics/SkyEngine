//
// Created on 2026/12/26.
//

#include <core/async/ThreadPool.h>
#include <core/memory/Memory.h>
#include <core/memory/MemorySanitizer.h>
#include <core/memory/ScratchArena.h>
#include <network/LoopbackTransport.h>
#include <network/NetworkHost.h>
#include <network/replication/ReplicationHost.h>
#include <network/replication/ReplicationSnapshot.h>
#include <network/replication/SpatialInterest.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace sky;
using namespace sky::net;

namespace {

    std::vector<uint8_t> MakePayload(size_t size, uint8_t tag, uint8_t version, bool compressible = false)
    {
        std::vector<uint8_t> buf(size);
        for (size_t i = 0; i < size; ++i) {
            if (compressible) {
                // Structured periodic pattern compresses cleanly with LZ4 while staying verifiable.
                buf[i] = static_cast<uint8_t>(((i % 8u) == 0u) ? tag : (((i % 8u) == 1u) ? version : ((i / 64u) & 0x0Fu)));
            } else {
                buf[i] = static_cast<uint8_t>((i * 23u + static_cast<size_t>(tag) * 13u + static_cast<size_t>(version) * 7u) & 0xFFu);
            }
        }
        return buf;
    }

    struct MemMockRecord final : public IReplicationRecord {
        ReplicatedEntityId   entity   = 0u;
        ReplicationTypeId    type     = 0u;
        uint32_t             revision = 1u;
        std::vector<uint8_t> state;

        std::atomic<bool>     *observeTags = nullptr;
        std::thread::id        mainThreadId{};
        std::atomic<uint32_t> *encodeTagOk   = nullptr;
        std::atomic<uint32_t> *applyTagOk    = nullptr;
        std::atomic<uint32_t> *wrongTagCount = nullptr;

        ReplicatedEntityId Entity() const override
        {
            return entity;
        }

        ReplicationTypeId Type() const override
        {
            return type;
        }

        uint32_t Revision() const override
        {
            return revision;
        }

        void Encode(std::vector<uint8_t> &out) const override
        {
#if SKY_USE_CUSTOM_MEMORY
            if (observeTags != nullptr && observeTags->load(std::memory_order_acquire)) {
                if (SkyMem_CurrentTag() == static_cast<uint8_t>(MemoryTag::Network)) {
                    if (encodeTagOk != nullptr) {
                        encodeTagOk->fetch_add(1u, std::memory_order_relaxed);
                    }
                } else if (wrongTagCount != nullptr) {
                    wrongTagCount->fetch_add(1u, std::memory_order_relaxed);
                }
            }
#endif
            out = state;
        }

        FieldMask DirtyMask() const override
        {
            return 0u;
        }

        void Apply(std::span<const uint8_t> data) override
        {
#if SKY_USE_CUSTOM_MEMORY
            if (observeTags != nullptr && observeTags->load(std::memory_order_acquire)) {
                if (SkyMem_CurrentTag() == static_cast<uint8_t>(MemoryTag::Network)) {
                    if (applyTagOk != nullptr) {
                        applyTagOk->fetch_add(1u, std::memory_order_relaxed);
                    }
                } else if (wrongTagCount != nullptr) {
                    wrongTagCount->fetch_add(1u, std::memory_order_relaxed);
                }
            }
#endif
            state.assign(data.begin(), data.end());
        }
    };

    struct MemMockSource final : public IReplicationSource {
        std::vector<std::unique_ptr<MemMockRecord>>                  storage;
        std::vector<MemMockRecord *>                                 records;
        std::unordered_map<RecordKey, MemMockRecord *, RecordKeyHash> lookup;

        std::atomic<bool>             observeTags{false};
        std::thread::id               mainThreadId = std::this_thread::get_id();
        mutable std::atomic<uint32_t> gatherTagOk{0u};
        mutable std::atomic<uint32_t> encodeTagOk{0u};
        mutable std::atomic<uint32_t> workerTagOk{0u};
        mutable std::atomic<uint32_t> applyTagOk{0u};
        mutable std::atomic<uint32_t> wrongTagCount{0u};

        void ResetCounters()
        {
            gatherTagOk.store(0u, std::memory_order_relaxed);
            encodeTagOk.store(0u, std::memory_order_relaxed);
            workerTagOk.store(0u, std::memory_order_relaxed);
            applyTagOk.store(0u, std::memory_order_relaxed);
            wrongTagCount.store(0u, std::memory_order_relaxed);
        }

        MemMockRecord *Add(ReplicatedEntityId entity, ReplicationTypeId type, std::vector<uint8_t> state, uint32_t rev = 1u)
        {
            auto record           = std::make_unique<MemMockRecord>();
            record->entity        = entity;
            record->type          = type;
            record->revision      = rev;
            record->state         = std::move(state);
            record->observeTags   = &observeTags;
            record->mainThreadId  = mainThreadId;
            record->encodeTagOk   = &encodeTagOk;
            record->applyTagOk    = &applyTagOk;
            record->wrongTagCount = &wrongTagCount;

            auto *ptr = record.get();
            records.push_back(ptr);
            lookup[RecordKey{entity, type}] = ptr;
            storage.push_back(std::move(record));
            return ptr;
        }

        void Remove(ReplicatedEntityId entity, ReplicationTypeId type)
        {
            lookup.erase(RecordKey{entity, type});
            for (auto it = records.begin(); it != records.end(); ++it) {
                if ((*it)->entity == entity && (*it)->type == type) {
                    records.erase(it);
                    break;
                }
            }
        }

        void ClearAll()
        {
            records.clear();
            lookup.clear();
            storage.clear();
        }

        MemMockRecord *FindUnchecked(ReplicatedEntityId entity, ReplicationTypeId type) const
        {
            const auto it = lookup.find(RecordKey{entity, type});
            return it != lookup.end() ? it->second : nullptr;
        }

        void RecordTagCheck(bool fromQueryHook) const
        {
#if SKY_USE_CUSTOM_MEMORY
            if (!observeTags.load(std::memory_order_acquire)) {
                return;
            }
            const bool isNetwork = (SkyMem_CurrentTag() == static_cast<uint8_t>(MemoryTag::Network));
            if (isNetwork) {
                if (fromQueryHook && std::this_thread::get_id() != mainThreadId) {
                    workerTagOk.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    gatherTagOk.fetch_add(1u, std::memory_order_relaxed);
                }
            } else {
                wrongTagCount.fetch_add(1u, std::memory_order_relaxed);
            }
#else
            static_cast<void>(fromQueryHook);
#endif
        }

        void ForEachRecord(const std::function<void(IReplicationRecord &)> &fn) override
        {
            RecordTagCheck(false);
            for (auto *record : records) {
                fn(*record);
            }
        }

        bool IsRelevantFor(const IReplicationRecord &record, ConnectionId connection) const override
        {
            static_cast<void>(record);
            static_cast<void>(connection);
            RecordTagCheck(true);
            return true;
        }

        float PriorityFor(const IReplicationRecord &record, ConnectionId connection) const override
        {
            static_cast<void>(record);
            static_cast<void>(connection);
            RecordTagCheck(true);
            return 1.0f;
        }

        IReplicationRecord *CreateReplica(ReplicatedEntityId entity, ReplicationTypeId type) override
        {
            RecordTagCheck(false);
            return Add(entity, type, {});
        }

        bool DestroyReplica(ReplicatedEntityId entity, ReplicationTypeId type) override
        {
            Remove(entity, type);
            return true;
        }

        IReplicationRecord *FindReplica(ReplicatedEntityId entity, ReplicationTypeId type) override
        {
            RecordTagCheck(true);
            return FindUnchecked(entity, type);
        }
    };

    struct TestClientPeer {
        std::unique_ptr<LoopbackTransport> backend;
        std::unique_ptr<NetworkHost>       host;
        std::unique_ptr<MemMockSource>     source;
        std::unique_ptr<ReplicationHost>   repl;
    };

    struct LoopbackCluster {
        LoopbackHub                        hub;
        std::unique_ptr<LoopbackTransport> serverBackend;
        std::unique_ptr<NetworkHost>       serverHost;
        MemMockSource                      serverSource;
        std::unique_ptr<ReplicationHost>   serverRepl;
        std::vector<TestClientPeer>        clients;

        bool Init(const char *address, size_t clientCount, const ReplicationConfig &replCfg, sky::ThreadPool *pool, uint32_t parallelThreshold)
        {
            serverBackend = std::make_unique<LoopbackTransport>(hub);
            if (!serverBackend->Init()) {
                return false;
            }

            NetworkHostConfig srvCfg;
            srvCfg.role = NetworkRole::Server;
            serverHost  = std::make_unique<NetworkHost>(srvCfg);
            serverHost->SetServer(true);
            if (!serverHost->AttachTransport(NetworkRole::Server, serverBackend.get())) {
                return false;
            }
            if (!serverHost->Start()) {
                return false;
            }
            if (!serverHost->Listen(NetworkAddress::Parse(address), static_cast<uint32_t>(clientCount + 8u))) {
                return false;
            }

            serverRepl = std::make_unique<ReplicationHost>(*serverHost, serverSource, replCfg);
            serverRepl->SetServer(true);
            if (pool != nullptr) {
                serverRepl->SetWorkerPool(pool, parallelThreshold);
            }

            clients.reserve(clientCount);
            for (size_t i = 0; i < clientCount; ++i) {
                TestClientPeer peer;
                peer.backend = std::make_unique<LoopbackTransport>(hub);
                if (!peer.backend->Init()) {
                    return false;
                }
                NetworkHostConfig cliCfg;
                cliCfg.role = NetworkRole::Client;
                peer.host   = std::make_unique<NetworkHost>(cliCfg);
                if (!peer.host->AttachTransport(NetworkRole::Client, peer.backend.get())) {
                    return false;
                }
                if (!peer.host->Start()) {
                    return false;
                }
                peer.source = std::make_unique<MemMockSource>();
                peer.repl   = std::make_unique<ReplicationHost>(*peer.host, *peer.source, replCfg);
                peer.repl->SetServer(false);
                if (!IsValid(peer.host->Connect(NetworkAddress::Parse(address)))) {
                    return false;
                }
                clients.push_back(std::move(peer));
            }

            for (int i = 0; i < 8; ++i) {
                serverHost->Update();
                for (auto &c : clients) {
                    c.host->Update();
                }
            }
            return serverRepl->ConnectionCount() == clientCount;
        }

        void PumpTick(double dt = 1.0 / 30.0)
        {
            serverHost->Update();
            serverRepl->Update(dt);
            for (auto &c : clients) {
                c.host->Update();
                c.repl->Update(dt);
            }
            serverHost->Update();
        }
    };

    void RunEncodeCacheEvictionScenario(bool parallel, const char *listenAddr)
    {
        ReplicationConfig cfg;
        cfg.tickRateHz             = 30u;
        cfg.maxEntitiesPerSnapshot = 512u;
        cfg.bandwidthBudgetBytes   = 65536u;
        cfg.maxMessageBytes        = 1024u;

        std::unique_ptr<ThreadPool> pool;
        if (parallel) {
            pool = std::make_unique<ThreadPool>(4u);
        }

        LoopbackCluster cluster;
        ASSERT_TRUE(cluster.Init(listenAddr, parallel ? 8u : 2u, cfg, pool.get(), 4u));

        // Populate 200 revisioned entities so encodeCache fills to 200 entries.
        for (ReplicatedEntityId e = 1u; e <= 200u; ++e) {
            cluster.serverSource.Add(e, 100u, MakePayload(32u, static_cast<uint8_t>(e & 0xFFu), 1u), 1u);
        }
        for (int t = 0; t < 4; ++t) {
            cluster.PumpTick();
        }
        for (const auto &c : cluster.clients) {
            ASSERT_EQ(c.source->records.size(), 200u);
        }

        // Remove 185 entities (leaving 15) so encodeCache.Size() (200) > records.size() * 2 + 64 (94),
        // triggering liveKeys scratch hash map eviction on the next Update().
        for (ReplicatedEntityId e = 16u; e <= 200u; ++e) {
            cluster.serverSource.Remove(e, 100u);
        }
        for (ReplicatedEntityId e = 1u; e <= 15u; ++e) {
            auto *rec = cluster.serverSource.FindUnchecked(e, 100u);
            ASSERT_NE(rec, nullptr);
            rec->state    = MakePayload(32u, static_cast<uint8_t>(e), 2u);
            rec->revision = 2u;
        }
        for (ReplicatedEntityId e = 1001u; e <= 1010u; ++e) {
            cluster.serverSource.Add(e, 100u, MakePayload(32u, static_cast<uint8_t>(e & 0xFFu), 1u), 1u);
        }

        const auto &ctx = ThreadMemoryContext::Current();
        for (int t = 0; t < 4; ++t) {
            cluster.PumpTick();
            EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
            EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
        }

        // Verify surviving entities received updated data intact and new entities replicated cleanly.
        for (const auto &c : cluster.clients) {
            for (ReplicatedEntityId e = 1u; e <= 15u; ++e) {
                const auto *rep = c.source->FindUnchecked(e, 100u);
                ASSERT_NE(rep, nullptr) << "missing survivor e=" << e;
                EXPECT_EQ(rep->state, MakePayload(32u, static_cast<uint8_t>(e), 2u));
            }
            for (ReplicatedEntityId e = 1001u; e <= 1010u; ++e) {
                const auto *rep = c.source->FindUnchecked(e, 100u);
                ASSERT_NE(rep, nullptr) << "missing new e=" << e;
                EXPECT_EQ(rep->state, MakePayload(32u, static_cast<uint8_t>(e & 0xFFu), 1u));
            }
        }

        // Repeat multiple transient entity add/evict waves to stress scratch map reuse.
        for (uint32_t wave = 1u; wave <= 4u; ++wave) {
            const ReplicatedEntityId baseId = 2000u + static_cast<ReplicatedEntityId>(wave) * 200u;
            for (ReplicatedEntityId i = 0u; i < 160u; ++i) {
                cluster.serverSource.Add(baseId + i, 100u, MakePayload(24u, static_cast<uint8_t>(i), static_cast<uint8_t>(wave)), 1u);
            }
            cluster.PumpTick();
            for (ReplicatedEntityId i = 0u; i < 160u; ++i) {
                cluster.serverSource.Remove(baseId + i, 100u);
            }
            for (ReplicatedEntityId e = 1u; e <= 15u; ++e) {
                auto *rec = cluster.serverSource.FindUnchecked(e, 100u);
                ASSERT_NE(rec, nullptr);
                rec->revision = 2u + wave;
                rec->state    = MakePayload(32u, static_cast<uint8_t>(e), static_cast<uint8_t>(2u + wave));
            }
            for (int t = 0; t < 3; ++t) {
                cluster.PumpTick();
                EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
                EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
            }
        }

        for (const auto &c : cluster.clients) {
            for (ReplicatedEntityId e = 1u; e <= 15u; ++e) {
                const auto *rep = c.source->FindUnchecked(e, 100u);
                ASSERT_NE(rep, nullptr);
                EXPECT_EQ(rep->state, MakePayload(32u, static_cast<uint8_t>(e), 6u));
            }
        }
    }

    void RunSpatialAoIScenario(bool parallel, const char *listenAddr)
    {
        ReplicationConfig cfg;
        cfg.tickRateHz             = 30u;
        cfg.maxEntitiesPerSnapshot = 256u;
        cfg.bandwidthBudgetBytes   = 32768u;

        std::unique_ptr<ThreadPool> pool;
        if (parallel) {
            pool = std::make_unique<ThreadPool>(4u);
        }

        LoopbackCluster cluster;
        ASSERT_TRUE(cluster.Init(listenAddr, parallel ? 8u : 2u, cfg, pool.get(), 4u));

        UniformGridInterestIndex spatial(20.0f);
        cluster.serverRepl->SetSpatialIndex(&spatial);

        for (ReplicatedEntityId e = 1u; e <= 24u; ++e) {
            cluster.serverSource.Add(e, 100u, MakePayload(48u, static_cast<uint8_t>(e), 1u), 1u);
            spatial.Upsert(e, SpatialPosition{static_cast<float>(e) * 0.5f, 0.0f, 0.0f});
        }
        for (const ConnectionId cid : cluster.serverRepl->GetConnections()) {
            cluster.serverRepl->SetViewerInterest(cid, ViewerInterest{SpatialPosition{0.0f, 0.0f, 0.0f}, 30.0f, 40.0f});
        }

        const auto &ctx = ThreadMemoryContext::Current();
        for (int t = 0; t < 5; ++t) {
            cluster.PumpTick();
            EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
            EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
        }

        for (const auto &c : cluster.clients) {
            ASSERT_EQ(c.source->records.size(), 24u);
        }

        // Move entities 1..12 outside exitRadius -> triggers exitedRecords scratch collection + despawn delivery.
        for (ReplicatedEntityId e = 1u; e <= 12u; ++e) {
            spatial.Upsert(e, SpatialPosition{600.0f + static_cast<float>(e), 0.0f, 0.0f});
        }
        for (ReplicatedEntityId e = 13u; e <= 24u; ++e) {
            auto *rec     = cluster.serverSource.FindUnchecked(e, 100u);
            rec->revision = 2u;
            rec->state    = MakePayload(48u, static_cast<uint8_t>(e), 2u);
        }

        for (int t = 0; t < 5; ++t) {
            cluster.PumpTick();
            EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
            EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
        }

        for (const auto &c : cluster.clients) {
            for (ReplicatedEntityId e = 1u; e <= 12u; ++e) {
                EXPECT_EQ(c.source->FindUnchecked(e, 100u), nullptr) << "entity should have despawned e=" << e;
            }
            for (ReplicatedEntityId e = 13u; e <= 24u; ++e) {
                const auto *rep = c.source->FindUnchecked(e, 100u);
                ASSERT_NE(rep, nullptr);
                EXPECT_EQ(rep->state, MakePayload(48u, static_cast<uint8_t>(e), 2u));
            }
        }

        // Move entities 1..6 back inside enterRadius -> clients re-receive full state.
        for (ReplicatedEntityId e = 1u; e <= 6u; ++e) {
            spatial.Upsert(e, SpatialPosition{4.0f, 0.0f, 0.0f});
        }
        for (int t = 0; t < 5; ++t) {
            cluster.PumpTick();
        }
        for (const auto &c : cluster.clients) {
            for (ReplicatedEntityId e = 1u; e <= 6u; ++e) {
                const auto *rep = c.source->FindUnchecked(e, 100u);
                ASSERT_NE(rep, nullptr) << "entity should have re-entered e=" << e;
                EXPECT_EQ(rep->state, MakePayload(48u, static_cast<uint8_t>(e), 1u));
            }
        }

        if (pool != nullptr) {
            pool->WaitIdle();
            std::atomic<uint32_t> nonZeroWorkerScratch{0u};
            pool->Parallel(4u, [&](uint32_t, uint32_t, ThreadContext &) {
                const auto &wctx = ThreadMemoryContext::Current();
                if (wctx.scratchBanks[0].GetUsedBytes() != 0u || wctx.scratchBanks[1].GetUsedBytes() != 0u) {
                    nonZeroWorkerScratch.fetch_add(1u, std::memory_order_relaxed);
                }
            }).wait();
            EXPECT_EQ(nonZeroWorkerScratch.load(), 0u);
        }
    }

} // namespace

TEST(ReplicationMemoryTest, EncodeCacheEvictionPreservesLiveRecordsSerialAndParallel)
{
    RunEncodeCacheEvictionScenario(false, "127.0.0.1:42610");
    RunEncodeCacheEvictionScenario(true, "127.0.0.1:42611");
}

TEST(ReplicationMemoryTest, SpatialAoIExitAndReentrySerialAndParallel)
{
    RunSpatialAoIScenario(false, "127.0.0.1:42620");
    RunSpatialAoIScenario(true, "127.0.0.1:42621");
}

TEST(ReplicationMemoryTest, Lz4CompressedSnapshotRoundTripMalformedRejectionAndScratchUnwind)
{
    MemMockSource serverSource;
    for (ReplicatedEntityId e = 1u; e <= 16u; ++e) {
        serverSource.Add(e, 100u, MakePayload(256u, static_cast<uint8_t>(e), 1u, true), 1u);
    }

    ReplicationConfig cfg;
    cfg.enableCompression         = true;
    cfg.compressionThresholdBytes = 64u;
    cfg.bandwidthBudgetBytes      = 65536u;
    cfg.maxMessageBytes           = 16384u;

    SnapshotCodec::ConnectionState codecState;
    std::vector<uint8_t>           snapshot;
    SnapshotCodec::BuildState(serverSource, codecState, cfg, 1u, snapshot);
    ASSERT_FALSE(snapshot.empty());

    const auto &ctx = ThreadMemoryContext::Current();
    EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
    EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);

    MemMockSource    clientSource;
    SnapshotSequence seqOut = 0u;
    ASSERT_EQ(SnapshotCodec::ApplyStateEx(clientSource, snapshot, seqOut), ApplyStateResult::Ok);
    EXPECT_EQ(seqOut, 1u);
    EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
    EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);

    ASSERT_EQ(clientSource.records.size(), 16u);
    for (ReplicatedEntityId e = 1u; e <= 16u; ++e) {
        const auto *rep = clientSource.FindUnchecked(e, 100u);
        ASSERT_NE(rep, nullptr);
        EXPECT_EQ(rep->state, MakePayload(256u, static_cast<uint8_t>(e), 1u, true));
    }

    // Truncated compressed snapshot must fail with Malformed and still unwind scratch cleanly.
    if (snapshot.size() > 8u) {
        std::vector<uint8_t> truncated(snapshot.begin(), snapshot.begin() + static_cast<ptrdiff_t>(snapshot.size() / 2u));
        MemMockSource        badClient;
        SnapshotSequence     badSeq = 0u;
        EXPECT_EQ(SnapshotCodec::ApplyStateEx(badClient, truncated, badSeq), ApplyStateResult::Malformed);
        EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
        EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
    }

    // Steady-state compressed BuildState + ApplyStateEx loop (warmup + 100 iterations).
    for (uint32_t round = 2u; round <= 11u; ++round) {
        for (auto *rec : serverSource.records) {
            rec->revision = round;
            rec->state    = MakePayload(256u, static_cast<uint8_t>(rec->entity), static_cast<uint8_t>(round & 0xFFu), true);
        }
        snapshot.clear();
        SnapshotCodec::BuildState(serverSource, codecState, cfg, round, snapshot);
        ASSERT_FALSE(snapshot.empty());
        ASSERT_EQ(SnapshotCodec::ApplyStateEx(clientSource, snapshot, seqOut), ApplyStateResult::Ok);
        SnapshotCodec::Acknowledge(codecState, round);
    }

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalBefore = MemoryManager::GetGlobalStats(true);
#endif

    for (uint32_t round = 12u; round < 112u; ++round) {
        for (auto *rec : serverSource.records) {
            rec->revision = round;
            rec->state    = MakePayload(256u, static_cast<uint8_t>(rec->entity), static_cast<uint8_t>(round & 0xFFu), true);
        }
        snapshot.clear();
        SnapshotCodec::BuildState(serverSource, codecState, cfg, round, snapshot);
        ASSERT_FALSE(snapshot.empty());
        ASSERT_EQ(SnapshotCodec::ApplyStateEx(clientSource, snapshot, seqOut), ApplyStateResult::Ok);
        EXPECT_EQ(seqOut, round);
        SnapshotCodec::Acknowledge(codecState, round);
        EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
        EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
    }

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalAfter = MemoryManager::GetGlobalStats(true);
    EXPECT_LE(globalAfter.chunkPoolInUseBytes, globalBefore.chunkPoolInUseBytes + 256u * 1024u);
    EXPECT_LE(globalAfter.largeLiveBytes, globalBefore.largeLiveBytes + 256u * 1024u);
#endif

    // End-to-end compressed snapshot delivery through ReplicationHost over LoopbackTransport.
    ReplicationConfig wireCfg = cfg;
    wireCfg.maxMessageBytes   = 1024u;
    LoopbackCluster cluster;
    ASSERT_TRUE(cluster.Init("127.0.0.1:42625", 2u, wireCfg, nullptr, 8u));
    for (ReplicatedEntityId e = 1u; e <= 8u; ++e) {
        cluster.serverSource.Add(e, 100u, MakePayload(256u, static_cast<uint8_t>(e), 7u, true), 1u);
    }
    for (int t = 0; t < 4; ++t) {
        cluster.PumpTick();
    }
    for (const auto &c : cluster.clients) {
        ASSERT_EQ(c.source->records.size(), 8u);
        for (ReplicatedEntityId e = 1u; e <= 8u; ++e) {
            const auto *rep = c.source->FindUnchecked(e, 100u);
            ASSERT_NE(rep, nullptr);
            EXPECT_EQ(rep->state, MakePayload(256u, static_cast<uint8_t>(e), 7u, true));
        }
    }
}

TEST(ReplicationMemoryTest, SteadyStateParallelTicksUnwindScratchAndBoundChunks)
{
    ReplicationConfig cfg;
    cfg.tickRateHz                = 30u;
    cfg.enableCompression         = true;
    cfg.compressionThresholdBytes = 64u;
    cfg.bandwidthBudgetBytes      = 32768u;
    cfg.pendingSnapshotWindow     = 32u;

    ThreadPool      pool(4u);
    LoopbackCluster cluster;
    ASSERT_TRUE(cluster.Init("127.0.0.1:42630", 8u, cfg, &pool, 4u));

    UniformGridInterestIndex spatial(25.0f);
    cluster.serverRepl->SetSpatialIndex(&spatial);

    for (ReplicatedEntityId e = 1u; e <= 32u; ++e) {
        cluster.serverSource.Add(e, 100u, MakePayload(128u, static_cast<uint8_t>(e), 1u, true), 1u);
        spatial.Upsert(e, SpatialPosition{static_cast<float>(e), 0.0f, 0.0f});
    }
    for (const ConnectionId cid : cluster.serverRepl->GetConnections()) {
        cluster.serverRepl->SetViewerInterest(cid, ViewerInterest{SpatialPosition{16.0f, 0.0f, 0.0f}, 60.0f, 80.0f});
    }

    auto mutateTick = [&](uint32_t tickIndex) {
        for (uint32_t i = 0; i < 8u; ++i) {
            const ReplicatedEntityId e   = 1u + ((tickIndex * 8u + i) % 32u);
            auto                    *rec = cluster.serverSource.FindUnchecked(e, 100u);
            rec->revision                = tickIndex + 2u;
            rec->state                   = MakePayload(128u, static_cast<uint8_t>(e), static_cast<uint8_t>(tickIndex & 0xFFu), true);
        }
        if ((tickIndex % 20u) == 0u) {
            const float x = ((tickIndex / 20u) % 2u == 0u) ? 500.0f : 10.0f;
            spatial.Upsert(1u, SpatialPosition{x, 0.0f, 0.0f});
            spatial.Upsert(2u, SpatialPosition{x, 0.0f, 0.0f});
        }
    };

    // Warmup 20 ticks before measuring steady-state chunk usage.
    for (uint32_t tick = 0; tick < 20u; ++tick) {
        mutateTick(tick);
        cluster.PumpTick();
    }

    const auto &ctx = ThreadMemoryContext::Current();
    EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
    EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalBefore = MemoryManager::GetGlobalStats(true);
#endif

    for (uint32_t tick = 20u; tick < 120u; ++tick) {
        mutateTick(tick);
        cluster.PumpTick();
        EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
        EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
    }

    pool.WaitIdle();
    std::atomic<uint32_t> nonZeroWorkerScratch{0u};
    pool.Parallel(4u, [&](uint32_t, uint32_t, ThreadContext &) {
        const auto &wctx = ThreadMemoryContext::Current();
        if (wctx.scratchBanks[0].GetUsedBytes() != 0u || wctx.scratchBanks[1].GetUsedBytes() != 0u) {
            nonZeroWorkerScratch.fetch_add(1u, std::memory_order_relaxed);
        }
    }).wait();
    EXPECT_EQ(nonZeroWorkerScratch.load(), 0u);

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalAfter = MemoryManager::GetGlobalStats(true);
    EXPECT_LE(globalAfter.chunkPoolInUseBytes, globalBefore.chunkPoolInUseBytes + 256u * 1024u);
    EXPECT_LE(globalAfter.largeLiveBytes, globalBefore.largeLiveBytes + 256u * 1024u);
#endif
}

TEST(ReplicationMemoryTest, NetworkTagAttributionAcrossUpdateBroadcastSpawnAndTryApplySnapshot)
{
    ReplicationConfig cfg;
    cfg.tickRateHz                = 30u;
    cfg.bandwidthBudgetBytes      = 65536u;
    cfg.maxMessageBytes           = 1024u;
    cfg.enableCompression         = true;
    cfg.compressionThresholdBytes = 64u;

    ThreadPool      pool(4u);
    LoopbackCluster cluster;
    ASSERT_TRUE(cluster.Init("127.0.0.1:42640", 8u, cfg, &pool, 4u));

    for (ReplicatedEntityId e = 1u; e <= 16u; ++e) {
        cluster.serverSource.Add(e, 100u, MakePayload(256u, static_cast<uint8_t>(e), 1u, true), 1u);
    }

    // 1) Observe SKY_MEM_TAG_SCOPE(MemoryTag::Network) during parallel Update() and client TryApplySnapshot().
    cluster.serverSource.ResetCounters();
    cluster.serverSource.observeTags.store(true, std::memory_order_release);
    for (auto &c : cluster.clients) {
        c.source->ResetCounters();
        c.source->observeTags.store(true, std::memory_order_release);
    }

    for (int t = 0; t < 4; ++t) {
        cluster.PumpTick();
    }

    cluster.serverSource.observeTags.store(false, std::memory_order_release);
    for (auto &c : cluster.clients) {
        c.source->observeTags.store(false, std::memory_order_release);
    }

#if SKY_USE_CUSTOM_MEMORY
    EXPECT_GT(cluster.serverSource.gatherTagOk.load(std::memory_order_relaxed), 0u);
    EXPECT_GT(cluster.serverSource.encodeTagOk.load(std::memory_order_relaxed), 0u);
    EXPECT_GT(cluster.serverSource.workerTagOk.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(cluster.serverSource.wrongTagCount.load(std::memory_order_relaxed), 0u);

    uint32_t totalClientApplyOk = 0u;
    uint32_t totalClientWrong   = 0u;
    for (const auto &c : cluster.clients) {
        totalClientApplyOk += c.source->applyTagOk.load(std::memory_order_relaxed);
        totalClientWrong += c.source->wrongTagCount.load(std::memory_order_relaxed);
    }
    EXPECT_GT(totalClientApplyOk, 0u);
    EXPECT_EQ(totalClientWrong, 0u);
#endif

    // 2) Observe SKY_MEM_TAG_SCOPE(MemoryTag::Network) during BroadcastSpawn().
    cluster.serverSource.Add(999u, 100u, MakePayload(256u, 0x99u, 1u, true), 1u);
    cluster.serverSource.ResetCounters();
    cluster.serverSource.observeTags.store(true, std::memory_order_release);
    cluster.serverRepl->BroadcastSpawn(999u, 100u);
    cluster.serverSource.observeTags.store(false, std::memory_order_release);

#if SKY_USE_CUSTOM_MEMORY
    EXPECT_GT(cluster.serverSource.encodeTagOk.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(cluster.serverSource.wrongTagCount.load(std::memory_order_relaxed), 0u);
#endif

    for (int t = 0; t < 3; ++t) {
        cluster.PumpTick();
    }
    for (const auto &c : cluster.clients) {
        ASSERT_NE(c.source->FindUnchecked(999u, 100u), nullptr);
    }

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING && defined(SKY_OVERRIDE_GLOBAL_NEW) && SKY_OVERRIDE_GLOBAL_NEW && !SKY_HAS_ASAN
    // 3) Verify MemoryManager::GetTagStats(MemoryTag::Network) credits live bytes across replication paths.
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats netBefore{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Network, netBefore));

    {
        ReplicationConfig bigCfg;
        bigCfg.tickRateHz             = 30u;
        bigCfg.maxEntitiesPerSnapshot = 256u;
        bigCfg.bandwidthBudgetBytes   = 256u * 1024u;
        bigCfg.maxMessageBytes        = 1024u;
        bigCfg.enableCompression      = false;

        LoopbackCluster bigCluster;
        ASSERT_TRUE(bigCluster.Init("127.0.0.1:42645", 2u, bigCfg, nullptr, 8u));
        for (ReplicatedEntityId e = 1u; e <= 128u; ++e) {
            bigCluster.serverSource.Add(e, 100u, MakePayload(512u, static_cast<uint8_t>(e & 0xFFu), 1u, false), 1u);
        }
        for (int t = 0; t < 6; ++t) {
            bigCluster.PumpTick();
        }
        bigCluster.serverRepl->BroadcastSpawn(1u, 100u);
        bigCluster.PumpTick();

        MemoryManager::TickFrame();
        SkyMemBucketStats netDuring{};
        ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Network, netDuring));
        EXPECT_GT(netDuring.allocCount, netBefore.allocCount);
        EXPECT_GT(netDuring.liveBytes, netBefore.liveBytes);

        bigCluster.serverRepl->ResetState();
        for (auto &c : bigCluster.clients) {
            c.repl->ResetState();
            c.source->ClearAll();
        }
        bigCluster.serverSource.ClearAll();

        ThreadMemoryContext::FlushCurrentThread();
        MemoryManager::TickFrame();
        SkyMemBucketStats netAfterReset{};
        ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Network, netAfterReset));
        EXPECT_LT(netAfterReset.liveBytes, netDuring.liveBytes);
    }
#endif
}
