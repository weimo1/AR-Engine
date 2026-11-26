#include "Presentation.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <limits>
#include <string>
#include <utility>

#include "PresentationUtil.h"
#include "binding/DescriptorHeapTable.h"
#include "core/Diagnostics.h"
#include "core/Profile.h"
#include "resources/DeviceResources.h"
#include "rhi/RhiSession.h"

namespace ar::rhi::detail {
namespace {

using presentation::create;
using presentation::failed;
using presentation::kFrameTimeout;
using presentation::toVkFormat;
using presentation::unavailable;

bool presentEnqueued(VkResult result) {
    // Surface rejection still enqueues work. On device loss or an unknown result,
    // keep the fence in the terminal wait because the operation may have reached the queue.
    return result != VK_ERROR_OUT_OF_HOST_MEMORY && result != VK_ERROR_OUT_OF_DEVICE_MEMORY &&
           result != VK_ERROR_VALIDATION_FAILED_EXT;
}

} // namespace

Presentation::Presentation(VkDevice device, VkQueue graphicsQueue, VkQueue presentQueue) noexcept
    : m_device(device), m_graphicsQueue(graphicsQueue), m_presentQueue(presentQueue) {}

std::expected<void, core::Error> Presentation::open(
    VkPhysicalDevice physical,
    VkSurfaceKHR surface,
    std::uint32_t graphicsFamily,
    std::uint32_t presentFamily,
    VkExtent2D framebuffer,
    const TriangleShaders* shaders,
    bool enableScreenshot,
    VkDescriptorSetLayout bindingLayout,
    VkDescriptorSet bindingSet,
    StaticSceneDraw* staticScene,
    bool enableGBuffer,
    const DeferredLighting* lighting,
    PlanPresentationGraph planner,
    const PresentationSpec* spec,
    DescriptorHeapTable* heapBinding,
    DeviceResources* resources,
    const OverlayShaders* overlayShaders,
    PresentMode requestedPresentMode) {
    if (!vkGetPhysicalDeviceSurfaceCapabilitiesKHR || !vkGetPhysicalDeviceSurfaceFormatsKHR ||
        !vkCreateSwapchainKHR || !vkDestroySwapchainKHR || !vkGetSwapchainImagesKHR ||
        !vkAcquireNextImageKHR || !vkQueuePresentKHR) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Capability,
                "Vulkan swapchain entry points are unavailable",
                std::nullopt});
    }
    m_physical = physical;
    m_surface = surface;
    m_graphicsFamily = graphicsFamily;
    m_presentFamily = presentFamily;
    m_shaders = shaders;
    m_enableScreenshot = enableScreenshot;
    m_bindingSet = bindingSet;
    m_heapBinding = heapBinding;
    m_staticScene = staticScene;
    m_enableGBuffer = enableGBuffer;
    m_spec = spec ? *spec : PresentationSpec{};
    m_planPresentation = planner;
    m_lighting = lighting;
    m_requestedPresentMode = requestedPresentMode;
    m_activePresentMode = PresentMode::Fifo;
    if (m_heapBinding) {
        const auto& plan = m_heapBinding->plan();
        if (plan.imageStride == 0 || plan.samplerStride == 0 || plan.bufferStride == 0 ||
            plan.imageRegionSize < kHeapTotalSceneImages * plan.imageStride ||
            plan.bufferRegionSize < kHeapSceneBufferCount * plan.bufferStride ||
            plan.samplerRegionSize < kHeapSceneSamplerCount * plan.samplerStride ||
            plan.imageStride > (std::numeric_limits<std::uint32_t>::max)() ||
            plan.imageRegionSize > (std::numeric_limits<std::uint32_t>::max)() ||
            plan.samplerStride > (std::numeric_limits<std::uint32_t>::max)() ||
            plan.samplerRegionSize > (std::numeric_limits<std::uint32_t>::max)() ||
            plan.bufferBaseOffset > (std::numeric_limits<std::uint32_t>::max)() ||
            plan.bufferStride > (std::numeric_limits<std::uint32_t>::max)() ||
            plan.bufferRegionSize >
                (std::numeric_limits<std::uint32_t>::max)() - plan.bufferBaseOffset) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::QueryFailed,
                    core::ErrorStage::Capability,
                    "Descriptor Heap offsets or strides exceed 32-bit mapping fields",
                    std::nullopt});
        }
    }
    VkPhysicalDeviceProperties deviceProps{};
    vkGetPhysicalDeviceProperties(m_physical, &deviceProps);
    m_timestampPeriodNs = deviceProps.limits.timestampPeriod;
    std::uint32_t queueFamilyCount = 0u;
    vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &queueFamilyCount, nullptr);
    if (graphicsFamily < queueFamilyCount) {
        std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(
            m_physical, &queueFamilyCount, queueFamilies.data());
        m_timestampValidBits = queueFamilies[graphicsFamily].timestampValidBits;
    } else {
        m_timestampValidBits = 0u;
    }
    if (m_timestampPeriodNs <= 0.F || m_timestampValidBits == 0u || vkCreateQueryPool == nullptr ||
        vkDestroyQueryPool == nullptr || vkCmdResetQueryPool == nullptr ||
        vkCmdWriteTimestamp2 == nullptr || vkGetQueryPoolResults == nullptr) {
        m_timestampValidBits = 0u;
        m_timestampUnavailableReason =
            m_timestampPeriodNs <= 0.F ? "physical device reports non-positive timestampPeriod"
                                       : "graphics queue does not support GPU timestamp queries";
        m_latestTimings = {};
        m_latestTimings.unavailableReason = m_timestampUnavailableReason;
    } else {
        m_timestampUnavailableReason.clear();
        m_latestTimings = {};
        m_latestTimings.unavailableReason = "awaiting first completed GPU frame";
    }

    for (Frame& frame : m_frames) {
        if (auto created = createFrame(frame, graphicsFamily); !created) {
            return created;
        }
    }
    if (overlayShaders && resources) {
        m_overlay.emplace(m_device, *resources, m_heapBinding, *overlayShaders);
        if (auto opened = m_overlay->open(); !opened) {
            return opened;
        }
    }
    if (m_shaders && !m_heapBinding) {
        const auto indirectLayout =
            m_staticScene ? m_staticScene->indirectLayout() : VK_NULL_HANDLE;
        const std::array setLayouts{bindingLayout, indirectLayout};
        VkPipelineLayoutCreateInfo layout{};
        layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        if (bindingLayout) {
            layout.setLayoutCount = indirectLayout ? 2u : 1u;
            layout.pSetLayouts = setLayouts.data();
        }
        const VkPushConstantRange matrix{
            m_enableGBuffer ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
                            : static_cast<VkShaderStageFlags>(VK_SHADER_STAGE_VERTEX_BIT),
            0,
            m_enableGBuffer ? 128u : 64u};
        if (m_staticScene && !indirectLayout) {
            layout.pushConstantRangeCount = 1;
            layout.pPushConstantRanges = &matrix;
        }
        if (auto created = create(
                m_device,
                m_pipelineLayout,
                layout,
                vkCreatePipelineLayout,
                "vkCreatePipelineLayout");
            !created) {
            return created;
        }
    }
    if (m_lighting && !m_heapBinding) {
        if (auto created = createLightingLayout(); !created) {
            return created;
        }
    }
    if (m_lighting) {
        if (auto created = createPersistentLightingResources(); !created) {
            return created;
        }
    }
    auto created = createSwapchain(framebuffer);
    if (!created) {
        return std::unexpected(std::move(created.error()));
    }
    if (!*created) {
        return std::unexpected(unavailable("the initial surface has no drawable extent"));
    }
    return {};
}

