#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <vector>

#include <volk.h>

#include "core/ThreadAffinity.h"
#include "rhi/Queue.h"
#include "rhi/Swapchain.h"
#include "vulkan/core/DeviceChildRegistry.h"
#include "vulkan/core/VulkanDevice.h"
#include "vulkan/resources/ImageStore.h"

namespace ar::rhi {

struct Swapchain::Impl {
    struct FrameSync {
        VkSemaphore imageAvailable = VK_NULL_HANDLE;
        VkSemaphore renderFinished = VK_NULL_HANDLE;
        VkFence presentFence = VK_NULL_HANDLE;
        bool presentPending = false;
        SyncPoint lastSubmit{};
    };

    struct SwapImage {
        VkImage vkImage = VK_NULL_HANDLE;
        ImageHandle imageHandle{};
        ImageViewHandle viewHandle{};
    };

    core::ThreadOwnerGuard ownerThread;
    detail::DeviceChildRegistry* childRegistry = nullptr;
    const detail::VulkanDevice* vulkan = nullptr;
    QueueScheduler* queues = nullptr;
    RetireQueue* retireQueue = nullptr;
    ImageStore* images = nullptr;

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    SwapchainDesc desc{};
    Extent2D extent{};
    Format format = Format::Undefined;
    VkFormat vkFormat = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    PresentMode presentMode = PresentMode::Fifo;
    VkPresentModeKHR vkPresentMode = VK_PRESENT_MODE_FIFO_KHR;

    std::vector<SwapImage> swapImages;
    std::vector<FrameSync> frameSyncs;
    std::uint32_t currentSyncIndex = 0u;
    bool hasPendingAcquire = false;
    std::uint32_t acquiredSyncIndex = 0u;
    std::uint32_t acquiredImageIndex = UINT32_MAX;
    bool closed = false;

    [[nodiscard]] static std::expected<std::unique_ptr<Swapchain>, core::Error> create(
        const detail::VulkanDevice& vulkan,
        QueueScheduler& queues,
        RetireQueue& retireQueue,
        ImageStore& images,
        const SwapchainDesc& desc,
        std::uint32_t maxFramesInFlight);

    [[nodiscard]] std::expected<SwapchainStatus, core::Error> recreate(Extent2D requestedExtent);
    void releaseImportedImages() noexcept;
    void closeInternal(bool deviceLost) noexcept;
    static void closeFromDevice(void* raw, bool deviceLost) noexcept;

    // Hooks used by CommandContext::submit(..., Swapchain*)
    [[nodiscard]] bool hasAcquiredImage() const noexcept {
        return hasPendingAcquire && !closed && acquiredSyncIndex < frameSyncs.size();
    }
    [[nodiscard]] VkSemaphoreSubmitInfo pendingAcquireWaitInfo() const noexcept;
    [[nodiscard]] VkSemaphoreSubmitInfo pendingRenderFinishedSignalInfo() const noexcept;
    void markSubmitted(SyncPoint point) noexcept;
};

} // namespace ar::rhi
