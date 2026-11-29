#pragma once

#include <expected>
#include <memory>

#include "vulkan/binding/BindingBackend.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi::detail {

// Vulkan 1.3 Global Bindless Descriptor Set backend (Set 0, bindings 0..4 + shared PipelineLayout).
class SetBindingBackend final : public IBindingBackend {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<SetBindingBackend>, core::Error>
    create(const VulkanDevice& vulkan, const BindingPoolLimits& requestedLimits);

    ~SetBindingBackend() override;

    SetBindingBackend(const SetBindingBackend&) = delete;
    SetBindingBackend& operator=(const SetBindingBackend&) = delete;

    [[nodiscard]] BindingBackend kind() const noexcept override {
        return BindingBackend::DescriptorSet13;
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
        return m_pipelineLayout;
    }
    [[nodiscard]] std::span<const VkDescriptorSetAndBindingMappingEXT>
    heapMappings() const noexcept override {
        return {};
    }
    [[nodiscard]] std::uint64_t backendLayoutHash() const noexcept override {
        return m_layoutHash;
    }

    void shutdown(bool deviceLost) noexcept override;

private:
    SetBindingBackend(const VulkanDevice& vulkan, BindingPoolLimits limits) noexcept
        : m_vulkan(&vulkan), m_limits(limits) {}

    const VulkanDevice* m_vulkan = nullptr;
    BindingPoolLimits m_limits{};
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_pool = VK_NULL_HANDLE;
    VkDescriptorSet m_set = VK_NULL_HANDLE;
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    std::uint64_t m_layoutHash = 0u;
    bool m_shutdown = false;
};

} // namespace ar::rhi::detail