std::expected<bool, core::Error> Presentation::createSwapchain(VkExtent2D framebuffer) {
    VkSurfaceCapabilitiesKHR caps{};
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physical, m_surface, &caps);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", result));
    }
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        return std::unexpected(unavailable("the surface does not support color attachments"));
    }
    m_swapchain.extent = caps.currentExtent;
    if (m_swapchain.extent.width == std::numeric_limits<std::uint32_t>::max()) {
        m_swapchain.extent = {
            std::clamp(framebuffer.width, caps.minImageExtent.width, caps.maxImageExtent.width),
            std::clamp(framebuffer.height, caps.minImageExtent.height, caps.maxImageExtent.height),
        };
    }
    if (m_swapchain.extent.width == 0 || m_swapchain.extent.height == 0) {
        return false;
    }

    std::uint32_t count = 0;
    result = vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical, m_surface, &count, nullptr);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkGetPhysicalDeviceSurfaceFormatsKHR", result));
    }
    std::vector<VkSurfaceFormatKHR> formats(count);
    if (formats.empty()) {
        return std::unexpected(unavailable("the surface has no formats"));
    }
    result = vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical, m_surface, &count, formats.data());
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkGetPhysicalDeviceSurfaceFormatsKHR", result));
    }
    formats.resize(count);
    if (formats.empty()) {
        return std::unexpected(unavailable("the surface has no formats"));
    }
    constexpr std::array preferredFormats{
        VK_FORMAT_B8G8R8A8_SRGB,
        VK_FORMAT_R8G8B8A8_SRGB,
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_R8G8B8A8_UNORM};
    const auto format = std::ranges::find_if(preferredFormats, [&](VkFormat candidate) {
        return std::ranges::any_of(formats, [candidate](const VkSurfaceFormatKHR& surfaceFormat) {
            return surfaceFormat.format == candidate &&
                   surfaceFormat.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        });
    });
    if (format == preferredFormats.end()) {
        return std::unexpected(unavailable("the surface has no supported 8-bit SDR color format"));
    }
    m_swapchain.format = *format;
    if (m_enableScreenshot && !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return std::unexpected(
            unavailable("the surface cannot copy swapchain images for screenshots"));
    }
    std::uint32_t imageCount = std::max(3u, caps.minImageCount);
    if (caps.maxImageCount != 0) {
        imageCount = std::min(imageCount, caps.maxImageCount);
    }
    constexpr std::array alphaModes{
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR};
    const auto alpha = std::ranges::find_if(alphaModes, [&](VkCompositeAlphaFlagBitsKHR mode) {
        return (caps.supportedCompositeAlpha & mode) != 0;
    });
    if (alpha == alphaModes.end()) {
        return std::unexpected(unavailable("the surface has no supported composite alpha mode"));
    }

    const std::array families{m_graphicsFamily, m_presentFamily};
    VkSwapchainCreateInfoKHR swapchain{};
    swapchain.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swapchain.surface = m_surface;
    swapchain.minImageCount = imageCount;
    swapchain.imageFormat = *format;
    swapchain.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    swapchain.imageExtent = m_swapchain.extent;
    swapchain.imageArrayLayers = 1;
    swapchain.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (m_enableScreenshot) {
        swapchain.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    swapchain.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (m_graphicsFamily != m_presentFamily) {
        swapchain.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        swapchain.queueFamilyIndexCount = static_cast<std::uint32_t>(families.size());
        swapchain.pQueueFamilyIndices = families.data();
    }
    VkPresentModeKHR chosenPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    m_activePresentMode = PresentMode::Fifo;
    if (m_requestedPresentMode != PresentMode::Fifo &&
        vkGetPhysicalDeviceSurfacePresentModesKHR != nullptr) {
        std::uint32_t modeCount = 0u;
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(m_physical, m_surface, &modeCount, nullptr) ==
                VK_SUCCESS &&
            modeCount > 0u) {
            std::vector<VkPresentModeKHR> modes(modeCount);
            if (vkGetPhysicalDeviceSurfacePresentModesKHR(
                    m_physical, m_surface, &modeCount, modes.data()) == VK_SUCCESS) {
                modes.resize(modeCount);
                const auto supports = [&](VkPresentModeKHR candidate) {
                    return std::ranges::find(modes, candidate) != modes.end();
                };
                if (m_requestedPresentMode == PresentMode::Immediate) {
                    if (supports(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
                        chosenPresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                        m_activePresentMode = PresentMode::Immediate;
                    } else if (supports(VK_PRESENT_MODE_MAILBOX_KHR)) {
                        chosenPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
                        m_activePresentMode = PresentMode::Mailbox;
                    }
                } else if (m_requestedPresentMode == PresentMode::Mailbox) {
                    if (supports(VK_PRESENT_MODE_MAILBOX_KHR)) {
                        chosenPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
                        m_activePresentMode = PresentMode::Mailbox;
                    } else if (supports(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
                        chosenPresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                        m_activePresentMode = PresentMode::Immediate;
                    }
                }
            }
        }
    }
    swapchain.preTransform = caps.currentTransform;
    swapchain.compositeAlpha = *alpha;
    swapchain.presentMode = chosenPresentMode;
    swapchain.clipped = VK_TRUE;
    if (auto created = create(
            m_device, m_swapchain.handle, swapchain, vkCreateSwapchainKHR, "vkCreateSwapchainKHR");
        !created) {
        return std::unexpected(std::move(created.error()));
    }

    result = vkGetSwapchainImagesKHR(m_device, m_swapchain.handle, &count, nullptr);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkGetSwapchainImagesKHR", result));
    }
    std::vector<VkImage> images(count);
    if (!images.empty()) {
        result = vkGetSwapchainImagesKHR(m_device, m_swapchain.handle, &count, images.data());
        if (result != VK_SUCCESS) {
            return std::unexpected(failed("vkGetSwapchainImagesKHR", result));
        }
    }
    if (count == 0) {
        return std::unexpected(unavailable("the swapchain has no images"));
    }
    m_swapchain.images.resize(count);
    for (std::size_t index = 0; index < m_swapchain.images.size(); ++index) {
        Image& image = m_swapchain.images[index];
        image.handle = images[index];
        VkImageViewCreateInfo view{};
        view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = image.handle;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = *format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (auto created =
                create(m_device, image.view, view, vkCreateImageView, "vkCreateImageView");
            !created) {
            return std::unexpected(std::move(created.error()));
        }
    }

    if (m_enableScreenshot) {
        for (auto& readback : m_swapchain.readbacks) {
            if (auto created = createReadback(m_physical, readback); !created) {
                return std::unexpected(std::move(created.error()));
            }
        }
    }
    m_viewportColorFormat = selectViewportColorFormat(*format);
    if (m_staticScene || m_lighting) {
        auto directViewport = createViewportResources(m_swapchain.extent, false);
        if (!directViewport) {
            return std::unexpected(std::move(directViewport.error()));
        }
        m_directViewport = std::move(*directViewport);
    }
    if (m_editorViewport && m_editorViewport->viewportColorFormat != m_viewportColorFormat) {
        const VkExtent2D prevExtent = m_editorViewport->extent;
        auto recreated = createViewportResources(prevExtent, true);
        if (!recreated) {
            return std::unexpected(std::move(recreated.error()));
        }
        m_editorViewport = std::move(*recreated);
        if (m_overlay) {
            m_overlay->setViewportState(
                static_cast<std::uint32_t>(m_editorViewport->generation),
                true,
                isSrgbFormat(m_editorViewport->viewportColorFormat));
        }
    }
    if (m_lighting && m_heapBinding && m_environmentReady) {
        if (auto written = writeEnvironmentHeapDescriptors(m_environment); !written) {
            return std::unexpected(std::move(written.error()));
        }
    }
    if (m_shaders) {
        const VkFormat geometryOutput = m_lighting ? VK_FORMAT_UNDEFINED : *format;
        const PipelineKind geometryKind = (m_staticScene && m_staticScene->indirectEnabled())
                                              ? PipelineKind::IndirectGeometry
                                              : PipelineKind::DirectGeometry;
        if (auto created = createGraphicsPipeline(
                geometryOutput,
                m_shaders->vertex,
                m_shaders->fragment,
                m_swapchain.pipeline,
                geometryKind);
            !created) {
            return std::unexpected(std::move(created.error()));
        }
    }
    if (m_lighting) {
        if (auto created = createGraphicsPipeline(
                toVkFormat(m_spec.hdrFormat),
                m_lighting->vertex,
                m_lighting->directFragment,
                m_swapchain.directPipeline,
                PipelineKind::DeferredLighting);
            !created) {
            return std::unexpected(std::move(created.error()));
        }
        if (auto created = createGraphicsPipeline(
                *format,
                m_lighting->vertex,
                m_lighting->displayFragment,
                m_swapchain.displayPipeline,
                PipelineKind::Display);
            !created) {
            return std::unexpected(std::move(created.error()));
        }
        if (m_viewportColorFormat != VK_FORMAT_UNDEFINED && m_viewportColorFormat != *format) {
            if (auto created = createGraphicsPipeline(
                    m_viewportColorFormat,
                    m_lighting->vertex,
                    m_lighting->displayFragment,
                    m_swapchain.viewportDisplayPipeline,
                    PipelineKind::Display);
                !created) {
                return std::unexpected(std::move(created.error()));
            }
        }
    }
    if (m_overlay) {
        if (auto created = m_overlay->createPipeline(*format); !created) {
            return std::unexpected(std::move(created.error()));
        }
    }
    m_requestedExtent = framebuffer;
    return true;
}

