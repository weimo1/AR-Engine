#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include "core/Error.h"
#include "core/ThreadAffinity.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

struct QueueWait {
    SyncPoint point{};
    PipelineStage stage = PipelineStage::AllCommands;
};

struct QueueInfo {
    QueueType role = QueueType::Graphics;
    PhysicalQueueId physicalId = kInvalidPhysicalQueueId;
    std::uint32_t familyIndex = (std::numeric_limits<std::uint32_t>::max)();
    bool dedicated = false;
};

// Dependency-ordered destruction priority: lower numeric values are destroyed first.
enum class RetireResourceKind : std::uint8_t {
    BindlessSlot = 0u,
    ImageView = 1u,
    Image = 2u,
    Buffer = 3u,
    Sampler = 4u,
    Pipeline = 5u,
    ShaderModule = 6u,
    StagingAllocation = 7u,
    Generic = 8u,
};

using RetireRecordId = std::uint64_t;
inline constexpr RetireRecordId kInvalidRetireRecordId = 0u;

namespace detail {
struct RetireQueueShutdownAccess;
struct RhiAccess;
} // namespace detail

class Device;

// Unified cross-queue retirement manager.
// External handle destruction immediately retires the record (blocking new CPU borrows), while
// active command recordings pin the internal record until submit() converts borrows into queue
// SyncPoints or discard() releases them immediately. A record is reclaimed only when
// recordingBorrows == 0 AND all physical queues in lastUsed have reached their values.
// Shutdown-only teardown methods are restricted to Device::close().
// Threading: device owner thread only (guarded in Debug builds).
class RetireQueue {
public:
    RetireQueue() noexcept = default;
    ~RetireQueue() = default;

    RetireQueue(const RetireQueue&) = delete;
    RetireQueue& operator=(const RetireQueue&) = delete;

    [[nodiscard]] RetireRecordId
    track(RetireResourceKind kind, std::move_only_function<void()> destroyFn);

    void pinForRecording(RetireRecordId id) noexcept;
    void unpinAndRecordUse(RetireRecordId id, SyncPoint usePoint) noexcept;
    void unpinWithoutSubmit(RetireRecordId id) noexcept;
    void recordUse(RetireRecordId id, SyncPoint usePoint) noexcept;
    void recordUseSet(RetireRecordId id, const SyncPointSet& points) noexcept;

    void retire(RetireRecordId id);

    // Reclaims all retired records with zero recording borrows whose SyncPointSet is satisfied,
    // executing destroy callbacks in strict RetireResourceKind ascending dependency order.
    std::size_t reclaim(std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues);

    [[nodiscard]] bool isTracked(RetireRecordId id) const noexcept;
    [[nodiscard]] bool isRetired(RetireRecordId id) const noexcept;
    [[nodiscard]] std::uint32_t recordingBorrowCount(RetireRecordId id) const noexcept;
    [[nodiscard]] SyncPointSet lastUsed(RetireRecordId id) const noexcept;
    [[nodiscard]] std::size_t trackedCount() const noexcept {
        return m_trackedCount;
    }
    [[nodiscard]] std::size_t pendingRetireCount() const noexcept {
        return m_retiredCount;
    }

private:
    friend class Device;
    friend struct detail::RetireQueueShutdownAccess;

    // Destroys all remaining tracked records in dependency order during deterministic shutdown.
    // Accessible only to Device::close() after waitIdle().
    std::size_t reclaimAllForShutdown();

    // Drops all tracked records without executing destroy callbacks (device-lost quarantine only).
    void abandonAll() noexcept;
    struct Record {
        std::uint32_t generation = 0u;
        bool occupied = false;
        bool retired = false;
        RetireResourceKind kind = RetireResourceKind::Generic;
        std::uint32_t recordingBorrows = 0u;
        SyncPointSet lastUsed{};
        std::move_only_function<void()> destroyFn;
    };

    [[nodiscard]] Record* findRecord(RetireRecordId id) noexcept;
    [[nodiscard]] const Record* findRecord(RetireRecordId id) const noexcept;
    [[nodiscard]] static RetireRecordId makeId(std::uint32_t index, std::uint32_t gen) noexcept;
    [[nodiscard]] static std::uint32_t idIndex(RetireRecordId id) noexcept;
    [[nodiscard]] static std::uint32_t idGeneration(RetireRecordId id) noexcept;

