#ifndef NOMINMAX
#define NOMINMAX
#endif
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>

#include "vulkan/execution/Swapchain.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "vulkan/VulkanResult.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi {

namespace {

core::Error swapError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult res) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)};
}

VkPresentModeKHR toVkPresentMode(PresentMode mode) noexcept {
    switch (mode) {
    case PresentMode::Fifo:
        return VK_PRESENT_MODE_FIFO_KHR;
    case PresentMode::Mailbox:
        return VK_PRESENT_MODE_MAILBOX_KHR;
    case PresentMode::Immediate:
        return VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    return VK_PRESENT_MODE_FIFO_KHR;
}

PresentMode fromVkPresentMode(VkPresentModeKHR mode) noexcept {
    switch (mode) {
    case VK_PRESENT_MODE_MAILBOX_KHR:
        return PresentMode::Mailbox;
    case VK_PRESENT_MODE_IMMEDIATE_KHR:
        return PresentMode::Immediate;
    case VK_PRESENT_MODE_FIFO_KHR:
    default:
        return PresentMode::Fifo;
    }
}

} // namespace

std::expected<std::unique_ptr<Swapchain>, core::Error> Swapchain::Impl::create(
    const detail::VulkanDevice& vulkan,
    QueueScheduler& queues,
    RetireQueue& retireQueue,
    ImageStore& images,
    const SwapchainDesc& desc,
    std::uint32_t maxFramesInFlight) {
    if (!desc.window.valid()) {
        return std::unexpected(swapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SwapchainDesc::window must contain a valid native window handle"));
    }
    if (!vulkan.caps().supportsSwapchainMaintenance1) {
        return std::unexpected(swapError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "Swapchain requires VK_KHR_swapchain_maintenance1 (Present Fence) for safe "
            "render-finished semaphore reuse"));
    }
    const auto& idisp = vulkan.instanceDispatch();
    const auto& tbl = vulkan.table();
    if (idisp.getInstanceProcAddr == nullptr || idisp.destroySurfaceKHR == nullptr ||
        idisp.getPhysicalDeviceSurfaceSupportKHR == nullptr ||
        idisp.getPhysicalDeviceSurfaceCapabilitiesKHR == nullptr ||
        idisp.getPhysicalDeviceSurfaceFormatsKHR == nullptr ||
        idisp.getPhysicalDeviceSurfacePresentModesKHR == nullptr ||
        tbl.vkCreateSwapchainKHR == nullptr || tbl.vkDestroySwapchainKHR == nullptr ||
        tbl.vkGetSwapchainImagesKHR == nullptr || tbl.vkAcquireNextImageKHR == nullptr ||
        tbl.vkQueuePresentKHR == nullptr) {
        return std::unexpected(swapError(
            core::ErrorCategory::LoaderSymbolMissing,
            core::ErrorStage::Capability,
            "required WSI/Swapchain entry points unavailable (did "
            "DeviceDesc::enableSwapchain=true?)"));
    }

    const auto createWin32Surface = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(
        idisp.getInstanceProcAddr(vulkan.instance(), "vkCreateWin32SurfaceKHR"));
    if (createWin32Surface == nullptr) {
        return std::unexpected(swapError(
            core::ErrorCategory::LoaderSymbolMissing,
            core::ErrorStage::Capability,
            "vkCreateWin32SurfaceKHR entry point unavailable"));
    }

    HWND hwnd = static_cast<HWND>(desc.window.hwnd);
    HINSTANCE hinst = desc.window.hinstance != nullptr
                          ? static_cast<HINSTANCE>(desc.window.hinstance)
                          : reinterpret_cast<HINSTANCE>(::GetWindowLongPtrW(hwnd, GWLP_HINSTANCE));
    if (hinst == nullptr) {
        hinst = ::GetModuleHandleW(nullptr);
    }

    auto impl = std::make_unique<Impl>();
    impl->vulkan = &vulkan;
    impl->queues = &queues;
    impl->retireQueue = &retireQueue;
    impl->images = &images;
    impl->desc = desc;

    VkWin32SurfaceCreateInfoKHR surfInfo{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    surfInfo.hinstance = hinst;
    surfInfo.hwnd = hwnd;
    VkResult res = createWin32Surface(vulkan.instance(), &surfInfo, nullptr, &impl->surface);
    if (res != VK_SUCCESS) {
        impl->surface = VK_NULL_HANDLE;
        return std::unexpected(swapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateWin32SurfaceKHR failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    const QueueInfo graphicsInfo = queues.queueInfo(QueueType::Graphics);
    VkBool32 presentSupported = VK_FALSE;
    res = idisp.getPhysicalDeviceSurfaceSupportKHR(
        vulkan.physicalDevice(), graphicsInfo.familyIndex, impl->surface, &presentSupported);
    if (res != VK_SUCCESS || presentSupported != VK_TRUE) {
        impl->closeInternal(false);
        return std::unexpected(swapError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "graphics queue family does not support presentation on the target surface"));
    }

    // Create per-frame-in-flight binary semaphores + optional Present Fences.
    const std::uint32_t syncCount = (std::max)(2u, maxFramesInFlight);
    impl->frameSyncs.resize(syncCount);
    VkSemaphoreCreateInfo semInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (auto& fs : impl->frameSyncs) {
        res = tbl.vkCreateSemaphore(vulkan.vkDevice(), &semInfo, nullptr, &fs.imageAvailable);
        if (res != VK_SUCCESS) {
            impl->closeInternal(false);
            return std::unexpected(swapError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkCreateSemaphore(imageAvailable) failed",
                vkOrigin(res)));
        }
        res = tbl.vkCreateSemaphore(vulkan.vkDevice(), &semInfo, nullptr, &fs.renderFinished);
        if (res != VK_SUCCESS) {
            impl->closeInternal(false);
            return std::unexpected(swapError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkCreateSemaphore(renderFinished) failed",
                vkOrigin(res)));
        }
        res = tbl.vkCreateFence(vulkan.vkDevice(), &fenceInfo, nullptr, &fs.presentFence);
        if (res != VK_SUCCESS) {
            impl->closeInternal(false);
            return std::unexpected(swapError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkCreateFence(presentFence) failed",
                vkOrigin(res)));
        }
    }

    auto created = impl->recreate(desc.extent);
    if (!created) {
        impl->closeInternal(false);
        return std::unexpected(std::move(created.error()));
    }

    return std::unique_ptr<Swapchain>(new Swapchain(std::move(impl)));
}

