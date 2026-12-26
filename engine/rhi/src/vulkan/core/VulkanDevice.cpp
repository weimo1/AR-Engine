#include "vulkan/core/VulkanDevice.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <vk_mem_alloc.h>

#include "binding/DescriptorHeapLayout.h"
#include "vulkan/VulkanResult.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi::detail {

namespace {

constexpr const char* kModuleName = "rhi";

core::Error makeDeviceError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult result) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)};
}

constexpr bool isDebugBuild() noexcept {
#ifdef _DEBUG
    return true;
#else
    return false;
#endif
}

constexpr std::uint32_t compatApiVersion(std::uint32_t version) noexcept {
    return VK_MAKE_API_VERSION(
        VK_API_VERSION_VARIANT(version),
        VK_API_VERSION_MAJOR(version),
        VK_API_VERSION_MINOR(version),
        0u);
}

void emitDiag(
    core::DiagnosticSession* diagnostics,
    core::LogLevel level,
    std::string_view eventId,
    std::string message,
    std::optional<core::ErrorStage> stage = std::nullopt,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    if (diagnostics == nullptr || !diagnostics->enabled(level)) {
        return;
    }
    core::Event event;
    event.level = level;
    event.module = kModuleName;
    event.eventId = std::string(eventId);
    event.message = std::move(message);
    event.stage = stage;
    event.origin = std::move(origin);
    static_cast<void>(diagnostics->emit(event));
}

VKAPI_ATTR VkBool32 VKAPI_CALL debugMessengerCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* userData) noexcept {
    const bool isError = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
    try {
        emitDiag(
            static_cast<core::DiagnosticSession*>(userData),
            isError ? core::LogLevel::Error : core::LogLevel::Warning,
            isError ? "rhi.validation.error" : "rhi.validation.warning",
            (data != nullptr && data->pMessage != nullptr) ? data->pMessage : "(null message)");
    } catch (...) {
        std::fputs("rhi: failed to forward Vulkan validation diagnostic\n", stderr);
    }
    return VK_FALSE;
}

bool hasExtensionName(const std::vector<VkExtensionProperties>& exts, const char* name) noexcept {
    return std::ranges::any_of(exts, [name](const VkExtensionProperties& prop) {
        return std::string_view(prop.extensionName) == std::string_view(name);
    });
}

