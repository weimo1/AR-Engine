#pragma once

#include <cstdint>
#include <expected>

#include <volk.h>

#include "core/Error.h"
#include "rhi/LoaderSource.h"

namespace ar::rhi::detail {

// Per-Device instance-level Vulkan function table resolved explicitly from one loaded module,
// avoiding process-global volk state collisions between multiple Device instances or RhiSession.
struct InstanceDispatch {
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
    PFN_vkEnumerateInstanceVersion enumerateInstanceVersion = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties enumerateInstanceExtensionProperties = nullptr;
    PFN_vkCreateInstance createInstance = nullptr;
    PFN_vkDestroyInstance destroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices enumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties getPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 getPhysicalDeviceProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures getPhysicalDeviceFeatures = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 getPhysicalDeviceFeatures2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties getPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties2 getPhysicalDeviceMemoryProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties getPhysicalDeviceFormatProperties = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties getPhysicalDeviceImageFormatProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties enumerateDeviceExtensionProperties = nullptr;
    PFN_vkCreateDevice createDevice = nullptr;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
    PFN_vkCreateDebugUtilsMessengerEXT createDebugUtilsMessengerEXT = nullptr;
    PFN_vkDestroyDebugUtilsMessengerEXT destroyDebugUtilsMessengerEXT = nullptr;
    PFN_vkDestroySurfaceKHR destroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR getPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR getPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR getPhysicalDeviceSurfaceCapabilities2KHR =
        nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR getPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR getPhysicalDeviceSurfacePresentModesKHR = nullptr;
    PFN_vkGetPhysicalDeviceDescriptorSizeEXT getPhysicalDeviceDescriptorSizeEXT = nullptr;
};

// Owns one OS-loaded Vulkan loader DLL (vulkan-1.dll or explicit fixture path) and its resolved
// global/instance entry points. Move-only, single-owner.
class VulkanLoader {
public:
    VulkanLoader() noexcept = default;
    ~VulkanLoader();

    VulkanLoader(const VulkanLoader&) = delete;
    VulkanLoader& operator=(const VulkanLoader&) = delete;
    VulkanLoader(VulkanLoader&& other) noexcept;
    VulkanLoader& operator=(VulkanLoader&& other) noexcept;

    [[nodiscard]] static std::expected<VulkanLoader, core::Error> load(const LoaderSource& source);

    [[nodiscard]] std::expected<std::uint32_t, core::Error> queryInstanceVersion() const;
    void loadInstanceFunctions(VkInstance instance) noexcept;

    [[nodiscard]] std::expected<void, core::Error> unload() noexcept;
    void abandon() noexcept;

    [[nodiscard]] bool isLoaded() const noexcept {
        return m_module != nullptr;
    }
    [[nodiscard]] const InstanceDispatch& dispatch() const noexcept {
        return m_dispatch;
    }

private:
    void* m_module = nullptr; // HMODULE kept opaque in header
    InstanceDispatch m_dispatch{};
};

} // namespace ar::rhi::detail