void Swapchain::Impl::releaseImportedImages() noexcept {
    if (images != nullptr) {
        for (auto& img : swapImages) {
            if (img.imageHandle.valid()) {
                detail::RhiAccess::impl(*images).removeExternalImage(img.imageHandle);
            }
        }
    }
    swapImages.clear();
    // Reclaim dependent VkImageViews synchronously while Graphics is idle so old VkSwapchainKHR
    // can be destroyed with zero live child views!
    if (retireQueue != nullptr && queues != nullptr) {
        static_cast<void>(retireQueue->reclaim(queues->completedValues()));
    }
}

std::expected<SwapchainStatus, core::Error> Swapchain::Impl::recreate(Extent2D requestedExtent) {
    ownerThread.assertOwnerThread();
    if (closed) {
        return std::unexpected(swapError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "Swapchain::recreate called after close()"));
    }

    if (auto idle = queues->waitIdle(); !idle) {
        return std::unexpected(std::move(idle.error()));
    }

    const auto& tbl = vulkan->table();
    const auto& idisp = vulkan->instanceDispatch();

    // Wait & reset any pending present fences before retiring old swapchain.
    for (auto& fs : frameSyncs) {
        if (fs.presentPending && fs.presentFence != VK_NULL_HANDLE) {
            static_cast<void>(
                tbl.vkWaitForFences(vulkan->vkDevice(), 1u, &fs.presentFence, VK_TRUE, UINT64_MAX));
            static_cast<void>(tbl.vkResetFences(vulkan->vkDevice(), 1u, &fs.presentFence));
            fs.presentPending = false;
        }
        fs.lastSubmit = {};
    }
    if (hasPendingAcquire && acquiredSyncIndex < frameSyncs.size()) {
        // An abandoned acquire left imageAvailable signaled without a matching queue wait;
        // binary semaphores cannot be host-reset, so destroy and recreate it unsignaled.
        auto& abandoned = frameSyncs[acquiredSyncIndex];
        if (abandoned.imageAvailable != VK_NULL_HANDLE) {
            tbl.vkDestroySemaphore(vulkan->vkDevice(), abandoned.imageAvailable, nullptr);
            abandoned.imageAvailable = VK_NULL_HANDLE;
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            const VkResult sres =
                tbl.vkCreateSemaphore(vulkan->vkDevice(), &sci, nullptr, &abandoned.imageAvailable);
            if (sres != VK_SUCCESS) {
                return std::unexpected(swapError(
                    core::ErrorCategory::InitializationFailed,
                    core::ErrorStage::Output,
                    "vkCreateSemaphore(recreate imageAvailable) failed: " +
                        detail::vkResultName(sres),
                    vkOrigin(sres)));
            }
        }
    }
    hasPendingAcquire = false;
    acquiredImageIndex = UINT32_MAX;

    // Always release dependent ImageViews before recreating/destroying old swapchain.
    releaseImportedImages();

    VkSurfaceCapabilitiesKHR surfCaps{};
    VkResult res =
        idisp.getPhysicalDeviceSurfaceCapabilitiesKHR(vulkan->physicalDevice(), surface, &surfCaps);
    if (res != VK_SUCCESS) {
        return std::unexpected(swapError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    VkExtent2D chosenExtent{};
    if (surfCaps.currentExtent.width != UINT32_MAX && surfCaps.currentExtent.height != UINT32_MAX) {
        chosenExtent = surfCaps.currentExtent;
    } else {
        chosenExtent.width = std::clamp(
            requestedExtent.width, surfCaps.minImageExtent.width, surfCaps.maxImageExtent.width);
        chosenExtent.height = std::clamp(
            requestedExtent.height, surfCaps.minImageExtent.height, surfCaps.maxImageExtent.height);
    }

    if (chosenExtent.width == 0u || chosenExtent.height == 0u ||
        (requestedExtent.width == 0u && requestedExtent.height == 0u &&
         surfCaps.currentExtent.width == UINT32_MAX)) {
        if (swapchain != VK_NULL_HANDLE) {
            tbl.vkDestroySwapchainKHR(vulkan->vkDevice(), swapchain, nullptr);
            swapchain = VK_NULL_HANDLE;
        }
        extent = {0u, 0u};
        return SwapchainStatus::Minimized;
    }

    // Surface formats
    std::uint32_t fmtCount = 0u;
    res = idisp.getPhysicalDeviceSurfaceFormatsKHR(
        vulkan->physicalDevice(), surface, &fmtCount, nullptr);
    if (res != VK_SUCCESS || fmtCount == 0u) {
        return std::unexpected(swapError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "no Vulkan surface formats available"));
    }
    std::vector<VkSurfaceFormatKHR> formats(fmtCount);
    res = idisp.getPhysicalDeviceSurfaceFormatsKHR(
        vulkan->physicalDevice(), surface, &fmtCount, formats.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        return std::unexpected(swapError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "vkGetPhysicalDeviceSurfaceFormatsKHR failed",
            vkOrigin(res)));
    }
    formats.resize(fmtCount);

    const VkFormat preferredVk = detail::toVkFormat(desc.preferredFormat);
    VkSurfaceFormatKHR chosenFormat = formats.front();
    bool matchedPreferred = false;
    for (const auto& sf : formats) {
        if (sf.format == preferredVk && sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosenFormat = sf;
            matchedPreferred = true;
            break;
        }
    }
    if (!matchedPreferred) {
        for (const auto& sf : formats) {
            if (detail::fromVkFormat(sf.format) != Format::Undefined &&
                sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                chosenFormat = sf;
                break;
            }
        }
    }
    const Format mappedFmt = detail::fromVkFormat(chosenFormat.format);
    if (mappedFmt == Format::Undefined) {
        return std::unexpected(swapError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "surface exposes no supported RHI color format"));
    }

    // Present modes
    std::uint32_t pmCount = 0u;
    res = idisp.getPhysicalDeviceSurfacePresentModesKHR(
        vulkan->physicalDevice(), surface, &pmCount, nullptr);
    std::vector<VkPresentModeKHR> modes(pmCount);
    if (res == VK_SUCCESS && pmCount > 0u) {
        static_cast<void>(idisp.getPhysicalDeviceSurfacePresentModesKHR(
            vulkan->physicalDevice(), surface, &pmCount, modes.data()));
        modes.resize(pmCount);
    }
    const VkPresentModeKHR desiredPm = toVkPresentMode(desc.preferredPresentMode);
    VkPresentModeKHR chosenPm = VK_PRESENT_MODE_FIFO_KHR;
    if (std::ranges::find(modes, desiredPm) != modes.end()) {
        chosenPm = desiredPm;
    }

    std::uint32_t imgCount = (std::max)(desc.minImageCount, surfCaps.minImageCount);
    if (surfCaps.maxImageCount > 0u) {
        imgCount = (std::min)(imgCount, surfCaps.maxImageCount);
    }

    const ImageUsage finalUsage = ImageUsage::ColorAttachment | desc.extraUsage;
    const VkImageUsageFlags vkUsage = detail::toVkImageUsage(finalUsage);
    if ((surfCaps.supportedUsageFlags & vkUsage) != vkUsage) {
        return std::unexpected(swapError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "requested Swapchain image usage flags are not supported by surface"));
    }

    VkSwapchainKHR oldSwap = swapchain;
    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = surface;
    sci.minImageCount = imgCount;
    sci.imageFormat = chosenFormat.format;
    sci.imageColorSpace = chosenFormat.colorSpace;
    sci.imageExtent = chosenExtent;
    sci.imageArrayLayers = 1u;
    sci.imageUsage = vkUsage;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = (surfCaps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0u
                           ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                           : surfCaps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = chosenPm;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = oldSwap;

    VkSwapchainKHR newSwap = VK_NULL_HANDLE;
    res = tbl.vkCreateSwapchainKHR(vulkan->vkDevice(), &sci, nullptr, &newSwap);
    if (oldSwap != VK_NULL_HANDLE) {
        tbl.vkDestroySwapchainKHR(vulkan->vkDevice(), oldSwap, nullptr);
    }
    if (res != VK_SUCCESS) {
        swapchain = VK_NULL_HANDLE;
        return std::unexpected(swapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateSwapchainKHR failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    swapchain = newSwap;
    extent = {chosenExtent.width, chosenExtent.height};
    format = mappedFmt;
    vkFormat = chosenFormat.format;
    colorSpace = chosenFormat.colorSpace;
    vkPresentMode = chosenPm;
    presentMode = fromVkPresentMode(chosenPm);

    std::uint32_t actualImgCount = 0u;
    res = tbl.vkGetSwapchainImagesKHR(vulkan->vkDevice(), swapchain, &actualImgCount, nullptr);
    if (res != VK_SUCCESS || actualImgCount == 0u) {
        return std::unexpected(swapError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "vkGetSwapchainImagesKHR count failed"));
    }
    std::vector<VkImage> vkImgs(actualImgCount);
    res =
        tbl.vkGetSwapchainImagesKHR(vulkan->vkDevice(), swapchain, &actualImgCount, vkImgs.data());
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        return std::unexpected(swapError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "vkGetSwapchainImagesKHR failed",
            vkOrigin(res)));
    }
    vkImgs.resize(actualImgCount);

    swapImages.reserve(vkImgs.size());
    for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(vkImgs.size()); ++i) {
        ImageInfo info{};
        info.type = ImageType::Image2D;
        info.format = format;
        info.width = extent.width;
        info.height = extent.height;
        info.depth = 1u;
        info.mipLevels = 1u;
        info.arrayLayers = 1u;
        info.samples = SampleCount::Count1;
        info.usage = finalUsage;
        info.external = true;

        auto imported = detail::RhiAccess::impl(*images).importExternalImage(
            vkImgs[i], info, "rhi.swapchain.image." + std::to_string(i));
        if (!imported) {
            releaseImportedImages();
            return std::unexpected(std::move(imported.error()));
        }
        auto view = images->getDefaultView(*imported);
        if (!view) {
            releaseImportedImages();
            return std::unexpected(std::move(view.error()));
        }
        swapImages.push_back(SwapImage{vkImgs[i], *imported, *view});
    }

    return SwapchainStatus::Ok;
}

