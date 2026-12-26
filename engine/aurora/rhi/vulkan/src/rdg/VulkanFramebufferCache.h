#pragma once

#include "VulkanRenderPassCache.h"
#include <VulkanImage.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace sky::aurora {
    class VulkanDevice;

    constexpr uint32_t MAX_VULKAN_RENDER_PASS_ATTACHMENTS = MAX_COLOR_ATTACHMENTS * 2 + 2;

    struct VulkanCachedFramebuffer {
        VulkanCachedFramebuffer(VulkanDevice &device, std::shared_ptr<VulkanCachedRenderPass> pass, VkFramebuffer fb)
            : device(device), renderPass(std::move(pass)), handle(fb)
        {
        }
        ~VulkanCachedFramebuffer();

        VulkanDevice                           &device;
        std::shared_ptr<VulkanCachedRenderPass> renderPass;
        VkFramebuffer                           handle = VK_NULL_HANDLE;
    };

    struct VulkanFramebufferAttachmentKey {
        uint64_t           imageId = 0;
        VulkanImageViewKey view{};

        bool operator==(const VulkanFramebufferAttachmentKey &) const noexcept = default;
    };

    struct VulkanFramebufferKey {
        uint64_t                                                                    renderPassIdentity = 0;
        VkRenderPass                                                                renderPassHandle   = VK_NULL_HANDLE;
        uint32_t                                                                    width              = 0;
        uint32_t                                                                    height             = 0;
        uint32_t                                                                    layers             = 1;
        uint32_t                                                                    attachmentCount    = 0;
        std::array<VulkanFramebufferAttachmentKey, MAX_VULKAN_RENDER_PASS_ATTACHMENTS> attachments{};
        uint64_t                                                                    hash = 0;

        void FinalizeHash() noexcept;
        bool operator==(const VulkanFramebufferKey &other) const noexcept;
    };

    struct VulkanFramebufferKeyHash {
        size_t operator()(const VulkanFramebufferKey &key) const noexcept
        {
            return static_cast<size_t>(key.hash);
        }
    };

    class VulkanFramebufferCache final {
    public:
        struct Stats {
            uint64_t hits          = 0;
            uint64_t misses        = 0;
            uint64_t evictions     = 0;
            uint64_t invalidations = 0;
            size_t   entries       = 0;
        };

        explicit VulkanFramebufferCache(VulkanDevice &device, size_t capacity = 1024) : device(device), capacity(capacity)
        {
        }
        ~VulkanFramebufferCache()
        {
            Clear();
        }

        std::variant<FrameError, std::shared_ptr<VulkanCachedFramebuffer>>
        Acquire(VulkanFramebufferKey key, std::shared_ptr<VulkanCachedRenderPass> renderPass, std::span<const VkImageView> views);
        // Must run synchronously before ~VulkanImage() destroys any VkImageView or VkImage.
        void InvalidateImage(uint64_t imageId) noexcept;
        void Clear() noexcept
        {
            std::vector<std::shared_ptr<VulkanCachedFramebuffer>> removed;
            {
                std::unique_lock lock(mutex);
                removed.reserve(entries.size());
                for (auto &entry : entries)
                    removed.push_back(std::move(entry.value));
                index.clear();
                imageIndex.clear();
                entries.clear();
            }
            removed.clear();
        }
        void Reset() noexcept
        {
            std::vector<std::shared_ptr<VulkanCachedFramebuffer>> removed;
            {
                std::unique_lock lock(mutex);
                removed.reserve(entries.size());
                for (auto &entry : entries)
                    removed.push_back(std::move(entry.value));
                index.clear();
                imageIndex.clear();
                entries.clear();
                hitCounter.store(0u, std::memory_order_relaxed);
                accessClock.store(0u, std::memory_order_relaxed);
                misses        = 0;
                evictions     = 0;
                invalidations = 0;
            }
            removed.clear();
        }
        Stats GetStats() const noexcept
        {
            std::shared_lock lock(mutex);
            return {hitCounter.load(std::memory_order_relaxed), misses, evictions, invalidations, entries.size()};
        }

    private:
        struct Entry {
            Entry(VulkanFramebufferKey k, std::shared_ptr<VulkanCachedFramebuffer> v, uint64_t tick)
                : key(std::move(k)), value(std::move(v)), lastUsedTick(tick)
            {
            }
            VulkanFramebufferKey                     key;
            std::shared_ptr<VulkanCachedFramebuffer> value;
            std::atomic_uint64_t                     lastUsedTick{0};
        };
        struct KeyPtrHash {
            size_t operator()(const VulkanFramebufferKey *key) const noexcept
            {
                return VulkanFramebufferKeyHash{}(*key);
            }
        };
        struct KeyPtrEqual {
            bool operator()(const VulkanFramebufferKey *a, const VulkanFramebufferKey *b) const noexcept
            {
                return *a == *b;
            }
        };
        using EntryList = std::list<Entry>;

        void UnlinkFromImageIndex(EntryList::iterator it) noexcept;

        VulkanDevice                                                                                  &device;
        const size_t                                                                                   capacity;
        mutable std::shared_mutex                                                                      mutex;
        EntryList                                                                                      entries;
        std::unordered_map<const VulkanFramebufferKey *, EntryList::iterator, KeyPtrHash, KeyPtrEqual> index;
        std::unordered_map<uint64_t, std::vector<EntryList::iterator>>                                 imageIndex;
        std::atomic_uint64_t                                                                           hitCounter{0};
        std::atomic_uint64_t                                                                           accessClock{0};
        uint64_t                                                                                       misses        = 0;
        uint64_t                                                                                       evictions     = 0;
        uint64_t                                                                                       invalidations = 0;
    };
} // namespace sky::aurora
