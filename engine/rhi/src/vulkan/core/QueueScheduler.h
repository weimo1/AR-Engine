#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <span>

#include <volk.h>

#include "core/Error.h"
#include "rhi/Queue.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi {

struct QueueScheduler::Impl {
    struct PhysicalQueueState {
        PhysicalQueueId id = kInvalidPhysicalQueueId;
        std::uint32_t familyIndex = UINT32_MAX;
        VkQueue queue = VK_NULL_HANDLE;
        VkSemaphore timelineSemaphore = VK_NULL_HANDLE;
        std::uint64_t lastSubmittedValue = 0u;
        std::atomic<std::uint64_t> cachedCompletedValue{0u};
        std::mutex submitMutex;
    };

    const detail::VulkanDevice* vulkan = nullptr;
    std::uint32_t physicalCount = 0u;
    std::array<PhysicalQueueState, kMaxPhysicalQueues> queues{};
    std::array<QueueInfo, 3> roleInfos{};
    std::atomic<bool> deviceLost{false};

    [[nodiscard]] static std::expected<std::unique_ptr<QueueScheduler>, core::Error>
    create(const detail::VulkanDevice& vulkan);

    ~Impl();

    [[nodiscard]] std::expected<SyncPoint, core::Error> submitCommands(
        QueueType role,
        std::span<const VkCommandBufferSubmitInfo> commandBuffers,
        std::span<const QueueWait> timelineWaits = {},
        std::span<const VkSemaphoreSubmitInfo> extraWaits = {},
        std::span<const VkSemaphoreSubmitInfo> extraSignals = {});

    [[nodiscard]] VkResult
    presentQueue(QueueType role, const VkPresentInfoKHR& presentInfo) noexcept;

    void destroySemaphores(bool abandoned) noexcept;
};

namespace detail {

[[nodiscard]] VkPipelineStageFlags2 toVkPipelineStage2(PipelineStage stage) noexcept;
[[nodiscard]] VkAccessFlags2 toVkAccessFlags2(AccessFlags access) noexcept;
[[nodiscard]] VkImageLayout toVkImageLayout(ImageLayout layout) noexcept;
[[nodiscard]] VkImageAspectFlags toVkImageAspect(ImageAspect aspect) noexcept;

} // namespace detail

} // namespace ar::rhi