VkSemaphoreSubmitInfo Swapchain::Impl::pendingAcquireWaitInfo() const noexcept {
    VkSemaphoreSubmitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    info.semaphore = frameSyncs[acquiredSyncIndex].imageAvailable;
    info.stageMask =
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    return info;
}

VkSemaphoreSubmitInfo Swapchain::Impl::pendingRenderFinishedSignalInfo() const noexcept {
    VkSemaphoreSubmitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    info.semaphore = frameSyncs[acquiredSyncIndex].renderFinished;
    info.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    return info;
}

void Swapchain::Impl::markSubmitted(SyncPoint point) noexcept {
    if (acquiredSyncIndex < frameSyncs.size()) {
        frameSyncs[acquiredSyncIndex].lastSubmit = point;
    }
}

void Swapchain::Impl::closeFromDevice(void* raw, bool deviceLost) noexcept {
    auto* self = static_cast<Swapchain::Impl*>(raw);
    self->childRegistry = nullptr;
    self->closeInternal(deviceLost);
}

void Swapchain::Impl::closeInternal(bool deviceLost) noexcept {
    if (childRegistry != nullptr) {
        childRegistry->unregisterChild(this);
        childRegistry = nullptr;
    }
    if (closed) {
        return;
    }
    closed = true;
    hasPendingAcquire = false;

    if (!deviceLost && queues != nullptr && !queues->isDeviceLost()) {
        static_cast<void>(queues->waitIdle());
    }
    if (!deviceLost && vulkan != nullptr && vulkan->vkDevice() != VK_NULL_HANDLE) {
        const auto& tbl = vulkan->table();
        for (auto& fs : frameSyncs) {
            if (fs.presentPending && fs.presentFence != VK_NULL_HANDLE) {
                static_cast<void>(tbl.vkWaitForFences(
                    vulkan->vkDevice(), 1u, &fs.presentFence, VK_TRUE, UINT64_MAX));
                fs.presentPending = false;
            }
        }
    }
    releaseImportedImages();

    if (!deviceLost && vulkan != nullptr && vulkan->vkDevice() != VK_NULL_HANDLE) {
        const auto& tbl = vulkan->table();
        if (swapchain != VK_NULL_HANDLE) {
            tbl.vkDestroySwapchainKHR(vulkan->vkDevice(), swapchain, nullptr);
        }
        for (auto& fs : frameSyncs) {
            if (fs.imageAvailable != VK_NULL_HANDLE) {
                tbl.vkDestroySemaphore(vulkan->vkDevice(), fs.imageAvailable, nullptr);
            }
            if (fs.renderFinished != VK_NULL_HANDLE) {
                tbl.vkDestroySemaphore(vulkan->vkDevice(), fs.renderFinished, nullptr);
            }
            if (fs.presentFence != VK_NULL_HANDLE) {
                tbl.vkDestroyFence(vulkan->vkDevice(), fs.presentFence, nullptr);
            }
        }
    }
    frameSyncs.clear();
    swapchain = VK_NULL_HANDLE;

    if (!deviceLost && vulkan != nullptr && vulkan->instance() != VK_NULL_HANDLE &&
        surface != VK_NULL_HANDLE && vulkan->instanceDispatch().destroySurfaceKHR != nullptr) {
        vulkan->instanceDispatch().destroySurfaceKHR(vulkan->instance(), surface, nullptr);
    }
    surface = VK_NULL_HANDLE;
    extent = {0u, 0u};
    vulkan = nullptr;
    queues = nullptr;
    retireQueue = nullptr;
    images = nullptr;
}

