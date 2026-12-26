//
// Created on 2026/12/25.
//

#include <core/budget/BudgetRegistry.h>
#include <core/console/CommandRegistry.h>
#include <core/memory/Memory.h>
#include <framework/application/Application.h>
#include <framework/console/CommandShell.h>
#include <framework/platform/PlatformBase.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

    // Ensures global stomp guard is always disabled before and after a test.
    struct ScopedStompGuardReset {
        ScopedStompGuardReset() noexcept
        {
            sky::MemoryManager::SetStompGuardEnabled(false);
        }

        ~ScopedStompGuardReset() noexcept
        {
            sky::MemoryManager::SetStompGuardEnabled(false);
        }

        ScopedStompGuardReset(const ScopedStompGuardReset &)            = delete;
        ScopedStompGuardReset &operator=(const ScopedStompGuardReset &) = delete;
    };

    class ProbeReclaimListener final : public sky::IMemoryReclaimListener {
    public:
        void OnMemoryReclaim(SkyMemPressureLevel level) noexcept override
        {
            totalCalls.fetch_add(1u, std::memory_order_relaxed);
            if (level == SKY_MEM_PRESSURE_CRITICAL) {
                criticalCalls.fetch_add(1u, std::memory_order_relaxed);
            }
            lastLevel.store(static_cast<uint32_t>(level), std::memory_order_relaxed);
        }

        std::atomic<uint32_t> totalCalls{0};
        std::atomic<uint32_t> criticalCalls{0};
        std::atomic<uint32_t> lastLevel{static_cast<uint32_t>(SKY_MEM_PRESSURE_NOMINAL)};
    };

    struct ScopedReclaimListener {
        explicit ScopedReclaimListener(sky::IMemoryReclaimListener *listener) noexcept
            : listenerId(sky::MemoryManager::RegisterReclaimListener(listener))
        {
        }

        ~ScopedReclaimListener() noexcept
        {
            if (listenerId != 0u) {
                sky::MemoryManager::UnregisterReclaimListener(listenerId);
                listenerId = 0u;
            }
        }

        ScopedReclaimListener(const ScopedReclaimListener &)            = delete;
        ScopedReclaimListener &operator=(const ScopedReclaimListener &) = delete;

        uint32_t listenerId = 0;
    };

    struct ScopedAppShutdown {
        explicit ScopedAppShutdown(sky::Application *target) noexcept
            : app(target)
        {
        }

        ~ScopedAppShutdown()
        {
            if (app != nullptr) {
                app->Shutdown();
            }
        }

        ScopedAppShutdown(const ScopedAppShutdown &)            = delete;
        ScopedAppShutdown &operator=(const ScopedAppShutdown &) = delete;

        sky::Application *app = nullptr;
    };

    struct ScopedMemoryBlock {
        void *ptr = nullptr;

        ScopedMemoryBlock(size_t bytes, size_t alignment, sky::MemoryTag tag) noexcept
            : ptr(sky::MemoryManager::Alloc(bytes, alignment, tag))
        {
        }

        ~ScopedMemoryBlock() noexcept
        {
            Reset();
        }

        void Reset() noexcept
        {
            if (ptr != nullptr) {
                sky::MemoryManager::Free(ptr);
                ptr = nullptr;
            }
        }

        ScopedMemoryBlock(const ScopedMemoryBlock &)            = delete;
        ScopedMemoryBlock &operator=(const ScopedMemoryBlock &) = delete;
    };

    struct ScopedTempFile {
        explicit ScopedTempFile(std::filesystem::path filePath)
            : path(std::move(filePath))
        {
        }

        ~ScopedTempFile()
        {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }

        ScopedTempFile(const ScopedTempFile &)            = delete;
        ScopedTempFile &operator=(const ScopedTempFile &) = delete;

        std::filesystem::path path;
    };

    struct ScopedBudgetPressureReset {
        ScopedBudgetPressureReset()
            : saved(sky::BudgetRegistry::Get()->GetPressureState())
        {
        }

        ~ScopedBudgetPressureReset()
        {
            sky::BudgetRegistry::Get()->SetPressureState(saved);
            sky::MemoryManager::TickFrame();
        }

        ScopedBudgetPressureReset(const ScopedBudgetPressureReset &)            = delete;
        ScopedBudgetPressureReset &operator=(const ScopedBudgetPressureReset &) = delete;

        sky::BudgetPressureState saved;
    };

    // Registers cpu.ram only if absent and removes it on exit so pre-existing pools stay untouched.
    struct ScopedCpuRamPool {
        ScopedCpuRamPool() = default;

        void EnsureExists()
        {
            auto *budget = sky::BudgetRegistry::Get();
            if (budget->FindPool(sky::BudgetRootNames::CPU_RAM) == sky::INVALID_BUDGET_POOL) {
                sky::BudgetLimits limits{};
                limits.softCap = 4ull * 1024ull * 1024ull * 1024ull;
                limits.hardCap = 8ull * 1024ull * 1024ull * 1024ull;
                ownedPoolId    = budget->RegisterPool(sky::BudgetRootNames::CPU_RAM, sky::BudgetKind::CAPACITY, limits);
            }
        }

        ~ScopedCpuRamPool()
        {
            if (ownedPoolId != sky::INVALID_BUDGET_POOL) {
                sky::BudgetRegistry::Get()->UnregisterPool(ownedPoolId);
                ownedPoolId = sky::INVALID_BUDGET_POOL;
            }
        }

        ScopedCpuRamPool(const ScopedCpuRamPool &)            = delete;
        ScopedCpuRamPool &operator=(const ScopedCpuRamPool &) = delete;

        sky::BudgetPoolId ownedPoolId = sky::INVALID_BUDGET_POOL;
    };

    class StompProbeApplication final : public sky::Application {
    public:
        explicit StompProbeApplication(bool preInitResult = true)
            : preInitReturnValue(preInitResult)
        {
        }

        bool preInitCalled         = false;
        bool stompEnabledInPreInit = false;
        bool postInitCalled        = false;
        bool stompEnabledInPostInit = false;

    private:
        bool PreInit() override
        {
            preInitCalled         = true;
            stompEnabledInPreInit = sky::MemoryManager::IsStompGuardEnabled();
            return preInitReturnValue;
        }

        void PostInit() override
        {
            postInitCalled         = true;
            stompEnabledInPostInit = sky::MemoryManager::IsStompGuardEnabled();
        }

        bool preInitReturnValue = true;
    };

    class LoopProbeApplication final : public sky::Application {
    public:
        uint32_t preTickCount = 0;
        uint32_t tickCount    = 0;

        void PreTick() override
        {
            ++preTickCount;
        }

        void Tick(float) override
        {
            ++tickCount;
        }
    };

    bool EnsurePlatformReady()
    {
        if (sky::Platform::Get()->GetImpl() == nullptr) {
            return sky::Platform::Get()->Init({});
        }
        return true;
    }

    std::string FirstLineWithoutDigits(std::string_view text)
    {
        const size_t           newline = text.find('\n');
        const std::string_view line    = (newline == std::string_view::npos) ? text : text.substr(0u, newline);
        std::string            out;
        out.reserve(line.size());
        for (const char ch : line) {
            if (!std::isdigit(static_cast<unsigned char>(ch))) {
                out.push_back(ch);
            }
        }
        return out;
    }

    std::vector<char *> MakeArgv(std::vector<std::string> &storage)
    {
        std::vector<char *> argv;
        argv.reserve(storage.size());
        for (auto &arg : storage) {
            argv.push_back(arg.data());
        }
        return argv;
    }

} // namespace

