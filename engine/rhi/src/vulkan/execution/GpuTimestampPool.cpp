#include "vulkan/execution/GpuTimestampPool.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "vulkan/VulkanResult.h"

namespace ar::rhi::detail {

namespace {

core::Error tsError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult res) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)};
}

} // namespace

std::expected<std::unique_ptr<GpuTimestampPool>, core::Error>
GpuTimestampPool::create(const VulkanDevice& vulkan, std::uint32_t slotCount) {
    const bool supported = vulkan.caps().graphicsSupportsTimestamps &&
                           vulkan.caps().timestampPeriodNs > 0.0F &&
                           vulkan.table().vkCmdWriteTimestamp2 != nullptr &&
                           vulkan.table().vkGetQueryPoolResults != nullptr;
    auto pool = std::unique_ptr<GpuTimestampPool>(new GpuTimestampPool(vulkan, supported));
    if (!supported) {
        pool->m_lastFrame.available = false;
        pool->m_lastFrame.unavailableReason = "device graphics queue does not support timestamps";
        return pool;
    }

    const std::uint32_t count = (std::max)(2u, slotCount + 1u);
    pool->m_slots.resize(count);

    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = kTimestampQueriesPerPool;

    for (std::uint32_t i = 0u; i < count; ++i) {
        const VkResult res = vulkan.table().vkCreateQueryPool(
            vulkan.vkDevice(), &ci, nullptr, &pool->m_slots[i].pool);
        if (res != VK_SUCCESS) {
            pool->shutdown(false);
            return std::unexpected(tsError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkCreateQueryPool(timestamp) failed: " + vkResultName(res),
                vkOrigin(res)));
        }
    }

    pool->m_lastFrame.available = false;
    pool->m_lastFrame.unavailableReason = "no GPU timestamp frame completed yet";
    return pool;
}

GpuTimestampPool::~GpuTimestampPool() {
    shutdown(false);
}

std::optional<GpuTimestampPool::RecordingHandle> GpuTimestampPool::acquireForRecording(
    std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues) {
    m_ownerThread.assertOwnerThread();
    if (!m_supported || m_shutdown) {
        return std::nullopt;
    }
    harvest(completedValues);
    for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(m_slots.size()); ++i) {
        if (m_slots[i].state == Slot::State::Idle) {
            m_slots[i].state = Slot::State::Recording;
            m_slots[i].passes.clear();
            m_slots[i].overflowed = false;
            RecordingHandle h{};
            h.slotIndex = i;
            h.queryPool = m_slots[i].pool;
            h.nextQuery = 0u;
            h.poolResetEmitted = false;
            return h;
        }
    }
    return std::nullopt;
}

void GpuTimestampPool::commitRecording(
    RecordingHandle&& handle, std::uint64_t submittedFrame, SyncPoint submitPoint) {
    m_ownerThread.assertOwnerThread();
    if (handle.slotIndex >= m_slots.size()) {
        return;
    }
    Slot& slot = m_slots[handle.slotIndex];
    if (handle.passes.empty() || !submitPoint.valid()) {
        slot.state = Slot::State::Idle;
        slot.passes.clear();
        slot.overflowed = false;
        return;
    }
    slot.state = Slot::State::Submitted;
    slot.submittedFrame = submittedFrame;
    slot.submitPoint = submitPoint;
    slot.passes = std::move(handle.passes);
    slot.overflowed = handle.overflowed;
}

void GpuTimestampPool::discardRecording(RecordingHandle&& handle) noexcept {
    if (handle.slotIndex >= m_slots.size()) {
        return;
    }
    Slot& slot = m_slots[handle.slotIndex];
    slot.state = Slot::State::Idle;
    slot.passes.clear();
    slot.overflowed = false;
}

