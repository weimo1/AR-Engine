#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <volk.h>

#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"
#include "rhi/Buffer.h"
#include "rhi/Queue.h"
#include "vulkan/core/VulkanDevice.h"

struct VmaAllocation_T;

namespace ar::rhi {

struct ResolvedBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation_T* allocation = nullptr;
    void* mapped = nullptr;
    BufferInfo info{};
    RetireRecordId retireId = kInvalidRetireRecordId;
};

struct BufferStore::Impl {
    using DestroyHook = std::move_only_function<void(BufferHandle)>;

    struct Entry {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation_T* allocation = nullptr;
        void* mapped = nullptr;
        BufferInfo info{};
        RetireRecordId retireId = kInvalidRetireRecordId;
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    RetireQueue* retireQueue = nullptr;
    core::SlotPool<Entry, BufferTag> pool;
    std::vector<DestroyHook> destroyHooks;

    [[nodiscard]] static std::unique_ptr<BufferStore>
    create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue);

    [[nodiscard]] std::optional<ResolvedBuffer> resolve(BufferHandle handle) const noexcept;
    void registerDestroyHook(DestroyHook hook);
};

} // namespace ar::rhi
