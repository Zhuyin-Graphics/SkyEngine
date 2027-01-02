//
// Blind TDD tests for ShaderCacheService::InvalidateProductIndex, same-tick index.bin
// publication visibility, and domain-aware standalone CompileShaderTechnique resolution.
//

#include "ShaderArtifactTest.h"

#include <aurora/shader/GlobalVariantLayout.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCacheStore.h>
#include <aurora/shader/ShaderCacheWriter.h>
#include <aurora/shader/ShaderCompanion.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderResolver.h>
#include <aurora/shader/ShaderTechnique.h>
#include <aurora/shader/ShaderUsage.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

namespace {

    struct ScopedShaderCacheReset {
        bool previousMemoryOnly = false;

        ScopedShaderCacheReset() : previousMemoryOnly(ShaderCacheService::Get().IsMemoryOnlyCacheEnabled())
        {
            ShaderCacheService::Get().ResetForTesting();
        }

        ~ScopedShaderCacheReset()
        {
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(previousMemoryOnly);
        }
    };

    ShaderCacheKey MakeTargetKey(const std::string &path,
                                 const std::string &entry,
                                 ShaderTarget       target,
                                 ShaderPlatform     platform,
                                 uint64_t           producerConfig)
    {
        ShaderCacheKey key          = TestCacheKey({}, path, target, platform);
        key.sourceEntry             = entry;
        key.entryHash               = HashEntryName(entry);
        key.producer.configuration  = producerConfig;
        key.toolchainFp             = ShaderProducerFingerprint(key.producer);
        return key;
    }

    std::optional<ShaderVariantValue> FindVariantValue(const std::vector<ShaderVariantValue> &values, std::string_view name)
    {
        for (const auto &v : values) {
            if (v.name == name) {
                return v;
            }
        }
        return std::nullopt;
    }

    const char *kDomainSplitCompanion = R"({
        "entries": ["VSMain", "FSMain", "CSMain"],
        "sources": [
            {"name": "water", "width": 2},
            {"name": "vertex", "width": 1}
        ],
        "variants": [
            {"key": "AURORA_TILE_LOCAL_READ", "source": "water", "domain": "pipeline", "width": 1, "type": "bool", "default": false},
            {"key": "WATER_DEBUG_VIEW", "source": "water", "width": 1, "type": "bool", "default": false},
            {"key": "SKINNED", "source": "vertex", "width": 1, "type": "bool", "default": false}
        ],
        "vertex": [
            {"name": "SKINNED", "semantics": ["JOINTS", "WEIGHTS"]}
        ]
    })";

    const char *kPipelineVariantsJson = R"({
        "reservedBits": 16,
        "variants": [
            {"key": "AURORA_TILE_LOCAL_READ", "type": "bool", "default": false},
            {"key": "AURORA_TILE_DEPTH_LOCAL_READ", "type": "bool", "default": false}
        ]
    })";

    const char *kWaterLikeCompanion = R"({
        "entries": ["VSMain", "FSMain"],
        "sources": [
            {"name": "water", "width": 2}
        ],
        "variants": [
            {"key": "AURORA_TILE_LOCAL_READ", "source": "water", "domain": "pipeline", "width": 1, "type": "bool", "default": false},
            {"key": "WATER_DEBUG_VIEW", "source": "water", "width": 1, "type": "bool", "default": false}
        ]
    })";

} // namespace