void GpuTimestampPool::harvest(std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues) {
    m_ownerThread.assertOwnerThread();
    if (!m_supported || m_shutdown) {
        return;
    }

    // Harvest completed slots in chronological submittedFrame order so m_lastFrame always
    // reflects the newest completed GPU submission.
    std::vector<std::uint32_t> readyIndices;
    for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(m_slots.size()); ++i) {
        const Slot& slot = m_slots[i];
        if (slot.state != Slot::State::Submitted || !slot.submitPoint.valid()) {
            continue;
        }
        if (completedValues[slot.submitPoint.queueId] >= slot.submitPoint.value) {
            readyIndices.push_back(i);
        }
    }
    std::ranges::sort(readyIndices, [&](std::uint32_t a, std::uint32_t b) {
        return m_slots[a].submittedFrame < m_slots[b].submittedFrame;
    });

    const double nsToMs = static_cast<double>(m_vulkan->caps().timestampPeriodNs) * 1e-6;
    for (const std::uint32_t idx : readyIndices) {
        Slot& slot = m_slots[idx];
        const std::uint32_t queryCount = static_cast<std::uint32_t>(slot.passes.size()) * 2u;
        std::vector<std::uint64_t> raw(static_cast<std::size_t>(queryCount) * 2u, 0u);
        const VkResult res = m_vulkan->table().vkGetQueryPoolResults(
            m_vulkan->vkDevice(),
            slot.pool,
            0u,
            queryCount,
            raw.size() * sizeof(std::uint64_t),
            raw.data(),
            sizeof(std::uint64_t) * 2u,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);

        GpuTimingFrame frame{};
        frame.submittedFrame = slot.submittedFrame;
        if (res != VK_SUCCESS) {
            frame.available = false;
            frame.unavailableReason =
                "vkGetQueryPoolResults did not complete: " + vkResultName(res);
        } else {
            bool allValid = true;
            std::uint64_t minBegin = (std::numeric_limits<std::uint64_t>::max)();
            std::uint64_t maxEnd = 0u;
            frame.passes.reserve(slot.passes.size());
            for (const auto& span : slot.passes) {
                const std::uint64_t beginVal = raw[static_cast<std::size_t>(span.beginQuery) * 2u];
                const std::uint64_t beginAvail =
                    raw[static_cast<std::size_t>(span.beginQuery) * 2u + 1u];
                const std::uint64_t endVal = raw[static_cast<std::size_t>(span.endQuery) * 2u];
                const std::uint64_t endAvail =
                    raw[static_cast<std::size_t>(span.endQuery) * 2u + 1u];
                if (beginAvail == 0u || endAvail == 0u || endVal < beginVal) {
                    allValid = false;
                    break;
                }
                minBegin = (std::min)(minBegin, beginVal);
                maxEnd = (std::max)(maxEnd, endVal);
                const double ms = static_cast<double>(endVal - beginVal) * nsToMs;
                frame.passes.push_back(GpuPassTiming{span.passName, span.debugName, ms});
            }
            if (allValid && !frame.passes.empty() && maxEnd >= minBegin) {
                frame.available = true;
                frame.totalGpuMs = static_cast<double>(maxEnd - minBegin) * nsToMs;
                if (slot.overflowed) {
                    frame.unavailableReason = "pass query budget exceeded; later passes truncated";
                }
            } else {
                frame.available = false;
                frame.passes.clear();
                frame.unavailableReason = "timestamp availability or monotonicity check failed";
            }
        }
        m_lastFrame = std::move(frame);
        slot.state = Slot::State::Idle;
        slot.passes.clear();
        slot.submitPoint = {};
        slot.overflowed = false;
    }
}

void GpuTimestampPool::shutdown(bool deviceLost) noexcept {
    if (m_shutdown) {
        return;
    }
    m_shutdown = true;
    if (!deviceLost && m_vulkan != nullptr && m_vulkan->vkDevice() != VK_NULL_HANDLE) {
        for (auto& slot : m_slots) {
            if (slot.pool != VK_NULL_HANDLE) {
                m_vulkan->table().vkDestroyQueryPool(m_vulkan->vkDevice(), slot.pool, nullptr);
                slot.pool = VK_NULL_HANDLE;
            }
        }
    }
    m_slots.clear();
}

} // namespace ar::rhi::detail