FormatFeatures mapVkFormatFeatures(VkFormatFeatureFlags flags) noexcept {
    FormatFeatures out = FormatFeatures::None;
    if ((flags & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0u) {
        out |= FormatFeatures::Sampled;
    }
    if ((flags & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u) {
        out |= FormatFeatures::SampledLinearFilter;
    }
    if ((flags & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u) {
        out |= FormatFeatures::StorageImage;
    }
    if ((flags & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0u) {
        out |= FormatFeatures::ColorAttachment;
    }
    if ((flags & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0u) {
        out |= FormatFeatures::ColorAttachmentBlend;
    }
    if ((flags & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u) {
        out |= FormatFeatures::DepthStencilAttachment;
    }
    if ((flags & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0u) {
        out |= FormatFeatures::BlitSrc;
    }
    if ((flags & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0u) {
        out |= FormatFeatures::BlitDst;
    }
    if ((flags & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) != 0u) {
        out |= FormatFeatures::TransferSrc;
    }
    if ((flags & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) != 0u) {
        out |= FormatFeatures::TransferDst;
    }
    return out;
}

std::optional<core::Error> validateDeviceDesc(const DeviceDesc& desc) {
    if (desc.requestedApi == 0u || apiVariant(desc.requestedApi) != 0) {
        return makeDeviceError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "requestedApi must be a valid Vulkan 1.3 or 1.4 version with variant 0");
    }
    const std::uint32_t major = VK_API_VERSION_MAJOR(desc.requestedApi);
    const std::uint32_t minor = VK_API_VERSION_MINOR(desc.requestedApi);
    if (major != 1u || minor < 3u || minor > 4u) {
        return makeDeviceError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "rhi::Device requires Vulkan API version 1.3 or 1.4");
    }
    if (desc.bindingBackend == BindingBackendPreference::DescriptorHeap14 &&
        desc.requestedApi < kApiVersion1_4) {
        return makeDeviceError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "DescriptorHeap14 requires requestedApi >= 1.4");
    }
    if (desc.maxFramesInFlight < 1u || desc.maxFramesInFlight > 3u) {
        return makeDeviceError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "maxFramesInFlight must be in [1, 3]");
    }
    return std::nullopt;
}

struct PhysicalCandidate {
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceFeatures features10{};
    VkPhysicalDeviceVulkan12Features features12{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features features13{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan14Features features14{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
    VkPhysicalDeviceDescriptorHeapFeaturesEXT heapFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR swapMaint1Features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR};
    std::vector<VkExtensionProperties> extensions;
    std::vector<VkQueueFamilyProperties> queueFamilies;
    std::uint32_t graphicsFamily = UINT32_MAX;
    std::uint32_t asyncComputeFamily = UINT32_MAX;
    std::uint32_t asyncTransferFamily = UINT32_MAX;
    bool hasHeapCandidate = false;
    DescriptorHeapLimits heapLimits{};
};

std::expected<PhysicalCandidate, core::Error> inspectPhysicalDevice(
    const InstanceDispatch& dispatch, VkPhysicalDevice physical, const DeviceDesc& desc) {
    PhysicalCandidate cand;
    cand.physical = physical;
    dispatch.getPhysicalDeviceProperties(physical, &cand.properties);
    if (apiVariant(cand.properties.apiVersion) != 0 ||
        compatApiVersion(cand.properties.apiVersion) < compatApiVersion(desc.requestedApi)) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::ApiVersionUnsupported,
            core::ErrorStage::Capability,
            "physical device does not support the requested Vulkan API version"));
    }

    std::uint32_t extCount = 0u;
    VkResult res =
        dispatch.enumerateDeviceExtensionProperties(physical, nullptr, &extCount, nullptr);
    if (res != VK_SUCCESS) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "vkEnumerateDeviceExtensionProperties count failed",
            vkOrigin(res)));
    }
    cand.extensions.resize(extCount);
    if (extCount > 0u) {
        res = dispatch.enumerateDeviceExtensionProperties(
            physical, nullptr, &extCount, cand.extensions.data());
        if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
            return std::unexpected(makeDeviceError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                "vkEnumerateDeviceExtensionProperties failed",
                vkOrigin(res)));
        }
        cand.extensions.resize(extCount);
    }

    for (const auto& reqExt : desc.requiredDeviceExtensions) {
        if (!hasExtensionName(cand.extensions, reqExt.c_str())) {
            return std::unexpected(makeDeviceError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                "missing required device extension: " + reqExt));
        }
    }

    const bool has14 = compatApiVersion(cand.properties.apiVersion) >= VK_API_VERSION_1_4;
    const bool hasHeapExt =
        hasExtensionName(cand.extensions, VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME) &&
        hasExtensionName(cand.extensions, VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME);
    const bool hasSwapMaint1Ext =
        hasExtensionName(cand.extensions, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);

    VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features2.pNext = &cand.features12;
    cand.features12.pNext = &cand.features13;
    void** tail = &cand.features13.pNext;
    if (has14) {
        *tail = &cand.features14;
        tail = &cand.features14.pNext;
    }
    if (hasHeapExt) {
        *tail = &cand.heapFeatures;
        tail = &cand.heapFeatures.pNext;
    }
    if (hasSwapMaint1Ext) {
        *tail = &cand.swapMaint1Features;
        tail = &cand.swapMaint1Features.pNext;
    }
    dispatch.getPhysicalDeviceFeatures2(physical, &features2);
    cand.features10 = features2.features;

    if (cand.features13.dynamicRendering != VK_TRUE ||
        cand.features13.synchronization2 != VK_TRUE) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "missing required Vulkan 1.3 dynamicRendering or synchronization2 feature"));
    }
    if (cand.features12.timelineSemaphore != VK_TRUE) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "missing required Vulkan 1.2 timelineSemaphore feature"));
    }

    // Queue family discovery: Graphics (required), dedicated AsyncCompute, dedicated AsyncTransfer.
    std::uint32_t qCount = 0u;
    dispatch.getPhysicalDeviceQueueFamilyProperties(physical, &qCount, nullptr);
    cand.queueFamilies.resize(qCount);
    if (qCount > 0u) {
        dispatch.getPhysicalDeviceQueueFamilyProperties(
            physical, &qCount, cand.queueFamilies.data());
    }
    for (std::uint32_t i = 0u; i < qCount; ++i) {
        const auto& q = cand.queueFamilies[i];
        if (q.queueCount == 0u) {
            continue;
        }
        const bool g = (q.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0u;
        const bool c = (q.queueFlags & VK_QUEUE_COMPUTE_BIT) != 0u;
        const bool t = (q.queueFlags & VK_QUEUE_TRANSFER_BIT) != 0u;
        if (g) {
            if (cand.graphicsFamily == UINT32_MAX ||
                ((cand.queueFamilies[cand.graphicsFamily].queueFlags & VK_QUEUE_COMPUTE_BIT) ==
                     0u &&
                 c)) {
                cand.graphicsFamily = i;
            }
        } else if (c && cand.asyncComputeFamily == UINT32_MAX) {
            cand.asyncComputeFamily = i;
        } else if (t && !c && cand.asyncTransferFamily == UINT32_MAX) {
            cand.asyncTransferFamily = i;
        }
    }
    if (cand.graphicsFamily == UINT32_MAX) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "physical device exposes no graphics queue family"));
    }

    // Check 1.4 Descriptor Heap eligibility & limits if present.
    if (has14 && hasHeapExt && cand.heapFeatures.descriptorHeap == VK_TRUE &&
        cand.features12.bufferDeviceAddress == VK_TRUE &&
        cand.features12.shaderSampledImageArrayNonUniformIndexing == VK_TRUE &&
        cand.features12.runtimeDescriptorArray == VK_TRUE &&
        cand.features14.maintenance5 == VK_TRUE &&
        dispatch.getPhysicalDeviceProperties2 != nullptr) {
        VkPhysicalDeviceDescriptorHeapPropertiesEXT heapProps{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        props2.pNext = &heapProps;
        dispatch.getPhysicalDeviceProperties2(physical, &props2);
        const DescriptorHeapLimits limits{
            heapProps.samplerHeapAlignment,
            heapProps.resourceHeapAlignment,
            heapProps.maxSamplerHeapSize,
            heapProps.maxResourceHeapSize,
            heapProps.minSamplerHeapReservedRange,
            heapProps.minResourceHeapReservedRange,
            heapProps.samplerDescriptorSize,
            heapProps.samplerDescriptorAlignment,
            heapProps.imageDescriptorSize,
            heapProps.imageDescriptorAlignment,
            heapProps.bufferDescriptorSize,
            heapProps.bufferDescriptorAlignment,
            heapProps.maxPushDataSize};
        if (validateDescriptorHeapLimits(limits)) {
            cand.hasHeapCandidate = true;
            cand.heapLimits = limits;
        }
    }

    if (desc.enableSwapchain) {
        if (!hasExtensionName(cand.extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            return std::unexpected(makeDeviceError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                "windowed presentation requires VK_KHR_swapchain device extension"));
        }
        if (!hasSwapMaint1Ext || cand.swapMaint1Features.swapchainMaintenance1 != VK_TRUE) {
            return std::unexpected(makeDeviceError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                "windowed presentation requires VK_KHR_swapchain_maintenance1 "
                "(swapchainMaintenance1 feature) for safe render-finished semaphore reuse"));
        }
    }

    if (desc.bindingBackend == BindingBackendPreference::DescriptorHeap14 &&
        !cand.hasHeapCandidate) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "DescriptorHeap14 requested but VK_EXT_descriptor_heap or required features/limits are "
            "unavailable"));
    }
    if ((desc.bindingBackend == BindingBackendPreference::DescriptorSet13 ||
         (desc.bindingBackend == BindingBackendPreference::Auto && !cand.hasHeapCandidate)) &&
        (cand.features12.shaderSampledImageArrayNonUniformIndexing != VK_TRUE ||
         cand.features12.runtimeDescriptorArray != VK_TRUE)) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "DescriptorSet13 requires shaderSampledImageArrayNonUniformIndexing and "
            "runtimeDescriptorArray"));
    }
    if (desc.enableSwapchain &&
        !hasExtensionName(cand.extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "VK_KHR_swapchain is required when enableSwapchain is true"));
    }

    return cand;
}

} // namespace

