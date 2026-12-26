//
// Created on 2026/12/26.
//

#pragma once

namespace sky::ai {

    // Installs thread-safe custom Recast/Detour allocators backed by MemoryManager (MemoryTag::Navigation).
    void EnsureRecastMemoryHooksInstalled() noexcept;

} // namespace sky::ai