VkFormat Presentation::selectViewportColorFormat(VkFormat swapchainFormat) const noexcept {
    constexpr VkFormatFeatureFlags required =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    const auto supported = [&](VkFormat candidate) {
        if (candidate == VK_FORMAT_UNDEFINED) {
            return false;
        }
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(m_physical, candidate, &props);
        return (props.optimalTilingFeatures & required) == required;
    };
    if (isSrgbFormat(swapchainFormat)) {
        for (const VkFormat candidate :
             {swapchainFormat,
              VK_FORMAT_R8G8B8A8_SRGB,
              VK_FORMAT_B8G8R8A8_SRGB,
              VK_FORMAT_R8G8B8A8_UNORM,
              VK_FORMAT_B8G8R8A8_UNORM}) {
            if (supported(candidate)) {
                return candidate;
            }
        }
    } else {
        for (const VkFormat candidate :
             {swapchainFormat, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}) {
            if (supported(candidate)) {
                return candidate;
            }
        }
    }
    return swapchainFormat;
}

std::expected<std::shared_ptr<ViewportResources>, core::Error>
Presentation::createViewportResources(VkExtent2D extent, bool createViewportColor) {
    ViewportResources::CreateParams params{};
    params.device = m_device;
    params.staticScene = m_staticScene;
    params.extent = extent;
    params.spec = &m_spec;
    params.enableGBuffer = m_enableGBuffer;
    params.enableLighting = m_lighting != nullptr;
    params.enableEnvironment = m_lighting != nullptr && m_lighting->environmentLighting;
    params.enableShadow = m_lighting != nullptr && m_lighting->shadow.has_value();
    params.enableScreenshot = m_enableScreenshot;
    params.heapMode = m_heapBinding != nullptr;
    params.createViewportColor = createViewportColor;
    params.viewportColorFormat = m_viewportColorFormat;
    params.lightingSetLayout = m_lightingSetLayout;
    params.displaySetLayout = m_displaySetLayout;
    params.shadowDepth = &m_shadowDepth;
    params.lightingFrames = &m_lightingFrames;
    params.environment = &m_environment;
    params.environmentReady = m_environmentReady;
    std::uint64_t nextGen = ++m_viewportGenCounter;
    if ((nextGen & 0xffffffffu) == 0u) {
        nextGen = ++m_viewportGenCounter;
    }
    params.generation = nextGen;
    return ViewportResources::create(params);
}

void Presentation::retireCompletedViewports() noexcept {
    AR_PROFILE_SCOPE_N("Viewport.Retire");
    for (Frame& frame : m_frames) {
        if (!frame.boundViewport) {
            continue;
        }
        if (!frame.submitted.pending) {
            frame.boundViewport.reset();
            continue;
        }
        if (vkGetFenceStatus(m_device, frame.submitted.handle) == VK_SUCCESS) {
            frame.submitted.pending = false;
            frame.boundViewport.reset();
        }
    }
    std::erase_if(m_retiredViewports, [](const std::shared_ptr<ViewportResources>& vp) {
        return !vp || vp.use_count() == 1;
    });
}

void Presentation::enforceRetiredViewportBudget() noexcept {
    retireCompletedViewports();
    while (m_retiredViewports.size() >= kMaxRetiredViewports) {
        Frame* oldest = nullptr;
        for (Frame& frame : m_frames) {
            if (!frame.boundViewport || !frame.submitted.pending) {
                continue;
            }
            const bool holdsRetired =
                std::ranges::any_of(m_retiredViewports, [&](const auto& retired) {
                    return retired.get() == frame.boundViewport.get();
                });
            if (holdsRetired && (oldest == nullptr || frame.submission < oldest->submission)) {
                oldest = &frame;
            }
        }
        if (oldest == nullptr) {
            break;
        }
        const VkResult waited =
            vkWaitForFences(m_device, 1u, &oldest->submitted.handle, VK_TRUE, kFrameTimeout);
        if (waited != VK_SUCCESS && waited != VK_ERROR_DEVICE_LOST) {
            break;
        }
        oldest->submitted.pending = false;
        oldest->boundViewport.reset();
        retireCompletedViewports();
    }
}

std::expected<void, core::Error> Presentation::setSceneOutputMode(SceneOutputMode mode) {
    if (mode == SceneOutputMode::EditorViewport &&
        (!m_lighting || !m_enableGBuffer || !m_staticScene || !m_overlay)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "editor offscreen viewport requires deferred lighting, GBuffer, static scene, and "
                "overlay rendering",
                std::nullopt});
    }
    m_outputMode = mode;
    return {};
}

std::expected<ViewportSnapshot, core::Error>
Presentation::configureViewport(ViewportRequest request) {
    if (!m_lighting || !m_enableGBuffer || !m_staticScene || !m_overlay) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "offscreen viewport requires deferred lighting, GBuffer, static scene, and "
                "overlay rendering",
                std::nullopt});
    }
    constexpr std::uint32_t kMaxViewportExtent = 16384u;
    if (request.width > kMaxViewportExtent || request.height > kMaxViewportExtent) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "offscreen viewport dimensions exceed maximum supported extent",
                std::nullopt});
    }
    if (request.width == 0u || request.height == 0u) {
        if (m_editorViewport) {
            m_retiredViewports.push_back(std::move(m_editorViewport));
            retireCompletedViewports();
        }
        m_overlay->setViewportState(0u, false, false);
        return ViewportSnapshot{};
    }
    if (m_editorViewport && m_editorViewport->extent.width == request.width &&
        m_editorViewport->extent.height == request.height &&
        m_editorViewport->viewportColorFormat == m_viewportColorFormat) {
        return viewportSnapshot();
    }
    enforceRetiredViewportBudget();
    auto candidate = createViewportResources({request.width, request.height}, true);
    if (!candidate) {
        return std::unexpected(std::move(candidate.error()));
    }
    {
        AR_PROFILE_SCOPE_N("Viewport.Publish");
        if (m_editorViewport) {
            m_retiredViewports.push_back(std::move(m_editorViewport));
        }
        m_editorViewport = std::move(*candidate);
        m_overlay->setViewportState(
            static_cast<std::uint32_t>(m_editorViewport->generation),
            true,
            isSrgbFormat(m_editorViewport->viewportColorFormat));
        retireCompletedViewports();
    }
    return viewportSnapshot();
}