VulkanDevice::~VulkanDevice() {
    static_cast<void>(close(false));
}

VulkanDevice::VulkanDevice(VulkanDevice&& other) noexcept
    : m_loader(std::move(other.m_loader)),
      m_diagnostics(std::exchange(other.m_diagnostics, nullptr)),
      m_instance(std::exchange(other.m_instance, VK_NULL_HANDLE)),
      m_debugMessenger(std::exchange(other.m_debugMessenger, VK_NULL_HANDLE)),
      m_physicalDevice(std::exchange(other.m_physicalDevice, VK_NULL_HANDLE)),
      m_device(std::exchange(other.m_device, VK_NULL_HANDLE)),
      m_table(std::exchange(other.m_table, VolkDeviceTable{})),
      m_heapDispatch(std::exchange(other.m_heapDispatch, DescriptorHeapDeviceDispatch{})),
      m_debugDispatch(std::exchange(other.m_debugDispatch, DebugUtilsDeviceDispatch{})),
      m_allocator(std::exchange(other.m_allocator, nullptr)),
      m_topology(std::exchange(other.m_topology, ResolvedQueueTopology{})),
      m_caps(std::move(other.m_caps)) {}

VulkanDevice& VulkanDevice::operator=(VulkanDevice&& other) noexcept {
    if (this != &other) {
        static_cast<void>(close(false));
        m_loader = std::move(other.m_loader);
        m_diagnostics = std::exchange(other.m_diagnostics, nullptr);
        m_instance = std::exchange(other.m_instance, VK_NULL_HANDLE);
        m_debugMessenger = std::exchange(other.m_debugMessenger, VK_NULL_HANDLE);
        m_physicalDevice = std::exchange(other.m_physicalDevice, VK_NULL_HANDLE);
        m_device = std::exchange(other.m_device, VK_NULL_HANDLE);
        m_table = std::exchange(other.m_table, VolkDeviceTable{});
        m_heapDispatch = std::exchange(other.m_heapDispatch, DescriptorHeapDeviceDispatch{});
        m_debugDispatch = std::exchange(other.m_debugDispatch, DebugUtilsDeviceDispatch{});
        m_allocator = std::exchange(other.m_allocator, nullptr);
        m_topology = std::exchange(other.m_topology, ResolvedQueueTopology{});
        m_caps = std::move(other.m_caps);
    }
    return *this;
}