TEST(ShaderCacheAndTechniqueBlindTest, InvalidateProductIndexEvictsOnlyMatchingRootAndTargetAndAccountingStaysValid)
{
    ScopedShaderCacheReset cacheScope;
    ShaderCacheDirectory   rootA("inv-root-a");
    ShaderCacheDirectory   rootB("inv-root-b");

    const uint32_t spirvTarget = static_cast<uint32_t>(ShaderTarget::SPIRV);
    const uint32_t mslTarget   = static_cast<uint32_t>(ShaderTarget::MSL);
    const uint32_t dxilTarget  = static_cast<uint32_t>(ShaderTarget::DXIL);

    const auto keyASpirv = MakeTargetKey("a.slang", "mainFS", ShaderTarget::SPIRV, ShaderPlatform::WINDOWS, 1u);
    const auto keyAMsl   = MakeTargetKey("a.slang", "mainFS", ShaderTarget::MSL, ShaderPlatform::MACOS, 2u);
    const auto keyADxil1 = MakeTargetKey("a.slang", "mainFS", ShaderTarget::DXIL, ShaderPlatform::WINDOWS, 3u);
    const auto keyADxil2 = MakeTargetKey("b.slang", "mainFS", ShaderTarget::DXIL, ShaderPlatform::WINDOWS, 4u);
    const auto keyBDxil  = MakeTargetKey("a.slang", "mainFS", ShaderTarget::DXIL, ShaderPlatform::WINDOWS, 5u);

    const auto artASpirv = TestArtifact(keyASpirv);
    const auto artAMsl   = TestArtifact(keyAMsl);
    const auto artADxil1 = TestArtifact(keyADxil1);
    const auto artADxil2 = TestArtifact(keyADxil2);
    const auto artBDxil  = TestArtifact(keyBDxil);

    std::string error;
    ASSERT_TRUE(UpsertLocalArtifact(*rootA.fs, ShaderTargetDirName(spirvTarget), keyASpirv.sourcePath, {}, keyASpirv.schemaFp, keyASpirv, artASpirv,
                                    {}, &error))
        << error;
    ASSERT_TRUE(UpsertLocalArtifact(*rootA.fs, ShaderTargetDirName(mslTarget), keyAMsl.sourcePath, {}, keyAMsl.schemaFp, keyAMsl, artAMsl, {},
                                    &error))
        << error;
    ASSERT_TRUE(UpsertLocalArtifact(*rootA.fs, ShaderTargetDirName(dxilTarget), keyADxil1.sourcePath, {}, keyADxil1.schemaFp, keyADxil1, artADxil1,
                                    {}, &error))
        << error;
    ASSERT_TRUE(UpsertLocalArtifact(*rootA.fs, ShaderTargetDirName(dxilTarget), keyADxil2.sourcePath, {}, keyADxil2.schemaFp, keyADxil2, artADxil2,
                                    {}, &error))
        << error;
    ASSERT_TRUE(UpsertLocalArtifact(*rootB.fs, ShaderTargetDirName(dxilTarget), keyBDxil.sourcePath, {}, keyBDxil.schemaFp, keyBDxil, artBDxil, {},
                                    &error))
        << error;

    auto &service = ShaderCacheService::Get();

    // Populate both mProductIndices and mProductLru/mProductMap across all targets and roots.
    const auto lookupASpirv = service.GetOrLoadProductIndex(*rootA.fs, spirvTarget);
    const auto lookupAMsl   = service.GetOrLoadProductIndex(*rootA.fs, mslTarget);
    const auto lookupADxil  = service.GetOrLoadProductIndex(*rootA.fs, dxilTarget);
    const auto lookupBDxil  = service.GetOrLoadProductIndex(*rootB.fs, dxilTarget);
    ASSERT_NE(lookupASpirv, nullptr);
    ASSERT_NE(lookupAMsl, nullptr);
    ASSERT_NE(lookupADxil, nullptr);
    ASSERT_NE(lookupBDxil, nullptr);

    const auto reqASpirv = PublishedRequest(keyASpirv);
    const auto reqAMsl   = PublishedRequest(keyAMsl);
    const auto reqADxil1 = PublishedRequest(keyADxil1);
    const auto reqADxil2 = PublishedRequest(keyADxil2);
    const auto reqBDxil  = PublishedRequest(keyBDxil);

    service.StoreProductMemory(*rootA.fs, keyASpirv.sourcePath, reqASpirv, {}, artASpirv);
    service.StoreProductMemory(*rootA.fs, keyAMsl.sourcePath, reqAMsl, {}, artAMsl);
    service.StoreProductMemory(*rootA.fs, keyADxil1.sourcePath, reqADxil1, {}, artADxil1);
    service.StoreProductMemory(*rootA.fs, keyADxil2.sourcePath, reqADxil2, {}, artADxil2);
    service.StoreProductMemory(*rootB.fs, keyBDxil.sourcePath, reqBDxil, {}, artBDxil);

    ShaderCompileResult hit;
    ASSERT_TRUE(service.LookupProductMemory(*rootA.fs, keyASpirv.sourcePath, reqASpirv, {}, hit));
    ASSERT_TRUE(service.LookupProductMemory(*rootA.fs, keyAMsl.sourcePath, reqAMsl, {}, hit));
    ASSERT_TRUE(service.LookupProductMemory(*rootA.fs, keyADxil1.sourcePath, reqADxil1, {}, hit));
    ASSERT_TRUE(service.LookupProductMemory(*rootA.fs, keyADxil2.sourcePath, reqADxil2, {}, hit));
    ASSERT_TRUE(service.LookupProductMemory(*rootB.fs, keyBDxil.sourcePath, reqBDxil, {}, hit));

    // Out-of-range targets must be safe no-ops and preserve all cached entries.
    service.InvalidateProductIndex(*rootA.fs, static_cast<uint32_t>(ShaderTarget::END));
    service.InvalidateProductIndex(*rootA.fs, static_cast<uint32_t>(ShaderTarget::END) + 1u);
    service.InvalidateProductIndex(*rootA.fs, std::numeric_limits<uint32_t>::max());

    EXPECT_EQ(service.GetOrLoadProductIndex(*rootA.fs, spirvTarget), lookupASpirv);
    EXPECT_EQ(service.GetOrLoadProductIndex(*rootA.fs, mslTarget), lookupAMsl);
    EXPECT_EQ(service.GetOrLoadProductIndex(*rootA.fs, dxilTarget), lookupADxil);
    EXPECT_EQ(service.GetOrLoadProductIndex(*rootB.fs, dxilTarget), lookupBDxil);
    EXPECT_TRUE(service.LookupProductMemory(*rootA.fs, keyADxil1.sourcePath, reqADxil1, {}, hit));
    EXPECT_TRUE(service.LookupProductMemory(*rootA.fs, keyADxil2.sourcePath, reqADxil2, {}, hit));

    // Rewrite rootA's DXIL index.bin directly via WriteFileAtomic with a new artifactId of identical byte size.
    const auto       keyADxilFresh = MakeTargetKey("a.slang", "mainFS", ShaderTarget::DXIL, ShaderPlatform::WINDOWS, 99u);
    const auto       artADxilFresh = TestArtifact(keyADxilFresh);
    ShaderCacheIndex freshIdx;
    ASSERT_TRUE(UpsertArtifact(freshIdx, keyADxilFresh.sourcePath, {}, keyADxilFresh.schemaFp, keyADxilFresh, artADxilFresh, {}, &error)) << error;
    ASSERT_TRUE(UpsertArtifact(freshIdx, keyADxil2.sourcePath, {}, keyADxil2.schemaFp, keyADxil2, artADxil2, {}, &error)) << error;
    const std::string dxilIndexRel = std::string(ShaderTargetDirName(dxilTarget)) + "/index.bin";
    ASSERT_TRUE(WriteFileAtomic(*rootA.fs, dxilIndexRel, EncodeIndex(freshIdx)));

    // Explicitly invalidate ONLY (rootA, DXIL).
    service.InvalidateProductIndex(*rootA.fs, dxilTarget);

    // Root A DXIL product memory entries are evicted and index reloads fresh disk contents.
    EXPECT_FALSE(service.LookupProductMemory(*rootA.fs, keyADxil1.sourcePath, reqADxil1, {}, hit));
    EXPECT_FALSE(service.LookupProductMemory(*rootA.fs, keyADxil2.sourcePath, reqADxil2, {}, hit));

    const auto reloadedADxil = service.GetOrLoadProductIndex(*rootA.fs, dxilTarget);
    ASSERT_NE(reloadedADxil, nullptr);
    EXPECT_NE(reloadedADxil, lookupADxil);
    const auto *freshRecord = reloadedADxil->FindPublishedArtifact(keyADxilFresh.sourcePath, reqADxil1);
    ASSERT_NE(freshRecord, nullptr);
    EXPECT_EQ(freshRecord->artifactId, artADxilFresh.artifactId);

    // Unrelated targets in rootA and the same target in rootB remain cached in both maps.
    EXPECT_EQ(service.GetOrLoadProductIndex(*rootA.fs, spirvTarget), lookupASpirv);
    EXPECT_EQ(service.GetOrLoadProductIndex(*rootA.fs, mslTarget), lookupAMsl);
    EXPECT_EQ(service.GetOrLoadProductIndex(*rootB.fs, dxilTarget), lookupBDxil);

    ASSERT_TRUE(service.LookupProductMemory(*rootA.fs, keyASpirv.sourcePath, reqASpirv, {}, hit));
    EXPECT_EQ(hit.artifactId, artASpirv.artifactId);
    ASSERT_TRUE(service.LookupProductMemory(*rootA.fs, keyAMsl.sourcePath, reqAMsl, {}, hit));
    EXPECT_EQ(hit.artifactId, artAMsl.artifactId);
    ASSERT_TRUE(service.LookupProductMemory(*rootB.fs, keyBDxil.sourcePath, reqBDxil, {}, hit));
    EXPECT_EQ(hit.artifactId, artBDxil.artifactId);

    // Repeated invalidation on an already-evicted target must not corrupt mProductBytes accounting.
    service.InvalidateProductIndex(*rootA.fs, dxilTarget);
    service.StoreProductMemory(*rootA.fs, keyADxilFresh.sourcePath, reqADxil1, {}, artADxilFresh);
    ASSERT_TRUE(service.LookupProductMemory(*rootA.fs, keyADxilFresh.sourcePath, reqADxil1, {}, hit));
    EXPECT_EQ(hit.artifactId, artADxilFresh.artifactId);
}

