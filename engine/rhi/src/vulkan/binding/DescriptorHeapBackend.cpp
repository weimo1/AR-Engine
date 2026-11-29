#include "vulkan/binding/DescriptorHeapBackend.h"

#include <algorithm>
#include <vector>

#include <vk_mem_alloc.h>

#include "core/Hash.h"
#include "vulkan/VulkanResult.h"

namespace ar::rhi::detail {

namespace {

core::Error heapError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult res) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)};
}

} // namespace

std::expected<void, core::Error> DescriptorHeapBackend::allocateHeap(
    VkDeviceSize size,
    VkDeviceSize alignment,
    const char* label,
    VkBuffer& outBuffer,
    VmaAllocation_T*& outAllocation,
    std::byte*& outMapped,
    VkDeviceAddress& outAddress) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags =
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VmaAllocationInfo allocInfo{};
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    const VkResult res = vmaCreateBufferWithAlignment(
        m_vulkan->allocator(), &bci, &aci, alignment, &buffer, &alloc, &allocInfo);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            std::string(label) + " failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    if (allocInfo.pMappedData == nullptr) {
        vmaDestroyBuffer(m_vulkan->allocator(), buffer, alloc);
        return std::unexpected(heapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            std::string(label) + " allocation is not host mapped"));
    }

    VkBufferDeviceAddressInfo addrInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    addrInfo.buffer = buffer;
    const VkDeviceAddress addr =
        m_vulkan->table().vkGetBufferDeviceAddress(m_vulkan->vkDevice(), &addrInfo);
    if (addr == 0u || (addr % alignment) != 0u) {
        vmaDestroyBuffer(m_vulkan->allocator(), buffer, alloc);
        return std::unexpected(heapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            std::string(label) + " device address violates heap alignment"));
    }

    m_vulkan->setObjectName(VK_OBJECT_TYPE_BUFFER, reinterpret_cast<std::uint64_t>(buffer), label);

    outBuffer = buffer;
    outAllocation = alloc;
    outMapped = static_cast<std::byte*>(allocInfo.pMappedData);
    outAddress = addr;
    return {};
}

