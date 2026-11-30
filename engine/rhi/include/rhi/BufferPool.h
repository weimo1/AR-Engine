#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>

#include "core/Error.h"
#include "rhi/Buffer.h"
#include "rhi/Handles.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

inline constexpr std::uint32_t kTransientTtlFrames = 8u;

struct TransientBufferRequest {
    BufferDesc desc{};
    // GPU-Only DeviceLocal buffers may be reused within the same frame across non-overlapping
    // passes; HostVisible buffers (CpuToGpu/GpuToCpu) never allow same-frame reuse.
    // Ordered reuse inside a recording only; recorded submit points must be completed.
    bool allowSameFrameReuse = true;
};

// Descriptor-hash pooled transient buffer cache with 8-frame TTL eviction into RetireQueue.
// Threading: device owner thread only.
class TransientBufferPool {
public:
    struct Impl;

    explicit TransientBufferPool(std::unique_ptr<Impl> impl) noexcept;
    ~TransientBufferPool();

    TransientBufferPool(const TransientBufferPool&) = delete;
    TransientBufferPool& operator=(const TransientBufferPool&) = delete;

    [[nodiscard]] std::expected<BufferHandle, core::Error>
    acquire(const TransientBufferRequest& request);
    void release(BufferHandle handle, SyncPoint usePoint = {}) noexcept;

    void beginFrame(
        std::uint64_t currentFrame,
        std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues);
    void setTtlFrames(std::uint32_t ttlFrames) noexcept;
    [[nodiscard]] std::uint32_t ttlFrames() const noexcept;

    [[nodiscard]] std::size_t pooledCount() const noexcept;
    [[nodiscard]] std::size_t activeCheckoutCount() const noexcept;
    [[nodiscard]] std::uint64_t cacheHits() const noexcept;
    [[nodiscard]] std::uint64_t cacheMisses() const noexcept;
    [[nodiscard]] std::uint64_t evictedCount() const noexcept;

private:
    friend struct detail::RhiAccess;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