ViewportSnapshot Presentation::viewportSnapshot() const noexcept {
    if (!m_editorViewport || m_editorViewport->extent.width == 0u ||
        m_editorViewport->extent.height == 0u) {
        return ViewportSnapshot{};
    }
    return ViewportSnapshot{
        OverlayTextureId{
            kOverlayViewportTextureIndex, static_cast<std::uint32_t>(m_editorViewport->generation)},
        m_editorViewport->generation,
        m_editorViewport->extent.width,
        m_editorViewport->extent.height,
        true};
}

std::expected<OverlayTextureId, core::Error>
Presentation::registerOverlayTexture(const OverlayTextureDesc& desc) {
    if (!m_overlay) {
        return std::unexpected(unavailable("overlay rendering is not enabled"));
    }
    return m_overlay->registerTexture(desc);
}

std::expected<void, core::Error> Presentation::unregisterOverlayTexture(OverlayTextureId id) {
    if (!m_overlay) {
        return std::unexpected(unavailable("overlay rendering is not enabled"));
    }
    if (auto error = drainFrames()) {
        return std::unexpected(std::move(*error));
    }
    return m_overlay->unregisterTexture(id);
}

std::expected<void, core::Error>
Presentation::createFrame(Frame& frame, std::uint32_t graphicsFamily) {
    VkCommandPoolCreateInfo pool{};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.queueFamilyIndex = graphicsFamily;
    if (auto created =
            create(m_device, frame.pool, pool, vkCreateCommandPool, "vkCreateCommandPool");
        !created) {
        return created;
    }
    VkCommandBufferAllocateInfo commands{};
    commands.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commands.commandPool = frame.pool;
    commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commands.commandBufferCount = 1;
    const VkResult result = vkAllocateCommandBuffers(m_device, &commands, &frame.commands);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkAllocateCommandBuffers", result));
    }
    VkSemaphoreCreateInfo semaphore{};
    semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (VkSemaphore* handle : {&frame.imageAvailable, &frame.renderingFinished}) {
        if (auto created =
                create(m_device, *handle, semaphore, vkCreateSemaphore, "vkCreateSemaphore");
            !created) {
            return created;
        }
    }
    VkFenceCreateInfo fence{};
    fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (Fence* slot : {&frame.acquired, &frame.submitted, &frame.presented}) {
        if (auto created = create(m_device, slot->handle, fence, vkCreateFence, "vkCreateFence");
            !created) {
            return created;
        }
    }
    if (m_timestampValidBits > 0u && m_timestampPeriodNs > 0.F) {
        VkQueryPoolCreateInfo queryPool{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        queryPool.queryType = VK_QUERY_TYPE_TIMESTAMP;
        queryPool.queryCount = kTimestampCount;
        if (auto created = create(
                m_device, frame.queryPool, queryPool, vkCreateQueryPool, "vkCreateQueryPool");
            !created) {
            return created;
        }
    }
    return {};
}

void Presentation::writeTimestamp(
    VkCommandBuffer commands,
    VkQueryPool pool,
    TimestampSlot slot,
    VkPipelineStageFlags2 stage) const noexcept {
    if (pool != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(commands, stage, pool, static_cast<std::uint32_t>(slot));
    }
}

