#include "frame/HistoryImagePool.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <string>
#include <utility>

#include "RenderTestHooks.h"
#include "rhi/Device.h"

namespace ar::render {
namespace {

#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<std::uint32_t> gFailHistoryImageCreateCounter{0u};

[[nodiscard]] bool shouldFailHistoryImageCreateForTesting() noexcept {
    std::uint32_t current = gFailHistoryImageCreateCounter.load(std::memory_order_acquire);
    while (current > 0u) {
        if (gFailHistoryImageCreateCounter.compare_exchange_weak(
                current, current - 1u, std::memory_order_acq_rel)) {
            return current == 1u;
        }
    }
    return false;
}
#endif

[[nodiscard]] core::Error
makePoolError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

[[nodiscard]] bool isSyncComplete(
    rhi::SyncPoint sp,
    const std::array<std::uint64_t, rhi::kMaxPhysicalQueues>& completed) noexcept {
    if (!sp.valid() || sp.queueId >= rhi::kMaxPhysicalQueues) {
        return true;
    }
    return completed[sp.queueId] >= sp.value;
}

[[nodiscard]] rhi::SyncPoint latestSync(rhi::SyncPoint a, rhi::SyncPoint b) noexcept {
    if (!a.valid()) {
        return b;
    }
    if (!b.valid()) {
        return a;
    }
    // History reads and writes are submitted on the same graphics timeline.
    // Use SyncPointSet before allowing independent compute submissions.
    assert(a.queueId == b.queueId);
    return (b.value >= a.value) ? b : a;
}

[[nodiscard]] std::expected<HistoryImagePool::Slot, core::Error>
createHistoryImage(rhi::Device& device, const HistoryImagePool::Spec& spec, rhi::Extent2D extent) {
#ifdef AR_ENABLE_TEST_HOOKS
    if (shouldFailHistoryImageCreateForTesting()) {
        return std::unexpected(makePoolError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            std::string("Injected HistoryImagePool allocation failure: ") + spec.debugName));
    }
#endif
    const auto& caps = device.caps();
    const auto idx = static_cast<std::size_t>(spec.format);
    const bool hasStorage =
        idx < caps.formatFeatures.size() &&
        (caps.formatFeatures[idx] & rhi::FormatFeatures::StorageImage) != rhi::FormatFeatures::None;

    rhi::ImageDesc desc{};
    desc.type = rhi::ImageType::Image2D;
    desc.format = spec.format;
    desc.width = extent.width;
    desc.height = extent.height;
    desc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::ColorAttachment |
                 rhi::ImageUsage::TransferSrc | rhi::ImageUsage::TransferDst;
    if (hasStorage) {
        desc.usage = desc.usage | rhi::ImageUsage::Storage;
    }
    desc.debugName = spec.debugName;

    auto created = device.images().create(desc);
    if (!created) {
        return std::unexpected(std::move(created.error()));
    }
    HistoryImagePool::Slot slot{};
    slot.image = *created;
    slot.extent = extent;
    return slot;
}

} // namespace

#ifdef AR_ENABLE_TEST_HOOKS
namespace detail {
void failNextHistoryImageCreateForTesting(std::uint32_t failOnCallIndex) noexcept {
    gFailHistoryImageCreateCounter.store(failOnCallIndex, std::memory_order_release);
}
} // namespace detail
#endif

void HistoryImagePool::retireSlot(rhi::Device& device, Slot& slot) noexcept {
    if (slot.image.valid()) {
        static_cast<void>(device.images().destroy(slot.image));
        slot.image = {};
    }
    slot.extent = {};
    slot.lastWriteSync = {};
    slot.lastReadSync = {};
    slot.inUseByPendingFrame = false;
}

void HistoryImagePool::retireMismatched(rhi::Device& device, rhi::Extent2D extent) noexcept {
    for (std::size_t i = 0u; i < m_slots.size(); ++i) {
        auto& slot = m_slots[i];
        if (!slot.valid() || slot.extent == extent) {
            continue;
        }
        retireSlot(device, slot);
        if (m_publishedSlot == i) {
            m_publishedSlot.reset();
        }
    }
}

void HistoryImagePool::retireAll(rhi::Device& device) noexcept {
    for (auto& slot : m_slots) {
        retireSlot(device, slot);
    }
    m_slots.clear();
    m_publishedSlot.reset();
}

