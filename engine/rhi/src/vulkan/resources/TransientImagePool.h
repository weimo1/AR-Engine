#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <volk.h>

#include "core/ThreadAffinity.h"
#include "rhi/ImagePool.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi {

struct TransientImagePool::Impl {
    struct Key {
        ImageType type = ImageType::Image2D;
        Format format = Format::Undefined;
        std::uint32_t width = 0u;
        std::uint32_t height = 0u;
        std::uint32_t depth = 1u;
        std::uint32_t mipLevels = 1u;
        std::uint32_t arrayLayers = 1u;
        SampleCount samples = SampleCount::Count1;
        ImageUsage usage = ImageUsage::None;
        constexpr bool operator==(const Key&) const noexcept = default;
    };

    struct Entry {
        ImageHandle handle{};
        Key key{};
        VkMemoryRequirements memoryRequirements{};
        std::uint64_t lastUsedFrame = 0u;
        SyncPointSet inUseUntil{};
        bool checkedOut = false;
        bool usedInCurrentFrame = false;
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    ImageStore* images = nullptr;
    std::uint32_t ttlFrames = kTransientTtlFrames;
    std::uint64_t currentFrame = 0u;
    std::array<std::uint64_t, kMaxPhysicalQueues> lastCompletedValues{};
    std::unordered_map<std::uint64_t, std::vector<Entry>> buckets;
    std::size_t pooledCount = 0u;
    std::size_t activeCheckouts = 0u;
    std::uint64_t hits = 0u;
    std::uint64_t misses = 0u;
    std::uint64_t evictions = 0u;

    [[nodiscard]] static std::unique_ptr<TransientImagePool>
    create(const detail::VulkanDevice& vulkan, ImageStore& images);
    void releaseAll();
};

} // namespace ar::rhi