void Presentation::harvestTimestamps(Frame& frame) noexcept {
    if (!frame.hasPendingTimestamps) {
        return;
    }
    frame.hasPendingTimestamps = false;
    GpuFrameTimings sample{};
    sample.frameNumber = frame.timestampFrame;
    if (frame.queryPool == VK_NULL_HANDLE || m_timestampValidBits == 0u ||
        m_timestampPeriodNs <= 0.F) {
        sample.available = false;
        sample.unavailableReason = m_timestampUnavailableReason.empty()
                                       ? "GPU timestamps unavailable"
                                       : m_timestampUnavailableReason;
    } else {
        std::array<std::uint64_t, kTimestampCount * 2u> raw{};
        const VkResult status = vkGetQueryPoolResults(
            m_device,
            frame.queryPool,
            0u,
            kTimestampCount,
            sizeof(raw),
            raw.data(),
            2u * sizeof(std::uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (status != VK_SUCCESS && status != VK_NOT_READY) {
            sample.available = false;
            sample.unavailableReason = "vkGetQueryPoolResults failed";
        } else {
            const std::uint64_t mask = m_timestampValidBits >= 64u
                                           ? ~std::uint64_t{0u}
                                           : ((std::uint64_t{1u} << m_timestampValidBits) - 1u);
            const double ticksToMs = static_cast<double>(m_timestampPeriodNs) * 1e-6;
            const auto spanMs = [&](TimestampSlot begin,
                                    TimestampSlot end) -> std::optional<double> {
                const auto b = static_cast<std::size_t>(begin) * 2u;
                const auto e = static_cast<std::size_t>(end) * 2u;
                if (raw[b + 1u] == 0u || raw[e + 1u] == 0u) {
                    return std::nullopt;
                }
                const std::uint64_t delta = (raw[e] - raw[b]) & mask;
                return static_cast<double>(delta) * ticksToMs;
            };
            sample.totalGpuMs = spanMs(TimestampSlot::FrameBegin, TimestampSlot::FrameEnd);
            if (sample.totalGpuMs) {
                sample.available = true;
                if ((frame.timestampPassMask & kPassShadow) != 0u) {
                    sample.shadowMs = spanMs(TimestampSlot::ShadowBegin, TimestampSlot::ShadowEnd);
                }
                if ((frame.timestampPassMask & kPassCull) != 0u) {
                    sample.cullMs = spanMs(TimestampSlot::CullBegin, TimestampSlot::CullEnd);
                }
                if ((frame.timestampPassMask & kPassGeometry) != 0u) {
                    sample.geometryMs =
                        spanMs(TimestampSlot::GeometryBegin, TimestampSlot::GeometryEnd);
                }
                if ((frame.timestampPassMask & kPassLighting) != 0u) {
                    sample.lightingMs =
                        spanMs(TimestampSlot::LightingBegin, TimestampSlot::LightingEnd);
                }
                if ((frame.timestampPassMask & kPassDisplay) != 0u) {
                    sample.displayMs =
                        spanMs(TimestampSlot::DisplayBegin, TimestampSlot::DisplayEnd);
                }
                if ((frame.timestampPassMask & kPassOverlay) != 0u) {
                    sample.overlayMs =
                        spanMs(TimestampSlot::OverlayBegin, TimestampSlot::OverlayEnd);
                }
            } else {
                sample.available = false;
                sample.unavailableReason = "GPU timestamp queries were not available";
            }
        }
    }
    if (m_staticScene && m_staticScene->gpuCullEnabled() &&
        m_staticScene->readIndirectCountsEnabled()) {
        const auto slot = static_cast<std::size_t>(&frame - m_frames.data());
        if (auto counts = m_staticScene->readIndirectCounts(slot); counts) {
            sample.visibleCount = counts->visibleCount;
            sample.drawCount = counts->drawCount;
            sample.overflowed = counts->visibleCount > counts->capacity;
        }
    }
    m_latestTimings = sample;
    if (m_completedTimings.size() >= 65536u) {
        m_completedTimings.erase(m_completedTimings.begin());
    }
    m_completedTimings.push_back(std::move(sample));
}

std::vector<GpuFrameTimings> Presentation::takeCompletedGpuTimings() {
    std::vector<GpuFrameTimings> out;
    out.swap(m_completedTimings);
    std::ranges::sort(out, {}, &GpuFrameTimings::frameNumber);
    return out;
}

std::expected<void, core::Error> Presentation::uploadOverlayFont(const OverlayFontAtlas& atlas) {
    if (!m_overlay) {
        return std::unexpected(unavailable("overlay rendering is not enabled"));
    }
    if (auto error = drainFrames()) {
        return std::unexpected(std::move(*error));
    }
    return m_overlay->uploadFont(atlas);
}

std::expected<std::vector<GpuFrameTimings>, core::Error> Presentation::drainCompletedGpuTimings() {
    if (auto error = drainFrames()) {
        return std::unexpected(std::move(*error));
    }
    for (Frame& frame : m_frames) {
        harvestTimestamps(frame);
    }
    std::vector<GpuFrameTimings> out;
    out.swap(m_completedTimings);
    std::ranges::sort(out, {}, &GpuFrameTimings::frameNumber);
    return out;
}

std::expected<void, core::Error> Presentation::record(
    Frame& frame,
    const Image& image,
    const ViewportResources* viewport,
    bool editorViewport,
    VkBuffer capture,
    const PresentationGraphPlan* plan,
    const OverlayDrawList* overlay,
    bool overlayActive) {
    VkCommandBuffer commands = frame.commands;
    const bool sceneActive = !editorViewport || (viewport != nullptr);
    const VkExtent2D sceneExtent = viewport ? viewport->extent : m_swapchain.extent;
    const float inverseAspect =
        static_cast<float>(sceneExtent.height) / static_cast<float>(sceneExtent.width);
    const bool activeShadows = sceneActive && activeShadowPass();
    const DebugViewMode effectiveView =
        (m_debugView == DebugViewMode::ShadowDepth && !activeShadows) ? DebugViewMode::Final
                                                                      : m_debugView;
    frame.timestampPassMask = sceneActive ? kPassGeometry : 0u;
    if (sceneActive && m_staticScene) {
        if (auto updated = m_staticScene->updateFrameView(m_frameIndex, m_frameView, inverseAspect);
            !updated) {
            return updated;
        }
    }
    if (sceneActive && m_lighting) {
        if (auto updated = writeLightingFrame(m_frameIndex, sceneExtent, activeShadows); !updated) {
            return updated;
        }
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult result = vkBeginCommandBuffer(commands, &begin);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkBeginCommandBuffer", result));
    }
    if (frame.queryPool != VK_NULL_HANDLE) {
        vkCmdResetQueryPool(commands, frame.queryPool, 0u, kTimestampCount);
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::FrameBegin,
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    }
    if (m_heapBinding) {
        const VkBindHeapInfoEXT resourceBind = m_heapBinding->resourceBindInfo();
        const VkBindHeapInfoEXT samplerBind = m_heapBinding->samplerBindInfo();
        m_heapBinding->dispatch().cmdBindResourceHeap(commands, &resourceBind);
        m_heapBinding->dispatch().cmdBindSamplerHeap(commands, &samplerBind);
    }
    if (plan && activeShadows) {
        frame.timestampPassMask |= kPassShadow;
        recordShadow(commands, frame.queryPool, image, viewport, *plan);
    }

    VkImageMemoryBarrier2 barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    // Acquire is waited at COLOR_ATTACHMENT_OUTPUT, including the layout transition.
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image.handle;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dependency{};
    dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &barrier;
    if (sceneActive) {
        if (plan) {
            recordGraphBarriers(commands, image, viewport, *plan, PresentationPass::Geometry);
            dependency.imageMemoryBarrierCount = 0;
            dependency.pImageMemoryBarriers = nullptr;
        } else {
            vkCmdPipelineBarrier2(commands, &dependency);
        }

        VkRenderingAttachmentInfo color{};
        color.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color.imageView = image.view;
        color.imageLayout = barrier.newLayout;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color = {
            {m_spec.clearColor[0],
             m_spec.clearColor[1],
             m_spec.clearColor[2],
             m_spec.clearColor[3]}};
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea.extent = sceneExtent;
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        std::array<VkRenderingAttachmentInfo, 4> colors{};
        colors[0] = color;
        if (m_lighting) {
            colors[0].imageView = VK_NULL_HANDLE;
        }
        rendering.pColorAttachments = colors.data();
        if (m_enableGBuffer && viewport) {
            const auto& attachments = viewport->slots[m_frameIndex].gbuffer;
            for (std::size_t index = 0; index < attachments.size(); ++index) {
                auto& target = colors[index + 1];
                target = color;
                target.imageView = attachments[index].view;
                target.clearValue = {};
            }
            rendering.colorAttachmentCount = static_cast<std::uint32_t>(colors.size());
        }
        VkRenderingAttachmentInfo depthAttachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (m_staticScene && viewport) {
            const auto& depth = viewport->slots[m_frameIndex].depth;
            if (!plan) {
                VkImageMemoryBarrier2 transition{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                transition.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                          VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                transition.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                transition.dstStageMask = transition.srcStageMask;
                transition.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                           VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                transition.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                transition.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                transition.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                transition.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                transition.image = depth.image;
                transition.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
                VkDependencyInfo depthDependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                depthDependency.imageMemoryBarrierCount = 1;
                depthDependency.pImageMemoryBarriers = &transition;
                vkCmdPipelineBarrier2(commands, &depthDependency);
            }
            depthAttachment.imageView = depth.view;
            depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            depthAttachment.storeOp =
                m_enableGBuffer ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            depthAttachment.clearValue.depthStencil = {m_spec.depthClear, 0};
            rendering.pDepthAttachment = &depthAttachment;
        }
        const auto* cull = m_cullFrames[m_frameIndex];
        const bool gpuCullActive =
            (cull != nullptr) || (m_staticScene && plan && m_staticScene->gpuCullEnabled());
        if (gpuCullActive) {
            frame.timestampPassMask |= kPassCull;
            writeTimestamp(
                commands,
                frame.queryPool,
                TimestampSlot::CullBegin,
                VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
        }
        if (cull) {
            cull->recordCull(commands, m_cullObjects, true);
        }
        if (m_staticScene && plan && m_staticScene->gpuCullEnabled()) {
            m_staticScene->cull(commands, m_frameIndex, *plan);
        }
        if (gpuCullActive) {
            writeTimestamp(
                commands,
                frame.queryPool,
                TimestampSlot::CullEnd,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
        }
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::GeometryBegin,
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
        vkCmdBeginRendering(commands, &rendering);
        if (m_swapchain.pipeline) {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_swapchain.pipeline);
            const float h = static_cast<float>(sceneExtent.height);
            const VkViewport vp{
                0.F,
                m_enableGBuffer ? h : 0.F,
                static_cast<float>(sceneExtent.width),
                m_enableGBuffer ? -h : h,
                0.F,
                1.F};
            const VkRect2D scissor{{0, 0}, sceneExtent};
            vkCmdSetViewport(commands, 0u, 1u, &vp);
            vkCmdSetScissor(commands, 0u, 1u, &scissor);
            if (m_bindingSet) {
                vkCmdBindDescriptorSets(
                    commands,
                    VK_PIPELINE_BIND_POINT_GRAPHICS,
                    m_pipelineLayout,
                    0,
                    1,
                    &m_bindingSet,
                    0,
                    nullptr);
            }
            if (cull) {
                cull->drawCull(commands);
            } else if (m_staticScene) {
                m_staticScene->record(
                    commands, m_pipelineLayout, m_frameView, inverseAspect, m_frameIndex);
            } else {
                vkCmdDraw(commands, 3, 1, 0, 0);
            }
        }
        vkCmdEndRendering(commands);
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::GeometryEnd,
            VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
        if (m_staticScene && plan && m_staticScene->gpuCullEnabled() &&
            (capture || m_staticScene->readIndirectCountsEnabled())) {
            m_staticScene->indirectReadback(commands, m_frameIndex, *plan);
        }
        if (m_lighting && plan && viewport) {
            if (m_lighting->shadow && !activeShadows &&
                m_shadowStates[m_frameIndex].layout != GraphLayout::ShaderRead) {
                VkImageMemoryBarrier2 shadowInit{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                shadowInit.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
                shadowInit.srcAccessMask = VK_ACCESS_2_NONE;
                shadowInit.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                shadowInit.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                shadowInit.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                shadowInit.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                shadowInit.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                shadowInit.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                shadowInit.image = m_shadowDepth[m_frameIndex].image;
                shadowInit.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
                VkDependencyInfo shadowInitDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                shadowInitDep.imageMemoryBarrierCount = 1;
                shadowInitDep.pImageMemoryBarriers = &shadowInit;
                vkCmdPipelineBarrier2(commands, &shadowInitDep);
            }
            frame.timestampPassMask |= kPassLighting | kPassDisplay;
            recordLighting(
                commands, frame.queryPool, image, *viewport, editorViewport, *plan, effectiveView);
        }
    } else if (plan) {
        dependency.imageMemoryBarrierCount = 0;
        dependency.pImageMemoryBarriers = nullptr;
    }

    if (overlayActive && m_overlay) {
        frame.timestampPassMask |= kPassOverlay;
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::OverlayBegin,
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
        if (plan) {
            recordGraphBarriers(commands, image, viewport, *plan, PresentationPass::Overlay);
        }
        const bool srgb = isSrgbFormat(m_swapchain.format);
        m_overlay->record(
            commands, image.view, m_swapchain.extent, srgb, editorViewport, m_frameIndex, overlay);
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::OverlayEnd,
            VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
    }

    barrier.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
    barrier.dstAccessMask = VK_ACCESS_2_NONE;
    barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkBufferMemoryBarrier2 host{};
    if (capture) {
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (plan) {
            recordGraphBarriers(commands, image, viewport, *plan, PresentationPass::Copy);
        } else {
            vkCmdPipelineBarrier2(commands, &dependency);
        }
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {m_swapchain.extent.width, m_swapchain.extent.height, 1};
        vkCmdCopyImageToBuffer(commands, image.handle, barrier.newLayout, capture, 1, &region);
        if (m_enableGBuffer && sceneActive && viewport) {
            copyRawProbes(commands, *viewport, capture);
        }

        host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = capture;
        host.size = VK_WHOLE_SIZE;
        dependency.bufferMemoryBarrierCount = 1;
        dependency.pBufferMemoryBarriers = &host;
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
        barrier.dstAccessMask = VK_ACCESS_2_NONE;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }
    if (plan) {
        recordGraphBarriers(commands, image, viewport, *plan, PresentationPass::Present);
    }
    if (!plan || capture) {
        vkCmdPipelineBarrier2(commands, &dependency);
    }
    writeTimestamp(
        commands, frame.queryPool, TimestampSlot::FrameEnd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
    result = vkEndCommandBuffer(commands);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkEndCommandBuffer", result));
    }
    return {};
}

VkResult Presentation::drain(Frame& frame, std::uint64_t timeout) {
    std::array<VkFence, 3> handles{};
    std::uint32_t count = 0;
    for (const Fence* fence : {&frame.acquired, &frame.submitted, &frame.presented}) {
        if (fence->pending) {
            handles[count++] = fence->handle;
        }
    }
    if (count == 0) {
        return VK_SUCCESS;
    }
    const VkResult result = vkWaitForFences(m_device, count, handles.data(), VK_TRUE, timeout);
    if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) {
        return result;
    }
    for (Fence* fence : {&frame.acquired, &frame.submitted, &frame.presented}) {
        fence->pending = false;
    }
    // A device-lost result retires these fences for pending/in-use checks, but still reports loss.
    return result;
}

std::expected<Presentation::DrawStatus, core::Error>
Presentation::draw(Frame& frame, bool capture, const OverlayDrawList* overlay) {
    VkResult result = drain(frame, kFrameTimeout);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("waiting for the frame fences", result));
    }
    harvestTimestamps(frame);
    frame.boundViewport.reset();
    retireCompletedViewports();

    const bool editorViewport = (m_outputMode == SceneOutputMode::EditorViewport);
    std::shared_ptr<ViewportResources> activeViewport =
        editorViewport ? m_editorViewport : m_directViewport;
    const bool sceneActive = !editorViewport || (activeViewport != nullptr);

    // Validate overlay commands and stage dynamic UI buffers BEFORE acquiring a swapchain image so
    // invalid/stale OverlayTextureIds fail cleanly without poisoning swapchain state.
    bool overlayActive = false;
    if (m_overlay && (overlay != nullptr || editorViewport)) {
        auto prepared = m_overlay->prepareFrame(m_frameIndex, overlay, editorViewport);
        if (!prepared) {
            return std::unexpected(std::move(prepared.error()));
        }
        overlayActive = *prepared;
    }

    // Rebind ONLY the idle current frame slot's Heap/Overlay descriptors when the target viewport
    // generation changed; sibling in-flight frame slots keep their descriptors & images intact.
    if (activeViewport) {
        if (m_heapBinding && m_lighting &&
            m_slotBoundAttachmentGen[m_frameIndex] != activeViewport->generation) {
            if (auto written = writeAttachmentHeapDescriptorsForSlot(m_frameIndex, *activeViewport);
                !written) {
                return std::unexpected(std::move(written.error()));
            }
            m_slotBoundAttachmentGen[m_frameIndex] = activeViewport->generation;
        }
        if (editorViewport && activeViewport->hasViewportColor && m_overlay &&
            m_slotBoundOverlayViewportGen[m_frameIndex] != activeViewport->generation) {
            const auto& vpColor = activeViewport->slots[m_frameIndex].viewportColor;
            if (auto bound = m_overlay->bindViewportSlot(
                    m_frameIndex, vpColor.image, vpColor.view, activeViewport->viewportColorFormat);
                !bound) {
                return std::unexpected(std::move(bound.error()));
            }
            m_slotBoundOverlayViewportGen[m_frameIndex] = activeViewport->generation;
        }
    }

    result = vkResetCommandPool(m_device, frame.pool, 0);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkResetCommandPool", result));
    }
    const std::array fences{frame.acquired.handle, frame.submitted.handle, frame.presented.handle};
    result = vkResetFences(m_device, static_cast<std::uint32_t>(fences.size()), fences.data());
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkResetFences", result));
    }
    std::uint32_t imageIndex = 0;
    result = vkAcquireNextImageKHR(
        m_device,
        m_swapchain.handle,
        kFrameTimeout,
        frame.imageAvailable,
        frame.acquired.handle,
        &imageIndex);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        return DrawStatus::OutOfDate;
    }
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        return std::unexpected(failed("vkAcquireNextImageKHR", result));
    }
    const bool suboptimalAcquire = result == VK_SUBOPTIMAL_KHR;
    frame.acquired.pending = true;
    auto& image = m_swapchain.images[imageIndex];
    const auto cpuStart = std::chrono::steady_clock::now();
    CpuFrameTimings cpuTimings{};
    const VkExtent2D sceneExtent = activeViewport ? activeViewport->extent : m_swapchain.extent;
    const float inverseAspect =
        static_cast<float>(sceneExtent.height) / static_cast<float>(sceneExtent.width);
    if (sceneActive && m_staticScene && m_staticScene->cpuCullEnabled()) {
        auto culled = m_staticScene->cullCpu(m_frameIndex, m_frameView, inverseAspect);
        if (!culled) {
            return std::unexpected(std::move(culled.error()));
        }
        cpuTimings.cullMs = culled->cullMs;
        cpuTimings.visibleCount = culled->visibleCount;
        cpuTimings.drawCount = culled->drawCount;
        cpuTimings.overflowed = culled->visibleCount > culled->capacity;
    }
    const auto recordStart = std::chrono::steady_clock::now();
    std::optional<PresentationGraphPlan> graph;
    const bool activeShadows = sceneActive && activeShadowPass();
    const DebugViewMode effectiveView =
        (m_debugView == DebugViewMode::ShadowDepth && !activeShadows) ? DebugViewMode::Final
                                                                      : m_debugView;
    if (m_planPresentation && m_enableGBuffer) {
        PresentationStates states =
            activeViewport ? activeViewport->slots[m_frameIndex].graphStates : PresentationStates{};
        states[std::to_underlying(PresentationImage::Output)] = image.state;
        states[std::to_underlying(PresentationImage::ShadowDepth)] = m_shadowStates[m_frameIndex];
        auto planned = m_planPresentation(
            {states,
             m_lighting != nullptr,
             capture,
             m_environmentReady,
             m_staticScene ? m_staticScene->indirectProducer() : IndirectProducer::None,
             activeShadows,
             effectiveView,
             overlayActive,
             m_staticScene && m_staticScene->readIndirectCountsEnabled(),
             editorViewport,
             activeViewport != nullptr});
        if (!planned) {
            return std::unexpected(std::move(planned.error()));
        }
        if (!validGraphPlan(*planned, activeViewport.get(), sceneActive, capture)) {
            return std::unexpected(
                unavailable("presentation graph contains an invalid resource binding or barrier"));
        }
        graph.emplace(std::move(*planned));
    }
    if (auto recorded = record(
            frame,
            image,
            activeViewport.get(),
            editorViewport,
            capture ? m_swapchain.readbacks[&frame - m_frames.data()].buffer : VK_NULL_HANDLE,
            graph ? &*graph : nullptr,
            overlay,
            overlayActive);
        !recorded) {
        return std::unexpected(std::move(recorded.error()));
    }

    VkSemaphoreSubmitInfo acquire{};
    acquire.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    acquire.semaphore = frame.imageAvailable;
    acquire.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSemaphoreSubmitInfo render{};
    render.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    render.semaphore = frame.renderingFinished;
    render.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo command{};
    command.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    command.commandBuffer = frame.commands;
    VkSubmitInfo2 submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.waitSemaphoreInfoCount = 1;
    submit.pWaitSemaphoreInfos = &acquire;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &command;
    submit.signalSemaphoreInfoCount = 1;
    submit.pSignalSemaphoreInfos = &render;
    result = vkQueueSubmit2(m_graphicsQueue, 1, &submit, frame.submitted.handle);
    const auto submitEnd = std::chrono::steady_clock::now();
    frame.submitted.pending = result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST;
    if (frame.submitted.pending) {
        frame.boundViewport = activeViewport;
        frame.submission = ++m_submission;
        if (result == VK_SUCCESS) {
            frame.hasPendingTimestamps = true;
            frame.timestampFrame = frame.submission;
            cpuTimings.frameNumber = frame.submission;
            cpuTimings.recordSubmitMs =
                std::chrono::duration<double, std::milli>(submitEnd - recordStart).count();
            cpuTimings.totalCpuMs =
                std::chrono::duration<double, std::milli>(submitEnd - cpuStart).count();
            m_lastCpuTimings = cpuTimings;
        }
    }
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkQueueSubmit2", result));
    }

    m_swapchain.readbacks[m_frameIndex].probeExtent =
        (sceneActive && activeViewport) ? activeViewport->extent : VkExtent2D{0u, 0u};

    if (graph) {
        constexpr auto output = std::to_underlying(PresentationImage::Output);
        constexpr auto shadowDepth = std::to_underlying(PresentationImage::ShadowDepth);
        image.state = graph->finalStates[output];
        if (sceneActive) {
            if (activeShadows) {
                m_shadowStates[m_frameIndex] = graph->finalStates[shadowDepth];
            } else if (
                m_lighting && m_lighting->shadow &&
                m_shadowStates[m_frameIndex].layout != GraphLayout::ShaderRead) {
                m_shadowStates[m_frameIndex] = {
                    GraphLayout::ShaderRead, std::to_underlying(GraphUsage::FragmentSample)};
            }
        }
        if (activeViewport) {
            activeViewport->slots[m_frameIndex].graphStates = graph->finalStates;
            activeViewport->slots[m_frameIndex].graphStates[output] = {};
            activeViewport->slots[m_frameIndex].graphStates[shadowDepth] = {};
        }
    }

    VkSwapchainPresentFenceInfoKHR presentFence{};
    presentFence.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR;
    presentFence.swapchainCount = 1;
    presentFence.pFences = &frame.presented.handle;
    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.pNext = &presentFence;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &frame.renderingFinished;
    present.swapchainCount = 1;
    present.pSwapchains = &m_swapchain.handle;
    present.pImageIndices = &imageIndex;
    result = vkQueuePresentKHR(m_presentQueue, &present);
    frame.presented.pending = presentEnqueued(result);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        return DrawStatus::OutOfDate;
    }
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        return std::unexpected(failed("vkQueuePresentKHR", result));
    }
    return suboptimalAcquire || result == VK_SUBOPTIMAL_KHR ? DrawStatus::Suboptimal
                                                            : DrawStatus::Presented;
}