std::expected<VulkanDevice, DeviceCreateFailure>
VulkanDevice::create(const DeviceDesc& desc, core::DiagnosticSession& diagnostics) {
    if (auto invalid = validateDeviceDesc(desc); invalid.has_value()) {
        return std::unexpected(DeviceCreateFailure{std::move(*invalid), {}, {}});
    }

    VulkanDevice result;
    result.m_diagnostics = &diagnostics;

    const auto failWithRollback = [&](core::Error primary) -> DeviceCreateFailure {
        const CloseResult cleaned = result.close(false);
        return DeviceCreateFailure{std::move(primary), cleaned.errors, cleaned.residualResources};
    };

    auto loaded = VulkanLoader::load(desc.loader);
    if (!loaded) {
        return std::unexpected(DeviceCreateFailure{std::move(loaded.error()), {}, {}});
    }
    result.m_loader = std::move(*loaded);

    const auto loaderVersion = result.m_loader.queryInstanceVersion();
    if (!loaderVersion) {
        return std::unexpected(failWithRollback(std::move(loaderVersion.error())));
    }
    if (apiVariant(*loaderVersion) != 0) {
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::ApiVariantUnsupported,
            core::ErrorStage::Instance,
            "Vulkan loader reports unsupported non-zero API variant")));
    }
    if (compatApiVersion(desc.requestedApi) > compatApiVersion(*loaderVersion)) {
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::ApiVersionUnsupported,
            core::ErrorStage::Instance,
            "Vulkan loader version is lower than requestedApi")));
    }
    if (result.m_loader.dispatch().createInstance == nullptr) {
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::LoaderSymbolMissing,
            core::ErrorStage::Loader,
            "vkCreateInstance is unavailable from the loader")));
    }

    // Create VkInstance
    const bool enableValidation = desc.enableValidation && isDebugBuild();
    std::vector<const char*> instanceExts;
    for (const auto& ext : desc.requiredInstanceExtensions) {
        instanceExts.push_back(ext.c_str());
    }
    if (desc.enableSwapchain) {
        instanceExts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        instanceExts.push_back("VK_KHR_win32_surface");
        instanceExts.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
        instanceExts.push_back(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
    }
    if (enableValidation) {
        instanceExts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
    std::ranges::sort(instanceExts, {}, [](const char* s) { return std::string_view(s); });
    const auto dupExts =
        std::ranges::unique(instanceExts, {}, [](const char* s) { return std::string_view(s); });
    instanceExts.erase(dupExts.begin(), dupExts.end());

    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "AR Engine";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0u, 0u, 2u, 0u);
    appInfo.pEngineName = "AR Engine";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0u, 0u, 2u, 0u);
    appInfo.apiVersion = desc.requestedApi;

    VkInstanceCreateInfo instInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instInfo.pApplicationInfo = &appInfo;
    instInfo.enabledExtensionCount = static_cast<std::uint32_t>(instanceExts.size());
    instInfo.ppEnabledExtensionNames = instanceExts.data();

    constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";
    VkDebugUtilsMessengerCreateInfoEXT debugInfo{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    if (enableValidation) {
        debugInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        debugInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        debugInfo.pfnUserCallback = debugMessengerCallback;
        debugInfo.pUserData = &diagnostics;
        instInfo.pNext = &debugInfo;
        instInfo.enabledLayerCount = 1u;
        instInfo.ppEnabledLayerNames = &kValidationLayer;
    }

    VkResult vkRes =
        result.m_loader.dispatch().createInstance(&instInfo, nullptr, &result.m_instance);
    if (vkRes != VK_SUCCESS) {
        result.m_instance = VK_NULL_HANDLE;
        const bool incompatible = (vkRes == VK_ERROR_INCOMPATIBLE_DRIVER);
        return std::unexpected(failWithRollback(makeDeviceError(
            incompatible ? core::ErrorCategory::RequestedApiUnsupported
                         : core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Instance,
            "vkCreateInstance failed: " + vkResultName(vkRes),
            vkOrigin(vkRes))));
    }
    result.m_loader.loadInstanceFunctions(result.m_instance);
    const auto& idisp = result.m_loader.dispatch();

    if (enableValidation) {
        if (idisp.createDebugUtilsMessengerEXT == nullptr ||
            idisp.destroyDebugUtilsMessengerEXT == nullptr) {
            return std::unexpected(failWithRollback(makeDeviceError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Instance,
                "Vulkan debug messenger entry points are unavailable")));
        }
        vkRes = idisp.createDebugUtilsMessengerEXT(
            result.m_instance, &debugInfo, nullptr, &result.m_debugMessenger);
        if (vkRes != VK_SUCCESS) {
            result.m_debugMessenger = VK_NULL_HANDLE;
            return std::unexpected(failWithRollback(makeDeviceError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Instance,
                "vkCreateDebugUtilsMessengerEXT failed: " + vkResultName(vkRes),
                vkOrigin(vkRes))));
        }
    }

    // Enumerate & select physical device
    if (idisp.enumeratePhysicalDevices == nullptr || idisp.getPhysicalDeviceProperties == nullptr ||
        idisp.getPhysicalDeviceFeatures2 == nullptr ||
        idisp.getPhysicalDeviceQueueFamilyProperties == nullptr ||
        idisp.enumerateDeviceExtensionProperties == nullptr || idisp.createDevice == nullptr ||
        idisp.getDeviceProcAddr == nullptr) {
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::LoaderSymbolMissing,
            core::ErrorStage::Enumeration,
            "required Vulkan physical/logical device entry points are unavailable")));
    }

    std::uint32_t physCount = 0u;
    vkRes = idisp.enumeratePhysicalDevices(result.m_instance, &physCount, nullptr);
    if (vkRes != VK_SUCCESS) {
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Enumeration,
            "vkEnumeratePhysicalDevices count failed",
            vkOrigin(vkRes))));
    }
    if (physCount == 0u) {
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::DeviceNotFound,
            core::ErrorStage::Enumeration,
            "no Vulkan physical devices found")));
    }
    std::vector<VkPhysicalDevice> physicals(physCount);
    vkRes = idisp.enumeratePhysicalDevices(result.m_instance, &physCount, physicals.data());
    if (vkRes != VK_SUCCESS && vkRes != VK_INCOMPLETE) {
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Enumeration,
            "vkEnumeratePhysicalDevices failed",
            vkOrigin(vkRes))));
    }
    physicals.resize(physCount);

    std::optional<PhysicalCandidate> chosen;
    core::Error lastCandidateError = makeDeviceError(
        core::ErrorCategory::DeviceNotFound,
        core::ErrorStage::Capability,
        "no compatible Vulkan physical device found");
    if (const auto* explicitIdx = std::get_if<ExplicitDeviceIndex>(&desc.deviceSelection);
        explicitIdx != nullptr) {
        if (explicitIdx->index >= physicals.size()) {
            return std::unexpected(failWithRollback(makeDeviceError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Enumeration,
                "explicit device index is out of range")));
        }
        auto inspected = inspectPhysicalDevice(idisp, physicals[explicitIdx->index], desc);
        if (!inspected) {
            return std::unexpected(failWithRollback(std::move(inspected.error())));
        }
        chosen = std::move(*inspected);
    } else {
        for (VkPhysicalDevice phys : physicals) {
            auto inspected = inspectPhysicalDevice(idisp, phys, desc);
            if (inspected) {
                chosen = std::move(*inspected);
                break;
            }
            lastCandidateError = std::move(inspected.error());
        }
        if (!chosen) {
            return std::unexpected(failWithRollback(std::move(lastCandidateError)));
        }
    }

    const PhysicalCandidate& sel = *chosen;
    result.m_physicalDevice = sel.physical;

    // Build deduplicated VkDeviceQueueCreateInfo list
    constexpr float kQueuePriority = 1.0F;
    std::vector<std::uint32_t> uniqueFamilies;
    uniqueFamilies.push_back(sel.graphicsFamily);
    if (sel.asyncComputeFamily != UINT32_MAX && sel.asyncComputeFamily != sel.graphicsFamily) {
        uniqueFamilies.push_back(sel.asyncComputeFamily);
    }
    if (sel.asyncTransferFamily != UINT32_MAX && sel.asyncTransferFamily != sel.graphicsFamily &&
        sel.asyncTransferFamily != sel.asyncComputeFamily) {
        uniqueFamilies.push_back(sel.asyncTransferFamily);
    }
    std::vector<VkDeviceQueueCreateInfo> queueInfos;
    queueInfos.reserve(uniqueFamilies.size());
    for (const std::uint32_t fam : uniqueFamilies) {
        VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueFamilyIndex = fam;
        qi.queueCount = 1u;
        qi.pQueuePriorities = &kQueuePriority;
        queueInfos.push_back(qi);
    }

    // Determine final binding backend & enabled features/extensions
    const bool useHeap =
        (desc.bindingBackend == BindingBackendPreference::DescriptorHeap14) ||
        (desc.bindingBackend == BindingBackendPreference::Auto && sel.hasHeapCandidate);

    std::vector<const char*> deviceExts;
    for (const auto& reqExt : desc.requiredDeviceExtensions) {
        deviceExts.push_back(reqExt.c_str());
    }
    if (useHeap) {
        deviceExts.push_back(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME);
    }
    const bool enableSwapMaint1 =
        desc.enableSwapchain &&
        hasExtensionName(sel.extensions, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&
        sel.swapMaint1Features.swapchainMaintenance1 == VK_TRUE;
    if (desc.enableSwapchain) {
        deviceExts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        if (enableSwapMaint1) {
            deviceExts.push_back(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
        }
    }
    std::ranges::sort(deviceExts, {}, [](const char* s) { return std::string_view(s); });
    const auto dupDev =
        std::ranges::unique(deviceExts, {}, [](const char* s) { return std::string_view(s); });
    deviceExts.erase(dupDev.begin(), dupDev.end());

    VkPhysicalDeviceFeatures enabled10{};
    enabled10.samplerAnisotropy = sel.features10.samplerAnisotropy;
    enabled10.independentBlend = sel.features10.independentBlend;
    enabled10.multiDrawIndirect = sel.features10.multiDrawIndirect;
    enabled10.drawIndirectFirstInstance = sel.features10.drawIndirectFirstInstance;
    enabled10.imageCubeArray = sel.features10.imageCubeArray;
    enabled10.fragmentStoresAndAtomics = sel.features10.fragmentStoresAndAtomics;

    VkPhysicalDeviceVulkan12Features enabled12{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    enabled12.timelineSemaphore = VK_TRUE;
    enabled12.bufferDeviceAddress = sel.features12.bufferDeviceAddress;
    enabled12.drawIndirectCount = sel.features12.drawIndirectCount;
    enabled12.hostQueryReset = sel.features12.hostQueryReset;
    enabled12.shaderSampledImageArrayNonUniformIndexing =
        sel.features12.shaderSampledImageArrayNonUniformIndexing;
    enabled12.shaderStorageImageArrayNonUniformIndexing =
        sel.features12.shaderStorageImageArrayNonUniformIndexing;
    enabled12.shaderStorageBufferArrayNonUniformIndexing =
        sel.features12.shaderStorageBufferArrayNonUniformIndexing;
    enabled12.shaderUniformBufferArrayNonUniformIndexing =
        sel.features12.shaderUniformBufferArrayNonUniformIndexing;
    enabled12.runtimeDescriptorArray = sel.features12.runtimeDescriptorArray;
    enabled12.descriptorBindingPartiallyBound = sel.features12.descriptorBindingPartiallyBound;
    enabled12.descriptorBindingUpdateUnusedWhilePending =
        sel.features12.descriptorBindingUpdateUnusedWhilePending;
    enabled12.descriptorBindingSampledImageUpdateAfterBind =
        sel.features12.descriptorBindingSampledImageUpdateAfterBind;
    enabled12.descriptorBindingStorageImageUpdateAfterBind =
        sel.features12.descriptorBindingStorageImageUpdateAfterBind;
    enabled12.descriptorBindingStorageBufferUpdateAfterBind =
        sel.features12.descriptorBindingStorageBufferUpdateAfterBind;
    enabled12.descriptorBindingUniformBufferUpdateAfterBind =
        sel.features12.descriptorBindingUniformBufferUpdateAfterBind;

    VkPhysicalDeviceVulkan13Features enabled13{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    enabled13.dynamicRendering = VK_TRUE;
    enabled13.synchronization2 = VK_TRUE;
    enabled13.shaderDemoteToHelperInvocation = sel.features13.shaderDemoteToHelperInvocation;
    enabled13.pNext = &enabled12;

    VkPhysicalDeviceMaintenance5Features enabledMaint5{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES};
    VkPhysicalDeviceDescriptorHeapFeaturesEXT enabledHeap{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR enabledSwapMaint1{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR};

    void** devNext = &enabled12.pNext;
    if (useHeap) {
        enabledMaint5.maintenance5 = VK_TRUE;
        enabledHeap.descriptorHeap = VK_TRUE;
        *devNext = &enabledMaint5;
        devNext = &enabledMaint5.pNext;
        *devNext = &enabledHeap;
        devNext = &enabledHeap.pNext;
    }
    if (enableSwapMaint1) {
        enabledSwapMaint1.swapchainMaintenance1 = VK_TRUE;
        *devNext = &enabledSwapMaint1;
        devNext = &enabledSwapMaint1.pNext;
    }

    VkDeviceCreateInfo devInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    devInfo.pNext = &enabled13;
    devInfo.queueCreateInfoCount = static_cast<std::uint32_t>(queueInfos.size());
    devInfo.pQueueCreateInfos = queueInfos.data();
    devInfo.enabledExtensionCount = static_cast<std::uint32_t>(deviceExts.size());
    devInfo.ppEnabledExtensionNames = deviceExts.data();
    devInfo.pEnabledFeatures = &enabled10;

    vkRes = idisp.createDevice(sel.physical, &devInfo, nullptr, &result.m_device);
    if (vkRes != VK_SUCCESS) {
        result.m_device = VK_NULL_HANDLE;
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateDevice failed: " + vkResultName(vkRes),
            vkOrigin(vkRes))));
    }

    // Load per-device VolkDeviceTable cleanly via our instance's vkGetDeviceProcAddr without
    // polluting process-global volk state for other Devices or legacy RhiSession.
    {
        static std::mutex s_volkDeviceTableMutex;
        std::scoped_lock lock(s_volkDeviceTableMutex);
        const PFN_vkGetDeviceProcAddr saved = vkGetDeviceProcAddr;
        vkGetDeviceProcAddr = idisp.getDeviceProcAddr;
        volkLoadDeviceTable(&result.m_table, result.m_device);
        vkGetDeviceProcAddr = saved;
    }
    const auto resolveDev = [&](const char* name) -> PFN_vkVoidFunction {
        return idisp.getDeviceProcAddr(result.m_device, name);
    };

    if (result.m_table.vkDestroyDevice == nullptr || result.m_table.vkGetDeviceQueue == nullptr ||
        result.m_table.vkCreateSemaphore == nullptr ||
        result.m_table.vkDestroySemaphore == nullptr ||
        result.m_table.vkWaitSemaphores == nullptr ||
        result.m_table.vkGetSemaphoreCounterValue == nullptr ||
        result.m_table.vkQueueSubmit2 == nullptr) {
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::LoaderSymbolMissing,
            core::ErrorStage::Capability,
            "required Vulkan 1.3 device/timeline entry points are unavailable")));
    }

    // Resolve Descriptor Heap EXT entry points when enabled
    if (useHeap) {
        result.m_heapDispatch.writeResourceDescriptors =
            reinterpret_cast<PFN_vkWriteResourceDescriptorsEXT>(
                resolveDev("vkWriteResourceDescriptorsEXT"));
        result.m_heapDispatch.writeSamplerDescriptors =
            reinterpret_cast<PFN_vkWriteSamplerDescriptorsEXT>(
                resolveDev("vkWriteSamplerDescriptorsEXT"));
        result.m_heapDispatch.cmdBindResourceHeap =
            reinterpret_cast<PFN_vkCmdBindResourceHeapEXT>(resolveDev("vkCmdBindResourceHeapEXT"));
        result.m_heapDispatch.cmdBindSamplerHeap =
            reinterpret_cast<PFN_vkCmdBindSamplerHeapEXT>(resolveDev("vkCmdBindSamplerHeapEXT"));
        result.m_heapDispatch.cmdPushData =
            reinterpret_cast<PFN_vkCmdPushDataEXT>(resolveDev("vkCmdPushDataEXT"));
        if (result.m_heapDispatch.writeResourceDescriptors == nullptr ||
            result.m_heapDispatch.writeSamplerDescriptors == nullptr ||
            result.m_heapDispatch.cmdBindResourceHeap == nullptr ||
            result.m_heapDispatch.cmdBindSamplerHeap == nullptr ||
            result.m_heapDispatch.cmdPushData == nullptr) {
            return std::unexpected(failWithRollback(makeDeviceError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Capability,
                "required VK_EXT_descriptor_heap device entry points are unavailable")));
        }
    }

    // Resolve optional DebugUtils device entry points
    if (enableValidation) {
        result.m_debugDispatch.setObjectName = reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(
            resolveDev("vkSetDebugUtilsObjectNameEXT"));
        result.m_debugDispatch.cmdBeginLabel = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
            resolveDev("vkCmdBeginDebugUtilsLabelEXT"));
        result.m_debugDispatch.cmdEndLabel = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
            resolveDev("vkCmdEndDebugUtilsLabelEXT"));
        result.m_debugDispatch.cmdInsertLabel = reinterpret_cast<PFN_vkCmdInsertDebugUtilsLabelEXT>(
            resolveDev("vkCmdInsertDebugUtilsLabelEXT"));
    }

    // Resolve physical queues & logical-to-physical topology (transparent single-queue fallback)
    auto addPhysicalQueue =
        [&](std::uint32_t family) -> std::expected<PhysicalQueueId, core::Error> {
        VkQueue q = VK_NULL_HANDLE;
        result.m_table.vkGetDeviceQueue(result.m_device, family, 0u, &q);
        if (q == VK_NULL_HANDLE) {
            return std::unexpected(makeDeviceError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkGetDeviceQueue returned VK_NULL_HANDLE"));
        }
        const auto id = static_cast<PhysicalQueueId>(result.m_topology.physicalCount++);
        result.m_topology.physicalQueues[id] = ResolvedQueueSlot{id, family, q};
        return id;
    };

    auto gId = addPhysicalQueue(sel.graphicsFamily);
    if (!gId) {
        return std::unexpected(failWithRollback(std::move(gId.error())));
    }
    result.m_topology.graphicsId = *gId;

    if (sel.asyncComputeFamily != UINT32_MAX && sel.asyncComputeFamily != sel.graphicsFamily) {
        auto cId = addPhysicalQueue(sel.asyncComputeFamily);
        if (!cId) {
            return std::unexpected(failWithRollback(std::move(cId.error())));
        }
        result.m_topology.asyncComputeId = *cId;
        result.m_topology.dedicatedAsyncCompute = true;
    } else {
        result.m_topology.asyncComputeId = *gId;
        result.m_topology.dedicatedAsyncCompute = false;
    }

    if (sel.asyncTransferFamily != UINT32_MAX && sel.asyncTransferFamily != sel.graphicsFamily &&
        sel.asyncTransferFamily != sel.asyncComputeFamily) {
        auto tId = addPhysicalQueue(sel.asyncTransferFamily);
        if (!tId) {
            return std::unexpected(failWithRollback(std::move(tId.error())));
        }
        result.m_topology.asyncTransferId = *tId;
        result.m_topology.dedicatedAsyncTransfer = true;
    } else {
        result.m_topology.asyncTransferId = *gId;
        result.m_topology.dedicatedAsyncTransfer = false;
    }

    // Create VMA allocator using explicit instance/device proc resolvers (zero global volk
    // reliance)
    VmaVulkanFunctions vmaFuncs{};
    vmaFuncs.vkGetInstanceProcAddr = idisp.getInstanceProcAddr;
    vmaFuncs.vkGetDeviceProcAddr = idisp.getDeviceProcAddr;

    VmaAllocatorCreateInfo vmaInfo{};
    vmaInfo.physicalDevice = result.m_physicalDevice;
    vmaInfo.device = result.m_device;
    vmaInfo.instance = result.m_instance;
    vmaInfo.vulkanApiVersion = desc.requestedApi;
    vmaInfo.pVulkanFunctions = &vmaFuncs;
    if (enabled12.bufferDeviceAddress == VK_TRUE) {
        vmaInfo.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    }
    vkRes = vmaCreateAllocator(&vmaInfo, &result.m_allocator);
    if (vkRes != VK_SUCCESS) {
        result.m_allocator = nullptr;
        return std::unexpected(failWithRollback(makeDeviceError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vmaCreateAllocator failed: " + vkResultName(vkRes),
            vkOrigin(vkRes))));
    }

    // Freeze immutable DeviceCaps once at startup
    DeviceCaps& caps = result.m_caps;
    caps.apiVersion = sel.properties.apiVersion;
    caps.loaderApiVersion = *loaderVersion;
    caps.requestedApiVersion = desc.requestedApi;
    caps.vendorId = sel.properties.vendorID;
    caps.deviceId = sel.properties.deviceID;
    caps.driverVersion = sel.properties.driverVersion;
    std::memcpy(caps.pipelineCacheUuid.data(), sel.properties.pipelineCacheUUID, 16u);
    caps.deviceName = sel.properties.deviceName;
    caps.bindingBackend =
        useHeap ? BindingBackend::DescriptorHeap14 : BindingBackend::DescriptorSet13;
    caps.validationEnabled = enableValidation;
    caps.debugUtilsEnabled = result.m_debugDispatch.setObjectName != nullptr;
    caps.graphicsQueueFamily = sel.graphicsFamily;
    caps.asyncComputeQueueFamily =
        result.m_topology.dedicatedAsyncCompute ? sel.asyncComputeFamily : sel.graphicsFamily;
    caps.asyncTransferQueueFamily =
        result.m_topology.dedicatedAsyncTransfer ? sel.asyncTransferFamily : sel.graphicsFamily;
    caps.hasAsyncComputeQueue = result.m_topology.dedicatedAsyncCompute;
    caps.hasAsyncTransferQueue = result.m_topology.dedicatedAsyncTransfer;
    caps.timestampPeriodNs = sel.properties.limits.timestampPeriod;
    caps.graphicsSupportsTimestamps =
        sel.queueFamilies[sel.graphicsFamily].timestampValidBits > 0u &&
        sel.properties.limits.timestampPeriod > 0.0F;
    caps.minUniformBufferOffsetAlignment = sel.properties.limits.minUniformBufferOffsetAlignment;
    caps.minStorageBufferOffsetAlignment = sel.properties.limits.minStorageBufferOffsetAlignment;
    caps.maxPushConstantsSize = sel.properties.limits.maxPushConstantsSize;
    caps.maxImageDimension2D = sel.properties.limits.maxImageDimension2D;
    caps.maxColorAttachments = sel.properties.limits.maxColorAttachments;
    caps.maxDrawIndirectCount = sel.properties.limits.maxDrawIndirectCount;
    caps.maxSamplerAnisotropy = sel.properties.limits.maxSamplerAnisotropy;
    caps.maxPerStageSampledImages = sel.properties.limits.maxPerStageDescriptorSampledImages;
    caps.maxPerStageStorageImages = sel.properties.limits.maxPerStageDescriptorStorageImages;
    caps.maxPerStageStorageBuffers = sel.properties.limits.maxPerStageDescriptorStorageBuffers;
    caps.maxPerStageUniformBuffers = sel.properties.limits.maxPerStageDescriptorUniformBuffers;
    caps.maxPerStageSamplers = sel.properties.limits.maxPerStageDescriptorSamplers;
    caps.supportsMultiDrawIndirect = enabled10.multiDrawIndirect == VK_TRUE;
    caps.supportsMultiDrawIndirectCount = enabled12.drawIndirectCount == VK_TRUE;
    caps.supportsDrawIndirectFirstInstance = enabled10.drawIndirectFirstInstance == VK_TRUE;
    caps.supportsBufferDeviceAddress = enabled12.bufferDeviceAddress == VK_TRUE;
    caps.supportsTimelineSemaphore = true;
    caps.supportsSwapchainMaintenance1 = enableSwapMaint1;
    caps.supportsSamplerAnisotropy = enabled10.samplerAnisotropy == VK_TRUE;
    caps.supportsIndependentBlend = enabled10.independentBlend == VK_TRUE;
    caps.supportsMaintenance5 = sel.features14.maintenance5 == VK_TRUE;
    caps.supportsMaintenance6 = sel.features14.maintenance6 == VK_TRUE;
    caps.supportsDynamicRenderingLocalRead = sel.features14.dynamicRenderingLocalRead == VK_TRUE;
    caps.supportsHostImageCopy = sel.features14.hostImageCopy == VK_TRUE;
    caps.supportsDescriptorPartiallyBound = enabled12.descriptorBindingPartiallyBound == VK_TRUE;
    caps.supportsUpdateUnusedWhilePending =
        enabled12.descriptorBindingUpdateUnusedWhilePending == VK_TRUE;
    caps.supportsSampledImageUpdateAfterBind =
        enabled12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE;
    caps.supportsStorageImageUpdateAfterBind =
        enabled12.descriptorBindingStorageImageUpdateAfterBind == VK_TRUE;
    caps.supportsStorageBufferUpdateAfterBind =
        enabled12.descriptorBindingStorageBufferUpdateAfterBind == VK_TRUE;
    caps.supportsUniformBufferUpdateAfterBind =
        enabled12.descriptorBindingUniformBufferUpdateAfterBind == VK_TRUE;
    caps.physicalDeviceSupportsDescriptorHeap = sel.hasHeapCandidate;
    if (useHeap) {
        caps.descriptorHeap = sel.heapLimits;
    }

    // Query maxBufferSize via Maintenance3/Vulkan13 properties if available
    caps.maxBufferSize = 256ull * 1024ull * 1024ull;
    if (idisp.getPhysicalDeviceProperties2 != nullptr) {
        VkPhysicalDeviceVulkan13Properties props13{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        props2.pNext = &props13;
        idisp.getPhysicalDeviceProperties2(sel.physical, &props2);
        if (props13.maxBufferSize > 0u) {
            caps.maxBufferSize = props13.maxBufferSize;
        }
    }

    // Cache optimal-tiling format capabilities once at startup for O(1) runtime queries.
    if (idisp.getPhysicalDeviceFormatProperties != nullptr) {
        for (std::size_t idx = 1u; idx < kFormatCount; ++idx) {
            const VkFormat vkFmt = toVkFormat(static_cast<Format>(idx));
            if (vkFmt != VK_FORMAT_UNDEFINED) {
                VkFormatProperties fp{};
                idisp.getPhysicalDeviceFormatProperties(sel.physical, vkFmt, &fp);
                caps.formatFeatures[idx] = mapVkFormatFeatures(fp.optimalTilingFeatures);
            }
        }
    }

    return result;
}