    core::ThreadOwnerGuard m_ownerThread;
    std::vector<Record> m_records;
    std::vector<std::uint32_t> m_freeList;
    std::size_t m_trackedCount = 0u;
    std::size_t m_retiredCount = 0u;
};

// Multi-queue Vulkan timeline scheduler (Graphics, AsyncCompute, AsyncTransfer) with transparent
// single-queue fallback when dedicated compute or transfer queue families are absent.
// Threading: submit/completedValue/wait are mutex-protected per physical queue so background
// AsyncUploader transfers and main-thread graphics submissions synchronize safely.
class QueueScheduler {
public:
    struct Impl;

    explicit QueueScheduler(std::unique_ptr<Impl> impl) noexcept;
    ~QueueScheduler();

    QueueScheduler(const QueueScheduler&) = delete;
    QueueScheduler& operator=(const QueueScheduler&) = delete;

    [[nodiscard]] QueueInfo queueInfo(QueueType role) const noexcept;
    [[nodiscard]] std::uint32_t physicalQueueCount() const noexcept;

    [[nodiscard]] std::uint64_t completedValue(PhysicalQueueId physicalId) const noexcept;
    [[nodiscard]] std::uint64_t completedValue(QueueType role) const noexcept;
    [[nodiscard]] std::array<std::uint64_t, kMaxPhysicalQueues> completedValues() const noexcept;
    [[nodiscard]] SyncPoint lastSubmitted(QueueType role) const noexcept;

    [[nodiscard]] std::expected<std::array<std::uint64_t, kMaxPhysicalQueues>, core::Error>
    refreshCompletedValues();

    [[nodiscard]] std::expected<bool, core::Error> isComplete(SyncPoint point) const;
    [[nodiscard]] std::expected<void, core::Error>
    wait(SyncPoint point, std::uint64_t timeoutNs = (std::numeric_limits<std::uint64_t>::max)());
    [[nodiscard]] std::expected<void, core::Error> waitAll(
        const SyncPointSet& points,
        std::uint64_t timeoutNs = (std::numeric_limits<std::uint64_t>::max)());

    // Submits a zero-command timeline signal (with optional cross-queue waits) on the target queue.
    [[nodiscard]] std::expected<SyncPoint, core::Error>
    submitEmptySignal(QueueType role, std::span<const QueueWait> waits = {});

    [[nodiscard]] std::expected<void, core::Error> waitIdle();
    [[nodiscard]] bool isDeviceLost() const noexcept;

private:
    friend struct detail::RhiAccess;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

// Graphics-queue timeline frame window throttler (maxFramesInFlight = 2 or 3).
// Never calls vkDeviceWaitIdle() during steady-state rendering; waits only on the oldest in-flight
// frame slot when the window is full.
// Threading: device owner thread only.
class FrameClock {
public:
    explicit FrameClock(std::uint32_t maxFramesInFlight = 2u) noexcept;

    [[nodiscard]] std::expected<std::uint64_t, core::Error> beginFrame(QueueScheduler& queues);
    void recordFrameSubmission(SyncPoint graphicsPoint) noexcept;

    [[nodiscard]] std::uint32_t maxFramesInFlight() const noexcept {
        return m_maxFramesInFlight;
    }
    [[nodiscard]] std::uint64_t cpuFrame() const noexcept {
        return m_cpuFrame;
    }
    [[nodiscard]] std::uint64_t completedFrame() const noexcept {
        return m_completedFrame;
    }
    [[nodiscard]] std::uint32_t currentFrameSlot() const noexcept {
        return m_currentSlot;
    }
    [[nodiscard]] SyncPoint slotSyncPoint(std::uint32_t slot) const noexcept;

private:
    static constexpr std::uint32_t kMaxSupportedFramesInFlight = 3u;

    core::ThreadOwnerGuard m_ownerThread;
    std::uint32_t m_maxFramesInFlight = 2u;
    std::uint64_t m_cpuFrame = 0u;
    std::uint64_t m_completedFrame = 0u;
    std::uint32_t m_currentSlot = 0u;
    std::array<SyncPoint, kMaxSupportedFramesInFlight> m_slotSyncPoints{};
    std::array<std::uint64_t, kMaxSupportedFramesInFlight> m_slotFrameNumbers{};
};

} // namespace ar::rhi