std::expected<PresentStatus, core::Error> Presentation::presentFrame(
    VkExtent2D framebuffer, FrameScreenshot* screenshot, const OverlayDrawList* overlay) {
    if (m_lighting && m_lighting->environmentLighting && !m_environmentReady) {
        return std::unexpected(unavailable("environment lighting is waiting for its first upload"));
    }
    if (m_failed || (screenshot && !m_enableScreenshot)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "the swapchain cannot accept another frame",
                std::nullopt});
    }
    if (framebuffer.width == 0 || framebuffer.height == 0) {
        return PresentStatus::Retry;
    }
    if (!m_swapchain.handle || m_rebuild || framebuffer.width != m_requestedExtent.width ||
        framebuffer.height != m_requestedExtent.height) {
        if (auto error = drainFrames()) {
            m_failed = true;
            return std::unexpected(std::move(*error));
        }
        destroySwapchain();
        auto created = createSwapchain(framebuffer);
        if (!created) {
            m_failed = true;
            return std::unexpected(std::move(created.error()));
        }
        if (!*created) {
            return PresentStatus::Retry;
        }
        m_rebuild = false;
    }
    auto& frame = m_frames[m_frameIndex];
    auto result = draw(frame, screenshot != nullptr || m_deferCapture, overlay);
    if (!result) {
        if (result.error().stage != core::ErrorStage::Validation) {
            m_failed = true;
        }
        return std::unexpected(std::move(result.error()));
    }
    m_rebuild = *result != DrawStatus::Presented;
    if (*result == DrawStatus::OutOfDate) {
        return PresentStatus::Retry;
    }
    m_swapchain.readbacks[m_frameIndex].captured = screenshot != nullptr || m_deferCapture;
    if (screenshot) {
        if (auto captured = readScreenshot(frame, *screenshot); !captured) {
            m_failed = true;
            return std::unexpected(std::move(captured.error()));
        }
    }
    m_frameIndex = (m_frameIndex + 1) % m_frames.size();
    return PresentStatus::Presented;
}