// ============================================================================
// CommandShell Built-ins: mem.dump and mem.trim
// ============================================================================

TEST(MemoryStage4FrameworkTest, CommandShellMemCommandsRegisteredAndDiscoverable)
{
    sky::CommandShell shell;

    const auto *dumpEntry = sky::CommandRegistry::Get()->FindCommand("mem.dump");
    ASSERT_NE(dumpEntry, nullptr);
    EXPECT_EQ(dumpEntry->name, "mem.dump");
    EXPECT_EQ(dumpEntry->category, "mem");
    EXPECT_FALSE(dumpEntry->desc.empty());

    const auto *trimEntry = sky::CommandRegistry::Get()->FindCommand("mem.trim");
    ASSERT_NE(trimEntry, nullptr);
    EXPECT_EQ(trimEntry->name, "mem.trim");
    EXPECT_EQ(trimEntry->category, "mem");
    EXPECT_FALSE(trimEntry->desc.empty());

    const auto helpCat = shell.Execute("help mem");
    EXPECT_EQ(helpCat.status, sky::CommandResult::Status::OK);
    EXPECT_NE(helpCat.output.find("mem.dump"), std::string::npos);
    EXPECT_NE(helpCat.output.find("mem.trim"), std::string::npos);

    const auto helpDump = shell.Execute("help mem.dump");
    EXPECT_EQ(helpDump.status, sky::CommandResult::Status::OK);
    EXPECT_NE(helpDump.output.find("mem.dump"), std::string::npos);

    const auto helpTrim = shell.Execute("help mem.trim");
    EXPECT_EQ(helpTrim.status, sky::CommandResult::Status::OK);
    EXPECT_NE(helpTrim.output.find("mem.trim"), std::string::npos);

    const auto findMem = shell.Execute("find mem");
    EXPECT_EQ(findMem.status, sky::CommandResult::Status::OK);
    EXPECT_NE(findMem.output.find("mem.dump"), std::string::npos);
    EXPECT_NE(findMem.output.find("mem.trim"), std::string::npos);

    const auto matches   = sky::CommandRegistry::Get()->FindByPrefix("mem.");
    bool       foundDump = false;
    bool       foundTrim = false;
    for (const auto &match : matches) {
        if (match.cmd != nullptr && match.cmd->name == "mem.dump") {
            foundDump = true;
        }
        if (match.cmd != nullptr && match.cmd->name == "mem.trim") {
            foundTrim = true;
        }
    }
    EXPECT_TRUE(foundDump);
    EXPECT_TRUE(foundTrim);
}