void HistoryImagePool::destroyStagedImage(rhi::Device& device, StagedWrite& staged) noexcept {
    if (staged.stagedNewSlot.has_value()) {
        retireSlot(device, *staged.stagedNewSlot);
        staged.stagedNewSlot.reset();
    }
}

std::expected<HistoryImagePool::StagedWrite, core::Error> HistoryImagePool::stageReadAndWrite(
    rhi::Device& device,
    const Spec& spec,
    rhi::Extent2D extent,
    bool allowReadPrevious,
    std::array<std::uint64_t, rhi::kMaxPhysicalQueues>& completedCache,
    bool& hasCompletedCache) const {
    if (!hasCompletedCache) {
        auto completed = device.queues().refreshCompletedValues();
        if (!completed) {
            return std::unexpected(std::move(completed.error()));
        }
        completedCache = *completed;
        hasCompletedCache = true;
    }

    StagedWrite out{};
    out.active = true;
    out.extent = extent;

    if (allowReadPrevious && m_publishedSlot.has_value() && *m_publishedSlot < m_slots.size()) {
        const auto& pub = m_slots[*m_publishedSlot];
        if (pub.valid() && pub.extent == extent) {
            out.readSlot = m_publishedSlot;
            out.readImage = pub.image;
        }
    }

    bool hasMismatchedImages = false;
    std::size_t liveSameExtentCount = 0u;
    for (const auto& slot : m_slots) {
        if (!slot.valid()) {
            continue;
        }
        if (slot.extent != extent) {
            hasMismatchedImages = true;
            continue;
        }
        ++liveSameExtentCount;
    }

    // 1. Prefer an already-allocated same-extent image whose last read & write have completed on
    //    the GPU and which is neither the currently published read source nor in-use by pending.
    for (std::size_t i = 0u; i < m_slots.size(); ++i) {
        if (m_publishedSlot == i) {
            continue;
        }
        const auto& slot = m_slots[i];
        if (!slot.valid() || slot.inUseByPendingFrame || slot.extent != extent) {
            continue;
        }
        if (isSyncComplete(slot.lastWriteSync, completedCache) &&
            isSyncComplete(slot.lastReadSync, completedCache)) {
            out.reusedWriteSlot = i;
            out.retireMismatchedOnCommit = hasMismatchedImages;
            out.writeImage = slot.image;
            return out;
        }
    }

    // 2. Stage a fresh candidate image within per-view same-extent budget (maxFramesInFlight + 1).
    const std::size_t maxPoolImages =
        static_cast<std::size_t>((std::max)(2u, device.frameClock().maxFramesInFlight())) + 1u;
    if (liveSameExtentCount < maxPoolImages) {
        auto created = createHistoryImage(device, spec, extent);
        if (!created) {
            return std::unexpected(std::move(created.error()));
        }
        out.writeImage = created->image;
        out.stagedNewSlot = *created;
        out.retireMismatchedOnCommit = hasMismatchedImages;
        return out;
    }

    // 3. Same-extent pool is at budget and all non-published slots are still in flight: wait
    //    strictly on the earliest-completing candidate SyncPoint (NEVER Device::waitIdle()).
    std::optional<std::size_t> earliestIdx;
    rhi::SyncPoint earliestSync{};
    for (std::size_t i = 0u; i < m_slots.size(); ++i) {
        if (m_publishedSlot == i) {
            continue;
        }
        const auto& slot = m_slots[i];
        if (!slot.valid() || slot.inUseByPendingFrame || slot.extent != extent) {
            continue;
        }
        const rhi::SyncPoint busyUntil = latestSync(slot.lastWriteSync, slot.lastReadSync);
        if (!earliestIdx.has_value() || busyUntil.value < earliestSync.value) {
            earliestIdx = i;
            earliestSync = busyUntil;
        }
    }
    if (!earliestIdx.has_value()) {
        return std::unexpected(makePoolError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "HistoryImagePool has no available image slot for pending write"));
    }
    if (earliestSync.valid()) {
        if (auto waited = device.queues().wait(earliestSync); !waited) {
            return std::unexpected(std::move(waited.error()));
        }
    }
    const auto& reused = m_slots[*earliestIdx];
    out.reusedWriteSlot = *earliestIdx;
    out.retireMismatchedOnCommit = hasMismatchedImages;
    out.writeImage = reused.image;
    return out;
}