std::expected<void, core::Error>
Presentation::waitForBindingFrames(core::DiagnosticSession& diagnostics, std::size_t& waits) {
    for (auto& frame : m_frames) {
        if (!frame.submitted.pending) {
            continue;
        }
        const auto status = vkGetFenceStatus(m_device, frame.submitted.handle);
        if (status == VK_SUCCESS) {
            frame.submitted.pending = false;
            continue;
        }
        if (status != VK_NOT_READY) {
            return std::unexpected(failed("checking descriptor set users", status));
        }
        ++waits;
        const auto trace = [&](std::string_view phase) {
            if (!diagnostics.enabled(core::LogLevel::Debug)) {
                return;
            }
            core::Event event;
            event.level = core::LogLevel::Debug;
            event.module = "rhi";
            event.eventId = "rhi.binding.wait";
            event.message = "reason=descriptor_update phase=" + std::string(phase) +
                            " frame=" + std::to_string(&frame - m_frames.data()) +
                            " submission=" + std::to_string(frame.submission);
            (void)diagnostics.emit(event);
        };
        trace("begin");
        const auto result =
            vkWaitForFences(m_device, 1, &frame.submitted.handle, VK_TRUE, kFrameTimeout);
        if (result != VK_SUCCESS) {
            return std::unexpected(failed("waiting for descriptor set users", result));
        }
        trace("complete");
        frame.submitted.pending = false;
    }
    return {};
}

