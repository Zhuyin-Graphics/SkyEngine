//
// Created on 2026/12/21.
//

#pragma once

#include <memory>
#include <optional>
#include <water/WaterRendering.h>

namespace sky::water {
    class WaterEditorService final : public std::enable_shared_from_this<WaterEditorService> {
    public:
        bool Register();
        void Unregister();
        void Deactivate();

        bool IsActive() const noexcept
        {
            return active;
        }
        bool IsRegistered() const noexcept
        {
            return registered;
        }

        void                          SetDebugViewOverride(std::optional<WaterDebugView> view) noexcept;
        std::optional<WaterDebugView> GetDebugViewOverride() const noexcept;
        void                          CycleDebugView() noexcept;

    private:
        bool active     = true;
        bool registered = false;
    };
} // namespace sky::water
