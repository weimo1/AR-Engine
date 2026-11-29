#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <vector>

#include "core/Error.h"
#include "rhi/Handles.h"
#include "rhi/Image.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

inline constexpr std::uint64_t kDefaultStagingRingBytes = 32ull * 1024ull * 1024ull;
inline constexpr std::uint64_t kDefaultAsyncUploadStaticRingBytes = 16ull * 1024ull * 1024ull;

struct StagingAllocation {
    BufferHandle stagingBuffer{};
    std::uint64_t offset = 0u;
    std::uint64_t size = 0u;
    std::span<std::byte> mapped;

    [[nodiscard]] bool valid() const noexcept {
        return stagingBuffer.valid() && size != 0u && mapped.size() == size;
    }
};

struct ImageUploadRegion {
    ImageAspect aspect = ImageAspect::Color;
    std::uint32_t mipLevel = 0u;
    std::uint32_t baseArrayLayer = 0u;
    std::uint32_t layerCount = 1u;
    Offset3D imageOffset{};
    Extent3D imageExtent{};
    ImageLayout finalLayout = ImageLayout::ShaderReadOnly;
    PipelineStage finalStage = PipelineStage::FragmentShader;
    AccessFlags finalAccess = AccessFlags::ShaderSampledRead;
};

// Immutable handoff records shared identically between AsyncTransfer release barriers and
// Graphics acquire barriers so queue-family ownership transfers always match exact subranges.
struct BufferOwnershipTransfer {
    BufferHandle buffer{};
    std::uint64_t offset = 0u;
    std::uint64_t size = 0u;
    std::uint32_t srcQueueFamily = kQueueFamilyIgnored;
    std::uint32_t dstQueueFamily = kQueueFamilyIgnored;
    PipelineStage dstStage = PipelineStage::AllCommands;
    AccessFlags dstAccess = AccessFlags::MemoryRead;
};

struct ImageOwnershipTransfer {
    ImageHandle image{};
    SubresourceRange range{};
    ImageLayout oldLayout = ImageLayout::TransferDst;
    ImageLayout finalLayout = ImageLayout::ShaderReadOnly;
    std::uint32_t srcQueueFamily = kQueueFamilyIgnored;
    std::uint32_t dstQueueFamily = kQueueFamilyIgnored;
    PipelineStage dstStage = PipelineStage::FragmentShader;
    AccessFlags dstAccess = AccessFlags::ShaderSampledRead;
};

// Track 1: Persistent-mapped per-frame ring buffer (default 32 MiB) for low-latency incremental
// SSBO/UBO/small-buffer updates, wrapping safely as GPU SyncPoints complete.
// Threading: device owner thread only.
class FrameStagingRing {
public:
    struct Impl;

    explicit FrameStagingRing(std::unique_ptr<Impl> impl) noexcept;
    ~FrameStagingRing();

    FrameStagingRing(const FrameStagingRing&) = delete;
    FrameStagingRing& operator=(const FrameStagingRing&) = delete;

    [[nodiscard]] std::expected<StagingAllocation, core::Error>
    allocate(std::uint64_t size, std::uint64_t alignment = 16u);

    [[nodiscard]] std::expected<void, core::Error> stageBufferCopy(
        BufferHandle dstBuffer, std::uint64_t dstOffset, std::span<const std::byte> data);

    // Submits all currently staged copies on the Graphics queue and binds the ring watermark
    // to the returned SyncPoint for automatic wraparound reclamation.
    [[nodiscard]] std::expected<SyncPoint, core::Error> flushCopies();

    void reclaimCompleted(std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues);

    [[nodiscard]] std::uint64_t capacityBytes() const noexcept;
    [[nodiscard]] std::uint64_t usedBytes() const noexcept;
    [[nodiscard]] std::uint64_t wrapCount() const noexcept;
    [[nodiscard]] std::size_t pendingCopyCount() const noexcept;

private:
    friend struct detail::RhiAccess;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

struct AsyncUploadBatch {
    SyncPoint transferPoint{};
    // Populated when partial sub-rect image uploads executed directly on Graphics to preserve
    // previously committed image contents outside the updated rectangle.
    SyncPoint graphicsPoint{};
    bool usedDynamicStaging = false;
    bool needsQueueFamilyAcquire = false;
    std::uint32_t copyCount = 0u;
    std::vector<BufferOwnershipTransfer> bufferTransfers;
    std::vector<ImageOwnershipTransfer> imageTransfers;
    std::vector<ImageStateDelta> pendingImageStates;
};

// Track 2: Dual-buffer asynchronous uploader (resident StaticRing + on-demand DynamicStaging for
// oversized uploads). Supports thread-safe multi-producer enqueue from background worker threads,
// submits full-subresource initializations and buffer copies on AsyncTransfer (with matched QFOT
// handoff records), preserves existing image contents on partial sub-rect updates, and guarantees
// leak-free staging rollback on validation or submission failure.
class AsyncUploader {
public:
    struct Impl;

    explicit AsyncUploader(std::unique_ptr<Impl> impl) noexcept;
    ~AsyncUploader();

    AsyncUploader(const AsyncUploader&) = delete;
    AsyncUploader& operator=(const AsyncUploader&) = delete;

    // Thread-safe: may be called concurrently from JobSystem Background threads.
    [[nodiscard]] std::expected<void, core::Error> enqueueBufferUpload(
        BufferHandle dstBuffer,
        std::uint64_t dstOffset,
        std::span<const std::byte> data,
        PipelineStage dstStage = PipelineStage::AllCommands,
        AccessFlags dstAccess = AccessFlags::MemoryRead);

    // Thread-safe: may be called concurrently from JobSystem Background threads.
    // Full-subresource uploads initialize from Undefined on AsyncTransfer; partial sub-rect
    // uploads require a previously committed layout (!= Undefined) and preserve outer pixels.
    [[nodiscard]] std::expected<void, core::Error> enqueueImageUpload(
        ImageHandle dstImage, const ImageUploadRegion& region, std::span<const std::byte> data);

    // Owner thread: validates all queued uploads, records & submits transfers, and rolls back
    // all staging allocations cleanly on any failure.
    [[nodiscard]] std::expected<AsyncUploadBatch, core::Error> flush();

    // Owner thread: waits on transferPoint on Graphics, executes matching QFOT acquire barriers
    // from the batch's immutable handoff records, and publishes final ImageStateDeltas ONLY after
    // Graphics submit succeeds.
    [[nodiscard]] std::expected<SyncPoint, core::Error>
    acquireOnGraphics(const AsyncUploadBatch& batch);

    void reclaimCompleted(std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues);
    void stopAccepting() noexcept;

    [[nodiscard]] std::uint64_t staticRingCapacityBytes() const noexcept;
    [[nodiscard]] std::uint64_t staticRingUsedBytes() const noexcept;
    [[nodiscard]] std::uint64_t dynamicStagingCount() const noexcept;
    [[nodiscard]] std::uint64_t activeDynamicStagingCount() const noexcept;
    [[nodiscard]] std::size_t queuedUploadCount() const noexcept;

private:
    friend struct detail::RhiAccess;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
