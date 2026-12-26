//
// Created on 2026/12/23.
//

#pragma once

namespace sky {
    class SerializationContext;
} // namespace sky

namespace sky::phy {

    // Sole process-once metadata owner for physics assets, persistent component schemas, and subsystem config.
    void RegisterPhysicsMetadata(SerializationContext *context);

} // namespace sky::phy