TEST(MemoryStage4FrameworkTest, CommandShellMemDumpDefaultByModuleAndByTag)
{
    sky::CommandShell shell;

    // Allocate a tagged block so tag dump output has live activity under custom memory.
    ScopedMemoryBlock taggedBlock(65536u, 64u, sky::MemoryTag::Navigation);
    ASSERT_NE(taggedBlock.ptr, nullptr);
    std::memset(taggedBlock.ptr, 0x3C, 65536u);
    sky::MemoryManager::TickFrame();

    const std::string refModule = sky::MemoryManager::FormatDump(false);
    const std::string refTag    = sky::MemoryManager::FormatDump(true);
    ASSERT_FALSE(refModule.empty());
    ASSERT_FALSE(refTag.empty());

    const auto resDefault = shell.Execute("mem.dump");
    const auto resModule  = shell.Execute("mem.dump by_module");
    const auto resTag     = shell.Execute("mem.dump by_tag");
    const auto resSpaces  = shell.Execute("   mem.dump   by_tag   ");

    EXPECT_EQ(resDefault.status, sky::CommandResult::Status::OK);
    EXPECT_EQ(resModule.status, sky::CommandResult::Status::OK);
    EXPECT_EQ(resTag.status, sky::CommandResult::Status::OK);
    EXPECT_EQ(resSpaces.status, sky::CommandResult::Status::OK);

    EXPECT_FALSE(resDefault.output.empty());
    EXPECT_FALSE(resModule.output.empty());
    EXPECT_FALSE(resTag.output.empty());
    EXPECT_FALSE(resSpaces.output.empty());

#if SKY_USE_CUSTOM_MEMORY
    EXPECT_EQ(FirstLineWithoutDigits(resDefault.output), FirstLineWithoutDigits(refModule));
    EXPECT_EQ(FirstLineWithoutDigits(resModule.output), FirstLineWithoutDigits(refModule));
    EXPECT_EQ(FirstLineWithoutDigits(resTag.output), FirstLineWithoutDigits(refTag));
    EXPECT_EQ(FirstLineWithoutDigits(resSpaces.output), FirstLineWithoutDigits(refTag));

    // When FormatDump distinguishes by_tag from by_module via tag names, mem.dump must honor the requested mode.
    if (refTag.find("Navigation") != std::string::npos && refModule.find("Navigation") == std::string::npos) {
        EXPECT_NE(resTag.output.find("Navigation"), std::string::npos);
        EXPECT_NE(resSpaces.output.find("Navigation"), std::string::npos);
        EXPECT_EQ(resDefault.output.find("Navigation"), std::string::npos);
        EXPECT_EQ(resModule.output.find("Navigation"), std::string::npos);
    }
#else
    EXPECT_NE(resDefault.output.find("SkyMemory disabled"), std::string::npos);
    EXPECT_NE(resModule.output.find("SkyMemory disabled"), std::string::npos);
    EXPECT_NE(resTag.output.find("SkyMemory disabled"), std::string::npos);
    EXPECT_NE(resSpaces.output.find("SkyMemory disabled"), std::string::npos);
#endif
}

