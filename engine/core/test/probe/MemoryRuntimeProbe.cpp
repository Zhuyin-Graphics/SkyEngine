//
// Created on 2026/12/20.
//

#include <core/memory/MemoryRuntime.h>
#include <core/platform/Platform.h>

#include <cstdint>
#include <cstring>
#include <new>
#include <string>

namespace {
    struct alignas(64) ProbeOverAligned {
        uint64_t payload[8]{};
    };
} // namespace

extern "C" {

SKY_EXPORT uint8_t MemoryRuntimeProbe_GetModuleId()
{
    return SkyMem_RegisterModule("MemoryRuntimeProbe");
}

SKY_EXPORT void *MemoryRuntimeProbe_SkyAlloc(size_t size, size_t alignment)
{
    const uint8_t modId = SkyMem_RegisterModule("MemoryRuntimeProbe");
    void         *ptr   = SkyMem_Alloc(size, alignment, modId, 0);
    if (ptr != nullptr && size > 0) {
        std::memset(ptr, 0xAB, size);
    }
    return ptr;
}

SKY_EXPORT void MemoryRuntimeProbe_SkyFree(void *ptr)
{
    SkyMem_Free(ptr);
}

SKY_EXPORT void *MemoryRuntimeProbe_NewBytes(size_t size)
{
    auto *ptr = static_cast<uint8_t *>(::operator new(size));
    if (ptr != nullptr && size > 0) {
        std::memset(ptr, 0xAB, size);
    }
    return ptr;
}

SKY_EXPORT void *MemoryRuntimeProbe_NewAlign64()
{
    auto *obj       = new ProbeOverAligned();
    obj->payload[0] = 0x1122334455667788ULL;
    obj->payload[7] = 0x8877665544332211ULL;
    return obj;
}

SKY_EXPORT void *MemoryRuntimeProbe_NewString(size_t len)
{
    return new std::string(len, 'Z');
}

SKY_EXPORT void MemoryRuntimeProbe_DeleteBytes(void *ptr)
{
    ::operator delete(ptr);
}

} // extern "C"
