//
// Created on 2026/09/23.
//

#pragma once

#include <physics/IPhysicsBackend.h>

#include <core/environment/Singleton.h>

#include <memory>

namespace sky::phy {

    // Process-wide singleton registry for the single active physics backend (stored in Environment across DLLs).
    class PhysicsBackendRegistry : public Singleton<PhysicsBackendRegistry> {
    public:
        static PhysicsBackendRegistry &Get();

        // Takes ownership of the backend. Shuts down and releases any previously registered backend.
        bool Register(std::unique_ptr<IPhysicsBackend> backend);
        void Unregister();

        bool HasBackend() const
        {
            return backend != nullptr;
        }
        const PhysicsBackendCaps *GetCaps() const;

        // True when the active backend advertises support for the requested math mode.
        bool IsModeAvailable(PhysicsMathMode mode) const;

        // Returns nullptr when no backend is registered or the mode is unavailable.
        IPhysicsWorld *CreateWorld(const PhysicsWorldDesc &desc);
        void           DestroyWorld(IPhysicsWorld *world);

    private:
        friend class Singleton<PhysicsBackendRegistry>;

        PhysicsBackendRegistry() = default;

        std::unique_ptr<IPhysicsBackend> backend;
    };

} // namespace sky::phy