TEST(MemoryStage4FrameworkTest, CommandShellMemDumpInvalidArgsReturnUsageError)
{
    sky::CommandShell shell;

    const std::vector<std::string_view> invalidInputs = {
        "mem.dump bogus",
        "mem.dump by_module extra",
        "mem.dump by_tag extra",
        "mem.dump BY_TAG",
        "mem.dump BY_MODULE",
        "mem.dump a b c",
    };

    for (const auto input : invalidInputs) {
        const auto result = shell.Execute(input);
        EXPECT_EQ(result.status, sky::CommandResult::Status::ERROR) << "input=" << input;
        EXPECT_NE(result.output.find("Usage: mem.dump [by_module|by_tag]"), std::string::npos)
            << "input=" << input << " output=" << result.output;
    }
}

TEST(MemoryStage4FrameworkTest, CommandShellMemTrimDefaultForceAndReclaimListener)
{
    sky::CommandShell     shell;
    ProbeReclaimListener  listener;
    ScopedReclaimListener listenerGuard(&listener);

    // Stage idle 64 KiB chunks so trimming has real pool state to operate on.
    std::vector<void *> chunks;
    chunks.reserve(16u);
    for (size_t i = 0; i < 16u; ++i) {
        void *chunk = sky::MemoryManager::AllocChunk(SKY_MEM_CHUNK_64K, sky::MemoryTag::Core);
        ASSERT_NE(chunk, nullptr);
        std::memset(chunk, 0x5A, 64u);
        chunks.push_back(chunk);
    }
    for (void *chunk : chunks) {
        sky::MemoryManager::FreeChunk(chunk, SKY_MEM_CHUNK_64K, sky::MemoryTag::Core);
    }

    const auto highResult = shell.Execute("mem.trim");
    EXPECT_EQ(highResult.status, sky::CommandResult::Status::OK);
    EXPECT_FALSE(highResult.output.empty());
    EXPECT_EQ(listener.criticalCalls.load(), 0u);

    const auto forceResult = shell.Execute("mem.trim force");
    EXPECT_EQ(forceResult.status, sky::CommandResult::Status::OK);
    EXPECT_FALSE(forceResult.output.empty());

    const auto spacedForceResult = shell.Execute("  mem.trim   force  ");
    EXPECT_EQ(spacedForceResult.status, sky::CommandResult::Status::OK);
    EXPECT_FALSE(spacedForceResult.output.empty());

#if SKY_USE_CUSTOM_MEMORY
    EXPECT_EQ(listener.criticalCalls.load(), 2u);
    EXPECT_EQ(listener.lastLevel.load(), static_cast<uint32_t>(SKY_MEM_PRESSURE_CRITICAL));
#else
    EXPECT_EQ(listener.criticalCalls.load(), 0u);
    EXPECT_EQ(listener.totalCalls.load(), 0u);
#endif
}

TEST(MemoryStage4FrameworkTest, CommandShellMemTrimInvalidArgsReturnUsageError)
{
    sky::CommandShell     shell;
    ProbeReclaimListener  listener;
    ScopedReclaimListener listenerGuard(&listener);

    const std::vector<std::string_view> invalidInputs = {
        "mem.trim bogus",
        "mem.trim force extra",
        "mem.trim FORCE",
        "mem.trim high",
        "mem.trim critical",
        "mem.trim a b",
    };

    for (const auto input : invalidInputs) {
        const auto result = shell.Execute(input);
        EXPECT_EQ(result.status, sky::CommandResult::Status::ERROR) << "input=" << input;
        EXPECT_NE(result.output.find("Usage: mem.trim [force]"), std::string::npos)
            << "input=" << input << " output=" << result.output;
    }
    EXPECT_EQ(listener.totalCalls.load(), 0u);
}

