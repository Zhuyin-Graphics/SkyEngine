//
// Shared child pointer routing for layout containers (see StackPanel/DockPanel/GridPanel/Overlay).
//

#pragma once

#include <ui/UIElement.h>
#include <ui/UIEvent.h>

#include <vector>

namespace sky::ui {

    // Routes a parent-space pointer event to children in reverse z-order, respecting ancestor clips unless captured.
    // Clears `captured` before UP dispatch; `capturedPointerId` pins direct capture to the originating DOWN pointer.
    UIEventResult RouteChildPointer(const std::vector<UIElementPtr> &children,
                                    UIElement                      *&captured,
                                    const UIPointerEvent            &event,
                                    bool                             topmostFirst,
                                    uint32_t                        *capturedPointerId = nullptr);

    // Releases the parent's direct capture before notifying the child.
    void CancelChildPointer(UIElement *&captured, uint32_t pointerId);

} // namespace sky::ui