Swapchain::Swapchain(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

Swapchain::~Swapchain() {
    close();
}

std::expected<SwapchainAcquireResult, core::Error> Swapchain::acquireNextImage() {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return std::unexpected(swapError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "Swapchain::acquireNextImage called after close()"));
    }
    if (m_impl->swapchain == VK_NULL_HANDLE || m_impl->extent.width == 0u ||
        m_impl->extent.height == 0u) {
        return SwapchainAcquireResult{
            SwapchainStatus::Minimized, {}, {}, {0u, 0u}, UINT32_MAX, m_impl->format};
    }

    auto& fs = m_impl->frameSyncs[m_impl->currentSyncIndex];
    const auto& tbl = m_impl->vulkan->table();
    if (fs.presentPending) {
        VkResult waitRes = tbl.vkWaitForFences(
            m_impl->vulkan->vkDevice(), 1u, &fs.presentFence, VK_TRUE, UINT64_MAX);
        if (waitRes != VK_SUCCESS) {
            return std::unexpected(swapError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "vkWaitForFences(presentFence) failed: " + detail::vkResultName(waitRes),
                vkOrigin(waitRes)));
        }
        static_cast<void>(tbl.vkResetFences(m_impl->vulkan->vkDevice(), 1u, &fs.presentFence));
        fs.presentPending = false;
    }
    if (fs.lastSubmit.valid()) {
        if (auto waited = m_impl->queues->wait(fs.lastSubmit); !waited) {
            return std::unexpected(std::move(waited.error()));
        }
        fs.lastSubmit = {};
    }

    std::uint32_t imgIdx = UINT32_MAX;
    const VkResult res = tbl.vkAcquireNextImageKHR(
        m_impl->vulkan->vkDevice(),
        m_impl->swapchain,
        UINT64_MAX,
        fs.imageAvailable,
        VK_NULL_HANDLE,
        &imgIdx);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        return SwapchainAcquireResult{
            SwapchainStatus::OutOfDate, {}, {}, m_impl->extent, UINT32_MAX, m_impl->format};
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        return std::unexpected(swapError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkAcquireNextImageKHR failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    if (imgIdx >= m_impl->swapImages.size()) {
        return std::unexpected(swapError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Output,
            "vkAcquireNextImageKHR returned out-of-range image index"));
    }

    m_impl->hasPendingAcquire = true;
    m_impl->acquiredSyncIndex = m_impl->currentSyncIndex;
    m_impl->acquiredImageIndex = imgIdx;

    const auto& swImg = m_impl->swapImages[imgIdx];
    const ImageStateDelta acquiredDelta{
        swImg.imageHandle,
        SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
        SubresourceState{
            ImageLayout::Undefined,
            PipelineStage::ColorAttachmentOutput | PipelineStage::Transfer,
            AccessFlags::None,
            m_impl->vulkan->caps().graphicsQueueFamily}};
    detail::RhiAccess::impl(*m_impl->images).publishSubmittedStates(std::span{&acquiredDelta, 1u});
    return SwapchainAcquireResult{
        res == VK_SUBOPTIMAL_KHR ? SwapchainStatus::Suboptimal : SwapchainStatus::Ok,
        swImg.imageHandle,
        swImg.viewHandle,
        m_impl->extent,
        imgIdx,
        m_impl->format};
}

