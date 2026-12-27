#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <vector>

#include "core/Error.h"
#include "rhi/Handles.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"

namespace ar::rhi {
class Device;
} // namespace ar::rhi

namespace ar::render {

// Private per-consumer cross-frame history image pool (TA-10).
// Manages one physical image format (e.g. Rgba16Float Color, R32Float RefDepth, R8Unorm AO) with:
// - strict two-phase staging vs commit publication (prepare never mutates published slots or
//   retires live images; commit is noexcept and allocation-free once reserveForCommit() succeeds),
// - SyncPoint-based reuse bounded to (maxFramesInFlight + 1) per extent without Device::waitIdle(),
// - independent VRAM accounting and clean retirement when a consumer turns off or resizes.
class HistoryImagePool {
public:
    struct Spec {
        rhi::Format format = rhi::Format::Undefined;
        std::uint32_t bytesPerPixel = 0u;
        const char* debugName = "ViewHistory.Image";
    };

    struct Slot {
        rhi::ImageHandle image{};
        rhi::Extent2D extent{};
        rhi::SyncPoint lastWriteSync{};
        rhi::SyncPoint lastReadSync{};
        bool inUseByPendingFrame = false;

        [[nodiscard]] bool valid() const noexcept {
            return image.valid();
        }
    };

    struct StagedWrite {
        bool active = false;
        bool retireAllOnCommit = false;
        bool retireMismatchedOnCommit = false;
        rhi::Extent2D extent{};
        std::optional<std::size_t> readSlot;
        std::optional<std::size_t> reusedWriteSlot;
        std::optional<Slot> stagedNewSlot;
        rhi::ImageHandle readImage{};
        rhi::ImageHandle writeImage{};
    };

    // Resolves the readable published image (when `allowReadPrevious` is true and extent matches)
    // and acquires or stages a write target for `extent`. Does not mutate pool state until
    // `armPending()` / `commit()`.
    [[nodiscard]] std::expected<StagedWrite, core::Error> stageReadAndWrite(
        rhi::Device& device,
        const Spec& spec,
        rhi::Extent2D extent,
        bool allowReadPrevious,
        std::array<std::uint64_t, rhi::kMaxPhysicalQueues>& completedCache,
        bool& hasCompletedCache) const;

    // Stages retirement of all live images upon commitPendingFrame(), preserving published images
    // if the frame is aborted.
    [[nodiscard]] StagedWrite stageRetireAll() const noexcept;

    // Pre-reserves vector capacity before arming pending state so commit() is strictly noexcept.
    void reserveForCommit(const StagedWrite& staged);

    // Marks reused slot in-use after all fallible steps in beginView() succeed (noexcept).
    void armPending(const StagedWrite& staged) noexcept;

    // Atomically publishes the staged write target and retires obsolete images (noexcept, 0 alloc).
    void commit(rhi::Device& device, StagedWrite& staged, rhi::SyncPoint submitted) noexcept;

    // Discards any uncommitted staged image and releases reused-slot lock (noexcept).
    void abort(rhi::Device& device, StagedWrite& staged) noexcept;

    // Immediately destroys any staged-only image inside `staged` (used by rollback guards before
    // armPending() is called).
    static void destroyStagedImage(rhi::Device& device, StagedWrite& staged) noexcept;

    // Retires all images owned by this pool immediately (used on destroyView / releaseAll).
    void retireAll(rhi::Device& device) noexcept;

    [[nodiscard]] bool hasLiveImages() const noexcept;
    [[nodiscard]] bool hasReadablePublished(rhi::Extent2D extent) const noexcept;
    [[nodiscard]] std::size_t liveImageCount() const noexcept;
    [[nodiscard]] std::uint64_t estimatedVramBytes(std::uint32_t bytesPerPixel) const noexcept;

private:
    static void retireSlot(rhi::Device& device, Slot& slot) noexcept;
    void retireMismatched(rhi::Device& device, rhi::Extent2D extent) noexcept;

    std::vector<Slot> m_slots;
    std::optional<std::size_t> m_publishedSlot;
};

} // namespace ar::render