std::expected<std::unique_ptr<DescriptorHeapBackend>, core::Error> DescriptorHeapBackend::create(
    const VulkanDevice& vulkan, const BindingPoolLimits& requestedLimits) {
    const DeviceCaps& caps = vulkan.caps();
    if (!caps.descriptorHeap.has_value()) {
        return std::unexpected(heapError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "DescriptorHeapBackend requires DeviceCaps::descriptorHeap"));
    }
    const DescriptorHeapLimits& heapLimits = *caps.descriptorHeap;
    const auto& dispatch = vulkan.heapDispatch();
    if (dispatch.writeResourceDescriptors == nullptr ||
        dispatch.writeSamplerDescriptors == nullptr || dispatch.cmdBindResourceHeap == nullptr ||
        dispatch.cmdBindSamplerHeap == nullptr || dispatch.cmdPushData == nullptr ||
        vulkan.table().vkGetBufferDeviceAddress == nullptr) {
        return std::unexpected(heapError(
            core::ErrorCategory::LoaderSymbolMissing,
            core::ErrorStage::Capability,
            "required VK_EXT_descriptor_heap or vkGetBufferDeviceAddress entry points missing"));
    }

    BindingPoolLimits limits = requestedLimits;
    limits.maxPushDataBytes = static_cast<std::uint32_t>(
        (std::min)(static_cast<std::uint64_t>(requestedLimits.maxPushDataBytes),
                   heapLimits.maxPushDataSize));
    if (limits.maxPushDataBytes == 0u) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "maxPushDataBytes must be positive"));
    }

    auto planned = planGenericDescriptorHeaps(heapLimits, limits);
    if (!planned) {
        return std::unexpected(std::move(planned.error()));
    }

    // Validate actual per-descriptor-type byte sizes against planned strides.
    const auto getDescSize = vulkan.instanceDispatch().getPhysicalDeviceDescriptorSizeEXT;
    if (getDescSize != nullptr) {
        const VkPhysicalDevice phys = vulkan.physicalDevice();
        const VkDeviceSize sampledSz = getDescSize(phys, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        const VkDeviceSize storageImgSz = getDescSize(phys, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        const VkDeviceSize ssboSz = getDescSize(phys, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        const VkDeviceSize uboSz = getDescSize(phys, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        const VkDeviceSize samplerSz = getDescSize(phys, VK_DESCRIPTOR_TYPE_SAMPLER);
        if (sampledSz == 0u || sampledSz > planned->imageStride || storageImgSz == 0u ||
            storageImgSz > planned->imageStride || ssboSz == 0u || ssboSz > planned->bufferStride ||
            uboSz == 0u || uboSz > planned->bufferStride || samplerSz == 0u ||
            samplerSz > planned->samplerStride) {
            return std::unexpected(heapError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                "physical device descriptor size exceeds planned Descriptor Heap stride"));
        }
    }

    auto backend =
        std::unique_ptr<DescriptorHeapBackend>(new DescriptorHeapBackend(vulkan, limits, *planned));

    if (auto allocRes = backend->allocateHeap(
            backend->m_plan.resourceHeapSize,
            heapLimits.resourceHeapAlignment,
            "rhi.bindless.resourceHeap",
            backend->m_resourceBuffer,
            backend->m_resourceAllocation,
            backend->m_resourceMapped,
            backend->m_resourceAddress);
        !allocRes) {
        backend->shutdown(false);
        return std::unexpected(std::move(allocRes.error()));
    }

    if (auto allocSamp = backend->allocateHeap(
            backend->m_plan.samplerHeapSize,
            heapLimits.samplerHeapAlignment,
            "rhi.bindless.samplerHeap",
            backend->m_samplerBuffer,
            backend->m_samplerAllocation,
            backend->m_samplerMapped,
            backend->m_samplerAddress);
        !allocSamp) {
        backend->shutdown(false);
        return std::unexpected(std::move(allocSamp.error()));
    }

    const auto makeConstantMapping =
        [](std::uint32_t binding,
           VkSpirvResourceTypeFlagsEXT mask,
           std::uint64_t heapOffset,
           std::uint64_t stride) -> VkDescriptorSetAndBindingMappingEXT {
        VkDescriptorSetAndBindingMappingEXT m{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT};
        m.descriptorSet = kBindlessSetIndex;
        m.firstBinding = binding;
        m.bindingCount = 1u;
        m.resourceMask = mask;
        m.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
        m.sourceData.constantOffset.heapOffset = static_cast<std::uint32_t>(heapOffset);
        m.sourceData.constantOffset.heapArrayStride = static_cast<std::uint32_t>(stride);
        m.sourceData.constantOffset.pEmbeddedSampler = nullptr;
        m.sourceData.constantOffset.samplerHeapOffset = 0u;
        m.sourceData.constantOffset.samplerHeapArrayStride = 0u;
        return m;
    };

    backend->m_mappings = {{
        makeConstantMapping(
            kBindlessSampledImageBinding,
            VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT,
            backend->m_plan.sampledImageBaseOffset,
            backend->m_plan.imageStride),
        makeConstantMapping(
            kBindlessStorageImageBinding,
            VK_SPIRV_RESOURCE_TYPE_READ_ONLY_IMAGE_BIT_EXT |
                VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT,
            backend->m_plan.storageImageBaseOffset,
            backend->m_plan.imageStride),
        makeConstantMapping(
            kBindlessStorageBufferBinding,
            VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT |
                VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT,
            backend->m_plan.storageBufferBaseOffset,
            backend->m_plan.bufferStride),
        makeConstantMapping(
            kBindlessUniformBufferBinding,
            VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT,
            backend->m_plan.uniformBufferBaseOffset,
            backend->m_plan.bufferStride),
        makeConstantMapping(
            kBindlessSamplerBinding,
            VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT,
            0u,
            backend->m_plan.samplerStride),
    }};

    core::HashBuilder hb;
    hb.append(static_cast<std::uint8_t>(BindingBackend::DescriptorHeap14));
    hb.append(backend->m_plan.imageStride);
    hb.append(backend->m_plan.bufferStride);
    hb.append(backend->m_plan.samplerStride);
    hb.append(backend->m_plan.sampledImageBaseOffset);
    hb.append(backend->m_plan.storageImageBaseOffset);
    hb.append(backend->m_plan.storageBufferBaseOffset);
    hb.append(backend->m_plan.uniformBufferBaseOffset);
    hb.append(limits.maxPushDataBytes);
    backend->m_layoutHash = hb.finish();

    return backend;
}

DescriptorHeapBackend::~DescriptorHeapBackend() {
    shutdown(false);
}

std::expected<void, core::Error> DescriptorHeapBackend::populateDefaults(
    const ResolvedImageView& defaultSampled,
    const ResolvedImageView& defaultStorage,
    const ResolvedBuffer& defaultBuffer,
    const ResolvedSampler& defaultSampler) {
    if (defaultBuffer.info.deviceAddress == 0u) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "default bindless buffer has zero device address"));
    }

    const auto& dispatch = m_vulkan->heapDispatch();
    const VkDevice dev = m_vulkan->vkDevice();

    // Batch-write all Resource Heap default slots in one vkWriteResourceDescriptorsEXT call.
    const std::size_t totalRes = static_cast<std::size_t>(m_limits.sampledImageCapacity) +
                                 m_limits.storageImageCapacity + m_limits.storageBufferCapacity +
                                 m_limits.uniformBufferCapacity;

    VkImageDescriptorInfoEXT sampledImgDesc{VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT};
    sampledImgDesc.pView = &defaultSampled.createInfo;
    sampledImgDesc.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkImageDescriptorInfoEXT storageImgDesc{VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT};
    storageImgDesc.pView = &defaultStorage.createInfo;
    storageImgDesc.layout = VK_IMAGE_LAYOUT_GENERAL;

    const VkDeviceAddressRangeEXT defaultBufRange{
        defaultBuffer.info.deviceAddress, defaultBuffer.info.size};

    std::vector<VkResourceDescriptorInfoEXT> resInfos;
    std::vector<VkHostAddressRangeEXT> resDsts;
    resInfos.reserve(totalRes);
    resDsts.reserve(totalRes);

    for (std::uint32_t i = 0u; i < m_limits.sampledImageCapacity; ++i) {
        VkResourceDescriptorInfoEXT ri{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
        ri.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        ri.data.pImage = &sampledImgDesc;
        resInfos.push_back(ri);
        resDsts.push_back(
            VkHostAddressRangeEXT{
                m_resourceMapped + m_plan.sampledImageBaseOffset +
                    static_cast<VkDeviceSize>(i) * m_plan.imageStride,
                static_cast<std::size_t>(m_plan.imageStride)});
    }
    for (std::uint32_t i = 0u; i < m_limits.storageImageCapacity; ++i) {
        VkResourceDescriptorInfoEXT ri{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
        ri.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        ri.data.pImage = &storageImgDesc;
        resInfos.push_back(ri);
        resDsts.push_back(
            VkHostAddressRangeEXT{
                m_resourceMapped + m_plan.storageImageBaseOffset +
                    static_cast<VkDeviceSize>(i) * m_plan.imageStride,
                static_cast<std::size_t>(m_plan.imageStride)});
    }
    for (std::uint32_t i = 0u; i < m_limits.storageBufferCapacity; ++i) {
        VkResourceDescriptorInfoEXT ri{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
        ri.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ri.data.pAddressRange = &defaultBufRange;
        resInfos.push_back(ri);
        resDsts.push_back(
            VkHostAddressRangeEXT{
                m_resourceMapped + m_plan.storageBufferBaseOffset +
                    static_cast<VkDeviceSize>(i) * m_plan.bufferStride,
                static_cast<std::size_t>(m_plan.bufferStride)});
    }
    for (std::uint32_t i = 0u; i < m_limits.uniformBufferCapacity; ++i) {
        VkResourceDescriptorInfoEXT ri{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
        ri.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        ri.data.pAddressRange = &defaultBufRange;
        resInfos.push_back(ri);
        resDsts.push_back(
            VkHostAddressRangeEXT{
                m_resourceMapped + m_plan.uniformBufferBaseOffset +
                    static_cast<VkDeviceSize>(i) * m_plan.bufferStride,
                static_cast<std::size_t>(m_plan.bufferStride)});
    }

    VkResult res = dispatch.writeResourceDescriptors(
        dev, static_cast<std::uint32_t>(resInfos.size()), resInfos.data(), resDsts.data());
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkWriteResourceDescriptorsEXT(populateDefaults) failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    res = vmaFlushAllocation(m_vulkan->allocator(), m_resourceAllocation, 0u, VK_WHOLE_SIZE);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vmaFlushAllocation(resourceHeap defaults) failed: " + vkResultName(res),
            vkOrigin(res)));
    }

    std::vector<VkSamplerCreateInfo> sampInfos(m_limits.samplerCapacity, defaultSampler.createInfo);
    std::vector<VkHostAddressRangeEXT> sampDsts;
    sampDsts.reserve(m_limits.samplerCapacity);
    for (std::uint32_t i = 0u; i < m_limits.samplerCapacity; ++i) {
        sampDsts.push_back(
            VkHostAddressRangeEXT{
                m_samplerMapped + static_cast<VkDeviceSize>(i) * m_plan.samplerStride,
                static_cast<std::size_t>(m_plan.samplerStride)});
    }
    res = dispatch.writeSamplerDescriptors(
        dev, m_limits.samplerCapacity, sampInfos.data(), sampDsts.data());
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkWriteSamplerDescriptorsEXT(populateDefaults) failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    res = vmaFlushAllocation(m_vulkan->allocator(), m_samplerAllocation, 0u, VK_WHOLE_SIZE);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vmaFlushAllocation(samplerHeap defaults) failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    return {};
}