std::expected<SwapchainStatus, core::Error> Swapchain::present(std::uint32_t imageIndex) {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed || m_impl->swapchain == VK_NULL_HANDLE) {
        return std::unexpected(swapError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "Swapchain::present called on closed or minimized swapchain"));
    }
    if (!m_impl->hasPendingAcquire || imageIndex != m_impl->acquiredImageIndex) {
        return std::unexpected(swapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "Swapchain::present requires the imageIndex from a matching acquireNextImage()"));
    }

    auto& fs = m_impl->frameSyncs[m_impl->acquiredSyncIndex];

    VkSwapchainPresentFenceInfoKHR presentFenceInfo{
        VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR};
    presentFenceInfo.swapchainCount = 1u;
    presentFenceInfo.pFences = &fs.presentFence;

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    if (m_impl->vulkan->caps().supportsSwapchainMaintenance1) {
        pi.pNext = &presentFenceInfo;
    }
    pi.waitSemaphoreCount = 1u;
    pi.pWaitSemaphores = &fs.renderFinished;
    pi.swapchainCount = 1u;
    pi.pSwapchains = &m_impl->swapchain;
    pi.pImageIndices = &imageIndex;

    const VkResult res =
        detail::RhiAccess::impl(*m_impl->queues).presentQueue(QueueType::Graphics, pi);
    m_impl->hasPendingAcquire = false;
    m_impl->acquiredImageIndex = UINT32_MAX;
    // Per Vulkan spec (VK_KHR_swapchain + VK_KHR_swapchain_maintenance1), the semaphore wait
    // and present fence are still considered queued on OUT_OF_DATE and SURFACE_LOST.
    const bool fenceQueued =
        (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR || res == VK_ERROR_OUT_OF_DATE_KHR ||
         res == VK_ERROR_SURFACE_LOST_KHR);
    if (fenceQueued && m_impl->vulkan->caps().supportsSwapchainMaintenance1) {
        fs.presentPending = true;
    }
    m_impl->currentSyncIndex =
        (m_impl->currentSyncIndex + 1u) % static_cast<std::uint32_t>(m_impl->frameSyncs.size());

    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        return SwapchainStatus::OutOfDate;
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        return std::unexpected(swapError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkQueuePresentKHR failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    return res == VK_SUBOPTIMAL_KHR ? SwapchainStatus::Suboptimal : SwapchainStatus::Ok;
}

std::expected<SwapchainStatus, core::Error> Swapchain::resize(Extent2D newExtent) {
    if (m_impl->closed) {
        return std::unexpected(swapError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "Swapchain::resize called after close()"));
    }
    return m_impl->recreate(newExtent);
}

Extent2D Swapchain::extent() const noexcept {
    return m_impl->extent;
}

Format Swapchain::format() const noexcept {
    return m_impl->format;
}

PresentMode Swapchain::presentMode() const noexcept {
    return m_impl->presentMode;
}

std::uint32_t Swapchain::imageCount() const noexcept {
    return static_cast<std::uint32_t>(m_impl->swapImages.size());
}

bool Swapchain::isClosed() const noexcept {
    return m_impl->closed;
}

void Swapchain::close() noexcept {
    if (m_impl != nullptr) {
        const bool lost = m_impl->queues != nullptr && m_impl->queues->isDeviceLost();
        m_impl->closeInternal(lost);
    }
}

} // namespace ar::rhi