TEST(ShaderCacheAndTechniqueBlindTest, SameSizeSameTickIndexRewriteViaUpsertLocalArtifactIsImmediatelyVisible)
{
    ScopedShaderCacheReset cacheScope;
    ShaderCacheDirectory   dir("samesize-upsert");

    const uint32_t              dxilTarget = static_cast<uint32_t>(ShaderTarget::DXIL);
    const std::string           subDir     = ShaderTargetDirName(dxilTarget);
    const std::filesystem::path indexPath  = dir.path / subDir / "index.bin";

    ShaderFileSystem        emptySources;
    ShaderResolver          products(dir.fs.Get(), nullptr, emptySources, 0, 0, ShaderResolveMode::PRODUCTS);
    ShaderResolver::Request req;
    req.relativePath = "s.slang";
    req.entry        = "mainFS";
    req.stage        = ShaderStageFlagBit::FS;
    req.target       = dxilTarget;
    req.environment  = DefaultShaderEnvironment(ShaderTarget::DXIL, ShaderPlatform::WINDOWS);

    uint64_t expectedIndexSize = 0u;
    uint64_t prevArtifactId    = 0u;

    for (uint64_t iter = 0u; iter < 20u; ++iter) {
        SCOPED_TRACE(iter);
        const auto  key      = MakeTargetKey("s.slang", "mainFS", ShaderTarget::DXIL, ShaderPlatform::WINDOWS, iter + 1u);
        const auto  artifact = TestArtifact(key);
        ASSERT_NE(artifact.artifactId, prevArtifactId);

        ShaderBlobStore blobStore(nullptr, dir.fs.Get());
        ASSERT_TRUE(blobStore.Store(key, artifact)) << blobStore.LastError();

        std::string error;
        ASSERT_TRUE(UpsertLocalArtifact(*dir.fs, subDir, key.sourcePath, {}, key.schemaFp, key, artifact, {}, &error)) << error;

        std::error_code ec;
        const uint64_t  indexSize = std::filesystem::file_size(indexPath, ec);
        ASSERT_FALSE(ec);
        if (iter == 0u) {
            expectedIndexSize = indexSize;
        } else {
            // Confirm same-byte-size rewrite inside the same mtime tick.
            EXPECT_EQ(indexSize, expectedIndexSize);
        }

        // Immediately resolve in PRODUCTS mode (populates mProductIndices + mProductMap) with zero sleep.
        ShaderCompileResult resolved;
        ASSERT_TRUE(products.ResolveShader(req, resolved, &error)) << error;
        EXPECT_EQ(resolved.artifactId, artifact.artifactId);
        EXPECT_EQ(resolved.identity.producer.configuration, iter + 1u);

        // Warm product-memory read must also return the new artifact before the next rewrite.
        ShaderCompileResult warm;
        ASSERT_TRUE(products.ResolveShader(req, warm, &error)) << error;
        EXPECT_EQ(warm.artifactId, artifact.artifactId);

        const auto lookup = ShaderCacheService::Get().GetOrLoadProductIndex(*dir.fs, dxilTarget);
        ASSERT_NE(lookup, nullptr);
        const auto *rec = lookup->FindPublishedArtifact(key.sourcePath, PublishedRequest(key));
        ASSERT_NE(rec, nullptr);
        EXPECT_EQ(rec->artifactId, artifact.artifactId);

        prevArtifactId = artifact.artifactId;
    }
}

