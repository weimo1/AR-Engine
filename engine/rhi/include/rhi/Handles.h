#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "core/Handle.h"

namespace ar::rhi {

struct BufferTag {
    static constexpr std::uint8_t kTagId = 1u;
};
struct ImageTag {
    static constexpr std::uint8_t kTagId = 2u;
};
struct ImageViewTag {
    static constexpr std::uint8_t kTagId = 3u;
};
struct SamplerTag {
    static constexpr std::uint8_t kTagId = 4u;
};
struct BindlessTag {
    static constexpr std::uint8_t kTagId = 5u;
};
struct ShaderTag {
    static constexpr std::uint8_t kTagId = 6u;
};
struct PipelineTag {
    static constexpr std::uint8_t kTagId = 7u;
};
struct ReadbackTag {
    static constexpr std::uint8_t kTagId = 8u;
};
struct SwapchainTag {
    static constexpr std::uint8_t kTagId = 9u;
};

using BufferHandle = core::Handle<BufferTag>;
using ImageHandle = core::Handle<ImageTag>;
using ImageViewHandle = core::Handle<ImageViewTag>;
using SamplerHandle = core::Handle<SamplerTag>;
using BindlessHandle = core::Handle<BindlessTag>;
using ShaderHandle = core::Handle<ShaderTag>;
using PipelineHandle = core::Handle<PipelineTag>;
using ReadbackHandle = core::Handle<ReadbackTag>;
using SwapchainHandle = core::Handle<SwapchainTag>;

static_assert(sizeof(BufferHandle) == 8u);
static_assert(sizeof(ImageHandle) == 8u);
static_assert(sizeof(ImageViewHandle) == 8u);
static_assert(sizeof(SamplerHandle) == 8u);
static_assert(sizeof(BindlessHandle) == 8u);
static_assert(sizeof(ShaderHandle) == 8u);
static_assert(sizeof(PipelineHandle) == 8u);
static_assert(sizeof(ReadbackHandle) == 8u);
static_assert(sizeof(SwapchainHandle) == 8u);

enum class QueueType : std::uint8_t {
    Graphics = 0u,
    AsyncCompute = 1u,
    AsyncTransfer = 2u,
};

using PhysicalQueueId = std::uint8_t;

inline constexpr std::size_t kMaxPhysicalQueues = 3u;
inline constexpr PhysicalQueueId kInvalidPhysicalQueueId = 0xFFu;

// Device-scoped timeline synchronization point on one physical submission queue.
struct SyncPoint {
    PhysicalQueueId queueId = kInvalidPhysicalQueueId;
    std::uint64_t value = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return queueId < kMaxPhysicalQueues && value != 0u;
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return valid();
    }

    constexpr bool operator==(const SyncPoint&) const noexcept = default;
};

// Fixed-capacity per-physical-queue maximum timeline values for zero-allocation cross-queue
// retirement tracking.
struct SyncPointSet {
    std::array<std::uint64_t, kMaxPhysicalQueues> values{};

    constexpr void record(SyncPoint point) noexcept {
        if (point.valid()) {
            values[point.queueId] = (std::max)(values[point.queueId], point.value);
        }
    }

    constexpr void merge(const SyncPointSet& other) noexcept {
        for (std::size_t i = 0u; i < kMaxPhysicalQueues; ++i) {
            values[i] = (std::max)(values[i], other.values[i]);
        }
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        for (const std::uint64_t v : values) {
            if (v != 0u) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] constexpr bool
    isSatisfiedBy(std::span<const std::uint64_t, kMaxPhysicalQueues> completed) const noexcept {
        for (std::size_t i = 0u; i < kMaxPhysicalQueues; ++i) {
            if (completed[i] < values[i]) {
                return false;
            }
        }
        return true;
    }

    constexpr bool operator==(const SyncPointSet&) const noexcept = default;
};

} // namespace ar::rhi
