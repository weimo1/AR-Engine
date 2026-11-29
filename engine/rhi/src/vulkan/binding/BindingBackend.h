#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>

#include <volk.h>

#include "core/Error.h"
#include "rhi/Binding.h"
#include "rhi/Capabilities.h"
#include "vulkan/resources/BufferStore.h"
#include "vulkan/resources/ImageStore.h"
#include "vulkan/resources/SamplerLibrary.h"

namespace ar::rhi::detail {

struct GenericHeapPlan {
    std::uint64_t imageStride = 0u;
    std::uint64_t bufferStride = 0u;
    std::uint64_t samplerStride = 0u;

    std::uint64_t sampledImageBaseOffset = 0u;
    std::uint64_t storageImageBaseOffset = 0u;
    std::uint64_t storageBufferBaseOffset = 0u;
    std::uint64_t uniformBufferBaseOffset = 0u;

    std::uint64_t resourceReservedOffset = 0u;
    std::uint64_t resourceReservedSize = 0u;
    std::uint64_t resourceHeapSize = 0u;

    std::uint64_t samplerReservedOffset = 0u;
    std::uint64_t samplerReservedSize = 0u;
    std::uint64_t samplerHeapSize = 0u;
};

[[nodiscard]] inline constexpr bool isPow2U64(std::uint64_t value) noexcept {
    return value != 0u && (value & (value - 1u)) == 0u;
}

[[nodiscard]] inline constexpr std::optional<std::uint64_t>
alignUpChecked(std::uint64_t value, std::uint64_t alignment) noexcept {
    if (!isPow2U64(alignment)) {
        return std::nullopt;
    }
    const std::uint64_t mask = alignment - 1u;
    if (value > (std::numeric_limits<std::uint64_t>::max)() - mask) {
        return std::nullopt;
    }
    return (value + mask) & ~mask;
}

[[nodiscard]] inline constexpr std::optional<std::uint64_t>
mulChecked(std::uint64_t lhs, std::uint64_t rhs) noexcept {
    if (lhs != 0u && rhs > (std::numeric_limits<std::uint64_t>::max)() / lhs) {
        return std::nullopt;
    }
    return lhs * rhs;
}

[[nodiscard]] inline constexpr std::optional<std::uint64_t>
addChecked(std::uint64_t lhs, std::uint64_t rhs) noexcept {
    if (lhs > (std::numeric_limits<std::uint64_t>::max)() - rhs) {
        return std::nullopt;
    }
    return lhs + rhs;
}

[[nodiscard]] inline std::expected<GenericHeapPlan, core::Error> planGenericDescriptorHeaps(
    const DescriptorHeapLimits& limits, const BindingPoolLimits& poolLimits) {
    const auto err = [](core::ErrorCategory cat, std::string msg) -> core::Error {
        return core::Error{cat, core::ErrorStage::Capability, std::move(msg), std::nullopt};
    };

    if (!isPow2U64(limits.samplerHeapAlignment) || !isPow2U64(limits.resourceHeapAlignment) ||
        !isPow2U64(limits.samplerDescriptorAlignment) ||
        !isPow2U64(limits.imageDescriptorAlignment) ||
        !isPow2U64(limits.bufferDescriptorAlignment) || limits.samplerDescriptorSize == 0u ||
        limits.imageDescriptorSize == 0u || limits.bufferDescriptorSize == 0u ||
        limits.maxPushDataSize == 0u ||
        limits.maxSamplerHeapSize <= limits.minSamplerHeapReservedRange ||
        limits.maxResourceHeapSize <= limits.minResourceHeapReservedRange) {
        return std::unexpected(
            err(core::ErrorCategory::QueryFailed, "invalid DescriptorHeapLimits"));
    }

    if (poolLimits.sampledImageCapacity < 2u || poolLimits.storageImageCapacity < 2u ||
        poolLimits.storageBufferCapacity < 2u || poolLimits.uniformBufferCapacity < 2u ||
        poolLimits.samplerCapacity < 2u) {
        return std::unexpected(
            err(core::ErrorCategory::InvalidArguments,
                "every BindlessKind requires capacity >= 2 (slot 0 default + >= 1 dynamic slot)"));
    }

    const auto imageStride =
        alignUpChecked(limits.imageDescriptorSize, limits.imageDescriptorAlignment);
    const auto bufferStride =
        alignUpChecked(limits.bufferDescriptorSize, limits.bufferDescriptorAlignment);
    const auto samplerStride =
        alignUpChecked(limits.samplerDescriptorSize, limits.samplerDescriptorAlignment);
    if (!imageStride || !bufferStride || !samplerStride) {
        return std::unexpected(
            err(core::ErrorCategory::QueryFailed, "descriptor stride alignment overflow"));
    }

    const auto sampledRegion = mulChecked(poolLimits.sampledImageCapacity, *imageStride);
    const auto storageImgRegion = mulChecked(poolLimits.storageImageCapacity, *imageStride);
    const auto ssboRegion = mulChecked(poolLimits.storageBufferCapacity, *bufferStride);
    const auto uboRegion = mulChecked(poolLimits.uniformBufferCapacity, *bufferStride);
    const auto samplerRegion = mulChecked(poolLimits.samplerCapacity, *samplerStride);
    if (!sampledRegion || !storageImgRegion || !ssboRegion || !uboRegion || !samplerRegion) {
        return std::unexpected(
            err(core::ErrorCategory::QueryFailed, "descriptor heap region size overflow"));
    }

    const std::uint64_t sampledBase = 0u;
    const auto storageImgBase = alignUpChecked(*sampledRegion, limits.imageDescriptorAlignment);
    if (!storageImgBase) {
        return std::unexpected(
            err(core::ErrorCategory::QueryFailed, "storageImage offset overflow"));
    }
    const auto storageImgEnd = addChecked(*storageImgBase, *storageImgRegion);
    if (!storageImgEnd) {
        return std::unexpected(err(core::ErrorCategory::QueryFailed, "storageImage end overflow"));
    }
    const auto ssboBase = alignUpChecked(*storageImgEnd, limits.bufferDescriptorAlignment);
    if (!ssboBase) {
        return std::unexpected(
            err(core::ErrorCategory::QueryFailed, "storageBuffer offset overflow"));
    }
    const auto ssboEnd = addChecked(*ssboBase, *ssboRegion);
    if (!ssboEnd) {
        return std::unexpected(err(core::ErrorCategory::QueryFailed, "storageBuffer end overflow"));
    }
    const auto uboBase = alignUpChecked(*ssboEnd, limits.bufferDescriptorAlignment);
    if (!uboBase) {
        return std::unexpected(
            err(core::ErrorCategory::QueryFailed, "uniformBuffer offset overflow"));
    }
    const auto resourceUsedEnd = addChecked(*uboBase, *uboRegion);
    if (!resourceUsedEnd) {
        return std::unexpected(err(core::ErrorCategory::QueryFailed, "resource heap end overflow"));
    }

    const std::uint64_t resReservedAlign =
        (std::
             max)({limits.resourceHeapAlignment, limits.imageDescriptorAlignment, limits.bufferDescriptorAlignment});
    const std::uint64_t sampReservedAlign =
        (std::max)(limits.samplerHeapAlignment, limits.samplerDescriptorAlignment);
    const auto resReservedOffset = alignUpChecked(*resourceUsedEnd, resReservedAlign);
    const auto sampReservedOffset = alignUpChecked(*samplerRegion, sampReservedAlign);
    if (!resReservedOffset || !sampReservedOffset) {
        return std::unexpected(err(core::ErrorCategory::QueryFailed, "reserved offset overflow"));
    }
    const auto resHeapSize = addChecked(*resReservedOffset, limits.minResourceHeapReservedRange);
    const auto sampHeapSize = addChecked(*sampReservedOffset, limits.minSamplerHeapReservedRange);
    if (!resHeapSize || !sampHeapSize) {
        return std::unexpected(err(core::ErrorCategory::QueryFailed, "heap total size overflow"));
    }
    if (*resHeapSize > limits.maxResourceHeapSize) {
        return std::unexpected(
            err(core::ErrorCategory::RequestedApiUnsupported,
                "planned Resource Heap size exceeds device maxResourceHeapSize"));
    }
    if (*sampHeapSize > limits.maxSamplerHeapSize) {
        return std::unexpected(
            err(core::ErrorCategory::RequestedApiUnsupported,
                "planned Sampler Heap size exceeds device maxSamplerHeapSize"));
    }

    constexpr std::uint64_t kMaxU32 = (std::numeric_limits<std::uint32_t>::max)();
    if (*imageStride > kMaxU32 || *bufferStride > kMaxU32 || *samplerStride > kMaxU32 ||
        *storageImgBase > kMaxU32 || *ssboBase > kMaxU32 || *uboBase > kMaxU32) {
        return std::unexpected(
            err(core::ErrorCategory::QueryFailed,
                "descriptor heap mapping offsets/strides exceed 32-bit Vulkan mapping fields"));
    }

    return GenericHeapPlan{
        *imageStride,
        *bufferStride,
        *samplerStride,
        sampledBase,
        *storageImgBase,
        *ssboBase,
        *uboBase,
        *resReservedOffset,
        limits.minResourceHeapReservedRange,
        *resHeapSize,
        *sampReservedOffset,
        limits.minSamplerHeapReservedRange,
        *sampHeapSize};
}

// Internal polymorphic backend bridging Vulkan 1.3 Descriptor Set and Vulkan 1.4 Descriptor Heap
// behind one uniform BindingSystem & CommandContext & PipelineCache contract.
class IBindingBackend {
public:
    virtual ~IBindingBackend() = default;

