#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>

#include "core/Error.h"
#include "rhi/BufferPool.h"
#include "rhi/Handles.h"
#include "rhi/Image.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

struct TransientImageRequest {
    ImageDesc desc{};
    // Only permits ordered reuse inside a recording. It never bypasses a release SyncPoint.
    bool allowSameFrameReuse = true;
};

// Descriptor-hash pooled transient image/render-target cache with 8-frame TTL eviction into
// RetireQueue and retained memory-requirement metadata for future RenderGraph aliasing.
// Threading: device owner thread only.
class TransientImagePool {
public:
    struct Impl;

    explicit TransientImagePool(std::unique_ptr<Impl> impl) noexcept;
    ~TransientImagePool();

    TransientImagePool(const TransientImagePool&) = delete;
    TransientImagePool& operator=(const TransientImagePool&) = delete;

    [[nodiscard]] std::expected<ImageHandle, core::Error>
    acquire(const TransientImageRequest& request);
    void release(ImageHandle handle, SyncPoint usePoint = {}) noexcept;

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
