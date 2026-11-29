#include "vulkan/core/VulkanLoader.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <utility>

#include "vulkan/VulkanResult.h"

namespace ar::rhi::detail {

namespace {

core::Error loaderError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> osErrorOrigin() {
    return core::ErrorOrigin{"os", static_cast<std::int64_t>(::GetLastError())};
}

template <typename Fn>
void loadProc(
    PFN_vkGetInstanceProcAddr resolver, VkInstance instance, const char* name, Fn& out) noexcept {
    out = reinterpret_cast<Fn>(resolver(instance, name));
}

} // namespace

VulkanLoader::~VulkanLoader() {
    static_cast<void>(unload());
}

VulkanLoader::VulkanLoader(VulkanLoader&& other) noexcept
    : m_module(std::exchange(other.m_module, nullptr)),
      m_dispatch(std::exchange(other.m_dispatch, InstanceDispatch{})) {}

VulkanLoader& VulkanLoader::operator=(VulkanLoader&& other) noexcept {
    if (this != &other) {
        static_cast<void>(unload());
        m_module = std::exchange(other.m_module, nullptr);
        m_dispatch = std::exchange(other.m_dispatch, InstanceDispatch{});
    }
    return *this;
}

std::expected<VulkanLoader, core::Error> VulkanLoader::load(const LoaderSource& source) {
    HMODULE module = nullptr;
    if (const auto* explicitPath = std::get_if<ExplicitLoaderPath>(&source);
        explicitPath != nullptr) {
        module = ::LoadLibraryW(explicitPath->path.wstring().c_str());
    } else {
        module = ::LoadLibraryW(L"vulkan-1.dll");
    }
    if (module == nullptr) {
        return std::unexpected(loaderError(
            core::ErrorCategory::LoaderUnavailable,
            core::ErrorStage::Loader,
            "the Vulkan loader module could not be loaded",
            osErrorOrigin()));
    }

    const auto getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        ::GetProcAddress(module, "vkGetInstanceProcAddr"));
    if (getInstanceProcAddr == nullptr) {
        static_cast<void>(::FreeLibrary(module));
        return std::unexpected(loaderError(
            core::ErrorCategory::LoaderSymbolMissing,
            core::ErrorStage::Loader,
            "the loaded module has no vkGetInstanceProcAddr export"));
    }

    VulkanLoader loader;
    loader.m_module = module;
    loader.m_dispatch.getInstanceProcAddr = getInstanceProcAddr;
    loadProc(
        getInstanceProcAddr,
        VK_NULL_HANDLE,
        "vkEnumerateInstanceVersion",
        loader.m_dispatch.enumerateInstanceVersion);
    loadProc(
        getInstanceProcAddr,
        VK_NULL_HANDLE,
        "vkEnumerateInstanceExtensionProperties",
        loader.m_dispatch.enumerateInstanceExtensionProperties);
    loadProc(
        getInstanceProcAddr,
        VK_NULL_HANDLE,
        "vkCreateInstance",
        loader.m_dispatch.createInstance);
    return loader;
}

std::expected<std::uint32_t, core::Error> VulkanLoader::queryInstanceVersion() const {
    if (m_dispatch.enumerateInstanceVersion == nullptr) {
        return VK_API_VERSION_1_0;
    }
    std::uint32_t version = VK_API_VERSION_1_0;
    const VkResult result = m_dispatch.enumerateInstanceVersion(&version);
    if (result != VK_SUCCESS) {
        return std::unexpected(loaderError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Loader,
            "vkEnumerateInstanceVersion failed: " + vkResultName(result),
            core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)}));
    }
    return version;
}

void VulkanLoader::loadInstanceFunctions(VkInstance instance) noexcept {
    if (m_dispatch.getInstanceProcAddr == nullptr || instance == VK_NULL_HANDLE) {
        return;
    }
    const auto gipa = m_dispatch.getInstanceProcAddr;
    loadProc(gipa, instance, "vkDestroyInstance", m_dispatch.destroyInstance);
    loadProc(gipa, instance, "vkEnumeratePhysicalDevices", m_dispatch.enumeratePhysicalDevices);
    loadProc(
        gipa, instance, "vkGetPhysicalDeviceProperties", m_dispatch.getPhysicalDeviceProperties);
    loadProc(
        gipa, instance, "vkGetPhysicalDeviceProperties2", m_dispatch.getPhysicalDeviceProperties2);
    loadProc(gipa, instance, "vkGetPhysicalDeviceFeatures", m_dispatch.getPhysicalDeviceFeatures);
    loadProc(gipa, instance, "vkGetPhysicalDeviceFeatures2", m_dispatch.getPhysicalDeviceFeatures2);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceMemoryProperties",
        m_dispatch.getPhysicalDeviceMemoryProperties);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceMemoryProperties2",
        m_dispatch.getPhysicalDeviceMemoryProperties2);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceQueueFamilyProperties",
        m_dispatch.getPhysicalDeviceQueueFamilyProperties);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceFormatProperties",
        m_dispatch.getPhysicalDeviceFormatProperties);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceImageFormatProperties",
        m_dispatch.getPhysicalDeviceImageFormatProperties);
    loadProc(
        gipa,
        instance,
        "vkEnumerateDeviceExtensionProperties",
        m_dispatch.enumerateDeviceExtensionProperties);
    loadProc(gipa, instance, "vkCreateDevice", m_dispatch.createDevice);
    loadProc(gipa, instance, "vkGetDeviceProcAddr", m_dispatch.getDeviceProcAddr);
    loadProc(
        gipa, instance, "vkCreateDebugUtilsMessengerEXT", m_dispatch.createDebugUtilsMessengerEXT);
    loadProc(
        gipa,
        instance,
        "vkDestroyDebugUtilsMessengerEXT",
        m_dispatch.destroyDebugUtilsMessengerEXT);
    loadProc(gipa, instance, "vkDestroySurfaceKHR", m_dispatch.destroySurfaceKHR);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceSurfaceSupportKHR",
        m_dispatch.getPhysicalDeviceSurfaceSupportKHR);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
        m_dispatch.getPhysicalDeviceSurfaceCapabilitiesKHR);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceSurfaceCapabilities2KHR",
        m_dispatch.getPhysicalDeviceSurfaceCapabilities2KHR);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceSurfaceFormatsKHR",
        m_dispatch.getPhysicalDeviceSurfaceFormatsKHR);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceSurfacePresentModesKHR",
        m_dispatch.getPhysicalDeviceSurfacePresentModesKHR);
    loadProc(
        gipa,
        instance,
        "vkGetPhysicalDeviceDescriptorSizeEXT",
        m_dispatch.getPhysicalDeviceDescriptorSizeEXT);
}

std::expected<void, core::Error> VulkanLoader::unload() noexcept {
    if (m_module == nullptr) {
        return {};
    }
    const HMODULE handle = static_cast<HMODULE>(std::exchange(m_module, nullptr));
    m_dispatch = {};
    if (::FreeLibrary(handle) == FALSE) {
        return std::unexpected(loaderError(
            core::ErrorCategory::CleanupFailed,
            core::ErrorStage::Cleanup,
            "the Vulkan loader module could not be unloaded",
            osErrorOrigin()));
    }
    return {};
}

void VulkanLoader::abandon() noexcept {
    m_module = nullptr;
    m_dispatch = {};
}

} // namespace ar::rhi::detail
