#pragma once

#include <aurora/backend/IRenderBackend.h>

#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace sky::aurora {

    inline bool IsDeviceLostError(const FrameError &error) noexcept
    {
        return error.code == FrameErrorCode::DEVICE_LOST || error.cause.code == GpuErrorCode::DEVICE_LOST;
    }

    // Shared weak-referenced teardown anchor so RAII handle owners never UAF after backend destruction.
    struct BackendLifetimeAnchor {
        std::mutex      mutex;
        IRenderBackend *backend = nullptr;

        explicit BackendLifetimeAnchor(IRenderBackend *b = nullptr) noexcept : backend(b) {}

        void Detach() noexcept
        {
            std::lock_guard lock(mutex);
            backend = nullptr;
        }
    };

    inline std::shared_ptr<const void> MakeOwnedBufferToken(const std::shared_ptr<BackendLifetimeAnchor> &anchor,
                                                            BufferHandle                                  handle,
                                                            std::function<bool()>                         claimRetire = {})
    {
        if (!anchor || !handle.IsValid()) {
            return {};
        }
        struct Token {
            std::weak_ptr<BackendLifetimeAnchor> weak;
            BufferHandle                         handle;
            std::function<bool()>                claimRetire;
            Token(const std::shared_ptr<BackendLifetimeAnchor> &a, BufferHandle h, std::function<bool()> cb) noexcept
                : weak(a), handle(h), claimRetire(std::move(cb))
            {
            }
            Token(const Token &)            = delete;
            Token &operator=(const Token &) = delete;
            ~Token()
            {
                if (auto locked = weak.lock()) {
                    std::lock_guard lock(locked->mutex);
                    if (IRenderBackend *raw = locked->backend) {
                        if (claimRetire && !claimRetire()) {
                            return;
                        }
                        // DestroyBuffer invalidates the handle and defers native release via backend RetireSet.
                        (void)raw->DestroyBuffer(handle);
                    }
                }
            }
        };
        return std::make_shared<Token>(anchor, handle, std::move(claimRetire));
    }

    inline std::shared_ptr<const void> MakeOwnedImageToken(const std::shared_ptr<BackendLifetimeAnchor> &anchor,
                                                           ImageHandle                                   handle,
                                                           std::function<bool()>                         claimRetire = {})
    {
        if (!anchor || !handle.IsValid()) {
            return {};
        }
        struct Token {
            std::weak_ptr<BackendLifetimeAnchor> weak;
            ImageHandle                          handle;
            std::function<bool()>                claimRetire;
            Token(const std::shared_ptr<BackendLifetimeAnchor> &a, ImageHandle h, std::function<bool()> cb) noexcept
                : weak(a), handle(h), claimRetire(std::move(cb))
            {
            }
            Token(const Token &)            = delete;
            Token &operator=(const Token &) = delete;
            ~Token()
            {
                if (auto locked = weak.lock()) {
                    std::lock_guard lock(locked->mutex);
                    if (IRenderBackend *raw = locked->backend) {
                        if (claimRetire && !claimRetire()) {
                            return;
                        }
                        (void)raw->DestroyImage(handle);
                    }
                }
            }
        };
        return std::make_shared<Token>(anchor, handle, std::move(claimRetire));
    }

} // namespace sky::aurora
