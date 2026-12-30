//
// Created by blues on 2026/3/29.
//

#pragma once

#include <aurora/rhi/Device.h>
#include <aurora/rhi/SubmissionResult.h>
#include <aurora/rhi/VulkanConfig.h>
#include <core/environment/Environment.h>
#include <core/environment/Singleton.h>
#include <core/util/DynamicModule.h>
#include <memory>
#include <mutex>
#include <string>
#include <variant>

namespace sky::aurora {

    class Instance : public Singleton<Instance> {
    public:
        Instance() = default;
        ~Instance() override;

        struct Descriptor {
            std::string  appName;
            std::string  engineName;
            bool         enableDebugLayer;
            API          api;
            VulkanConfig vulkan;
            DeviceInit   device;
        };

        class Impl {
        public:
            Impl()          = default;
            virtual ~Impl() = default;

            // Attaches the host process Environment when the backend DLL carries its own Core copy.
            virtual void AttachEnvironment(Environment *env)
            {
                if (env != nullptr && Environment::TryGet() != env) {
                    Environment::Attach(env);
                }
            }
            virtual bool    Init(const Descriptor &)         = 0;
            virtual Device *CreateDevice(const DeviceInit &) = 0;
        };

        class DeviceSession {
        public:
            ~DeviceSession();
            Device *GetDevice() const noexcept;
            DeviceSession(const DeviceSession &)            = delete;
            DeviceSession &operator=(const DeviceSession &) = delete;

        private:
            friend class Instance;
            explicit DeviceSession(Instance &);
            Instance &owner;
        };
        // Exclusive against other active sessions; destroy context/resources before releasing the session.
        std::variant<GpuError, std::unique_ptr<DeviceSession>> Acquire(const Descriptor &);

        Device *GetDevice() const
        {
            return device;
        }

    private:
        bool                           Load(const Descriptor &);
        void                           Reset();
        std::mutex                     mutex;
        bool                           claimed   = false;
        Device                        *device    = nullptr;
        std::unique_ptr<Impl>          impl;
        std::unique_ptr<DynamicModule> dynModule;
    };

} // namespace sky::aurora
