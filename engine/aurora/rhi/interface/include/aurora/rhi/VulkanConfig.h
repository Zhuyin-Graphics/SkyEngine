#pragma once

#include <cstdint>

namespace sky::aurora {
    enum class VulkanBindingMode : uint8_t {
        AUTO = 0,
        DESCRIPTOR_HEAP,
        DESCRIPTOR_SET,
        END,
    };

    constexpr bool IsValidVulkanBindingMode(VulkanBindingMode mode) noexcept
    {
        return mode < VulkanBindingMode::END;
    }

    struct VulkanConfig {
        bool              dynamicRendering = true;
        VulkanBindingMode bindingMode      = VulkanBindingMode::AUTO;
    };
} // namespace sky::aurora
