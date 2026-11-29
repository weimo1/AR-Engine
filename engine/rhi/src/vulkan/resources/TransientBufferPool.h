#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "core/ThreadAffinity.h"
#include "rhi/BufferPool.h"

namespace ar::rhi {

struct TransientBufferPool::Impl {
    struct Key {
        std::uint64_t size = 0u;
        BufferUsage usage = BufferUsage::None;
        MemoryDomain memory = MemoryDomain::DeviceLocal;
        constexpr bool operator==(const Key&) const noexcept = default;
    };

    struct Entry {
        BufferHandle handle{};
        Key key{};
        std::uint64_t lastUsedFrame = 0u;
        SyncPointSet inUseUntil{};
        bool checkedOut = false;
        bool usedInCurrentFrame = false;
    };

    core::ThreadOwnerGuard ownerThread;
    BufferStore* buffers = nullptr;
    std::uint32_t ttlFrames = kTransientTtlFrames;
    std::uint64_t currentFrame = 0u;
    std::array<std::uint64_t, kMaxPhysicalQueues> lastCompletedValues{};
    std::unordered_map<std::uint64_t, std::vector<Entry>> buckets;
    std::size_t pooledCount = 0u;
    std::size_t activeCheckouts = 0u;
    std::uint64_t hits = 0u;
    std::uint64_t misses = 0u;
    std::uint64_t evictions = 0u;

    [[nodiscard]] static std::unique_ptr<TransientBufferPool> create(BufferStore& buffers);
    void releaseAll();
};

} // namespace ar::rhi
