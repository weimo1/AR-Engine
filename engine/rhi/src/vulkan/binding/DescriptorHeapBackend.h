#pragma once

#include <array>
#include <cstddef>
#include <expected>
#include <memory>

#include "vulkan/binding/BindingBackend.h"
#include "vulkan/core/VulkanDevice.h"

struct VmaAllocation_T;

namespace ar::rhi::detail {

// Vulkan 1.4 VK_EXT_descriptor_heap backend (zero hardcoded business offsets; dynamic 5-category
// Resource Heap + Sampler Heap mapped onto the identical Set 0 bindings 0..4 SPIR-V interface).
class DescriptorHeapBackend final : public IBindingBackend {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<DescriptorHeapBackend>, core::Error>
    create(const VulkanDevice& vulkan, const BindingPoolLimits& requestedLimits);

    ~DescriptorHeapBackend() override;

    DescriptorHeapBackend(const DescriptorHeapBackend&) = delete;
    DescriptorHeapBackend& operator=(const DescriptorHeapBackend&) = delete;

    [[nodiscard]] BindingBackend kind() const noexcept override {
        return BindingBackend::DescriptorHeap14;
    }
    [[nodiscard]] const BindingPoolLimits& effectiveLimits() const noexcept override {
        return m_limits;
    }

    [[nodiscard]] std::expected<void, core::Error> populateDefaults(
        const ResolvedImageView& defaultSampled,
        const ResolvedImageView& defaultStorage,
        const ResolvedBuffer& defaultBuffer,
        const ResolvedSampler& defaultSampler) override;

    [[nodiscard]] std::expected<void, core::Error>
    writeSampledImage(std::uint32_t slot, const ResolvedImageView& view) override;
    [[nodiscard]] std::expected<void, core::Error>
    writeStorageImage(std::uint32_t slot, const ResolvedImageView& view) override;
    [[nodiscard]] std::expected<void, core::Error> writeStorageBuffer(
        std::uint32_t slot,
        const ResolvedBuffer& buffer,
        std::uint64_t offset,
        std::uint64_t size) override;
    [[nodiscard]] std::expected<void, core::Error> writeUniformBuffer(
        std::uint32_t slot,
        const ResolvedBuffer& buffer,
        std::uint64_t offset,
        std::uint64_t size) override;
    [[nodiscard]] std::expected<void, core::Error>
    writeSampler(std::uint32_t slot, const ResolvedSampler& sampler) override;

    void
    bindGlobalResources(VkCommandBuffer cmd, VkPipelineBindPoint bindPoint) const noexcept override;
    void pushConstants(VkCommandBuffer cmd, std::span<const std::byte> data, std::uint32_t offset)
        const noexcept override;

    [[nodiscard]] VkPipelineLayout pipelineLayout() const noexcept override {
        return VK_NULL_HANDLE;
    }
    [[nodiscard]] std::span<const VkDescriptorSetAndBindingMappingEXT>
    heapMappings() const noexcept override {
        return m_mappings;
    }
    [[nodiscard]] std::uint64_t backendLayoutHash() const noexcept override {
        return m_layoutHash;
    }

    void shutdown(bool deviceLost) noexcept override;

private:
    DescriptorHeapBackend(
        const VulkanDevice& vulkan, BindingPoolLimits limits, GenericHeapPlan plan) noexcept
        : m_vulkan(&vulkan), m_limits(limits), m_plan(plan) {}

    [[nodiscard]] std::expected<void, core::Error> allocateHeap(
        VkDeviceSize size,
        VkDeviceSize alignment,
        const char* label,
        VkBuffer& outBuffer,
        VmaAllocation_T*& outAllocation,
        std::byte*& outMapped,
        VkDeviceAddress& outAddress);

    [[nodiscard]] std::expected<void, core::Error> writeImageDescriptor(
        VkDeviceSize heapByteOffset,
        const VkImageViewCreateInfo& viewInfo,
        VkDescriptorType descType,
        VkImageLayout layout);

    [[nodiscard]] std::expected<void, core::Error> writeBufferDescriptor(
        VkDeviceSize heapByteOffset,
        VkDeviceAddress address,
        VkDeviceSize size,
        VkDescriptorType descType);

    const VulkanDevice* m_vulkan = nullptr;
    BindingPoolLimits m_limits{};
    GenericHeapPlan m_plan{};
    std::array<VkDescriptorSetAndBindingMappingEXT, 5> m_mappings{};
    std::uint64_t m_layoutHash = 0u;

    VkBuffer m_resourceBuffer = VK_NULL_HANDLE;
    VmaAllocation_T* m_resourceAllocation = nullptr;
    std::byte* m_resourceMapped = nullptr;
    VkDeviceAddress m_resourceAddress = 0u;

    VkBuffer m_samplerBuffer = VK_NULL_HANDLE;
    VmaAllocation_T* m_samplerAllocation = nullptr;
    std::byte* m_samplerMapped = nullptr;
    VkDeviceAddress m_samplerAddress = 0u;

    bool m_shutdown = false;
};

} // namespace ar::rhi::detail