TEST(MemoryStage4FrameworkTest, CommandShellExecFileRunsMemDumpAndMemTrim)
{
    const auto     cfgPath = std::filesystem::temp_directory_path() / "sky_memory_stage4_commands.cfg";
    ScopedTempFile tempCfg(cfgPath);
    {
        std::ofstream out(cfgPath);
        ASSERT_TRUE(out.is_open());
        out << "// Batch 4a memory commands script\n";
        out << "mem.dump\n";
        out << "mem.dump by_module\n";
        out << "mem.dump by_tag\n";
        out << "mem.trim\n";
        out << "mem.trim force\n";
    }

    sky::CommandShell     shell;
    ProbeReclaimListener  listener;
    ScopedReclaimListener listenerGuard(&listener);

    const auto result = shell.ExecFile(cfgPath.string());
    EXPECT_EQ(result.status, sky::CommandResult::Status::OK);
    EXPECT_NE(result.output.find("5 commands"), std::string::npos);

#if SKY_USE_CUSTOM_MEMORY
    EXPECT_EQ(listener.criticalCalls.load(), 1u);
#else
    EXPECT_EQ(listener.criticalCalls.load(), 0u);
#endif
}

// ============================================================================
// Application Integration: --mem-stomp Before PreInit & TickFrame In Loop
// ============================================================================

TEST(MemoryStage4FrameworkTest, ApplicationInitMemStompFlagEnablesBeforePreInit)
{
    ScopedStompGuardReset stompReset;
    ASSERT_FALSE(sky::MemoryManager::IsStompGuardEnabled());

    StompProbeApplication app(true);
    ScopedAppShutdown     shutdownGuard(&app);

    std::vector<std::string> args = {"FrameworkTest", "--mem-stomp"};
    auto                     argv = MakeArgv(args);
    ASSERT_TRUE(app.Init(static_cast<int>(argv.size()), argv.data()));

    EXPECT_TRUE(app.preInitCalled);
    EXPECT_TRUE(app.postInitCalled);

#if SKY_USE_CUSTOM_MEMORY
    EXPECT_TRUE(app.stompEnabledInPreInit);
    EXPECT_TRUE(app.stompEnabledInPostInit);
    EXPECT_TRUE(sky::MemoryManager::IsStompGuardEnabled());

    ScopedMemoryBlock block(256u, 64u, sky::MemoryTag::Core);
    ASSERT_NE(block.ptr, nullptr);
    std::memset(block.ptr, 0x77, 256u);
    block.Reset();
#else
    EXPECT_FALSE(app.stompEnabledInPreInit);
    EXPECT_FALSE(app.stompEnabledInPostInit);
    EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());
#endif

    app.Shutdown();
}

TEST(MemoryStage4FrameworkTest, ApplicationInitMemStompFlagAmongOtherArgsAndPreInitFailure)
{
    ScopedStompGuardReset stompReset;

    // Flag placed after unrelated arguments must still take effect before PreInit.
    {
        sky::MemoryManager::SetStompGuardEnabled(false);
        StompProbeApplication app(true);
        ScopedAppShutdown     shutdownGuard(&app);

        std::vector<std::string> args = {"FrameworkTest", "--unused-flag", "value", "--mem-stomp", "--trailing"};
        auto                     argv = MakeArgv(args);
        ASSERT_TRUE(app.Init(static_cast<int>(argv.size()), argv.data()));

        EXPECT_TRUE(app.preInitCalled);
#if SKY_USE_CUSTOM_MEMORY
        EXPECT_TRUE(app.stompEnabledInPreInit);
        EXPECT_TRUE(sky::MemoryManager::IsStompGuardEnabled());
#else
        EXPECT_FALSE(app.stompEnabledInPreInit);
        EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());
#endif
        app.Shutdown();
    }

    // Even when PreInit fails, stomp guard must already have been enabled before PreInit ran.
    {
        sky::MemoryManager::SetStompGuardEnabled(false);
        StompProbeApplication app(false);
        ScopedAppShutdown     shutdownGuard(&app);

        std::vector<std::string> args = {"FrameworkTest", "--mem-stomp"};
        auto                     argv = MakeArgv(args);
        EXPECT_FALSE(app.Init(static_cast<int>(argv.size()), argv.data()));

        EXPECT_TRUE(app.preInitCalled);
        EXPECT_FALSE(app.postInitCalled);
#if SKY_USE_CUSTOM_MEMORY
        EXPECT_TRUE(app.stompEnabledInPreInit);
#else
        EXPECT_FALSE(app.stompEnabledInPreInit);
#endif
        app.Shutdown();
    }
}

