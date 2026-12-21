//
// Created on 2026/12/20.
//

#pragma once

#include <core/platform/Platform.h>
#include <stddef.h>
#include <stdint.h>

#ifndef SKY_USE_CUSTOM_MEMORY
    #define SKY_USE_CUSTOM_MEMORY 1
#endif

#if !SKY_USE_CUSTOM_MEMORY || defined(SKY_MEMORY_STATIC) || defined(SKY_MODULE_STATIC)
    #define SKY_MEMORY_API
#elif defined(SKY_MEMORY_EXPORTS)
    #define SKY_MEMORY_API SKY_EXPORT
#else
    #define SKY_MEMORY_API SKY_IMPORT
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SKY_MEM_MAX_MODULES     = 256,
    SKY_MEM_MAX_TAGS        = 64,
    SKY_MEM_TAG_STACK_DEPTH = 16,
    SKY_MEM_CHUNK_64K       = 65536,
    SKY_MEM_CHUNK_256K      = 262144
};

typedef enum SkyMemPressureLevel {
    SKY_MEM_PRESSURE_NOMINAL  = 0,
    SKY_MEM_PRESSURE_ELEVATED = 1,
    SKY_MEM_PRESSURE_HIGH     = 2,
    SKY_MEM_PRESSURE_CRITICAL = 3,
    SKY_MEM_PRESSURE_END      = 4
} SkyMemPressureLevel;

typedef struct SkyMemBucketStats {
    uint64_t liveBytes;
    uint64_t peakBytes;
    uint64_t allocCount;
    uint64_t freeCount;
} SkyMemBucketStats;

typedef struct SkyMemGlobalStats {
    uint64_t totalLiveBytes;
    uint64_t totalPeakBytes;
    uint64_t totalAllocCount;
    uint64_t totalFreeCount;
    uint64_t chunkPoolHotBytes;
    uint64_t chunkPoolColdBytes;
    uint64_t chunkPoolInUseBytes;
    uint64_t largeLiveBytes;
    uint32_t registeredModuleCount;
    uint32_t registeredTagCount;
} SkyMemGlobalStats;

typedef void (*SkyMemThreadDetachFn)(void *userData);
typedef void (*SkyMemReclaimFn)(SkyMemPressureLevel level, void *userData);

#if SKY_USE_CUSTOM_MEMORY
// General heap C-ABI (always backed by the process-wide SkyMemory anchor).
SKY_MEMORY_API void  *SkyMem_Alloc(size_t size, size_t alignment, uint8_t moduleId, uint8_t tagId);
SKY_MEMORY_API void  *SkyMem_Realloc(void *ptr, size_t newSize, size_t alignment, uint8_t moduleId, uint8_t tagId);
SKY_MEMORY_API void   SkyMem_Free(void *ptr);
SKY_MEMORY_API size_t SkyMem_UsableSize(const void *ptr);

// Used by generated per-target operator new stubs; performs OOM trim-and-retry and aborts on failure.
SKY_MEMORY_API void *SkyMem_OperatorNew(size_t size, size_t alignment, uint8_t moduleId);

// Aligned 64 KiB / 256 KiB chunk pool C-ABI shared by L2 arenas and object pools.
SKY_MEMORY_API void *SkyMem_AllocChunk(size_t chunkBytes, uint8_t moduleId, uint8_t tagId);
SKY_MEMORY_API void  SkyMem_FreeChunk(void *chunk, size_t chunkBytes, uint8_t moduleId, uint8_t tagId);

// Module and tag registry (O(1) lookup, fixed 256 modules / 64 tags).
SKY_MEMORY_API uint8_t     SkyMem_RegisterModule(const char *name);
SKY_MEMORY_API const char *SkyMem_GetModuleName(uint8_t moduleId);
SKY_MEMORY_API uint8_t     SkyMem_RegisterTag(const char *name);
SKY_MEMORY_API const char *SkyMem_GetTagName(uint8_t tagId);

// Per-thread tag scope stack (0-lock TLS).
SKY_MEMORY_API void    SkyMem_PushTag(uint8_t tagId);
SKY_MEMORY_API void    SkyMem_PopTag(void);
SKY_MEMORY_API uint8_t SkyMem_CurrentTag(void);

// Thread lifecycle & stat folding.
SKY_MEMORY_API uint32_t SkyMem_GetThreadSlotId(void);
SKY_MEMORY_API void    *SkyMem_GetThreadUserData(void);
SKY_MEMORY_API void     SkyMem_SetThreadUserData(void *userData, SkyMemThreadDetachFn destructor);
SKY_MEMORY_API void     SkyMem_FlushCurrentThread(void);
SKY_MEMORY_API uint32_t SkyMem_RegisterThreadDetachHook(SkyMemThreadDetachFn fn, void *userData);
SKY_MEMORY_API void     SkyMem_UnregisterThreadDetachHook(uint32_t hookId);

// Frame-boundary stats folding, querying, trimming, and diagnostics.
SKY_MEMORY_API void     SkyMem_FoldStats(void);
SKY_MEMORY_API void     SkyMem_GetGlobalStats(SkyMemGlobalStats *outStats);
SKY_MEMORY_API int      SkyMem_GetModuleStats(uint8_t moduleId, SkyMemBucketStats *outStats);
SKY_MEMORY_API int      SkyMem_GetTagStats(uint8_t tagId, SkyMemBucketStats *outStats);
SKY_MEMORY_API uint64_t SkyMem_Trim(SkyMemPressureLevel level);

// Reclaim listeners & stomp page-guard debug toggle.
SKY_MEMORY_API uint32_t SkyMem_RegisterReclaimListener(SkyMemReclaimFn fn, void *userData);
SKY_MEMORY_API void     SkyMem_UnregisterReclaimListener(uint32_t listenerId);
SKY_MEMORY_API void     SkyMem_SetStompGuardEnabled(int enabled);
SKY_MEMORY_API int      SkyMem_IsStompGuardEnabled(void);
#endif // SKY_USE_CUSTOM_MEMORY

#ifdef __cplusplus
} // extern "C"
#endif