    [[nodiscard]] virtual BindingBackend kind() const noexcept = 0;
    [[nodiscard]] virtual const BindingPoolLimits& effectiveLimits() const noexcept = 0;

    [[nodiscard]] virtual std::expected<void, core::Error> populateDefaults(
        const ResolvedImageView& defaultSampled,
        const ResolvedImageView& defaultStorage,
        const ResolvedBuffer& defaultBuffer,
        const ResolvedSampler& defaultSampler) = 0;

    [[nodiscard]] virtual std::expected<void, core::Error>
    writeSampledImage(std::uint32_t slot, const ResolvedImageView& view) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    writeStorageImage(std::uint32_t slot, const ResolvedImageView& view) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error> writeStorageBuffer(
        std::uint32_t slot,
        const ResolvedBuffer& buffer,
        std::uint64_t offset,
        std::uint64_t size) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error> writeUniformBuffer(
        std::uint32_t slot,
        const ResolvedBuffer& buffer,
        std::uint64_t offset,
        std::uint64_t size) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    writeSampler(std::uint32_t slot, const ResolvedSampler& sampler) = 0;

    virtual void
    bindGlobalResources(VkCommandBuffer cmd, VkPipelineBindPoint bindPoint) const noexcept = 0;
    virtual void pushConstants(
        VkCommandBuffer cmd,
        std::span<const std::byte> data,
        std::uint32_t offset) const noexcept = 0;

    [[nodiscard]] virtual VkPipelineLayout pipelineLayout() const noexcept = 0;
    [[nodiscard]] virtual std::span<const VkDescriptorSetAndBindingMappingEXT>
    heapMappings() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t backendLayoutHash() const noexcept = 0;

    virtual void shutdown(bool deviceLost) noexcept = 0;
};

} // namespace ar::rhi::detail
