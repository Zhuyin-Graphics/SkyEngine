//
// Metal hard limits and binding-slot layout constants.
//

#pragma once

#include <aurora/rhi/Core.h>

namespace sky::aurora {

    // Metal guarantees 31 buffer argument slots per stage (indices 0..30).
    inline constexpr uint32_t METAL_MAX_BUFFER_SLOTS  = 31;
    inline constexpr uint32_t METAL_MAX_TEXTURE_SLOTS = 128;
    inline constexpr uint32_t METAL_MAX_SAMPLER_SLOTS = 16;

    // Reserved bindless GPU handle table argument buffer slots per stage.
    inline constexpr uint32_t METAL_BINDLESS_VS_RESOURCE_BUFFER_SLOT    = 13;
    inline constexpr uint32_t METAL_BINDLESS_VS_SAMPLER_BUFFER_SLOT     = 14;
    inline constexpr uint32_t METAL_BINDLESS_FS_CS_RESOURCE_BUFFER_SLOT = 29;
    inline constexpr uint32_t METAL_BINDLESS_FS_CS_SAMPLER_BUFFER_SLOT  = 30;

    // Vertex input binding i uses BASE + i; reflected vertex-stage buffers must stay below bindless slots.
    inline constexpr uint32_t METAL_VERTEX_BUFFER_SLOT_BASE = METAL_MAX_BUFFER_SLOTS - MAX_VERTEX_BINDINGS; // 15

} // namespace sky::aurora
