#include "vulkan/binding/SetBindingBackend.h"

#include <algorithm>
#include <array>
#include <vector>

#include "core/Hash.h"
#include "vulkan/VulkanResult.h"

namespace ar::rhi::detail {

namespace {

core::Error setError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult res) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)};
}

std::uint32_t clampCapacity(std::uint32_t requested, std::uint32_t hwMax) noexcept {
    const std::uint32_t effectiveHwMax = hwMax > 0u ? hwMax : requested;
    return (std::max)(2u, (std::min)(requested, effectiveHwMax));
}

} // namespace

std::expected<std::unique_ptr<SetBindingBackend>, core::Error>
SetBindingBackend::create(const VulkanDevice& vulkan, const BindingPoolLimits& requestedLimits) {
    const DeviceCaps& caps = vulkan.caps();
    BindingPoolLimits limits = requestedLimits;
    limits.sampledImageCapacity =
        clampCapacity(requestedLimits.sampledImageCapacity, caps.maxPerStageSampledImages);
    limits.storageImageCapacity =
        clampCapacity(requestedLimits.storageImageCapacity, caps.maxPerStageStorageImages);
    limits.storageBufferCapacity =
        clampCapacity(requestedLimits.storageBufferCapacity, caps.maxPerStageStorageBuffers);
    limits.uniformBufferCapacity =
        clampCapacity(requestedLimits.uniformBufferCapacity, caps.maxPerStageUniformBuffers);
    limits.samplerCapacity =
        clampCapacity(requestedLimits.samplerCapacity, caps.maxPerStageSamplers);
    limits.maxPushDataBytes =
        (std::min)(requestedLimits.maxPushDataBytes, caps.maxPushConstantsSize);
    if (limits.maxPushDataBytes == 0u) {
        return std::unexpected(setError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "maxPushDataBytes must be positive"));
    }

    auto backend = std::unique_ptr<SetBindingBackend>(new SetBindingBackend(vulkan, limits));

    const std::array<VkDescriptorSetLayoutBinding, 5> bindings{{
        {kBindlessSampledImageBinding,
         VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         limits.sampledImageCapacity,
         VK_SHADER_STAGE_ALL,
         nullptr},
        {kBindlessStorageImageBinding,
         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         limits.storageImageCapacity,
         VK_SHADER_STAGE_ALL,
         nullptr},
        {kBindlessStorageBufferBinding,
         VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         limits.storageBufferCapacity,
         VK_SHADER_STAGE_ALL,
         nullptr},
        {kBindlessUniformBufferBinding,
         VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         limits.uniformBufferCapacity,
         VK_SHADER_STAGE_ALL,
         nullptr},
        {kBindlessSamplerBinding,
         VK_DESCRIPTOR_TYPE_SAMPLER,
         limits.samplerCapacity,
         VK_SHADER_STAGE_ALL,
         nullptr},
    }};

    VkDescriptorBindingFlags commonFlags = 0u;
    if (caps.supportsDescriptorPartiallyBound) {
        commonFlags |= VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
    }
    if (caps.supportsUpdateUnusedWhilePending) {
        commonFlags |= VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    }

    std::array<VkDescriptorBindingFlags, 5> bindingFlags{
        commonFlags |
            (caps.supportsSampledImageUpdateAfterBind ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                                                      : 0u),
        commonFlags |
            (caps.supportsStorageImageUpdateAfterBind ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                                                      : 0u),
        commonFlags |
            (caps.supportsStorageBufferUpdateAfterBind ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                                                       : 0u),
        commonFlags |
            (caps.supportsUniformBufferUpdateAfterBind ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                                                       : 0u),
        commonFlags |
            (caps.supportsSampledImageUpdateAfterBind ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                                                      : 0u),
    };

    const bool anyUpdateAfterBind =
        std::ranges::any_of(bindingFlags, [](VkDescriptorBindingFlags f) {
            return (f & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT) != 0u;
        });

    VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    flagsInfo.bindingCount = static_cast<std::uint32_t>(bindingFlags.size());
    flagsInfo.pBindingFlags = bindingFlags.data();

    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.pNext = &flagsInfo;
    if (anyUpdateAfterBind) {
        layoutInfo.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    }
    layoutInfo.bindingCount = static_cast<std::uint32_t>(bindings.size());
    layoutInfo.pBindings = bindings.data();

    const auto& tbl = vulkan.table();
    VkResult res = tbl.vkCreateDescriptorSetLayout(
        vulkan.vkDevice(), &layoutInfo, nullptr, &backend->m_setLayout);
    if (res != VK_SUCCESS) {
        return std::unexpected(setError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateDescriptorSetLayout(globalBindless) failed: " + vkResultName(res),
            vkOrigin(res)));
    }

    const std::array<VkDescriptorPoolSize, 5> poolSizes{{
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, limits.sampledImageCapacity},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, limits.storageImageCapacity},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, limits.storageBufferCapacity},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, limits.uniformBufferCapacity},
        {VK_DESCRIPTOR_TYPE_SAMPLER, limits.samplerCapacity},
    }};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    if (anyUpdateAfterBind) {
        poolInfo.flags |= VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    }
    poolInfo.maxSets = 1u;
    poolInfo.poolSizeCount = static_cast<std::uint32_t>(poolSizes.size());
    poolInfo.pPoolSizes = poolSizes.data();

    res = tbl.vkCreateDescriptorPool(vulkan.vkDevice(), &poolInfo, nullptr, &backend->m_pool);
    if (res != VK_SUCCESS) {
        backend->shutdown(false);
        return std::unexpected(setError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateDescriptorPool(globalBindless) failed: " + vkResultName(res),
            vkOrigin(res)));
    }

    VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocInfo.descriptorPool = backend->m_pool;
    allocInfo.descriptorSetCount = 1u;
    allocInfo.pSetLayouts = &backend->m_setLayout;
    res = tbl.vkAllocateDescriptorSets(vulkan.vkDevice(), &allocInfo, &backend->m_set);
    if (res != VK_SUCCESS) {
        backend->shutdown(false);
        return std::unexpected(setError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkAllocateDescriptorSets(globalBindless) failed: " + vkResultName(res),
            vkOrigin(res)));
    }

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_ALL;
    pushRange.offset = 0u;
    pushRange.size = limits.maxPushDataBytes;

    VkPipelineLayoutCreateInfo pipeLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeLayoutInfo.setLayoutCount = 1u;
    pipeLayoutInfo.pSetLayouts = &backend->m_setLayout;
    pipeLayoutInfo.pushConstantRangeCount = 1u;
    pipeLayoutInfo.pPushConstantRanges = &pushRange;

    res = tbl.vkCreatePipelineLayout(
        vulkan.vkDevice(), &pipeLayoutInfo, nullptr, &backend->m_pipelineLayout);
    if (res != VK_SUCCESS) {
        backend->shutdown(false);
        return std::unexpected(setError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreatePipelineLayout(globalBindless) failed: " + vkResultName(res),
            vkOrigin(res)));
    }

    vulkan.setObjectName(
        VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
        reinterpret_cast<std::uint64_t>(backend->m_setLayout),
        "rhi.bindless.set0.layout");
    vulkan.setObjectName(
        VK_OBJECT_TYPE_PIPELINE_LAYOUT,
        reinterpret_cast<std::uint64_t>(backend->m_pipelineLayout),
        "rhi.bindless.pipelineLayout");

    core::HashBuilder hb;
    hb.append(static_cast<std::uint8_t>(BindingBackend::DescriptorSet13));
    hb.append(limits.sampledImageCapacity);
    hb.append(limits.storageImageCapacity);
    hb.append(limits.storageBufferCapacity);
    hb.append(limits.uniformBufferCapacity);
    hb.append(limits.samplerCapacity);
    hb.append(limits.maxPushDataBytes);
    backend->m_layoutHash = hb.finish();

    return backend;
}