CloseResult VulkanDevice::close(bool deviceLost) noexcept {
    CloseResult res;
    res.closed = true;

    const auto& idisp = m_loader.dispatch();
    if (deviceLost) {
        if (m_allocator != nullptr || m_device != VK_NULL_HANDLE) {
            res.resourcesReleased = false;
            res.residualResources.push_back(
                core::ResidualResource{
                    core::ResourceKind::DeviceResources, core::ResourceState::Retained});
        }
        if (m_instance != VK_NULL_HANDLE) {
            res.resourcesReleased = false;
            res.residualResources.push_back(
                core::ResidualResource{
                    core::ResourceKind::Instance, core::ResourceState::Retained});
        }
        if (m_loader.isLoaded()) {
            res.resourcesReleased = false;
            res.residualResources.push_back(
                core::ResidualResource{
                    core::ResourceKind::OsModule, core::ResourceState::Retained});
        }
        m_allocator = nullptr;
        m_device = VK_NULL_HANDLE;
        m_debugMessenger = VK_NULL_HANDLE;
        m_instance = VK_NULL_HANDLE;
        m_physicalDevice = VK_NULL_HANDLE;
        m_loader.abandon();
        return res;
    }

    if (m_allocator != nullptr) {
        vmaDestroyAllocator(m_allocator);
        m_allocator = nullptr;
    }
    if (m_device != VK_NULL_HANDLE) {
        if (m_table.vkDestroyDevice != nullptr) {
            m_table.vkDestroyDevice(m_device, nullptr);
        } else {
            res.resourcesReleased = false;
            res.residualResources.push_back(
                core::ResidualResource{
                    core::ResourceKind::DeviceResources, core::ResourceState::Retained});
            res.errors.push_back(makeDeviceError(
                core::ErrorCategory::CleanupFailed,
                core::ErrorStage::Cleanup,
                "vkDestroyDevice is unavailable"));
        }
        m_device = VK_NULL_HANDLE;
    }
    if (m_debugMessenger != VK_NULL_HANDLE) {
        if (idisp.destroyDebugUtilsMessengerEXT != nullptr && m_instance != VK_NULL_HANDLE) {
            idisp.destroyDebugUtilsMessengerEXT(m_instance, m_debugMessenger, nullptr);
        }
        m_debugMessenger = VK_NULL_HANDLE;
    }
    if (m_instance != VK_NULL_HANDLE) {
        if (res.resourcesReleased && idisp.destroyInstance != nullptr) {
            idisp.destroyInstance(m_instance, nullptr);
        } else {
            res.resourcesReleased = false;
            res.residualResources.push_back(
                core::ResidualResource{
                    core::ResourceKind::Instance, core::ResourceState::Retained});
            if (idisp.destroyInstance == nullptr) {
                res.errors.push_back(makeDeviceError(
                    core::ErrorCategory::CleanupFailed,
                    core::ErrorStage::Cleanup,
                    "vkDestroyInstance is unavailable"));
            }
        }
        m_instance = VK_NULL_HANDLE;
    }
    if (!res.resourcesReleased) {
        if (m_loader.isLoaded()) {
            res.residualResources.push_back(
                core::ResidualResource{
                    core::ResourceKind::OsModule, core::ResourceState::Retained});
            m_loader.abandon();
        }
        return res;
    }
    if (auto unloaded = m_loader.unload(); !unloaded) {
        res.resourcesReleased = false;
        res.residualResources.push_back(
            core::ResidualResource{core::ResourceKind::OsModule, core::ResourceState::Retained});
        res.errors.push_back(std::move(unloaded.error()));
    }
    m_physicalDevice = VK_NULL_HANDLE;
    m_table = {};
    m_heapDispatch = {};
    m_debugDispatch = {};
    m_topology = {};
    return res;
}