TEST(MemoryStage4FrameworkTest, ApplicationInitWithoutMemStompLeavesStompGuardDisabled)
{
    ScopedStompGuardReset stompReset;

    // Prefix/near-match arguments must not falsely enable stomp guard.
    {
        StompProbeApplication app(true);
        ScopedAppShutdown     shutdownGuard(&app);

        std::vector<std::string> args = {"FrameworkTest", "--mem-stomp-extra", "--mem-stom", "mem-stomp"};
        auto                     argv = MakeArgv(args);
        ASSERT_TRUE(app.Init(static_cast<int>(argv.size()), argv.data()));

        EXPECT_TRUE(app.preInitCalled);
        EXPECT_FALSE(app.stompEnabledInPreInit);
        EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());
        app.Shutdown();
    }

    // Zero arguments (argc == 0, argv == nullptr) must succeed safely with stomp guard disabled.
    {
        StompProbeApplication app(true);
        ScopedAppShutdown     shutdownGuard(&app);

        ASSERT_TRUE(app.Init(0, nullptr));
        EXPECT_TRUE(app.preInitCalled);
        EXPECT_FALSE(app.stompEnabledInPreInit);
        EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());
        app.Shutdown();
    }
}

TEST(MemoryStage4FrameworkTest, ApplicationLoopActiveFrameTicksMemoryManagerAndUpdatesBudgetCpuRam)
{
    ScopedStompGuardReset stompReset;
    if (!EnsurePlatformReady()) {
        GTEST_SKIP() << "Platform::Init({}) requires a desktop host";
    }

    LoopProbeApplication app;
    ScopedAppShutdown    shutdownGuard(&app);

    std::vector<std::string> args = {"FrameworkTest"};
    auto                     argv = MakeArgv(args);
    ASSERT_TRUE(app.Init(static_cast<int>(argv.size()), argv.data()));

    if (!sky::Platform::Get()->IsFrameActive()) {
        app.Loop();
        GTEST_SKIP() << "Platform frame is inactive on this host";
    }

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    // Warm up one active frame, then ensure BudgetRootNames::CPU_RAM exists without polluting pre-existing pools.
    app.Loop();
    ASSERT_EQ(app.tickCount, 1u);

    ScopedCpuRamPool cpuRamPoolGuard;
    cpuRamPoolGuard.EnsureExists();

    // Tick one baseline frame so CPU_RAM reflects current live memory.
    app.Loop();
    ASSERT_EQ(app.tickCount, 2u);

    auto      *budget       = sky::BudgetRegistry::Get();
    const auto baselineSnap = budget->GetSnapshot(sky::BudgetRootNames::CPU_RAM);
    ASSERT_TRUE(baselineSnap.has_value());
    const uint64_t baselineCpuRam     = baselineSnap->used;
    const uint64_t baselineFoldedLive = sky::MemoryManager::GetGlobalStats(false).totalLiveBytes;

    constexpr size_t  kProbeBytes = 4u * 1024u * 1024u;
    ScopedMemoryBlock probe(kProbeBytes, 64u, sky::MemoryTag::Core);
    ASSERT_NE(probe.ptr, nullptr);
    for (size_t offset = 0; offset < kProbeBytes; offset += 4096u) {
        static_cast<uint8_t *>(probe.ptr)[offset] = 0x5Au;
    }

    // Before Application::Loop() ticks, Alloc alone must not have synced BudgetRegistry::CPU_RAM.
    const auto beforeLoopSnap = budget->GetSnapshot(sky::BudgetRootNames::CPU_RAM);
    ASSERT_TRUE(beforeLoopSnap.has_value());
    EXPECT_LT(beforeLoopSnap->used, baselineCpuRam + (kProbeBytes / 2u));

    // Active frame tick must invoke MemoryManager::TickFrame(), folding stats and syncing CPU_RAM.
    app.Loop();
    EXPECT_EQ(app.tickCount, 3u);

    const auto afterAllocSnap = budget->GetSnapshot(sky::BudgetRootNames::CPU_RAM);
    ASSERT_TRUE(afterAllocSnap.has_value());
    const uint64_t afterAllocFoldedLive = sky::MemoryManager::GetGlobalStats(false).totalLiveBytes;

    EXPECT_GE(afterAllocSnap->used, baselineCpuRam + (kProbeBytes / 2u));
    EXPECT_GE(afterAllocFoldedLive, baselineFoldedLive + (kProbeBytes / 2u));

    // Free probe block and tick another active frame; CPU_RAM usage must drop back down.
    probe.Reset();
    app.Loop();
    EXPECT_EQ(app.tickCount, 4u);

    const auto afterFreeSnap = budget->GetSnapshot(sky::BudgetRootNames::CPU_RAM);
    ASSERT_TRUE(afterFreeSnap.has_value());
    const uint64_t afterFreeFoldedLive = sky::MemoryManager::GetGlobalStats(false).totalLiveBytes;

    EXPECT_LE(afterFreeSnap->used + (kProbeBytes / 2u), afterAllocSnap->used);
    EXPECT_LE(afterFreeFoldedLive + (kProbeBytes / 2u), afterAllocFoldedLive);
#else
    for (uint32_t frame = 0; frame < 3u; ++frame) {
        ScopedMemoryBlock scratch(65536u, 64u, sky::MemoryTag::Core);
        ASSERT_NE(scratch.ptr, nullptr);
        std::memset(scratch.ptr, 0x22, 65536u);
        app.Loop();
    }
    EXPECT_EQ(app.preTickCount, 3u);
    EXPECT_EQ(app.tickCount, 3u);
#endif

    app.Shutdown();
}