SetBindingBackend::~SetBindingBackend() {
    shutdown(false);
}

std::expected<void, core::Error> SetBindingBackend::populateDefaults(
    const ResolvedImageView& defaultSampled,
    const ResolvedImageView& defaultStorage,
    const ResolvedBuffer& defaultBuffer,
    const ResolvedSampler& defaultSampler) {
    std::vector<VkDescriptorImageInfo> sampledInfos(
        m_limits.sampledImageCapacity,
        VkDescriptorImageInfo{
            VK_NULL_HANDLE, defaultSampled.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
    std::vector<VkDescriptorImageInfo> storageInfos(
        m_limits.storageImageCapacity,
        VkDescriptorImageInfo{VK_NULL_HANDLE, defaultStorage.view, VK_IMAGE_LAYOUT_GENERAL});
    std::vector<VkDescriptorBufferInfo> ssboInfos(
        m_limits.storageBufferCapacity,
        VkDescriptorBufferInfo{defaultBuffer.buffer, 0u, defaultBuffer.info.size});
    std::vector<VkDescriptorBufferInfo> uboInfos(
        m_limits.uniformBufferCapacity,
        VkDescriptorBufferInfo{defaultBuffer.buffer, 0u, defaultBuffer.info.size});
    std::vector<VkDescriptorImageInfo> samplerInfos(
        m_limits.samplerCapacity,
        VkDescriptorImageInfo{defaultSampler.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});

    std::array<VkWriteDescriptorSet, 5> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[0].dstSet = m_set;
    writes[0].dstBinding = kBindlessSampledImageBinding;
    writes[0].descriptorCount = m_limits.sampledImageCapacity;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[0].pImageInfo = sampledInfos.data();

    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[1].dstSet = m_set;
    writes[1].dstBinding = kBindlessStorageImageBinding;
    writes[1].descriptorCount = m_limits.storageImageCapacity;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo = storageInfos.data();

    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[2].dstSet = m_set;
    writes[2].dstBinding = kBindlessStorageBufferBinding;
    writes[2].descriptorCount = m_limits.storageBufferCapacity;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[2].pBufferInfo = ssboInfos.data();

    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[3].dstSet = m_set;
    writes[3].dstBinding = kBindlessUniformBufferBinding;
    writes[3].descriptorCount = m_limits.uniformBufferCapacity;
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[3].pBufferInfo = uboInfos.data();

    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[4].dstSet = m_set;
    writes[4].dstBinding = kBindlessSamplerBinding;
    writes[4].descriptorCount = m_limits.samplerCapacity;
    writes[4].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    writes[4].pImageInfo = samplerInfos.data();

    m_vulkan->table().vkUpdateDescriptorSets(
        m_vulkan->vkDevice(),
        static_cast<std::uint32_t>(writes.size()),
        writes.data(),
        0u,
        nullptr);
    return {};
}

std::expected<void, core::Error>
SetBindingBackend::writeSampledImage(std::uint32_t slot, const ResolvedImageView& view) {
    if (m_shutdown || slot >= m_limits.sampledImageCapacity || view.view == VK_NULL_HANDLE) {
        return std::unexpected(setError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid SampledImage slot or view"));
    }
    VkDescriptorImageInfo info{VK_NULL_HANDLE, view.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = m_set;
    write.dstBinding = kBindlessSampledImageBinding;
    write.dstArrayElement = slot;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    write.pImageInfo = &info;
    m_vulkan->table().vkUpdateDescriptorSets(m_vulkan->vkDevice(), 1u, &write, 0u, nullptr);
    return {};
}

std::expected<void, core::Error>
SetBindingBackend::writeStorageImage(std::uint32_t slot, const ResolvedImageView& view) {
    if (m_shutdown || slot >= m_limits.storageImageCapacity || view.view == VK_NULL_HANDLE) {
        return std::unexpected(setError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid StorageImage slot or view"));
    }
    VkDescriptorImageInfo info{VK_NULL_HANDLE, view.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = m_set;
    write.dstBinding = kBindlessStorageImageBinding;
    write.dstArrayElement = slot;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = &info;
    m_vulkan->table().vkUpdateDescriptorSets(m_vulkan->vkDevice(), 1u, &write, 0u, nullptr);
    return {};
}

std::expected<void, core::Error> SetBindingBackend::writeStorageBuffer(
    std::uint32_t slot, const ResolvedBuffer& buffer, std::uint64_t offset, std::uint64_t size) {
    if (m_shutdown || slot >= m_limits.storageBufferCapacity || buffer.buffer == VK_NULL_HANDLE ||
        size == 0u || offset > buffer.info.size || size > buffer.info.size - offset) {
        return std::unexpected(setError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid StorageBuffer slot or buffer range"));
    }
    VkDescriptorBufferInfo info{buffer.buffer, offset, size};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = m_set;
    write.dstBinding = kBindlessStorageBufferBinding;
    write.dstArrayElement = slot;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &info;
    m_vulkan->table().vkUpdateDescriptorSets(m_vulkan->vkDevice(), 1u, &write, 0u, nullptr);
    return {};
}

std::expected<void, core::Error> SetBindingBackend::writeUniformBuffer(
    std::uint32_t slot, const ResolvedBuffer& buffer, std::uint64_t offset, std::uint64_t size) {
    if (m_shutdown || slot >= m_limits.uniformBufferCapacity || buffer.buffer == VK_NULL_HANDLE ||
        size == 0u || offset > buffer.info.size || size > buffer.info.size - offset) {
        return std::unexpected(setError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid UniformBuffer slot or buffer range"));
    }
    VkDescriptorBufferInfo info{buffer.buffer, offset, size};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = m_set;
    write.dstBinding = kBindlessUniformBufferBinding;
    write.dstArrayElement = slot;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    write.pBufferInfo = &info;
    m_vulkan->table().vkUpdateDescriptorSets(m_vulkan->vkDevice(), 1u, &write, 0u, nullptr);
    return {};
}

std::expected<void, core::Error>
SetBindingBackend::writeSampler(std::uint32_t slot, const ResolvedSampler& sampler) {
    if (m_shutdown || slot >= m_limits.samplerCapacity || sampler.sampler == VK_NULL_HANDLE) {
        return std::unexpected(setError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid Sampler slot or sampler"));
    }
    VkDescriptorImageInfo info{sampler.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = m_set;
    write.dstBinding = kBindlessSamplerBinding;
    write.dstArrayElement = slot;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    write.pImageInfo = &info;
    m_vulkan->table().vkUpdateDescriptorSets(m_vulkan->vkDevice(), 1u, &write, 0u, nullptr);
    return {};
}

void SetBindingBackend::bindGlobalResources(
    VkCommandBuffer cmd, VkPipelineBindPoint bindPoint) const noexcept {
    if (m_shutdown || m_set == VK_NULL_HANDLE || m_pipelineLayout == VK_NULL_HANDLE) {
        return;
    }
    m_vulkan->table().vkCmdBindDescriptorSets(
        cmd, bindPoint, m_pipelineLayout, kBindlessSetIndex, 1u, &m_set, 0u, nullptr);
}

void SetBindingBackend::pushConstants(
    VkCommandBuffer cmd, std::span<const std::byte> data, std::uint32_t offset) const noexcept {
    if (m_shutdown || m_pipelineLayout == VK_NULL_HANDLE || data.empty()) {
        return;
    }
    m_vulkan->table().vkCmdPushConstants(
        cmd,
        m_pipelineLayout,
        VK_SHADER_STAGE_ALL,
        offset,
        static_cast<std::uint32_t>(data.size()),
        data.data());
}

void SetBindingBackend::shutdown(bool deviceLost) noexcept {
    if (m_shutdown) {
        return;
    }
    m_shutdown = true;
    if (!deviceLost && m_vulkan != nullptr && m_vulkan->vkDevice() != VK_NULL_HANDLE) {
        const auto& tbl = m_vulkan->table();
        if (m_pipelineLayout != VK_NULL_HANDLE) {
            tbl.vkDestroyPipelineLayout(m_vulkan->vkDevice(), m_pipelineLayout, nullptr);
        }
        if (m_pool != VK_NULL_HANDLE) {
            tbl.vkDestroyDescriptorPool(m_vulkan->vkDevice(), m_pool, nullptr);
        }
        if (m_setLayout != VK_NULL_HANDLE) {
            tbl.vkDestroyDescriptorSetLayout(m_vulkan->vkDevice(), m_setLayout, nullptr);
        }
    }
    m_pipelineLayout = VK_NULL_HANDLE;
    m_pool = VK_NULL_HANDLE;
    m_set = VK_NULL_HANDLE;
    m_setLayout = VK_NULL_HANDLE;
}

} // namespace ar::rhi::detail