std::optional<core::Error> Presentation::drainFrames() {
    std::optional<core::Error> error;
    for (Frame& frame : m_frames) {
        const VkResult result = drain(frame, kFrameTimeout);
        if (result == VK_SUCCESS) {
            continue;
        }
        error = failed("draining the frame fences", result);
        error->category = core::ErrorCategory::CleanupFailed;
        error->stage = core::ErrorStage::Cleanup;
        if (result != VK_ERROR_DEVICE_LOST) {
            // The parent quarantines the process and preserves the complete lifetime chain.
            return error;
        }
    }
    return error;
}

std::expected<void, core::Error> Presentation::publishStaticScene(
    std::vector<StaticSceneDraw::Draw> draws,
    std::shared_ptr<StaticSceneIndirect::Scene> indirect) {
    if (auto error = drainFrames()) {
        return std::unexpected(std::move(*error));
    }
    return m_staticScene->publish(std::move(draws), std::move(indirect));
}

std::expected<void, core::Error>
Presentation::publishEnvironment(const EnvironmentUpload& upload, bool verifyRollback) {
    auto candidate = m_staticScene->prepareEnvironment(upload, verifyRollback);
    if (!candidate) {
        return std::unexpected(candidate.error());
    }
    if (auto error = drainFrames()) {
        m_staticScene->destroyEnvironment(*candidate);
        return std::unexpected(std::move(*error));
    }
    if (m_heapBinding) {
        if (auto written = writeEnvironmentHeapDescriptors(*candidate); !written) {
            if (m_environmentReady) {
                static_cast<void>(writeEnvironmentHeapDescriptors(m_environment));
            } else {
                resetEnvironmentHeapDescriptors();
            }
            m_staticScene->destroyEnvironment(*candidate);
            return written;
        }
    }
    std::swap(m_environment, *candidate);
    m_environmentReady = true;
    if (!m_heapBinding) {
        if (m_directViewport) {
            m_directViewport->writeEnvironmentDescriptors(m_environment);
        }
        if (m_editorViewport) {
            m_editorViewport->writeEnvironmentDescriptors(m_environment);
        }
    }
    m_staticScene->destroyEnvironment(*candidate);
    return {};
}

std::optional<core::Error> Presentation::close() {
    auto error = drainFrames();
    if (error && (!error->origin || error->origin->code != VK_ERROR_DEVICE_LOST)) {
        return error;
    }
    for (Frame& frame : m_frames) {
        frame.boundViewport.reset();
        if (frame.queryPool) {
            vkDestroyQueryPool(m_device, frame.queryPool, nullptr);
        }
        if (frame.pool) {
            vkDestroyCommandPool(m_device, frame.pool, nullptr);
        }
        for (VkSemaphore handle : {frame.imageAvailable, frame.renderingFinished}) {
            if (handle) {
                vkDestroySemaphore(m_device, handle, nullptr);
            }
        }
        for (Fence fence : {frame.acquired, frame.submitted, frame.presented}) {
            if (fence.handle) {
                vkDestroyFence(m_device, fence.handle, nullptr);
            }
        }
        frame = {};
    }
    if (m_overlay) {
        m_overlay->close();
        m_overlay.reset();
    }
    destroySwapchain();
    m_retiredViewports.clear();
    m_editorViewport.reset();
    m_directViewport.reset();
    m_slotBoundAttachmentGen = {};
    m_slotBoundOverlayViewportGen = {};
    if (m_heapBinding) {
        resetEnvironmentHeapDescriptors();
        resetShadowHeapDescriptors();
    }
    if (m_staticScene) {
        m_staticScene->destroyEnvironment(m_environment);
        for (auto& attachment : m_shadowDepth) {
            m_staticScene->destroyAttachment(attachment);
        }
        for (auto& frameUbo : m_lightingFrames) {
            m_staticScene->destroyUniformBuffer(frameUbo);
        }
    }
    m_shadowStates = {};
    for (VkPipeline* pipeline : {&m_directShadowPipeline, &m_indirectShadowPipeline}) {
        if (*pipeline) {
            vkDestroyPipeline(m_device, std::exchange(*pipeline, VK_NULL_HANDLE), nullptr);
        }
    }
    for (VkPipelineLayout* layout :
         {&m_directShadowLayout,
          &m_indirectShadowLayout,
          &m_pipelineLayout,
          &m_lightingLayout,
          &m_displayLayout}) {
        if (*layout) {
            vkDestroyPipelineLayout(m_device, std::exchange(*layout, VK_NULL_HANDLE), nullptr);
        }
    }
    for (VkDescriptorSetLayout* setLayout : {&m_lightingSetLayout, &m_displaySetLayout}) {
        if (*setLayout) {
            vkDestroyDescriptorSetLayout(
                m_device, std::exchange(*setLayout, VK_NULL_HANDLE), nullptr);
        }
    }
    for (VkSampler* sampler : {&m_lightingSampler, &m_environmentSampler, &m_shadowSampler}) {
        if (*sampler) {
            vkDestroySampler(m_device, std::exchange(*sampler, VK_NULL_HANDLE), nullptr);
        }
    }
    return error;
}

void Presentation::destroySwapchain() noexcept {
    for (Frame& frame : m_frames) {
        frame.boundViewport.reset();
    }
    retireCompletedViewports();
    if (m_overlay) {
        m_overlay->destroyPipeline();
        for (std::size_t i = 0u; i < 2u; ++i) {
            m_overlay->resetViewportSlot(i);
        }
    }
    if (m_heapBinding) {
        resetAttachmentHeapDescriptors();
    }
    m_slotBoundAttachmentGen = {};
    m_slotBoundOverlayViewportGen = {};
    for (VkPipeline pipeline :
         {m_swapchain.directPipeline,
          m_swapchain.displayPipeline,
          m_swapchain.viewportDisplayPipeline}) {
        if (pipeline) {
            vkDestroyPipeline(m_device, pipeline, nullptr);
        }
    }
    m_directViewport.reset();
    for (const Image& image : m_swapchain.images) {
        if (image.view) {
            vkDestroyImageView(m_device, image.view, nullptr);
        }
    }
    if (m_swapchain.pipeline) {
        vkDestroyPipeline(m_device, std::exchange(m_swapchain.pipeline, VK_NULL_HANDLE), nullptr);
    }
    for (const auto& readback : m_swapchain.readbacks) {
        if (readback.buffer) {
            vkDestroyBuffer(m_device, readback.buffer, nullptr);
        }
        if (readback.memory) {
            vkFreeMemory(m_device, readback.memory, nullptr);
        }
    }
    if (m_swapchain.handle) {
        vkDestroySwapchainKHR(m_device, m_swapchain.handle, nullptr);
    }
    m_swapchain = {};
}

} // namespace ar::rhi::detail
