//
// Created on 2026/12/20.
//

#include <core/memory/Memory.h>
#if SKY_USE_CUSTOM_MEMORY

    #include <core/budget/BudgetRegistry.h>
    #include <core/environment/Singleton.h>
    #include <core/profile/Profiler.h>

    #include <algorithm>
    #include <cstdio>
    #include <vector>

namespace sky {

    namespace {
        class CpuRamBudgetSync : public Singleton<CpuRamBudgetSync> {
        public:
            uint64_t lastReportedBytes = 0;
        };

        SkyMemPressureLevel ToMemPressure(BudgetPressureLevel level) noexcept
        {
            switch (level) {
            case BudgetPressureLevel::NOMINAL:  return SKY_MEM_PRESSURE_NOMINAL;
            case BudgetPressureLevel::ELEVATED: return SKY_MEM_PRESSURE_ELEVATED;
            case BudgetPressureLevel::HIGH:     return SKY_MEM_PRESSURE_HIGH;
            case BudgetPressureLevel::CRITICAL: return SKY_MEM_PRESSURE_CRITICAL;
            case BudgetPressureLevel::END:      break;
            }
            return SKY_MEM_PRESSURE_NOMINAL;
        }

        void ReclaimListenerTrampoline(SkyMemPressureLevel level, void *userData)
        {
            auto *listener = static_cast<IMemoryReclaimListener *>(userData);
            if (listener != nullptr) {
                listener->OnMemoryReclaim(level);
            }
        }
    } // namespace

    void MemoryManager::TickFrame() noexcept
    {
        SkyMem_FoldStats();

        SkyMemGlobalStats stats{};
        SkyMem_GetGlobalStats(&stats);

    #ifdef TRACY_ENABLE
        TracyPlot("Mem/CPU/LiveMiB", static_cast<double>(stats.totalLiveBytes) / (1024.0 * 1024.0));
        TracyPlot("Mem/CPU/ChunkHotMiB", static_cast<double>(stats.chunkPoolHotBytes) / (1024.0 * 1024.0));
        TracyPlot("Mem/CPU/LargeMiB", static_cast<double>(stats.largeLiveBytes) / (1024.0 * 1024.0));
    #endif

        auto *registry = BudgetRegistry::Get();
        if (registry == nullptr) {
            return;
        }

        const auto ramPool = registry->FindPool(BudgetRootNames::CPU_RAM);
        if (ramPool != INVALID_BUDGET_POOL) {
            auto      *sync = CpuRamBudgetSync::Get();
            const auto snap = registry->GetSnapshot(ramPool);
            // Reset delta anchor if BudgetRegistry was reset (e.g. between test cases).
            if (snap && snap->used < sync->lastReportedBytes) {
                sync->lastReportedBytes = snap->used;
            }

            if (stats.totalLiveBytes > sync->lastReportedBytes) {
                registry->TryConsume(ramPool, stats.totalLiveBytes - sync->lastReportedBytes, BudgetReservePolicy::EXEMPT);
                sync->lastReportedBytes = stats.totalLiveBytes;
            } else if (stats.totalLiveBytes < sync->lastReportedBytes) {
                registry->Release(ramPool, sync->lastReportedBytes - stats.totalLiveBytes);
                sync->lastReportedBytes = stats.totalLiveBytes;
            }
        }

        const auto pressure = ToMemPressure(registry->GetPressureState().ramPressure);
        if (pressure > SKY_MEM_PRESSURE_NOMINAL) {
            SkyMem_Trim(pressure);
        }
    }

    uint64_t MemoryManager::Trim(SkyMemPressureLevel level) noexcept
    {
        return SkyMem_Trim(level);
    }

    void MemoryManager::OnPlatformLowMemory(bool critical) noexcept
    {
        SkyMem_Trim(critical ? SKY_MEM_PRESSURE_CRITICAL : SKY_MEM_PRESSURE_HIGH);
    }

    SkyMemGlobalStats MemoryManager::GetGlobalStats(bool foldFirst) noexcept
    {
        if (foldFirst) {
            SkyMem_FoldStats();
        }
        SkyMemGlobalStats stats{};
        SkyMem_GetGlobalStats(&stats);
        return stats;
    }