HistoryImagePool::StagedWrite HistoryImagePool::stageRetireAll() const noexcept {
    StagedWrite out{};
    if (hasLiveImages()) {
        out.active = true;
        out.retireAllOnCommit = true;
    }
    return out;
}

void HistoryImagePool::reserveForCommit(const StagedWrite& staged) {
    if (staged.stagedNewSlot.has_value()) {
        m_slots.reserve(m_slots.size() + 1u);
    }
}

void HistoryImagePool::armPending(const StagedWrite& staged) noexcept {
    if (staged.reusedWriteSlot.has_value() && *staged.reusedWriteSlot < m_slots.size()) {
        m_slots[*staged.reusedWriteSlot].inUseByPendingFrame = true;
    }
}

void HistoryImagePool::commit(
    rhi::Device& device, StagedWrite& staged, rhi::SyncPoint submitted) noexcept {
    if (!staged.active) {
        return;
    }

    if (staged.readSlot.has_value() && *staged.readSlot < m_slots.size()) {
        auto& rSlot = m_slots[*staged.readSlot];
        rSlot.lastReadSync = latestSync(rSlot.lastReadSync, submitted);
    }

    if (staged.retireAllOnCommit) {
        retireAll(device);
        staged = {};
        return;
    }

    if (staged.retireMismatchedOnCommit) {
        retireMismatched(device, staged.extent);
    }

    if (staged.reusedWriteSlot.has_value() && *staged.reusedWriteSlot < m_slots.size()) {
        auto& wSlot = m_slots[*staged.reusedWriteSlot];
        wSlot.lastWriteSync = latestSync(wSlot.lastWriteSync, submitted);
        wSlot.inUseByPendingFrame = false;
        m_publishedSlot = staged.reusedWriteSlot;
    } else if (staged.stagedNewSlot.has_value()) {
        Slot committed = *staged.stagedNewSlot;
        committed.lastWriteSync = latestSync(committed.lastWriteSync, submitted);
        committed.inUseByPendingFrame = false;
        staged.stagedNewSlot.reset();

        std::optional<std::size_t> emptyIdx;
        for (std::size_t i = 0u; i < m_slots.size(); ++i) {
            if (!m_slots[i].valid()) {
                emptyIdx = i;
                break;
            }
        }
        if (emptyIdx.has_value()) {
            m_slots[*emptyIdx] = committed;
            m_publishedSlot = *emptyIdx;
        } else {
            // Capacity was pre-reserved in reserveForCommit() so push_back is non-allocating.
            m_slots.push_back(committed);
            m_publishedSlot = m_slots.size() - 1u;
        }
    }

    staged = {};
}

void HistoryImagePool::abort(rhi::Device& device, StagedWrite& staged) noexcept {
    if (staged.reusedWriteSlot.has_value() && *staged.reusedWriteSlot < m_slots.size()) {
        m_slots[*staged.reusedWriteSlot].inUseByPendingFrame = false;
    }
    destroyStagedImage(device, staged);
    staged = {};
}

bool HistoryImagePool::hasLiveImages() const noexcept {
    for (const auto& slot : m_slots) {
        if (slot.valid()) {
            return true;
        }
    }
    return false;
}

bool HistoryImagePool::hasReadablePublished(rhi::Extent2D extent) const noexcept {
    if (!m_publishedSlot.has_value() || *m_publishedSlot >= m_slots.size()) {
        return false;
    }
    const auto& slot = m_slots[*m_publishedSlot];
    return slot.valid() && slot.extent == extent;
}

std::size_t HistoryImagePool::liveImageCount() const noexcept {
    std::size_t count = 0u;
    for (const auto& slot : m_slots) {
        if (slot.valid()) {
            ++count;
        }
    }
    return count;
}

std::uint64_t HistoryImagePool::estimatedVramBytes(std::uint32_t bytesPerPixel) const noexcept {
    std::uint64_t total = 0u;
    for (const auto& slot : m_slots) {
        if (slot.valid()) {
            total += static_cast<std::uint64_t>(slot.extent.width) *
                     static_cast<std::uint64_t>(slot.extent.height) *
                     static_cast<std::uint64_t>(bytesPerPixel);
        }
    }
    return total;
}

} // namespace ar::render