void VulkanDevice::setObjectName(
    VkObjectType objectType, std::uint64_t objectHandle, std::string_view name) const noexcept {
    if (m_debugDispatch.setObjectName == nullptr || m_device == VK_NULL_HANDLE ||
        objectHandle == 0u || name.empty()) {
        return;
    }
    std::string nulTerminated(name);
    VkDebugUtilsObjectNameInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
    info.objectType = objectType;
    info.objectHandle = objectHandle;
    info.pObjectName = nulTerminated.c_str();
    static_cast<void>(m_debugDispatch.setObjectName(m_device, &info));
}

std::expected<ImageFormatSupport, core::Error>
VulkanDevice::queryImageFormatSupport(const ImageFormatQuery& query) const {
    if (m_physicalDevice == VK_NULL_HANDLE) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "queryImageFormatSupport called on an uninitialized or closed device"));
    }
    const VkFormat vkFmt = toVkFormat(query.format);
    if (vkFmt == VK_FORMAT_UNDEFINED) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "queryImageFormatSupport requires a concrete Format (not Format::Undefined)"));
    }
    const VkImageUsageFlags vkUsage = toVkImageUsage(query.usage);
    if (vkUsage == 0u) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "queryImageFormatSupport requires at least one concrete ImageUsage bit"));
    }
    const auto& idisp = m_loader.dispatch();
    if (idisp.getPhysicalDeviceImageFormatProperties == nullptr) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::LoaderSymbolMissing,
            core::ErrorStage::Capability,
            "vkGetPhysicalDeviceImageFormatProperties entry point unavailable"));
    }

    // Deterministic Vulkan image-creation constraints (checked before driver query so drivers that
    // report permissive raw format properties cannot advertise spec-illegal image descriptions):
    //   - Depth/stencil formats cannot be used as ColorAttachment; color formats cannot be used as
    //     DepthStencilAttachment.
    //   - VK_IMAGE_TYPE_3D forbids depth/stencil formats (VUID-VkImageCreateInfo-imageType-00961)
    //     and multisampling (VUID-VkImageCreateInfo-imageType-00956).
    //   - Linear tiling forbids multisampling (VUID-VkImageCreateInfo-tiling-04121).
    const bool depthFmt = isDepthFormat(query.format);
    if ((depthFmt && core::hasAny(query.usage, ImageUsage::ColorAttachment)) ||
        (!depthFmt && core::hasAny(query.usage, ImageUsage::DepthStencilAttachment)) ||
        (query.type == ImageType::Image3D && (depthFmt || query.samples != SampleCount::Count1)) ||
        (query.linearTiling && query.samples != SampleCount::Count1)) {
        return ImageFormatSupport{.supported = false};
    }

    VkImageCreateFlags vkFlags = 0u;
    if (query.type == ImageType::ImageCube) {
        vkFlags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    if (core::hasAny(query.usage, ImageUsage::MutableFormat)) {
        vkFlags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }

    VkImageFormatProperties props{};
    const VkResult res = idisp.getPhysicalDeviceImageFormatProperties(
        m_physicalDevice,
        vkFmt,
        toVkImageType(query.type),
        query.linearTiling ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL,
        vkUsage,
        vkFlags,
        &props);
    if (res == VK_ERROR_FORMAT_NOT_SUPPORTED) {
        return ImageFormatSupport{.supported = false};
    }
    if (res != VK_SUCCESS) {
        return std::unexpected(makeDeviceError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "vkGetPhysicalDeviceImageFormatProperties failed: " + vkResultName(res),
            vkOrigin(res)));
    }

    const VkSampleCountFlags requestedSampleBit =
        static_cast<VkSampleCountFlags>(toVkSampleCount(query.samples));
    ImageFormatSupport out{};
    out.supported = (props.sampleCounts & requestedSampleBit) != 0u;
    out.maxExtent = Extent3D{props.maxExtent.width, props.maxExtent.height, props.maxExtent.depth};
    out.maxMipLevels = props.maxMipLevels;
    out.maxArrayLayers = props.maxArrayLayers;
    out.supportedSampleCounts = static_cast<std::uint32_t>(props.sampleCounts);
    out.maxResourceSize = props.maxResourceSize;
    return out;
}

} // namespace ar::rhi::detail
