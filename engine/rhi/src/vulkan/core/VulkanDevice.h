#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string_view>

#include <volk.h>

#include "core/Diagnostics.h"
#include "rhi/Capabilities.h"
#include "rhi/Device.h"
#include "rhi/Handles.h"
#include "vulkan/core/VulkanLoader.h"

struct VmaAllocator_T;

namespace ar::rhi::detail {

struct DescriptorHeapDeviceDispatch {
    PFN_vkWriteResourceDescriptorsEXT writeResourceDescriptors = nullptr;
    PFN_vkWriteSamplerDescriptorsEXT writeSamplerDescriptors = nullptr;
    PFN_vkCmdBindResourceHeapEXT cmdBindResourceHeap = nullptr;
    PFN_vkCmdBindSamplerHeapEXT cmdBindSamplerHeap = nullptr;
    PFN_vkCmdPushDataEXT cmdPushData = nullptr;
};

struct DebugUtilsDeviceDispatch {
    PFN_vkSetDebugUtilsObjectNameEXT setObjectName = nullptr;
    PFN_vkCmdBeginDebugUtilsLabelEXT cmdBeginLabel = nullptr;
    PFN_vkCmdEndDebugUtilsLabelEXT cmdEndLabel = nullptr;
    PFN_vkCmdInsertDebugUtilsLabelEXT cmdInsertLabel = nullptr;
};

struct ResolvedQueueSlot {
    PhysicalQueueId physicalId = kInvalidPhysicalQueueId;
    std::uint32_t familyIndex = UINT32_MAX;
    VkQueue handle = VK_NULL_HANDLE;
};

struct ResolvedQueueTopology {
    std::uint32_t physicalCount = 0u;
    std::array<ResolvedQueueSlot, kMaxPhysicalQueues> physicalQueues{};
    PhysicalQueueId graphicsId = 0u;
    PhysicalQueueId asyncComputeId = 0u;
    PhysicalQueueId asyncTransferId = 0u;
    bool dedicatedAsyncCompute = false;
    bool dedicatedAsyncTransfer = false;
};

// Owns VulkanLoader, VkInstance, VkDebugUtilsMessengerEXT, VkPhysicalDevice, VkDevice,
// per-device VolkDeviceTable, VmaAllocator, and frozen immutable DeviceCaps.
class VulkanDevice {
public:
    VulkanDevice() noexcept = default;
    ~VulkanDevice();

    VulkanDevice(const VulkanDevice&) = delete;
    VulkanDevice& operator=(const VulkanDevice&) = delete;
    VulkanDevice(VulkanDevice&& other) noexcept;
    VulkanDevice& operator=(VulkanDevice&& other) noexcept;

    [[nodiscard]] static std::expected<VulkanDevice, DeviceCreateFailure>
    create(const DeviceDesc& desc, core::DiagnosticSession& diagnostics);

    [[nodiscard]] CloseResult close(bool deviceLost) noexcept;

    [[nodiscard]] std::expected<ImageFormatSupport, core::Error>
    queryImageFormatSupport(const ImageFormatQuery& query) const;

    void setObjectName(
        VkObjectType objectType, std::uint64_t objectHandle, std::string_view name) const noexcept;

    [[nodiscard]] const DeviceCaps& caps() const noexcept {
        return m_caps;
    }
    [[nodiscard]] const InstanceDispatch& instanceDispatch() const noexcept {
        return m_loader.dispatch();
    }
    [[nodiscard]] const VolkDeviceTable& table() const noexcept {
        return m_table;
    }
    [[nodiscard]] const DescriptorHeapDeviceDispatch& heapDispatch() const noexcept {
        return m_heapDispatch;
    }
    [[nodiscard]] const DebugUtilsDeviceDispatch& debugDispatch() const noexcept {
        return m_debugDispatch;
    }
    [[nodiscard]] const ResolvedQueueTopology& queueTopology() const noexcept {
        return m_topology;
    }
    [[nodiscard]] VkInstance instance() const noexcept {
        return m_instance;
    }
    [[nodiscard]] VkPhysicalDevice physicalDevice() const noexcept {
        return m_physicalDevice;
    }
    [[nodiscard]] VkDevice vkDevice() const noexcept {
        return m_device;
    }
    [[nodiscard]] VmaAllocator_T* allocator() const noexcept {
        return m_allocator;
    }
    [[nodiscard]] core::DiagnosticSession* diagnostics() const noexcept {
        return m_diagnostics;
    }

private:
    VulkanLoader m_loader;
    core::DiagnosticSession* m_diagnostics = nullptr;
    VkInstance m_instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT m_debugMessenger = VK_NULL_HANDLE;
    VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VolkDeviceTable m_table{};
    DescriptorHeapDeviceDispatch m_heapDispatch{};
    DebugUtilsDeviceDispatch m_debugDispatch{};
    VmaAllocator_T* m_allocator = nullptr;
    ResolvedQueueTopology m_topology{};
    DeviceCaps m_caps{};
};

} // namespace ar::rhi::detail