std::expected<void, core::Error> DescriptorHeapBackend::writeImageDescriptor(
    VkDeviceSize heapByteOffset,
    const VkImageViewCreateInfo& viewInfo,
    VkDescriptorType descType,
    VkImageLayout layout) {
    if (m_shutdown || m_resourceMapped == nullptr ||
        viewInfo.sType != VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO ||
        viewInfo.image == VK_NULL_HANDLE || viewInfo.format == VK_FORMAT_UNDEFINED) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid Descriptor Heap image descriptor write"));
    }

    VkImageDescriptorInfoEXT imgDesc{VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT};
    imgDesc.pView = &viewInfo;
    imgDesc.layout = layout;

    VkResourceDescriptorInfoEXT ri{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
    ri.type = descType;
    ri.data.pImage = &imgDesc;

    const VkHostAddressRangeEXT dst{
        m_resourceMapped + heapByteOffset, static_cast<std::size_t>(m_plan.imageStride)};
    VkResult res =
        m_vulkan->heapDispatch().writeResourceDescriptors(m_vulkan->vkDevice(), 1u, &ri, &dst);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkWriteResourceDescriptorsEXT(image) failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    res = vmaFlushAllocation(
        m_vulkan->allocator(), m_resourceAllocation, heapByteOffset, m_plan.imageStride);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vmaFlushAllocation(resourceHeap image) failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    return {};
}

