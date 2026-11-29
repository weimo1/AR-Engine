#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include <volk.h>

#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"
#include "rhi/Queue.h"
#include "rhi/Sampler.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi {

struct ResolvedSampler {
    VkSampler sampler = VK_NULL_HANDLE;
    VkSamplerCreateInfo createInfo{};
    SamplerDesc desc{};
    RetireRecordId retireId = kInvalidRetireRecordId;
};

struct SamplerLibrary::Impl {
    struct Entry {
        VkSampler sampler = VK_NULL_HANDLE;
        VkSamplerCreateInfo createInfo{};
        SamplerDesc normalizedDesc{};
        RetireRecordId retireId = kInvalidRetireRecordId;
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    RetireQueue* retireQueue = nullptr;
    core::SlotPool<Entry, SamplerTag> pool;
    std::unordered_map<std::uint64_t, std::vector<SamplerHandle>> hashBuckets;
    std::array<SamplerHandle, static_cast<std::size_t>(SamplerPreset::Count)> presets{};

    [[nodiscard]] static std::expected<std::unique_ptr<SamplerLibrary>, core::Error>
    create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue);

    [[nodiscard]] std::optional<ResolvedSampler> resolve(SamplerHandle handle) const noexcept;
};

} // namespace ar::rhi