    bool MemoryManager::GetModuleStats(uint8_t moduleId, SkyMemBucketStats &outStats) noexcept
    {
        return SkyMem_GetModuleStats(moduleId, &outStats) != 0;
    }

    bool MemoryManager::GetTagStats(MemoryTag tag, SkyMemBucketStats &outStats) noexcept
    {
        if (tag >= MemoryTag::END) {
            return false;
        }
        return SkyMem_GetTagStats(static_cast<uint8_t>(tag), &outStats) != 0;
    }

    uint8_t MemoryManager::RegisterCustomTag(const char *name) noexcept
    {
        return SkyMem_RegisterTag(name);
    }

    uint32_t MemoryManager::RegisterReclaimListener(IMemoryReclaimListener *listener) noexcept
    {
        if (listener == nullptr) {
            return 0;
        }
        return SkyMem_RegisterReclaimListener(&ReclaimListenerTrampoline, listener);
    }

    void MemoryManager::UnregisterReclaimListener(uint32_t listenerId) noexcept
    {
        SkyMem_UnregisterReclaimListener(listenerId);
    }

    void MemoryManager::SetStompGuardEnabled(bool enabled) noexcept
    {
        SkyMem_SetStompGuardEnabled(enabled ? 1 : 0);
    }

    bool MemoryManager::IsStompGuardEnabled() noexcept
    {
        return SkyMem_IsStompGuardEnabled() != 0;
    }

    std::string MemoryManager::FormatDump(bool byTag)
    {
        SkyMem_FoldStats();
        SkyMemGlobalStats global{};
        SkyMem_GetGlobalStats(&global);

        struct Row {
            const char       *name;
            SkyMemBucketStats stats;
        };

        std::vector<Row> rows;
        if (byTag) {
            rows.reserve(global.registeredTagCount);
            for (uint32_t i = 0; i < global.registeredTagCount; ++i) {
                SkyMemBucketStats bs{};
                if (SkyMem_GetTagStats(static_cast<uint8_t>(i), &bs) != 0 && (bs.liveBytes > 0 || bs.allocCount > 0)) {
                    rows.push_back(Row{SkyMem_GetTagName(static_cast<uint8_t>(i)), bs});
                }
            }
        } else {
            rows.reserve(global.registeredModuleCount);
            for (uint32_t i = 0; i < global.registeredModuleCount; ++i) {
                SkyMemBucketStats bs{};
                if (SkyMem_GetModuleStats(static_cast<uint8_t>(i), &bs) != 0 && (bs.liveBytes > 0 || bs.allocCount > 0)) {
                    rows.push_back(Row{SkyMem_GetModuleName(static_cast<uint8_t>(i)), bs});
                }
            }
        }

        std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
            if (a.stats.liveBytes != b.stats.liveBytes) {
                return a.stats.liveBytes > b.stats.liveBytes;
            }
            return std::string(a.name) < std::string(b.name);
        });

        std::string out;
        char        buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "SkyMemory (%s) | live=%.2f MiB peak=%.2f MiB large=%.2f MiB chunkHot=%.2f MiB chunkInUse=%.2f MiB\n",
                      byTag ? "by_tag" : "by_module",
                      static_cast<double>(global.totalLiveBytes) / (1024.0 * 1024.0),
                      static_cast<double>(global.totalPeakBytes) / (1024.0 * 1024.0),
                      static_cast<double>(global.largeLiveBytes) / (1024.0 * 1024.0),
                      static_cast<double>(global.chunkPoolHotBytes) / (1024.0 * 1024.0),
                      static_cast<double>(global.chunkPoolInUseBytes) / (1024.0 * 1024.0));
        out += buf;

        for (const auto &row : rows) {
            std::snprintf(buf, sizeof(buf),
                          "  %-32s live=%10llu B  peak=%10llu B  allocs=%llu  frees=%llu\n",
                          row.name,
                          static_cast<unsigned long long>(row.stats.liveBytes),
                          static_cast<unsigned long long>(row.stats.peakBytes),
                          static_cast<unsigned long long>(row.stats.allocCount),
                          static_cast<unsigned long long>(row.stats.freeCount));
            out += buf;
        }
        return out;
    }

} // namespace sky
#endif // SKY_USE_CUSTOM_MEMORY