TEST(MemoryStage4FrameworkTest, ApplicationLoopActiveFrameRespondsToCriticalRamPressure)
{
    ScopedStompGuardReset     stompReset;
    ScopedBudgetPressureReset pressureReset;
    if (!EnsurePlatformReady()) {
        GTEST_SKIP() << "Platform::Init({}) requires a desktop host";
    }

    LoopProbeApplication app;
    ScopedAppShutdown    shutdownGuard(&app);

    std::vector<std::string> args = {"FrameworkTest"};
    auto                     argv = MakeArgv(args);
    ASSERT_TRUE(app.Init(static_cast<int>(argv.size()), argv.data()));

    if (!sky::Platform::Get()->IsFrameActive()) {
        app.Loop();
        GTEST_SKIP() << "Platform frame is inactive on this host";
    }

    auto *budget = sky::BudgetRegistry::Get();

    sky::BudgetPressureState nominalState = budget->GetPressureState();
    nominalState.ramPressure              = sky::BudgetPressureLevel::NOMINAL;
    budget->SetPressureState(nominalState);
    app.Loop();

    ProbeReclaimListener  listener;
    ScopedReclaimListener listenerGuard(&listener);

    sky::BudgetPressureState criticalState = nominalState;
    criticalState.ramPressure              = sky::BudgetPressureLevel::CRITICAL;
    budget->SetPressureState(criticalState);

    app.Loop();

#if SKY_USE_CUSTOM_MEMORY
    EXPECT_GE(listener.criticalCalls.load(), 1u);
    EXPECT_EQ(listener.lastLevel.load(), static_cast<uint32_t>(SKY_MEM_PRESSURE_CRITICAL));
#else
    EXPECT_EQ(listener.criticalCalls.load(), 0u);
    EXPECT_EQ(app.tickCount, 2u);
#endif

    app.Shutdown();
}