TEST(ShaderCacheAndTechniqueBlindTest, SameSizeSameTickIndexRewriteViaShaderCacheWriterIsImmediatelyVisible)
{
    ScopedShaderCacheReset cacheScope;
    ShaderCacheDirectory   dir("samesize-writer");

    const uint32_t              dxilTarget = static_cast<uint32_t>(ShaderTarget::DXIL);
    const std::string           subDir     = ShaderTargetDirName(dxilTarget);
    const std::filesystem::path indexPath  = dir.path / subDir / "index.bin";

    ShaderCacheWriter writer(dir.fs.Get());
    std::string       error;
    ASSERT_TRUE(writer.Start(&error)) << error;

    ShaderFileSystem        emptySources;
    ShaderResolver          products(dir.fs.Get(), nullptr, emptySources, 0, 0, ShaderResolveMode::PRODUCTS);
    ShaderResolver::Request req;
    req.relativePath = "w.slang";
    req.entry        = "mainFS";
    req.stage        = ShaderStageFlagBit::FS;
    req.target       = dxilTarget;
    req.environment  = DefaultShaderEnvironment(ShaderTarget::DXIL, ShaderPlatform::WINDOWS);

    uint64_t expectedIndexSize = 0u;
    uint64_t prevArtifactId    = 0u;

    for (uint64_t iter = 0u; iter < 20u; ++iter) {
        SCOPED_TRACE(iter);
        ShaderCacheWriter::Pending pending;
        pending.key          = MakeTargetKey("w.slang", "mainFS", ShaderTarget::DXIL, ShaderPlatform::WINDOWS, 100u + iter);
        pending.result       = TestArtifact(pending.key);
        pending.relativePath = pending.key.sourcePath;
        pending.schemaFp     = pending.key.schemaFp;
        pending.sourceHash   = pending.key.sourceHash;
        ASSERT_NE(pending.result.artifactId, prevArtifactId);

        ASSERT_TRUE(writer.Submit(pending, &error)) << error;
        ASSERT_TRUE(writer.Flush(&error)) << error;

        std::error_code ec;
        const uint64_t  indexSize = std::filesystem::file_size(indexPath, ec);
        ASSERT_FALSE(ec);
        if (iter == 0u) {
            expectedIndexSize = indexSize;
        } else {
            EXPECT_EQ(indexSize, expectedIndexSize);
        }

        ShaderCompileResult resolved;
        ASSERT_TRUE(products.ResolveShader(req, resolved, &error)) << error;
        EXPECT_EQ(resolved.artifactId, pending.result.artifactId);
        EXPECT_EQ(resolved.identity.producer.configuration, 100u + iter);

        prevArtifactId = pending.result.artifactId;
    }

    ASSERT_TRUE(writer.Stop(&error)) << error;
}

