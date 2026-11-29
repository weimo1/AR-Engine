#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "core/Error.h"
#include "rhi/Handles.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

struct ImageReadbackDesc {
    ImageAspect aspect = ImageAspect::Color;
    std::uint32_t mipLevel = 0u;
    std::uint32_t arrayLayer = 0u;
    Extent2D extent{}; // {0, 0} defaults to full mip dimensions
    // Undefined queries ImageStore::querySubresourceState() automatically.
    ImageLayout currentLayout = ImageLayout::Undefined;
};

// Non-blocking GPU->CPU readback channel for screenshots, picking, indirect counts, and tests.
// Allocates GpuToCpu readback buffers, records copy commands with timeline SyncPoint tracking,
// and supports both non-blocking poll() and explicit wait().
// Threading: device owner thread only.
class ReadbackChannel {
public:
    struct Impl;

    explicit ReadbackChannel(std::unique_ptr<Impl> impl) noexcept;
    ~ReadbackChannel();

    ReadbackChannel(const ReadbackChannel&) = delete;
    ReadbackChannel& operator=(const ReadbackChannel&) = delete;

    [[nodiscard]] std::expected<ReadbackHandle, core::Error> readbackBuffer(
        BufferHandle srcBuffer,
        std::uint64_t offset,
        std::uint64_t size,
        std::span<const QueueWait> waits = {});

    [[nodiscard]] std::expected<ReadbackHandle, core::Error> readbackImage(
        ImageHandle srcImage,
        const ImageReadbackDesc& desc = {},
        std::span<const QueueWait> waits = {});

    // Non-blocking: returns std::nullopt while GPU copy is still in flight; when complete,
    // invalidates/copies bytes, retires the slot, invalidates handle, and returns the payload.
    [[nodiscard]] std::expected<std::optional<std::vector<std::byte>>, core::Error>
    poll(ReadbackHandle handle);

    // Blocks on the readback SyncPoint, retrieves exact bytes, and retires the slot.
    [[nodiscard]] std::expected<std::vector<std::byte>, core::Error> wait(
        ReadbackHandle handle,
        std::uint64_t timeoutNs = (std::numeric_limits<std::uint64_t>::max)());

    void release(ReadbackHandle handle);

    [[nodiscard]] bool isPending(ReadbackHandle handle) const noexcept;
    [[nodiscard]] std::size_t pendingCount() const noexcept;

private:
    friend struct detail::RhiAccess;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