std::expected<void, core::Error> DescriptorHeapBackend::writeBufferDescriptor(
    VkDeviceSize heapByteOffset,
    VkDeviceAddress address,
    VkDeviceSize size,
    VkDescriptorType descType) {
    if (m_shutdown || m_resourceMapped == nullptr || address == 0u || size == 0u) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid Descriptor Heap buffer descriptor write (address or size is 0)"));
    }

    const VkDeviceAddressRangeEXT range{address, size};
    VkResourceDescriptorInfoEXT ri{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
    ri.type = descType;
    ri.data.pAddressRange = &range;

    const VkHostAddressRangeEXT dst{
        m_resourceMapped + heapByteOffset, static_cast<std::size_t>(m_plan.bufferStride)};
    VkResult res =
        m_vulkan->heapDispatch().writeResourceDescriptors(m_vulkan->vkDevice(), 1u, &ri, &dst);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkWriteResourceDescriptorsEXT(buffer) failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    res = vmaFlushAllocation(
        m_vulkan->allocator(), m_resourceAllocation, heapByteOffset, m_plan.bufferStride);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vmaFlushAllocation(resourceHeap buffer) failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    return {};
}

std::expected<void, core::Error>
DescriptorHeapBackend::writeSampledImage(std::uint32_t slot, const ResolvedImageView& view) {
    if (slot >= m_limits.sampledImageCapacity) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SampledImage slot out of range"));
    }
    const VkDeviceSize offset =
        m_plan.sampledImageBaseOffset + static_cast<VkDeviceSize>(slot) * m_plan.imageStride;
    return writeImageDescriptor(
        offset,
        view.createInfo,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

std::expected<void, core::Error>
DescriptorHeapBackend::writeStorageImage(std::uint32_t slot, const ResolvedImageView& view) {
    if (slot >= m_limits.storageImageCapacity) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "StorageImage slot out of range"));
    }
    const VkDeviceSize offset =
        m_plan.storageImageBaseOffset + static_cast<VkDeviceSize>(slot) * m_plan.imageStride;
    return writeImageDescriptor(
        offset, view.createInfo, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
}

std::expected<void, core::Error> DescriptorHeapBackend::writeStorageBuffer(
    std::uint32_t slot, const ResolvedBuffer& buffer, std::uint64_t offset, std::uint64_t size) {
    if (slot >= m_limits.storageBufferCapacity || buffer.info.deviceAddress == 0u || size == 0u ||
        offset > buffer.info.size || size > buffer.info.size - offset) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid StorageBuffer slot, range, or missing device address"));
    }
    const VkDeviceSize heapOffset =
        m_plan.storageBufferBaseOffset + static_cast<VkDeviceSize>(slot) * m_plan.bufferStride;
    return writeBufferDescriptor(
        heapOffset, buffer.info.deviceAddress + offset, size, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
}

