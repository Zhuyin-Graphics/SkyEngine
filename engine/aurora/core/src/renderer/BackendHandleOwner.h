#pragma once

#include <aurora/backend/IRenderBackend.h>

#include <memory>
#include <mutex>

namespace sky::aurora {

    // Shared weak-referenced teardown anchor so RAII handle owners never UAF after backend destruction.
    struct BackendLifetimeAnchor {
        std::mutex      mutex;
        IRenderBackend *backend = nullptr;

        explicit BackendLifetimeAnchor(IRenderBackend *b = nullptr) noexcept : backend(b)
        {
        }

        void Detach() noexcept
        {
            std::lock_guard lock(mutex);
            backend = nullptr;
        }
    };

    inline std::shared_ptr<const void> MakeOwnedBufferToken(const std::shared_ptr<BackendLifetimeAnchor> &anchor,
                                                            BufferHandle                                  handle,
                                                            bool                                          tracked)
    {
        if (!anchor || !handle.IsValid()) {
            return {};
        }
        struct Token {
            std::weak_ptr<BackendLifetimeAnchor> weak;
            BufferHandle                         handle;
            bool                                 tracked = false;
            Token(const std::shared_ptr<BackendLifetimeAnchor> &a, BufferHandle h, bool t) noexcept : weak(a), handle(h), tracked(t) {}
            Token(const Token &)            = delete;
            Token &operator=(const Token &) = delete;
            ~Token()
            {
                if (auto locked = weak.lock()) {
                    std::lock_guard lock(locked->mutex);
                    if (locked->backend != nullptr) {
                        if (tracked) {
                            (void)locked->backend->UntrackBuffer(handle);
                        }
                        (void)locked->backend->DestroyBuffer(handle);
                    }
                }
            }
        };
        return std::make_shared<Token>(anchor, handle, tracked);
    }

    inline std::shared_ptr<const void> MakeOwnedImageToken(const std::shared_ptr<BackendLifetimeAnchor> &anchor,
                                                           ImageHandle                                   handle,
                                                           bool                                          tracked)
    {
        if (!anchor || !handle.IsValid()) {
            return {};
        }
        struct Token {
            std::weak_ptr<BackendLifetimeAnchor> weak;
            ImageHandle                          handle;
            bool                                 tracked = false;
            Token(const std::shared_ptr<BackendLifetimeAnchor> &a, ImageHandle h, bool t) noexcept : weak(a), handle(h), tracked(t) {}
            Token(const Token &)            = delete;
            Token &operator=(const Token &) = delete;
            ~Token()
            {
                if (auto locked = weak.lock()) {
                    std::lock_guard lock(locked->mutex);
                    if (locked->backend != nullptr) {
                        if (tracked) {
                            (void)locked->backend->UntrackImage(handle);
                        }
                        (void)locked->backend->DestroyImage(handle);
                    }
                }
            }
        };
        return std::make_shared<Token>(anchor, handle, tracked);
    }

    inline std::shared_ptr<const void> MakeOwnedShaderToken(const std::shared_ptr<BackendLifetimeAnchor> &anchor, ShaderHandle handle)
    {
        if (!anchor || !handle.IsValid()) {
            return {};
        }
        struct Token {
            std::weak_ptr<BackendLifetimeAnchor> weak;
            ShaderHandle                         handle;
            Token(const std::shared_ptr<BackendLifetimeAnchor> &a, ShaderHandle h) noexcept : weak(a), handle(h) {}
            Token(const Token &)            = delete;
            Token &operator=(const Token &) = delete;
            ~Token()
            {
                if (auto locked = weak.lock()) {
                    std::lock_guard lock(locked->mutex);
                    if (locked->backend != nullptr) {
                        (void)locked->backend->DestroyShader(handle);
                    }
                }
            }
        };
        return std::make_shared<Token>(anchor, handle);
    }

} // namespace sky::aurora
