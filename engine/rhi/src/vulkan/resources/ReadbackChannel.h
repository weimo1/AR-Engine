#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <vector>

#include <volk.h>

#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"
#include "rhi/Buffer.h"
#include "rhi/Image.h"
#include "rhi/Queue.h"
#include "rhi/Readback.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi {

struct ReadbackChannel::Impl {
    struct Entry {
        BufferHandle stagingBuffer{};
        std::uint64_t byteSize = 0u;
        SyncPoint syncPoint{};
    };

    struct CmdSlot {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        SyncPoint inUseUntil{};
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    QueueScheduler* queues = nullptr;
    RetireQueue* retireQueue = nullptr;
    BufferStore* buffers = nullptr;
    ImageStore* images = nullptr;

    core::SlotPool<Entry, ReadbackTag> pool;
    std::vector<CmdSlot> cmdSlots;

    [[nodiscard]] static std::unique_ptr<ReadbackChannel> create(
        const detail::VulkanDevice& vulkan,
        QueueScheduler& queues,
        RetireQueue& retireQueue,
        BufferStore& buffers,
        ImageStore& images);

    ~Impl();
    void shutdown(bool abandoned) noexcept;
    [[nodiscard]] std::expected<CmdSlot*, core::Error> acquireCmdSlot();
};

} // namespace ar::rhi