std::expected<void, core::Error> DescriptorHeapBackend::writeUniformBuffer(
    std::uint32_t slot, const ResolvedBuffer& buffer, std::uint64_t offset, std::uint64_t size) {
    if (slot >= m_limits.uniformBufferCapacity || buffer.info.deviceAddress == 0u || size == 0u ||
        offset > buffer.info.size || size > buffer.info.size - offset) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid UniformBuffer slot, range, or missing device address"));
    }
    const VkDeviceSize heapOffset =
        m_plan.uniformBufferBaseOffset + static_cast<VkDeviceSize>(slot) * m_plan.bufferStride;
    return writeBufferDescriptor(
        heapOffset, buffer.info.deviceAddress + offset, size, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
}

std::expected<void, core::Error>
DescriptorHeapBackend::writeSampler(std::uint32_t slot, const ResolvedSampler& sampler) {
    if (m_shutdown || m_samplerMapped == nullptr || slot >= m_limits.samplerCapacity) {
        return std::unexpected(heapError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid Sampler slot"));
    }
    const VkDeviceSize offset = static_cast<VkDeviceSize>(slot) * m_plan.samplerStride;
    const VkHostAddressRangeEXT dst{
        m_samplerMapped + offset, static_cast<std::size_t>(m_plan.samplerStride)};
    VkResult res = m_vulkan->heapDispatch().writeSamplerDescriptors(
        m_vulkan->vkDevice(), 1u, &sampler.createInfo, &dst);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkWriteSamplerDescriptorsEXT failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    res = vmaFlushAllocation(
        m_vulkan->allocator(), m_samplerAllocation, offset, m_plan.samplerStride);
    if (res != VK_SUCCESS) {
        return std::unexpected(heapError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vmaFlushAllocation(samplerHeap) failed: " + vkResultName(res),
            vkOrigin(res)));
    }
    return {};
}

void DescriptorHeapBackend::bindGlobalResources(
    VkCommandBuffer cmd, VkPipelineBindPoint /*bindPoint*/) const noexcept {
    if (m_shutdown || m_resourceAddress == 0u || m_samplerAddress == 0u) {
        return;
    }
    VkBindHeapInfoEXT resBind{VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT};
    resBind.heapRange = {m_resourceAddress, m_plan.resourceHeapSize};
    resBind.reservedRangeOffset = m_plan.resourceReservedOffset;
    resBind.reservedRangeSize = m_plan.resourceReservedSize;

    VkBindHeapInfoEXT sampBind{VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT};
    sampBind.heapRange = {m_samplerAddress, m_plan.samplerHeapSize};
    sampBind.reservedRangeOffset = m_plan.samplerReservedOffset;
    sampBind.reservedRangeSize = m_plan.samplerReservedSize;

    const auto& dispatch = m_vulkan->heapDispatch();
    dispatch.cmdBindResourceHeap(cmd, &resBind);
    dispatch.cmdBindSamplerHeap(cmd, &sampBind);
}

void DescriptorHeapBackend::pushConstants(
    VkCommandBuffer cmd, std::span<const std::byte> data, std::uint32_t offset) const noexcept {
    if (m_shutdown || data.empty()) {
        return;
    }
    VkPushDataInfoEXT pushInfo{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT};
    pushInfo.offset = offset;
    pushInfo.data = {data.data(), data.size()};
    m_vulkan->heapDispatch().cmdPushData(cmd, &pushInfo);
}

void DescriptorHeapBackend::shutdown(bool deviceLost) noexcept {
    if (m_shutdown) {
        return;
    }
    m_shutdown = true;
    if (!deviceLost && m_vulkan != nullptr && m_vulkan->allocator() != nullptr) {
        if (m_resourceBuffer != VK_NULL_HANDLE) {
            vmaDestroyBuffer(m_vulkan->allocator(), m_resourceBuffer, m_resourceAllocation);
        }
        if (m_samplerBuffer != VK_NULL_HANDLE) {
            vmaDestroyBuffer(m_vulkan->allocator(), m_samplerBuffer, m_samplerAllocation);
        }
    }
    m_resourceBuffer = VK_NULL_HANDLE;
    m_resourceAllocation = nullptr;
    m_resourceMapped = nullptr;
    m_resourceAddress = 0u;
    m_samplerBuffer = VK_NULL_HANDLE;
    m_samplerAllocation = nullptr;
    m_samplerMapped = nullptr;
    m_samplerAddress = 0u;
}

} // namespace ar::rhi::detail
