#include "vulkan/core/QueueScheduler.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "core/Assert.h"
#include "vulkan/VulkanResult.h"

namespace ar::rhi {

namespace {

core::Error queueError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult result) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)};
}

} // namespace

namespace detail {

VkPipelineStageFlags2 toVkPipelineStage2(PipelineStage stage) noexcept {
    if (stage == PipelineStage::None) {
        return VK_PIPELINE_STAGE_2_NONE;
    }
    VkPipelineStageFlags2 out = 0u;
    const auto map = [&](PipelineStage bit, VkPipelineStageFlags2 vkBit) {
        if (core::hasAny(stage, bit)) {
            out |= vkBit;
        }
    };
    map(PipelineStage::TopOfPipe, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    map(PipelineStage::DrawIndirect, VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT);
    map(PipelineStage::VertexInput, VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT);
    map(PipelineStage::VertexShader, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT);
    map(PipelineStage::FragmentShader, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
    map(PipelineStage::EarlyFragmentTests, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT);
    map(PipelineStage::LateFragmentTests, VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT);
    map(PipelineStage::ColorAttachmentOutput, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
    map(PipelineStage::ComputeShader, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    map(PipelineStage::Transfer, VK_PIPELINE_STAGE_2_TRANSFER_BIT);
    map(PipelineStage::Copy, VK_PIPELINE_STAGE_2_COPY_BIT);
    map(PipelineStage::Blit, VK_PIPELINE_STAGE_2_BLIT_BIT);
    map(PipelineStage::Clear, VK_PIPELINE_STAGE_2_CLEAR_BIT);
    map(PipelineStage::Host, VK_PIPELINE_STAGE_2_HOST_BIT);
    map(PipelineStage::AllGraphics, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
    map(PipelineStage::AllCommands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    map(PipelineStage::BottomOfPipe, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
    return out;
}

VkAccessFlags2 toVkAccessFlags2(AccessFlags access) noexcept {
    if (access == AccessFlags::None) {
        return VK_ACCESS_2_NONE;
    }
    VkAccessFlags2 out = 0u;
    const auto map = [&](AccessFlags bit, VkAccessFlags2 vkBit) {
        if (core::hasAny(access, bit)) {
            out |= vkBit;
        }
    };
    map(AccessFlags::IndirectCommandRead, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    map(AccessFlags::IndexRead, VK_ACCESS_2_INDEX_READ_BIT);
    map(AccessFlags::VertexAttributeRead, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
    map(AccessFlags::UniformRead, VK_ACCESS_2_UNIFORM_READ_BIT);
    map(AccessFlags::ShaderRead, VK_ACCESS_2_SHADER_READ_BIT);
    map(AccessFlags::ShaderWrite, VK_ACCESS_2_SHADER_WRITE_BIT);
    map(AccessFlags::ShaderSampledRead, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    map(AccessFlags::ShaderStorageRead, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    map(AccessFlags::ShaderStorageWrite, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    map(AccessFlags::ColorAttachmentRead, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
    map(AccessFlags::ColorAttachmentWrite, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    map(AccessFlags::DepthStencilAttachmentRead, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    map(AccessFlags::DepthStencilAttachmentWrite, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    map(AccessFlags::TransferRead, VK_ACCESS_2_TRANSFER_READ_BIT);
    map(AccessFlags::TransferWrite, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    map(AccessFlags::HostRead, VK_ACCESS_2_HOST_READ_BIT);
    map(AccessFlags::HostWrite, VK_ACCESS_2_HOST_WRITE_BIT);
    map(AccessFlags::MemoryRead, VK_ACCESS_2_MEMORY_READ_BIT);
    map(AccessFlags::MemoryWrite, VK_ACCESS_2_MEMORY_WRITE_BIT);
    return out;
}

VkImageLayout toVkImageLayout(ImageLayout layout) noexcept {
    switch (layout) {
    case ImageLayout::Undefined:
        return VK_IMAGE_LAYOUT_UNDEFINED;
    case ImageLayout::General:
        return VK_IMAGE_LAYOUT_GENERAL;
    case ImageLayout::ColorAttachment:
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    case ImageLayout::DepthStencilAttachment:
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    case ImageLayout::DepthStencilReadOnly:
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    case ImageLayout::ShaderReadOnly:
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case ImageLayout::TransferSrc:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case ImageLayout::TransferDst:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case ImageLayout::PresentSrc:
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }
    return VK_IMAGE_LAYOUT_UNDEFINED;
}

VkImageAspectFlags toVkImageAspect(ImageAspect aspect) noexcept {
    VkImageAspectFlags out = 0u;
    if (core::hasAny(aspect, ImageAspect::Color)) {
        out |= VK_IMAGE_ASPECT_COLOR_BIT;
    }
    if (core::hasAny(aspect, ImageAspect::Depth)) {
        out |= VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    if (core::hasAny(aspect, ImageAspect::Stencil)) {
        out |= VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    return out;
}

} // namespace detail

std::expected<std::unique_ptr<QueueScheduler>, core::Error>
QueueScheduler::Impl::create(const detail::VulkanDevice& vulkan) {
    auto impl = std::make_unique<QueueScheduler::Impl>();
    impl->vulkan = &vulkan;
    const auto& topo = vulkan.queueTopology();
    impl->physicalCount = topo.physicalCount;

    VkSemaphoreTypeCreateInfo typeInfo{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    typeInfo.initialValue = 0u;

    VkSemaphoreCreateInfo semInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    semInfo.pNext = &typeInfo;

    for (std::uint32_t i = 0u; i < topo.physicalCount; ++i) {
        auto& dst = impl->queues[i];
        dst.id = topo.physicalQueues[i].physicalId;
        dst.familyIndex = topo.physicalQueues[i].familyIndex;
        dst.queue = topo.physicalQueues[i].handle;
        const VkResult res = vulkan.table().vkCreateSemaphore(
            vulkan.vkDevice(), &semInfo, nullptr, &dst.timelineSemaphore);
        if (res != VK_SUCCESS) {
            impl->destroySemaphores(false);
            return std::unexpected(queueError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkCreateSemaphore (timeline) failed: " + detail::vkResultName(res),
                vkOrigin(res)));
        }
    }

    impl->roleInfos[static_cast<std::size_t>(QueueType::Graphics)] = QueueInfo{
        QueueType::Graphics,
        topo.graphicsId,
        topo.physicalQueues[topo.graphicsId].familyIndex,
        true};
    impl->roleInfos[static_cast<std::size_t>(QueueType::AsyncCompute)] = QueueInfo{
        QueueType::AsyncCompute,
        topo.asyncComputeId,
        topo.physicalQueues[topo.asyncComputeId].familyIndex,
        topo.dedicatedAsyncCompute};
    impl->roleInfos[static_cast<std::size_t>(QueueType::AsyncTransfer)] = QueueInfo{
        QueueType::AsyncTransfer,
        topo.asyncTransferId,
        topo.physicalQueues[topo.asyncTransferId].familyIndex,
        topo.dedicatedAsyncTransfer};

    return std::make_unique<QueueScheduler>(std::move(impl));
}

QueueScheduler::Impl::~Impl() {
    destroySemaphores(deviceLost.load(std::memory_order_acquire));
}

void QueueScheduler::Impl::destroySemaphores(bool abandoned) noexcept {
    if (vulkan == nullptr || vulkan->vkDevice() == VK_NULL_HANDLE) {
        return;
    }
    for (std::uint32_t i = 0u; i < physicalCount; ++i) {
        if (!abandoned && queues[i].timelineSemaphore != VK_NULL_HANDLE &&
            vulkan->table().vkDestroySemaphore != nullptr) {
            vulkan->table().vkDestroySemaphore(
                vulkan->vkDevice(), queues[i].timelineSemaphore, nullptr);
        }
        queues[i].timelineSemaphore = VK_NULL_HANDLE;
    }
}

std::expected<SyncPoint, core::Error> QueueScheduler::Impl::submitCommands(
    QueueType role,
    std::span<const VkCommandBufferSubmitInfo> commandBuffers,
    std::span<const QueueWait> timelineWaits,
    std::span<const VkSemaphoreSubmitInfo> extraWaits,
    std::span<const VkSemaphoreSubmitInfo> extraSignals) {
    if (deviceLost.load(std::memory_order_acquire)) {
        return std::unexpected(queueError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "cannot submit to QueueScheduler after VK_ERROR_DEVICE_LOST"));
    }

    const QueueInfo info = roleInfos[static_cast<std::size_t>(role)];
    if (info.physicalId >= physicalCount) {
        return std::unexpected(queueError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid QueueType"));
    }

    auto& pq = queues[info.physicalId];

    std::vector<VkSemaphoreSubmitInfo> waits;
    waits.reserve(timelineWaits.size() + extraWaits.size());
    for (const QueueWait& w : timelineWaits) {
        if (!w.point.valid()) {
            continue;
        }
        if (w.point.queueId >= physicalCount) {
            return std::unexpected(queueError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "QueueWait references an invalid physical queue id"));
        }
        VkSemaphoreSubmitInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        si.semaphore = queues[w.point.queueId].timelineSemaphore;
        si.value = w.point.value;
        si.stageMask = detail::toVkPipelineStage2(w.stage);
        waits.push_back(si);
    }
    for (const auto& extra : extraWaits) {
        waits.push_back(extra);
    }

    std::scoped_lock lock(pq.submitMutex);
    const std::uint64_t signalValue = pq.lastSubmittedValue + 1u;

    std::vector<VkSemaphoreSubmitInfo> signals;
    signals.reserve(1u + extraSignals.size());
    VkSemaphoreSubmitInfo timelineSignal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    timelineSignal.semaphore = pq.timelineSemaphore;
    timelineSignal.value = signalValue;
    timelineSignal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signals.push_back(timelineSignal);
    for (const auto& extra : extraSignals) {
        signals.push_back(extra);
    }

    VkSubmitInfo2 submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submitInfo.waitSemaphoreInfoCount = static_cast<std::uint32_t>(waits.size());
    submitInfo.pWaitSemaphoreInfos = waits.data();
    submitInfo.commandBufferInfoCount = static_cast<std::uint32_t>(commandBuffers.size());
    submitInfo.pCommandBufferInfos = commandBuffers.data();
    submitInfo.signalSemaphoreInfoCount = static_cast<std::uint32_t>(signals.size());
    submitInfo.pSignalSemaphoreInfos = signals.data();

    const VkResult res = vulkan->table().vkQueueSubmit2(pq.queue, 1u, &submitInfo, VK_NULL_HANDLE);
    if (res != VK_SUCCESS) {
        if (res == VK_ERROR_DEVICE_LOST) {
            deviceLost.store(true, std::memory_order_release);
        }
        return std::unexpected(queueError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkQueueSubmit2 failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    pq.lastSubmittedValue = signalValue;
    return SyncPoint{pq.id, signalValue};
}

VkResult QueueScheduler::Impl::presentQueue(
    QueueType role, const VkPresentInfoKHR& presentInfo) noexcept {
    const PhysicalQueueId physId = roleInfos[static_cast<std::size_t>(role)].physicalId;
    if (physId == kInvalidPhysicalQueueId || physId >= physicalCount) {
        return VK_ERROR_DEVICE_LOST;
    }
    auto& pq = queues[physId];
    std::scoped_lock lock(pq.submitMutex);
    return vulkan->table().vkQueuePresentKHR(pq.queue, &presentInfo);
}

QueueScheduler::QueueScheduler(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

QueueScheduler::~QueueScheduler() = default;

QueueInfo QueueScheduler::queueInfo(QueueType role) const noexcept {
    return m_impl->roleInfos[static_cast<std::size_t>(role)];
}

std::uint32_t QueueScheduler::physicalQueueCount() const noexcept {
    return m_impl->physicalCount;
}

std::uint64_t QueueScheduler::completedValue(PhysicalQueueId physicalId) const noexcept {
    if (physicalId >= m_impl->physicalCount) {
        return 0u;
    }
    return m_impl->queues[physicalId].cachedCompletedValue.load(std::memory_order_acquire);
}

std::uint64_t QueueScheduler::completedValue(QueueType role) const noexcept {
    return completedValue(queueInfo(role).physicalId);
}

std::array<std::uint64_t, kMaxPhysicalQueues> QueueScheduler::completedValues() const noexcept {
    std::array<std::uint64_t, kMaxPhysicalQueues> out{};
    for (std::uint32_t i = 0u; i < m_impl->physicalCount; ++i) {
        out[i] = m_impl->queues[i].cachedCompletedValue.load(std::memory_order_acquire);
    }
    return out;
}

SyncPoint QueueScheduler::lastSubmitted(QueueType role) const noexcept {
    const PhysicalQueueId physId = queueInfo(role).physicalId;
    if (physId == kInvalidPhysicalQueueId || physId >= m_impl->physicalCount) {
        return {};
    }
    auto& pq = m_impl->queues[physId];
    std::scoped_lock lock(pq.submitMutex);
    return pq.lastSubmittedValue > 0u ? SyncPoint{physId, pq.lastSubmittedValue} : SyncPoint{};
}

std::expected<std::array<std::uint64_t, kMaxPhysicalQueues>, core::Error>
QueueScheduler::refreshCompletedValues() {
    if (m_impl->deviceLost.load(std::memory_order_acquire)) {
        return std::unexpected(queueError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "QueueScheduler cannot query timeline counters after VK_ERROR_DEVICE_LOST"));
    }
    std::array<std::uint64_t, kMaxPhysicalQueues> out{};
    for (std::uint32_t i = 0u; i < m_impl->physicalCount; ++i) {
        std::uint64_t value = 0u;
        const VkResult res = m_impl->vulkan->table().vkGetSemaphoreCounterValue(
            m_impl->vulkan->vkDevice(), m_impl->queues[i].timelineSemaphore, &value);
        if (res != VK_SUCCESS) {
            if (res == VK_ERROR_DEVICE_LOST) {
                m_impl->deviceLost.store(true, std::memory_order_release);
            }
            return std::unexpected(queueError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Output,
                "vkGetSemaphoreCounterValue failed: " + detail::vkResultName(res),
                vkOrigin(res)));
        }
        std::uint64_t prev = m_impl->queues[i].cachedCompletedValue.load(std::memory_order_relaxed);
        while (value > prev && !m_impl->queues[i].cachedCompletedValue.compare_exchange_weak(
                                   prev, value, std::memory_order_release)) {}
        out[i] = (std::max)(prev, value);
    }
    return out;
}

std::expected<bool, core::Error> QueueScheduler::isComplete(SyncPoint point) const {
    if (!point.valid()) {
        return true;
    }
    if (point.queueId >= m_impl->physicalCount) {
        return std::unexpected(queueError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SyncPoint references an invalid physical queue id"));
    }
    if (completedValue(point.queueId) >= point.value) {
        return true;
    }
    if (m_impl->deviceLost.load(std::memory_order_acquire)) {
        return std::unexpected(queueError(
            core::ErrorCategory::InvalidState, core::ErrorStage::Output, "device is lost"));
    }
    std::uint64_t current = 0u;
    const VkResult res = m_impl->vulkan->table().vkGetSemaphoreCounterValue(
        m_impl->vulkan->vkDevice(), m_impl->queues[point.queueId].timelineSemaphore, &current);
    if (res != VK_SUCCESS) {
        if (res == VK_ERROR_DEVICE_LOST) {
            m_impl->deviceLost.store(true, std::memory_order_release);
        }
        return std::unexpected(queueError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Output,
            "vkGetSemaphoreCounterValue failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    std::uint64_t prev =
        m_impl->queues[point.queueId].cachedCompletedValue.load(std::memory_order_relaxed);
    while (current > prev &&
           !m_impl->queues[point.queueId].cachedCompletedValue.compare_exchange_weak(
               prev, current, std::memory_order_release)) {}
    return current >= point.value;
}

std::expected<void, core::Error> QueueScheduler::wait(SyncPoint point, std::uint64_t timeoutNs) {
    if (!point.valid()) {
        return {};
    }
    SyncPointSet set;
    set.record(point);
    return waitAll(set, timeoutNs);
}

std::expected<void, core::Error>
QueueScheduler::waitAll(const SyncPointSet& points, std::uint64_t timeoutNs) {
    if (points.empty()) {
        return {};
    }
    if (m_impl->deviceLost.load(std::memory_order_acquire)) {
        return std::unexpected(queueError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "cannot wait on timeline semaphores after VK_ERROR_DEVICE_LOST"));
    }

    std::array<VkSemaphore, kMaxPhysicalQueues> sems{};
    std::array<std::uint64_t, kMaxPhysicalQueues> vals{};
    std::uint32_t count = 0u;
    for (std::uint32_t i = 0u; i < m_impl->physicalCount; ++i) {
        if (points.values[i] == 0u) {
            continue;
        }
        if (completedValue(static_cast<PhysicalQueueId>(i)) >= points.values[i]) {
            continue;
        }
        sems[count] = m_impl->queues[i].timelineSemaphore;
        vals[count] = points.values[i];
        ++count;
    }
    if (count == 0u) {
        return {};
    }

    VkSemaphoreWaitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    waitInfo.semaphoreCount = count;
    waitInfo.pSemaphores = sems.data();
    waitInfo.pValues = vals.data();
    const VkResult res =
        m_impl->vulkan->table().vkWaitSemaphores(m_impl->vulkan->vkDevice(), &waitInfo, timeoutNs);
    if (res != VK_SUCCESS) {
        if (res == VK_ERROR_DEVICE_LOST) {
            m_impl->deviceLost.store(true, std::memory_order_release);
        }
        return std::unexpected(queueError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkWaitSemaphores failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    static_cast<void>(refreshCompletedValues());
    return {};
}

std::expected<SyncPoint, core::Error>
QueueScheduler::submitEmptySignal(QueueType role, std::span<const QueueWait> waits) {
    return m_impl->submitCommands(role, {}, waits);
}

std::expected<void, core::Error> QueueScheduler::waitIdle() {
    if (m_impl->deviceLost.load(std::memory_order_acquire)) {
        return std::unexpected(queueError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Cleanup,
            "device is lost during waitIdle"));
    }
    for (std::uint32_t i = 0u; i < m_impl->physicalCount; ++i) {
        std::scoped_lock lock(m_impl->queues[i].submitMutex);
        const VkResult res = m_impl->vulkan->table().vkQueueWaitIdle(m_impl->queues[i].queue);
        if (res != VK_SUCCESS) {
            if (res == VK_ERROR_DEVICE_LOST) {
                m_impl->deviceLost.store(true, std::memory_order_release);
            }
            return std::unexpected(queueError(
                core::ErrorCategory::CleanupFailed,
                core::ErrorStage::Cleanup,
                "vkQueueWaitIdle failed: " + detail::vkResultName(res),
                vkOrigin(res)));
        }
    }
    auto refreshed = refreshCompletedValues();
    if (!refreshed) {
        return std::unexpected(std::move(refreshed.error()));
    }
    return {};
}

bool QueueScheduler::isDeviceLost() const noexcept {
    return m_impl->deviceLost.load(std::memory_order_acquire);
}

// ---- FrameClock ----

FrameClock::FrameClock(std::uint32_t maxFramesInFlight) noexcept
    : m_maxFramesInFlight(std::clamp(maxFramesInFlight, 1u, kMaxSupportedFramesInFlight)) {}

std::expected<std::uint64_t, core::Error> FrameClock::beginFrame(QueueScheduler& queues) {
    m_ownerThread.assertOwnerThread();

    auto completed = queues.refreshCompletedValues();
    if (!completed) {
        return std::unexpected(std::move(completed.error()));
    }

    const std::uint64_t nextFrame = m_cpuFrame + 1u;
    const std::uint32_t nextSlot =
        static_cast<std::uint32_t>((nextFrame - 1u) % m_maxFramesInFlight);

    // Throttle ONLY on the oldest in-flight slot being reused; never call vkDeviceWaitIdle.
    if (m_slotSyncPoints[nextSlot].valid()) {
        if (auto waited = queues.wait(m_slotSyncPoints[nextSlot]); !waited) {
            return std::unexpected(std::move(waited.error()));
        }
        completed = queues.refreshCompletedValues();
        if (!completed) {
            return std::unexpected(std::move(completed.error()));
        }
    }

    m_cpuFrame = nextFrame;
    m_currentSlot = nextSlot;
    m_slotSyncPoints[nextSlot] = {};
    m_slotFrameNumbers[nextSlot] = nextFrame;

    const std::uint64_t graphicsDone = queues.completedValue(QueueType::Graphics);
    for (std::uint32_t s = 0u; s < m_maxFramesInFlight; ++s) {
        if (m_slotSyncPoints[s].valid() && graphicsDone >= m_slotSyncPoints[s].value) {
            m_completedFrame = (std::max)(m_completedFrame, m_slotFrameNumbers[s]);
        }
    }
    if (m_cpuFrame > m_maxFramesInFlight) {
        m_completedFrame = (std::max)(m_completedFrame, m_cpuFrame - m_maxFramesInFlight);
    }

    return m_cpuFrame;
}

void FrameClock::recordFrameSubmission(SyncPoint graphicsPoint) noexcept {
    m_ownerThread.assertOwnerThread();
    if (m_cpuFrame == 0u) {
        return;
    }
    m_slotSyncPoints[m_currentSlot] = graphicsPoint;
}

SyncPoint FrameClock::slotSyncPoint(std::uint32_t slot) const noexcept {
    if (slot >= m_maxFramesInFlight) {
        return {};
    }
    return m_slotSyncPoints[slot];
}

} // namespace ar::rhi
