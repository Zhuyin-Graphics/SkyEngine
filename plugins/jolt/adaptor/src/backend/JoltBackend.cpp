//
// Created on 2026/10/26.
//

#include "JoltBackend.h"
#include "JoltWorld.h"

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/Memory.h>
#include <Jolt/RegisterTypes.h>
#include <core/memory/Memory.h>
#include <jolt/PhysicsSystem.h>
#include <mutex>

namespace sky::phy {

    namespace {
#ifndef JPH_DISABLE_CUSTOM_ALLOCATOR
        void *JoltAllocate(size_t inSize)
        {
            return MemoryManager::Alloc(inSize, JPH_DEFAULT_ALLOCATE_ALIGNMENT, MemoryTag::Physics);
        }

        void *JoltReallocate(void *inBlock, size_t /*inOldSize*/, size_t inNewSize)
        {
            if (inNewSize == 0u) {
                MemoryManager::Free(inBlock);
                return nullptr;
            }
            return MemoryManager::Realloc(inBlock, inNewSize, JPH_DEFAULT_ALLOCATE_ALIGNMENT, MemoryTag::Physics);
        }

        void JoltFree(void *inBlock)
        {
            MemoryManager::Free(inBlock);
        }

        void *JoltAlignedAllocate(size_t inSize, size_t inAlignment)
        {
            const size_t align = inAlignment == 0u ? static_cast<size_t>(JPH_DEFAULT_ALLOCATE_ALIGNMENT) : inAlignment;
            return MemoryManager::Alloc(inSize, align, MemoryTag::Physics);
        }

        void JoltAlignedFree(void *inBlock)
        {
            MemoryManager::Free(inBlock);
        }
#endif

        void RegisterSkyJoltAllocator() noexcept
        {
#ifndef JPH_DISABLE_CUSTOM_ALLOCATOR
            JPH::Allocate        = &JoltAllocate;
            JPH::Reallocate      = &JoltReallocate;
            JPH::Free            = &JoltFree;
            JPH::AlignedAllocate = &JoltAlignedAllocate;
            JPH::AlignedFree     = &JoltAlignedFree;
#endif
        }

        struct JoltSdk {
            ~JoltSdk()
            {
                JPH::UnregisterTypes();
                delete JPH::Factory::sInstance;
                JPH::Factory::sInstance = nullptr;
            }
        };

        class JoltSdkState final {
        public:
            JoltSdkState() = default;

            std::mutex               debugMutex;
            std::shared_ptr<JoltSdk> Acquire()
            {
                std::lock_guard lock(mutex);
                if (auto existing = sdk.lock()) {
                    return existing;
                }
                if (JPH::Factory::sInstance != nullptr) {
                    return {};
                }
                SKY_MEM_TAG_SCOPE(MemoryTag::Physics);
                RegisterSkyJoltAllocator();
                JPH::Factory::sInstance = new JPH::Factory();
                JPH::RegisterTypes();
                auto created = std::shared_ptr<JoltSdk>(new JoltSdk(), [this](JoltSdk *state) {
                    std::lock_guard releaseLock(mutex);
                    delete state;
                });
                sdk          = created;
                return created;
            }

        private:
            std::mutex             mutex;
            std::weak_ptr<JoltSdk> sdk;
        };

        JoltSdkState &GetJoltSdkState()
        {
            // Static Jolt globals belong to this link image; SDK guards and callbacks must share that owner.
            static JoltSdkState state;
            return state;
        }
    } // namespace

    std::mutex &JoltDebugMutex()
    {
        return GetJoltSdkState().debugMutex;
    }

    JoltExecutor::JoltExecutor(uint32_t workers) : jobs(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, static_cast<int>(workers))
    {
    }

    std::shared_ptr<JoltExecutor> JoltSession::GetExecutor(uint32_t workers)
    {
        std::lock_guard lock(executorMutex);
        auto            result = executors[workers].lock();
        if (!result) {
            result             = std::make_shared<JoltExecutor>(workers);
            executors[workers] = result;
        }
        return result;
    }

    JoltBackend::JoltBackend()
    {
        caps.jobStepping         = true;
        caps.supportsCCD         = true;
        caps.supportsConstraints = true;
        caps.supportsCharacters  = true;
    }

    JoltBackend::~JoltBackend() = default;

    bool JoltBackend::Init()
    {
        if (session) {
            return true;
        }
        auto sdk = GetJoltSdkState().Acquire();
        if (!sdk) {
            status = {PhysicsError::InvalidState, "Jolt Factory has an unknown owner"};
            return false;
        }
        session      = std::make_shared<JoltSession>();
        session->sdk = std::move(sdk);
        status       = {};
        return true;
    }

    void JoltBackend::Shutdown()
    {
        session.reset();
    }
    const PhysicsBackendCaps &JoltBackend::GetCaps() const
    {
        return caps;
    }
    PhysicsStatus JoltBackend::GetLastStatus() const
    {
        return status;
    }

    IPhysicsWorld *JoltBackend::CreateWorld(const PhysicsWorldDesc &desc)
    {
        if (!session) {
            status = {PhysicsError::InvalidState, "Initialize the backend before creating a world"};
            return nullptr;
        }
        auto world = std::make_unique<JoltWorld>(session);
        status     = world->Init(desc);
        return status ? world.release() : nullptr;
    }

    void JoltBackend::DestroyWorld(IPhysicsWorld *world)
    {
        delete world;
    }

    std::unique_ptr<IPhysicsBackend> CreateJoltBackend()
    {
        return std::make_unique<JoltBackend>();
    }

} // namespace sky::phy