TEST(ShaderCacheAndTechniqueBlindTest, ConcurrentGetOrLoadAndInvalidateProductIndexStayThreadSafe)
{
    ScopedShaderCacheReset cacheScope;
    ShaderCacheDirectory   dir("concurrent-inv");

    const uint32_t    spirvTarget = static_cast<uint32_t>(ShaderTarget::SPIRV);
    const uint32_t    dxilTarget  = static_cast<uint32_t>(ShaderTarget::DXIL);
    const std::string spirvDir    = ShaderTargetDirName(spirvTarget);
    const std::string dxilDir     = ShaderTargetDirName(dxilTarget);

    // Seed initial blobs and indices for both targets.
    const auto seedSpirvKey = MakeTargetKey("c.slang", "mainFS", ShaderTarget::SPIRV, ShaderPlatform::WINDOWS, 1u);
    const auto seedDxilKey  = MakeTargetKey("c.slang", "mainFS", ShaderTarget::DXIL, ShaderPlatform::WINDOWS, 1u);
    const auto seedSpirvArt = TestArtifact(seedSpirvKey);
    const auto seedDxilArt  = TestArtifact(seedDxilKey);

    std::string seedErr;
    ASSERT_TRUE(ShaderBlobStore(nullptr, dir.fs.Get()).Store(seedSpirvKey, seedSpirvArt));
    ASSERT_TRUE(ShaderBlobStore(nullptr, dir.fs.Get()).Store(seedDxilKey, seedDxilArt));
    ASSERT_TRUE(UpsertLocalArtifact(*dir.fs, spirvDir, seedSpirvKey.sourcePath, {}, seedSpirvKey.schemaFp, seedSpirvKey, seedSpirvArt, {}, &seedErr))
        << seedErr;
    ASSERT_TRUE(UpsertLocalArtifact(*dir.fs, dxilDir, seedDxilKey.sourcePath, {}, seedDxilKey.schemaFp, seedDxilKey, seedDxilArt, {}, &seedErr))
        << seedErr;

    const auto spirvReq = PublishedRequest(seedSpirvKey);
    const auto dxilReq  = PublishedRequest(seedDxilKey);

    std::atomic<bool>     stopReaders{false};
    std::atomic<uint32_t> readerFailures{0u};
    std::atomic<uint32_t> writerFailures{0u};

    std::vector<std::thread> readers;
    for (uint32_t r = 0u; r < 4u; ++r) {
        readers.emplace_back([&, r] {
            auto &service = ShaderCacheService::Get();
            while (!stopReaders.load(std::memory_order_acquire)) {
                const uint32_t                target = (r % 2u == 0u) ? dxilTarget : spirvTarget;
                const ShaderPublishedRequest &req    = (target == dxilTarget) ? dxilReq : spirvReq;
                const auto                    lookup = service.GetOrLoadProductIndex(*dir.fs, target);
                if (lookup) {
                    if (!lookup->index || !ValidateIndex(*lookup->index)) {
                        readerFailures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                ShaderCompileResult hit;
                if (service.LookupProductMemory(*dir.fs, "c.slang", req, {}, hit)) {
                    if (hit.artifactId == 0u) {
                        readerFailures.fetch_add(1u, std::memory_order_relaxed);
                    }
                } else {
                    service.StoreProductMemory(*dir.fs, "c.slang", req, {}, target == dxilTarget ? seedDxilArt : seedSpirvArt);
                }
            }
        });
    }

    auto runWriter = [&](ShaderTarget target, const std::string &subDir, uint64_t baseConfig) {
        for (uint64_t iter = 0u; iter < 30u; ++iter) {
            const auto key = MakeTargetKey("c.slang", "mainFS", target, ShaderPlatform::WINDOWS, baseConfig + iter);
            const auto art = TestArtifact(key);
            if (!ShaderBlobStore(nullptr, dir.fs.Get()).Store(key, art)) {
                writerFailures.fetch_add(1u, std::memory_order_relaxed);
                continue;
            }
            std::string err;
            bool        upserted = false;
            for (int attempt = 0; attempt < 8 && !upserted; ++attempt) {
                upserted = UpsertLocalArtifact(*dir.fs, subDir, key.sourcePath, {}, key.schemaFp, key, art, {}, &err);
                if (!upserted) {
                    std::this_thread::yield();
                }
            }
            if (!upserted) {
                writerFailures.fetch_add(1u, std::memory_order_relaxed);
            }
            if ((iter % 3u) == 0u) {
                ShaderCacheService::Get().InvalidateProductIndex(*dir.fs, static_cast<uint32_t>(target));
                ShaderCacheService::Get().InvalidateProductIndex(*dir.fs, static_cast<uint32_t>(ShaderTarget::END));
            }
        }
    };

    std::thread dxilWriter(runWriter, ShaderTarget::DXIL, dxilDir, 1000u);
    std::thread spirvWriter(runWriter, ShaderTarget::SPIRV, spirvDir, 2000u);
    dxilWriter.join();
    spirvWriter.join();

    stopReaders.store(true, std::memory_order_release);
    for (auto &t : readers) {
        t.join();
    }

    EXPECT_EQ(readerFailures.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(writerFailures.load(std::memory_order_acquire), 0u);

    // Final publication after reader quiescence must be visible immediately with zero stale hits.
    const auto finalDxilKey  = MakeTargetKey("c.slang", "mainFS", ShaderTarget::DXIL, ShaderPlatform::WINDOWS, 9001u);
    const auto finalSpirvKey = MakeTargetKey("c.slang", "mainFS", ShaderTarget::SPIRV, ShaderPlatform::WINDOWS, 9002u);
    const auto finalDxilArt  = TestArtifact(finalDxilKey);
    const auto finalSpirvArt = TestArtifact(finalSpirvKey);

    ASSERT_TRUE(ShaderBlobStore(nullptr, dir.fs.Get()).Store(finalDxilKey, finalDxilArt));
    ASSERT_TRUE(ShaderBlobStore(nullptr, dir.fs.Get()).Store(finalSpirvKey, finalSpirvArt));
    std::string finalErr;
    ASSERT_TRUE(UpsertLocalArtifact(*dir.fs, dxilDir, finalDxilKey.sourcePath, {}, finalDxilKey.schemaFp, finalDxilKey, finalDxilArt, {}, &finalErr))
        << finalErr;
    ASSERT_TRUE(
        UpsertLocalArtifact(*dir.fs, spirvDir, finalSpirvKey.sourcePath, {}, finalSpirvKey.schemaFp, finalSpirvKey, finalSpirvArt, {}, &finalErr))
        << finalErr;

    ShaderFileSystem        emptySources;
    ShaderResolver          products(dir.fs.Get(), nullptr, emptySources, 0, 0, ShaderResolveMode::PRODUCTS);
    ShaderResolver::Request req;
    req.relativePath = "c.slang";
    req.entry        = "mainFS";
    req.stage        = ShaderStageFlagBit::FS;

    req.target      = dxilTarget;
    req.environment = DefaultShaderEnvironment(ShaderTarget::DXIL, ShaderPlatform::WINDOWS);
    ShaderCompileResult outDxil;
    ASSERT_TRUE(products.ResolveShader(req, outDxil, &finalErr)) << finalErr;
    EXPECT_EQ(outDxil.artifactId, finalDxilArt.artifactId);

    req.target      = spirvTarget;
    req.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, ShaderPlatform::WINDOWS);
    ShaderCompileResult outSpirv;
    ASSERT_TRUE(products.ResolveShader(req, outSpirv, &finalErr)) << finalErr;
    EXPECT_EQ(outSpirv.artifactId, finalSpirvArt.artifactId);
}

TEST(ShaderCacheAndTechniqueBlindTest, StandaloneCompileShaderTechniqueSplitsPipelineAndShaderDomains)
{
    ScopedShaderCacheReset     cacheScope;
    TestShaderCompiler         compiler;
    const CompilerRegistration reg(&compiler);

    auto sources = std::make_shared<ShaderFileSystem>();
    sources->AddVirtualFile("test/DomainSplit.slang", "// virtual shader");
    sources->AddVirtualFile("test/DomainSplit.slang.json", kDomainSplitCompanion);

    // Verify companion schema parsed all three domains accurately.
    ShaderCompanion companion;
    std::string     error;
    ASSERT_TRUE(LoadShaderCompanion(*sources, "test/DomainSplit.slang", companion, &error)) << error;
    ASSERT_NE(companion.schema.FindEntry(Name("AURORA_TILE_LOCAL_READ")), nullptr);
    EXPECT_EQ(companion.schema.FindEntry(Name("AURORA_TILE_LOCAL_READ"))->domain, ShaderVariantDomain::PIPELINE);
    ASSERT_NE(companion.schema.FindEntry(Name("WATER_DEBUG_VIEW")), nullptr);
    EXPECT_EQ(companion.schema.FindEntry(Name("WATER_DEBUG_VIEW"))->domain, ShaderVariantDomain::SHADER);
    ASSERT_NE(companion.schema.FindEntry(Name("SKINNED")), nullptr);
    EXPECT_EQ(companion.schema.FindEntry(Name("SKINNED"))->domain, ShaderVariantDomain::VERTEX);

    ShaderResources resources;
    resources.mode    = ShaderResourceMode::DEVELOPMENT;
    resources.sources = sources;

    // 1. All 4 combinations of PIPELINE + SHADER bools succeed with distinct hashes and exact selection values.
    std::set<uint64_t> seenHashes;
    uint64_t           explicitFalseFalseHash = 0u;
    for (const uint32_t tileLocalRead : {0u, 1u}) {
        for (const uint32_t debugView : {0u, 1u}) {
            SCOPED_TRACE("tile=" + std::to_string(tileLocalRead) + ",debug=" + std::to_string(debugView));
            ShaderTechnique tech;
            tech.vertex          = {"test/DomainSplit.slang", "VSMain"};
            tech.fragment        = {"test/DomainSplit.slang", "FSMain"};
            tech.variant.entries = {
                {Name("AURORA_TILE_LOCAL_READ"), tileLocalRead, ShaderVariantType::BOOL},
                {Name("WATER_DEBUG_VIEW"), debugView, ShaderVariantType::BOOL},
            };

            const auto compiled = CompileShaderTechnique(resources, API::VULKAN, tech, nullptr);
            ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled))
                << (std::holds_alternative<RendererError>(compiled) ? std::get<RendererError>(compiled).message : "");
            const auto &prog = std::get<RenderTechniqueData>(compiled);
            ASSERT_NE(prog.vertex, nullptr);
            ASSERT_NE(prog.fragment, nullptr);
            EXPECT_NE(prog.variantHash, 0u);
            EXPECT_TRUE(seenHashes.insert(prog.variantHash).second);

            const auto selTile    = FindVariantValue(prog.selection, "AURORA_TILE_LOCAL_READ");
            const auto selDebug   = FindVariantValue(prog.selection, "WATER_DEBUG_VIEW");
            const auto selSkinned = FindVariantValue(prog.selection, "SKINNED");
            ASSERT_TRUE(selTile.has_value());
            ASSERT_TRUE(selDebug.has_value());
            ASSERT_TRUE(selSkinned.has_value());
            EXPECT_EQ(selTile->value, tileLocalRead);
            EXPECT_EQ(selTile->type, ShaderVariantType::BOOL);
            EXPECT_EQ(selDebug->value, debugView);
            EXPECT_EQ(selDebug->type, ShaderVariantType::BOOL);
            EXPECT_EQ(selSkinned->value, 0u);

            if (tileLocalRead == 0u && debugView == 0u) {
                explicitFalseFalseHash = prog.variantHash;
            }
        }
    }
    EXPECT_EQ(seenHashes.size(), 4u);

    // 2. Omitting either or both keys defaults cleanly to false.
    {
        ShaderTechnique emptyTech{.vertex = {"test/DomainSplit.slang", "VSMain"}, .fragment = {"test/DomainSplit.slang", "FSMain"}};
        const auto      res = CompileShaderTechnique(resources, API::VULKAN, emptyTech, nullptr);
        ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(res));
        const auto &prog = std::get<RenderTechniqueData>(res);
        EXPECT_EQ(prog.variantHash, explicitFalseFalseHash);
    }
    {
        ShaderTechnique onlyPipeline{.vertex = {"test/DomainSplit.slang", "VSMain"}, .fragment = {"test/DomainSplit.slang", "FSMain"}};
        onlyPipeline.variant.entries = {{Name("AURORA_TILE_LOCAL_READ"), 1u, ShaderVariantType::BOOL}};
        const auto res               = CompileShaderTechnique(resources, API::VULKAN, onlyPipeline, nullptr);
        ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(res));
        const auto &prog = std::get<RenderTechniqueData>(res);
        ASSERT_TRUE(FindVariantValue(prog.selection, "AURORA_TILE_LOCAL_READ").has_value());
        EXPECT_EQ(FindVariantValue(prog.selection, "AURORA_TILE_LOCAL_READ")->value, 1u);
        ASSERT_TRUE(FindVariantValue(prog.selection, "WATER_DEBUG_VIEW").has_value());
        EXPECT_EQ(FindVariantValue(prog.selection, "WATER_DEBUG_VIEW")->value, 0u);
    }
    {
        ShaderTechnique onlyShader{.vertex = {"test/DomainSplit.slang", "VSMain"}, .fragment = {"test/DomainSplit.slang", "FSMain"}};
        onlyShader.variant.entries = {{Name("WATER_DEBUG_VIEW"), 1u, ShaderVariantType::BOOL}};
        const auto res             = CompileShaderTechnique(resources, API::VULKAN, onlyShader, nullptr);
        ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(res));
        const auto &prog = std::get<RenderTechniqueData>(res);
        ASSERT_TRUE(FindVariantValue(prog.selection, "AURORA_TILE_LOCAL_READ").has_value());
        EXPECT_EQ(FindVariantValue(prog.selection, "AURORA_TILE_LOCAL_READ")->value, 0u);
        ASSERT_TRUE(FindVariantValue(prog.selection, "WATER_DEBUG_VIEW").has_value());
        EXPECT_EQ(FindVariantValue(prog.selection, "WATER_DEBUG_VIEW")->value, 1u);
    }

    // 3. Compute technique also splits PIPELINE and SHADER domains cleanly.
    {
        ShaderTechnique computeTech{.compute = {"test/DomainSplit.slang", "CSMain"}};
        computeTech.variant.entries = {
            {Name("AURORA_TILE_LOCAL_READ"), 1u, ShaderVariantType::BOOL},
            {Name("WATER_DEBUG_VIEW"), 1u, ShaderVariantType::BOOL},
        };
        const auto res = CompileShaderTechnique(resources, API::VULKAN, computeTech, nullptr);
        ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(res));
        EXPECT_NE(std::get<RenderTechniqueData>(res).compute, nullptr);
    }

    // 4. Reject undeclared, VERTEX-domain, duplicate, wrong-type, and out-of-range bool entries with INVALID_ARGUMENT.
    const auto expectInvalidArg = [&](const char *label, std::vector<ShaderVariantEntry> entries) {
        SCOPED_TRACE(label);
        ShaderTechnique tech{.vertex = {"test/DomainSplit.slang", "VSMain"}, .fragment = {"test/DomainSplit.slang", "FSMain"}};
        tech.variant.entries = std::move(entries);
        const auto res       = CompileShaderTechnique(resources, API::VULKAN, tech, nullptr);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::INVALID_ARGUMENT);
    };

    expectInvalidArg("undeclared-key", {{Name("UNKNOWN_SWITCH"), 1u, ShaderVariantType::BOOL}});
    expectInvalidArg("vertex-domain-true", {{Name("SKINNED"), 1u, ShaderVariantType::BOOL}});
    expectInvalidArg("vertex-domain-false", {{Name("SKINNED"), 0u, ShaderVariantType::BOOL}});
    expectInvalidArg("duplicate-pipeline-key",
                     {{Name("AURORA_TILE_LOCAL_READ"), 0u, ShaderVariantType::BOOL}, {Name("AURORA_TILE_LOCAL_READ"), 1u, ShaderVariantType::BOOL}});
    expectInvalidArg("duplicate-shader-key",
                     {{Name("WATER_DEBUG_VIEW"), 0u, ShaderVariantType::BOOL}, {Name("WATER_DEBUG_VIEW"), 1u, ShaderVariantType::BOOL}});
    expectInvalidArg("wrong-type-pipeline", {{Name("AURORA_TILE_LOCAL_READ"), 1u, ShaderVariantType::UINT32}});
    expectInvalidArg("wrong-type-shader", {{Name("WATER_DEBUG_VIEW"), 1u, ShaderVariantType::INT32}});
    expectInvalidArg("out-of-range-bool-pipeline", {{Name("AURORA_TILE_LOCAL_READ"), 2u, ShaderVariantType::BOOL}});
    expectInvalidArg("out-of-range-bool-shader", {{Name("WATER_DEBUG_VIEW"), 2u, ShaderVariantType::BOOL}});
}

