#pragma once

#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <vector>

#include <volk.h>

#include "core/ThreadAffinity.h"
#include "rhi/Buffer.h"
#include "rhi/Queue.h"
#include "rhi/Uploader.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi {

struct FrameStagingRing::Impl {
    struct PendingCopy {
        BufferHandle dstBuffer{};
        std::uint64_t srcOffset = 0u;
        std::uint64_t dstOffset = 0u;
        std::uint64_t size = 0u;
    };

    struct SubmittedRegion {
        std::uint64_t bytesConsumed = 0u;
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

    BufferHandle ringBuffer{};
    std::uint64_t capacity = 0u;
    std::uint64_t head = 0u;
    std::uint64_t tail = 0u;
    std::uint64_t used = 0u;
    std::uint64_t unsubmittedBytes = 0u;
    std::uint64_t wrapCount = 0u;

#ifdef AR_ENABLE_TEST_HOOKS
    bool failNextStageFlushOnce = false;
    bool failNextStageRegistrationOnce = false;
#endif
    std::vector<PendingCopy> pendingCopies;
    std::deque<SubmittedRegion> inFlightRegions;
    std::vector<CmdSlot> cmdSlots;

    [[nodiscard]] static std::expected<std::unique_ptr<FrameStagingRing>, core::Error> create(
        const detail::VulkanDevice& vulkan,
        QueueScheduler& queues,
        RetireQueue& retireQueue,
        BufferStore& buffers,
        std::uint64_t capacityBytes);

    ~Impl();
    void destroyCommandPools(bool abandoned) noexcept;
    [[nodiscard]] std::expected<CmdSlot*, core::Error> acquireCmdSlot();
};

} // namespace ar::rhi
