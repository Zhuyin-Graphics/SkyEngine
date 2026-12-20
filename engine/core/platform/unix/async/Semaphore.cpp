//
// Created by Zach Lee on 2023/6/1.
//

#include <core/async/Semaphore.h>

#include <cerrno>
#include <semaphore.h>

namespace sky {

    Semaphore::Semaphore(int initial)
    {
        // Use POSIX sem_t instead of libstdc++ std::counting_semaphore (GCC PR 104928 futex lost wakeup).
        auto              *sem   = new sem_t{};
        const unsigned int count = initial > 0 ? static_cast<unsigned int>(initial) : 0u;
        if (sem_init(sem, 0, count) != 0) {
            delete sem;
            handle = nullptr;
            return;
        }
        handle = sem;
    }

    Semaphore::~Semaphore()
    {
        if (handle != nullptr) {
            auto *sem = static_cast<sem_t *>(handle);
            sem_destroy(sem);
            delete sem;
            handle = nullptr;
        }
    }

    void Semaphore::Wait()
    {
        if (handle == nullptr) {
            return;
        }
        auto *sem = static_cast<sem_t *>(handle);
        while (sem_wait(sem) == -1 && errno == EINTR) {
        }
    }

    void Semaphore::Signal(int32_t count)
    {
        if (handle == nullptr || count <= 0) {
            return;
        }
        auto *sem = static_cast<sem_t *>(handle);
        for (int32_t i = 0; i < count; ++i) {
            if (sem_post(sem) != 0) {
                break;
            }
        }
    }

} // namespace sky