TEST(ShaderCacheAndTechniqueBlindTest, StandaloneCompileShaderTechniqueProductsParityWithMergedPipelineSchema)
{
    ScopedShaderCacheReset     cacheScope;
    ShaderCacheDirectory       productsDir("standalone-products-parity");
    TestShaderCompiler         compiler;
    const CompilerRegistration reg(&compiler);

    auto sources = std::make_shared<ShaderFileSystem>();
    sources->AddVirtualFile("aurora/config/pipeline_variants.json", kPipelineVariantsJson);
    sources->AddVirtualFile("test/WaterLike.slang", "// virtual water shader");
    sources->AddVirtualFile("test/WaterLike.slang.json", kWaterLikeCompanion);

    GlobalVariantLayout pipelineLayout;
    std::string         error;
    ASSERT_TRUE(pipelineLayout.Load(*sources, "aurora/config/pipeline_variants.json", &error)) << error;
    ASSERT_NE(pipelineLayout.Find(Name("AURORA_TILE_LOCAL_READ")), nullptr);
    ASSERT_NE(pipelineLayout.Find(Name("AURORA_TILE_DEPTH_LOCAL_READ")), nullptr);

    ShaderCompanion companion;
    ASSERT_TRUE(LoadShaderCompanion(*sources, "test/WaterLike.slang", companion, &error)) << error;
    const ShaderVariantSchema mergedSchema = MergeVariantSchemas(companion.schema, &pipelineLayout.schema);
    ASSERT_NE(mergedSchema.totalBits, std::numeric_limits<uint32_t>::max());
    ASSERT_TRUE(mergedSchema.Validate(&error)) << error;
    const uint64_t expectedSchemaFp = HashSchema(mergedSchema);

    // Build offline usage for all 4 (AURORA_TILE_LOCAL_READ x WATER_DEBUG_VIEW) combinations.
    const auto                    env = DefaultShaderEnvironment(ShaderTarget::SPIRV);
    std::vector<ShaderUsageEntry> usage;
    for (const uint32_t tileLocalRead : {0u, 1u}) {
        for (const uint32_t debugView : {0u, 1u}) {
            for (const auto &[entryName, stage] : std::vector<std::pair<std::string, ShaderStageFlagBit>>{
                     {"VSMain", ShaderStageFlagBit::VS}, {"FSMain", ShaderStageFlagBit::FS}}) {
                ShaderUsageEntry item;
                item.relativePath    = "test/WaterLike.slang";
                item.entry           = entryName;
                item.stage           = static_cast<uint32_t>(stage);
                item.target          = static_cast<uint32_t>(ShaderTarget::SPIRV);
                item.environment     = env;
                item.variant.entries = {
                    {Name("AURORA_TILE_LOCAL_READ"), tileLocalRead, ShaderVariantType::BOOL},
                    {Name("WATER_DEBUG_VIEW"), debugView, ShaderVariantType::BOOL},
                };
                usage.push_back(std::move(item));
            }
        }
    }

    ShaderResolver devResolver(nullptr, productsDir.fs.Get(), *sources, 0, 0);
    ASSERT_TRUE(BuildUsageCache(devResolver, usage, &error, &pipelineLayout.schema)) << error;
    EXPECT_EQ(compiler.count.load(), 8u);

    const std::string manifest = TestProductManifest(env);
    ASSERT_TRUE(WriteFileAtomic(*productsDir.fs, "distribution.json", {manifest.begin(), manifest.end()}));

    // Switch to compiler-free, source-free PRODUCTS mode and clear RAM caches.
    ShaderCompilerFactory::Get().Register(nullptr);
    ShaderCacheService::Get().ClearMemoryCache();

    ShaderResources productsRes;
    productsRes.mode     = ShaderResourceMode::PRODUCTS;
    productsRes.sources  = std::make_shared<ShaderFileSystem>();
    productsRes.products = productsDir.fs;

    // Resolve each cooked combo passing ONLY {AURORA_TILE_LOCAL_READ, WATER_DEBUG_VIEW}.
    uint64_t falseFalseVsId = 0u;
    uint64_t falseFalseFsId = 0u;
    for (const uint32_t tileLocalRead : {0u, 1u}) {
        for (const uint32_t debugView : {0u, 1u}) {
            SCOPED_TRACE("products tile=" + std::to_string(tileLocalRead) + ",debug=" + std::to_string(debugView));
            ShaderTechnique tech{.vertex = {"test/WaterLike.slang", "VSMain"}, .fragment = {"test/WaterLike.slang", "FSMain"}};
            tech.variant.entries = {
                {Name("AURORA_TILE_LOCAL_READ"), tileLocalRead, ShaderVariantType::BOOL},
                {Name("WATER_DEBUG_VIEW"), debugView, ShaderVariantType::BOOL},
            };

            const auto resolved = CompileShaderTechnique(productsRes, API::VULKAN, tech, nullptr);
            ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(resolved))
                << (std::holds_alternative<RendererError>(resolved) ? std::get<RendererError>(resolved).message : "");
            const auto &prog = std::get<RenderTechniqueData>(resolved);
            ASSERT_NE(prog.vertex, nullptr);
            ASSERT_NE(prog.fragment, nullptr);
            EXPECT_NE(prog.vertex->artifactId, 0u);
            EXPECT_NE(prog.fragment->artifactId, 0u);
            EXPECT_EQ(prog.vertex->identity.schemaFp, expectedSchemaFp);
            EXPECT_EQ(prog.fragment->identity.schemaFp, expectedSchemaFp);

            // Omitted AURORA_TILE_DEPTH_LOCAL_READ from pipeline_variants.json must default cleanly to false.
            const auto selTile  = FindVariantValue(prog.selection, "AURORA_TILE_LOCAL_READ");
            const auto selDepth = FindVariantValue(prog.selection, "AURORA_TILE_DEPTH_LOCAL_READ");
            const auto selDebug = FindVariantValue(prog.selection, "WATER_DEBUG_VIEW");
            ASSERT_TRUE(selTile.has_value());
            ASSERT_TRUE(selDepth.has_value());
            ASSERT_TRUE(selDebug.has_value());
            EXPECT_EQ(selTile->value, tileLocalRead);
            EXPECT_EQ(selDepth->value, 0u);
            EXPECT_EQ(selDebug->value, debugView);

            if (tileLocalRead == 0u && debugView == 0u) {
                falseFalseVsId = prog.vertex->artifactId;
                falseFalseFsId = prog.fragment->artifactId;
            }
        }
    }

    // Omitting both keys in PRODUCTS mode must hit the {false, false} artifact identically.
    {
        ShaderTechnique emptyTech{.vertex = {"test/WaterLike.slang", "VSMain"}, .fragment = {"test/WaterLike.slang", "FSMain"}};
        const auto      resolved = CompileShaderTechnique(productsRes, API::VULKAN, emptyTech, nullptr);
        ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(resolved));
        const auto &prog = std::get<RenderTechniqueData>(resolved);
        EXPECT_EQ(prog.vertex->artifactId, falseFalseVsId);
        EXPECT_EQ(prog.fragment->artifactId, falseFalseFsId);
    }

    // Unpublished pipeline value (AURORA_TILE_DEPTH_LOCAL_READ=true) must fail cleanly in PRODUCTS mode.
    {
        ShaderTechnique unpublished{.vertex = {"test/WaterLike.slang", "VSMain"}, .fragment = {"test/WaterLike.slang", "FSMain"}};
        unpublished.variant.entries = {
            {Name("AURORA_TILE_DEPTH_LOCAL_READ"), 1u, ShaderVariantType::BOOL},
        };
        const auto res = CompileShaderTechnique(productsRes, API::VULKAN, unpublished, nullptr);
        EXPECT_TRUE(std::holds_alternative<RendererError>(res));
    }

    // Undeclared key in PRODUCTS mode must fail explicitly with INVALID_ARGUMENT.
    {
        ShaderTechnique invalid{.vertex = {"test/WaterLike.slang", "VSMain"}, .fragment = {"test/WaterLike.slang", "FSMain"}};
        invalid.variant.entries = {{Name("UNDECLARED_KEY"), 1u, ShaderVariantType::BOOL}};
        const auto res          = CompileShaderTechnique(productsRes, API::VULKAN, invalid, nullptr);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::INVALID_ARGUMENT);
    }

    // Compiler must never have been invoked during PRODUCTS resolution.
    EXPECT_EQ(compiler.count.load(), 8u);
}
