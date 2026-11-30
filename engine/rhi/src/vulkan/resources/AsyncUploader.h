#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <vector>

#include <volk.h>

#include "core/ThreadAffinity.h"
#include "rhi/Buffer.h"
#include "rhi/Image.h"
#include "rhi/Queue.h"
#include "rhi/Uploader.h"
#include "vulkan/core/VulkanDevice.h"

struct VmaAllocation_T;

namespace ar::rhi {

struct AsyncUploader::Impl {
    struct DynamicStaging {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation_T* allocation = nullptr;
    };

    struct QueuedUpload {
        bool isImage = false;
        BufferHandle dstBuffer{};
        std::uint64_t dstOffset = 0u;
        PipelineStage dstStage = PipelineStage::AllCommands;
        AccessFlags dstAccess = AccessFlags::MemoryRead;

        ImageHandle dstImage{};
        ImageUploadRegion imageRegion{};

        VkBuffer srcBuffer = VK_NULL_HANDLE;
        std::uint64_t srcOffset = 0u;
        std::uint64_t size = 0u;
        bool isDynamic = false;
        DynamicStaging dynamic{};
    };

    struct SubmittedStaticRegion {
        std::uint64_t bytesConsumed = 0u;
        SyncPointSet syncPoints{};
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

    mutable std::mutex queueMutex;
    VkBuffer staticBuffer = VK_NULL_HANDLE;
    VmaAllocation_T* staticAllocation = nullptr;
    std::byte* staticMapped = nullptr;
    std::uint64_t staticCapacity = 0u;
    std::uint64_t staticHead = 0u;
    std::uint64_t staticTail = 0u;
    std::uint64_t staticUsed = 0u;
    std::uint64_t unsubmittedStaticBytes = 0u;
    std::vector<QueuedUpload> queued;
    std::deque<SubmittedStaticRegion> inFlightStatic;
    std::atomic<bool> accepting{true};
    std::atomic<std::uint64_t> dynamicCount{0u};
    std::atomic<std::uint64_t> activeDynamicCount{0u};
#ifdef AR_ENABLE_TEST_HOOKS
    bool failNextFlushSubmitOnce = false;
    bool failNextStageFlushOnce = false;
    bool failNextStageRegistrationOnce = false;
#endif

    std::vector<CmdSlot> transferCmdSlots;
    std::vector<CmdSlot> graphicsCmdSlots;

    [[nodiscard]] static std::expected<std::unique_ptr<AsyncUploader>, core::Error> create(
        const detail::VulkanDevice& vulkan,
        QueueScheduler& queues,
        RetireQueue& retireQueue,
        BufferStore& buffers,
        ImageStore& images,
        std::uint64_t staticRingBytes);

    ~Impl();
    void shutdown(bool abandoned) noexcept;

    [[nodiscard]] std::expected<CmdSlot*, core::Error>
    acquireCmdSlot(std::vector<CmdSlot>& slots, std::uint32_t queueFamily);

    [[nodiscard]] std::optional<std::uint64_t>
    tryAllocateStaticLocked(std::uint64_t size, std::uint64_t alignment) noexcept;

    void reclaimStaticLocked(
        std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues) noexcept;

    [[nodiscard]] std::expected<void, core::Error>
    enqueueStagedLocked(QueuedUpload item, std::span<const std::byte> data);

    [[nodiscard]] std::expected<DynamicStaging, core::Error>
    allocateDynamicStaging(std::span<const std::byte> data) const;
};

} // namespace ar::rhi
