#include "vulkan/execution/CommandContext.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>
#include <vector>

#include "core/Assert.h"
#include "vulkan/VulkanResult.h"
#include "vulkan/binding/BindingSystem.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/execution/Swapchain.h"
#include "vulkan/pipeline/PipelineCache.h"
#include "vulkan/resources/BufferStore.h"
#include "vulkan/resources/ImageStore.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi {

namespace {

core::Error cmdError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult res) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)};
}

VkAttachmentLoadOp toVkLoadOp(LoadOp op) noexcept {
    switch (op) {
    case LoadOp::Load:
        return VK_ATTACHMENT_LOAD_OP_LOAD;
    case LoadOp::Clear:
        return VK_ATTACHMENT_LOAD_OP_CLEAR;
    case LoadOp::DontCare:
        return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
    return VK_ATTACHMENT_LOAD_OP_CLEAR;
}

VkAttachmentStoreOp toVkStoreOp(StoreOp op) noexcept {
    switch (op) {
    case StoreOp::Store:
        return VK_ATTACHMENT_STORE_OP_STORE;
    case StoreOp::DontCare:
        return VK_ATTACHMENT_STORE_OP_DONT_CARE;
    case StoreOp::None:
        return VK_ATTACHMENT_STORE_OP_NONE;
    }
    return VK_ATTACHMENT_STORE_OP_DONT_CARE;
}

VkImageSubresourceRange
toVkSubresourceRange(const SubresourceRange& range, const ImageInfo& info) noexcept {
    const std::uint32_t levelCount =
        (range.levelCount == kRemainingMipLevels)
            ? (range.baseMipLevel < info.mipLevels ? info.mipLevels - range.baseMipLevel : 0u)
            : range.levelCount;
    const std::uint32_t layerCount =
        (range.layerCount == kRemainingArrayLayers)
            ? (range.baseArrayLayer < info.arrayLayers ? info.arrayLayers - range.baseArrayLayer
                                                       : 0u)
            : range.layerCount;
    return VkImageSubresourceRange{
        detail::toVkImageAspect(range.aspectMask),
        range.baseMipLevel,
        levelCount,
        range.baseArrayLayer,
        layerCount};
}

} // namespace

std::expected<std::unique_ptr<CommandContext>, core::Error> CommandContext::Impl::create(
    const detail::VulkanDevice& vulkan,
    QueueScheduler& queues,
    FrameClock& frameClock,
    RetireQueue& retireQueue,
    BufferStore& buffers,
    ImageStore& images,
    BindingSystem& binding,
    PipelineCache& pipelines,
    detail::GpuTimestampPool& timestamps,
    QueueType queueType,
    std::uint32_t maxFramesInFlight) {
    const QueueInfo qInfo = queues.queueInfo(queueType);
    auto impl = std::make_unique<Impl>();
    impl->vulkan = &vulkan;
    impl->queues = &queues;
    impl->frameClock = &frameClock;
    impl->retireQueue = &retireQueue;
    impl->buffers = &buffers;
    impl->images = &images;
    impl->binding = &binding;
    impl->pipelines = &pipelines;
    impl->timestamps = &timestamps;
    impl->queueType = queueType;
    impl->queueFamilyIndex = qInfo.familyIndex;

    const std::uint32_t slotCount = (std::max)(2u, maxFramesInFlight + 1u);
    impl->slots.resize(slotCount);

    const auto& tbl = vulkan.table();
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pci.queueFamilyIndex = qInfo.familyIndex;

    for (auto& slot : impl->slots) {
        VkResult res = tbl.vkCreateCommandPool(vulkan.vkDevice(), &pci, nullptr, &slot.pool);
        if (res != VK_SUCCESS) {
            impl->destroyPools(false);
            return std::unexpected(cmdError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkCreateCommandPool(CommandContext) failed: " + detail::vkResultName(res),
                vkOrigin(res)));
        }
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = slot.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1u;
        res = tbl.vkAllocateCommandBuffers(vulkan.vkDevice(), &ai, &slot.cmd);
        if (res != VK_SUCCESS) {
            impl->destroyPools(false);
            return std::unexpected(cmdError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkAllocateCommandBuffers(CommandContext) failed: " + detail::vkResultName(res),
                vkOrigin(res)));
        }
    }

    return std::unique_ptr<CommandContext>(new CommandContext(std::move(impl)));
}

CommandContext::Impl::~Impl() {
    if (childRegistry != nullptr) {
        childRegistry->unregisterChild(this);
        childRegistry = nullptr;
    }
    if (recording) {
        releaseRecordingState(std::nullopt);
    }
    const bool lost = queues != nullptr && queues->isDeviceLost();
    destroyPools(lost);
}

void CommandContext::Impl::closeFromDevice(void* raw, bool deviceLost) noexcept {
    auto* self = static_cast<CommandContext::Impl*>(raw);
    self->childRegistry = nullptr;
    if (self->recording) {
        self->releaseRecordingState(std::nullopt);
    }
    self->destroyPools(deviceLost);
    self->vulkan = nullptr;
    self->queues = nullptr;
    self->frameClock = nullptr;
    self->retireQueue = nullptr;
    self->buffers = nullptr;
    self->images = nullptr;
    self->binding = nullptr;
    self->pipelines = nullptr;
    self->timestamps = nullptr;
}

void CommandContext::Impl::pin(RetireRecordId id) {
    if (id == kInvalidRetireRecordId || retireQueue == nullptr) {
        return;
    }
    if (pinnedSet.insert(id).second) {
        retireQueue->pinForRecording(id);
        pinnedIds.push_back(id);
    }
}

void CommandContext::Impl::ensureGlobalBoundFor(VkPipelineBindPoint bindPoint) {
    if (binding == nullptr) {
        return;
    }
    if (!globalRecordingToken.has_value()) {
        globalRecordingToken = detail::RhiAccess::impl(*binding).beginGlobalRecordingUse();
    }
    if (binding->backend() == BindingBackend::DescriptorHeap14) {
        if ((globalBoundMask & 1u) == 0u) {
            detail::RhiAccess::impl(*binding).bindGlobalResources(currentCmd(), bindPoint);
            globalBoundMask |= 1u;
        }
    } else {
        const std::uint8_t bit = (bindPoint == VK_PIPELINE_BIND_POINT_COMPUTE) ? 4u : 2u;
        if ((globalBoundMask & bit) == 0u) {
            detail::RhiAccess::impl(*binding).bindGlobalResources(currentCmd(), bindPoint);
            globalBoundMask |= bit;
        }
    }
}

void CommandContext::Impl::releaseRecordingState(std::optional<SyncPoint> submittedPoint) noexcept {
    if (submittedPoint.has_value() && submittedPoint->valid()) {
        for (const RetireRecordId id : pinnedIds) {
            retireQueue->unpinAndRecordUse(id, *submittedPoint);
        }
        if (globalRecordingToken.has_value()) {
            detail::RhiAccess::impl(*binding).endGlobalRecordingUse(
                *globalRecordingToken, *submittedPoint);
        }
        if (!pendingImageDeltas.empty()) {
            for (auto& d : pendingImageDeltas) {
                d.finalState.lastUse = *submittedPoint;
            }
            detail::RhiAccess::impl(*images).publishSubmittedStates(pendingImageDeltas);
        }
        if (tsRecording.has_value()) {
            timestamps->commitRecording(
                std::move(*tsRecording), frameClock->cpuFrame(), *submittedPoint);
        }
    } else {
        for (const RetireRecordId id : pinnedIds) {
            retireQueue->unpinWithoutSubmit(id);
        }
        if (globalRecordingToken.has_value()) {
            detail::RhiAccess::impl(*binding).endGlobalRecordingUse(
                *globalRecordingToken, std::nullopt);
        }
        if (tsRecording.has_value()) {
            timestamps->discardRecording(std::move(*tsRecording));
        }
    }

    pinnedIds.clear();
    pinnedSet.clear();
    pendingImageDeltas.clear();
    globalRecordingToken.reset();
    tsRecording.reset();
    activePassOpen = false;
    openPassIndex = 0u;
    boundPipeline = {};
    hasBoundPipeline = false;
    globalBoundMask = 0u;
    wantsGlobalBind = false;
    boundIndexBuffer = {};
    boundIndexOffset = 0u;
    renderingActive = false;
    recording = false;
}

void CommandContext::Impl::destroyPools(bool deviceLost) noexcept {
    if (destroyed) {
        return;
    }
    destroyed = true;
    if (!deviceLost && vulkan != nullptr && vulkan->vkDevice() != VK_NULL_HANDLE) {
        if (queues != nullptr && !queues->isDeviceLost()) {
            for (const auto& slot : slots) {
                if (slot.inUseUntil.valid()) {
                    static_cast<void>(queues->wait(slot.inUseUntil));
                }
            }
        }
        const bool lostAfterWait = queues != nullptr && queues->isDeviceLost();
        if (!lostAfterWait) {
            for (auto& slot : slots) {
                if (slot.pool != VK_NULL_HANDLE) {
                    vulkan->table().vkDestroyCommandPool(vulkan->vkDevice(), slot.pool, nullptr);
                    slot.pool = VK_NULL_HANDLE;
                    slot.cmd = VK_NULL_HANDLE;
                }
            }
        }
    }
    slots.clear();
}

CommandContext::CommandContext(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

CommandContext::~CommandContext() = default;

QueueType CommandContext::queueType() const noexcept {
    return m_impl->queueType;
}

bool CommandContext::isRecording() const noexcept {
    return m_impl->recording;
}

std::expected<void, core::Error> CommandContext::begin() {
    if (m_impl->destroyed || m_impl->vulkan == nullptr || m_impl->queues == nullptr) {
        return std::unexpected(cmdError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "CommandContext::begin called after parent Device was closed"));
    }
    if (m_impl->recording) {
        return std::unexpected(cmdError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "CommandContext::begin called while already recording"));
    }
    if (m_impl->queues->isDeviceLost()) {
        return std::unexpected(cmdError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "CommandContext::begin rejected after VK_ERROR_DEVICE_LOST"));
    }

    // Pick a completed pool slot; if all are in flight, wait on the oldest slot's SyncPoint.
    const auto completed = m_impl->queues->completedValues();
    std::uint32_t chosen = UINT32_MAX;
    for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(m_impl->slots.size()); ++i) {
        const auto& s = m_impl->slots[i];
        if (!s.inUseUntil.valid() || completed[s.inUseUntil.queueId] >= s.inUseUntil.value) {
            chosen = i;
            break;
        }
    }
    if (chosen == UINT32_MAX) {
        chosen = 0u;
        for (std::uint32_t i = 1u; i < static_cast<std::uint32_t>(m_impl->slots.size()); ++i) {
            if (m_impl->slots[i].inUseUntil.value < m_impl->slots[chosen].inUseUntil.value) {
                chosen = i;
            }
        }
        if (auto waited = m_impl->queues->wait(m_impl->slots[chosen].inUseUntil); !waited) {
            return std::unexpected(std::move(waited.error()));
        }
    }

    m_impl->activeSlot = chosen;
    auto& slot = m_impl->slots[chosen];
    const auto& tbl = m_impl->vulkan->table();
    VkResult res = tbl.vkResetCommandPool(m_impl->vulkan->vkDevice(), slot.pool, 0u);
    if (res != VK_SUCCESS) {
        return std::unexpected(cmdError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkResetCommandPool failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    res = tbl.vkBeginCommandBuffer(slot.cmd, &bi);
    if (res != VK_SUCCESS) {
        return std::unexpected(cmdError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkBeginCommandBuffer failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    m_impl->recording = true;
    m_impl->renderingActive = false;
    m_impl->dispatchCount = 0u;
    m_impl->boundPipeline = {};
    m_impl->hasBoundPipeline = false;
    m_impl->globalBoundMask = 0u;
    m_impl->wantsGlobalBind = false;
    m_impl->boundIndexBuffer = {};
    m_impl->boundIndexOffset = 0u;
    m_impl->pinnedIds.clear();
    m_impl->pinnedSet.clear();
    m_impl->pendingImageDeltas.clear();
    m_impl->globalRecordingToken.reset();
    m_impl->tsRecording.reset();
    m_impl->activePassOpen = false;
    return {};
}

std::expected<SyncPoint, core::Error>
CommandContext::submit(std::span<const QueueWait> waits, Swapchain* presentSwapchain) {
    if (!m_impl->recording) {
        return std::unexpected(cmdError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "CommandContext::submit called when not recording"));
    }
    if (m_impl->renderingActive) {
        endRendering();
    }
    if (m_impl->activePassOpen) {
        endGpuPass();
    }

    const VkResult endRes = m_impl->vulkan->table().vkEndCommandBuffer(m_impl->currentCmd());
    if (endRes != VK_SUCCESS) {
        m_impl->releaseRecordingState(std::nullopt);
        return std::unexpected(cmdError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkEndCommandBuffer failed: " + detail::vkResultName(endRes),
            vkOrigin(endRes)));
    }

    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = m_impl->currentCmd();

    std::vector<VkSemaphoreSubmitInfo> extraWaits;
    std::vector<VkSemaphoreSubmitInfo> extraSignals;
    if (presentSwapchain != nullptr) {
        if (!detail::RhiAccess::impl(*presentSwapchain).hasAcquiredImage()) {
            m_impl->releaseRecordingState(std::nullopt);
            return std::unexpected(cmdError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "CommandContext::submit passed a Swapchain without an active acquired image"));
        }
        extraWaits.push_back(detail::RhiAccess::impl(*presentSwapchain).pendingAcquireWaitInfo());
        extraSignals.push_back(
            detail::RhiAccess::impl(*presentSwapchain).pendingRenderFinishedSignalInfo());
    }

    auto submitted =
        detail::RhiAccess::impl(*m_impl->queues)
            .submitCommands(
                m_impl->queueType, std::span{&cbi, 1u}, waits, extraWaits, extraSignals);
    if (!submitted) {
        m_impl->releaseRecordingState(std::nullopt);
        return std::unexpected(std::move(submitted.error()));
    }

    m_impl->slots[m_impl->activeSlot].inUseUntil = *submitted;
    if (presentSwapchain != nullptr) {
        detail::RhiAccess::impl(*presentSwapchain).markSubmitted(*submitted);
    }
    m_impl->releaseRecordingState(*submitted);
    return *submitted;
}

void CommandContext::discard() noexcept {
    if (!m_impl->recording) {
        return;
    }
    static_cast<void>(m_impl->vulkan->table().vkEndCommandBuffer(m_impl->currentCmd()));
    m_impl->releaseRecordingState(std::nullopt);
}

void CommandContext::barrier(
    std::span<const BufferBarrier> bufferBarriers, std::span<const ImageBarrier> imageBarriers) {
    AR_ASSERT(m_impl->recording, "CommandContext::barrier requires active recording");
    if (bufferBarriers.empty() && imageBarriers.empty()) {
        return;
    }

    std::vector<VkBufferMemoryBarrier2> vkBufs;
    vkBufs.reserve(bufferBarriers.size());
    for (const auto& b : bufferBarriers) {
        const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(b.buffer);
        if (!resolved) {
            continue;
        }
        m_impl->pin(resolved->retireId);
        VkBufferMemoryBarrier2 vb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        vb.srcStageMask = detail::toVkPipelineStage2(b.srcStage);
        vb.srcAccessMask = detail::toVkAccessFlags2(b.srcAccess);
        vb.dstStageMask = detail::toVkPipelineStage2(b.dstStage);
        vb.dstAccessMask = detail::toVkAccessFlags2(b.dstAccess);
        vb.srcQueueFamilyIndex =
            (b.srcQueueFamily == kQueueFamilyIgnored) ? VK_QUEUE_FAMILY_IGNORED : b.srcQueueFamily;
        vb.dstQueueFamilyIndex =
            (b.dstQueueFamily == kQueueFamilyIgnored) ? VK_QUEUE_FAMILY_IGNORED : b.dstQueueFamily;
        vb.buffer = resolved->buffer;
        vb.offset = b.offset;
        vb.size = (b.size == kWholeSize) ? VK_WHOLE_SIZE : b.size;
        vkBufs.push_back(vb);
    }

    std::vector<VkImageMemoryBarrier2> vkImgs;
    vkImgs.reserve(imageBarriers.size());
    for (const auto& b : imageBarriers) {
        const auto resolved = detail::RhiAccess::impl(*m_impl->images).resolveImage(b.image);
        if (!resolved) {
            continue;
        }
        m_impl->pin(resolved->retireId);
        const VkImageSubresourceRange vkRange = toVkSubresourceRange(b.range, resolved->info);
        VkImageMemoryBarrier2 vi{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        vi.srcStageMask = detail::toVkPipelineStage2(b.srcStage);
        vi.srcAccessMask = detail::toVkAccessFlags2(b.srcAccess);
        vi.dstStageMask = detail::toVkPipelineStage2(b.dstStage);
        vi.dstAccessMask = detail::toVkAccessFlags2(b.dstAccess);
        vi.oldLayout = detail::toVkImageLayout(b.oldLayout);
        vi.newLayout = detail::toVkImageLayout(b.newLayout);
        vi.srcQueueFamilyIndex =
            (b.srcQueueFamily == kQueueFamilyIgnored) ? VK_QUEUE_FAMILY_IGNORED : b.srcQueueFamily;
        vi.dstQueueFamilyIndex =
            (b.dstQueueFamily == kQueueFamilyIgnored) ? VK_QUEUE_FAMILY_IGNORED : b.dstQueueFamily;
        vi.image = resolved->image;
        vi.subresourceRange = vkRange;
        vkImgs.push_back(vi);

        SubresourceRange resolvedRange = b.range;
        resolvedRange.levelCount = vkRange.levelCount;
        resolvedRange.layerCount = vkRange.layerCount;
        const std::uint32_t finalQueueFam =
            (b.dstQueueFamily != kQueueFamilyIgnored) ? b.dstQueueFamily : m_impl->queueFamilyIndex;
        m_impl->pendingImageDeltas.push_back(
            ImageStateDelta{
                b.image,
                resolvedRange,
                SubresourceState{
                    b.newLayout, b.dstStage, b.dstAccess, finalQueueFam, SyncPoint{}}});
    }

    if (!vkBufs.empty() || !vkImgs.empty()) {
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.bufferMemoryBarrierCount = static_cast<std::uint32_t>(vkBufs.size());
        dep.pBufferMemoryBarriers = vkBufs.data();
        dep.imageMemoryBarrierCount = static_cast<std::uint32_t>(vkImgs.size());
        dep.pImageMemoryBarriers = vkImgs.data();
        m_impl->vulkan->table().vkCmdPipelineBarrier2(m_impl->currentCmd(), &dep);
    }
}

void CommandContext::memoryBarrier(const MemoryBarrier& barrier) {
    AR_ASSERT(m_impl->recording, "CommandContext::memoryBarrier requires active recording");
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = detail::toVkPipelineStage2(barrier.srcStage);
    mb.srcAccessMask = detail::toVkAccessFlags2(barrier.srcAccess);
    mb.dstStageMask = detail::toVkPipelineStage2(barrier.dstStage);
    mb.dstAccessMask = detail::toVkAccessFlags2(barrier.dstAccess);
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1u;
    dep.pMemoryBarriers = &mb;
    m_impl->vulkan->table().vkCmdPipelineBarrier2(m_impl->currentCmd(), &dep);
}

void CommandContext::beginRendering(const RenderingInfo& info) {
    AR_ASSERT(m_impl->recording, "CommandContext::beginRendering requires active recording");
    AR_ASSERT(!m_impl->renderingActive, "nested beginRendering is invalid");

    std::vector<VkRenderingAttachmentInfo> colorAtts;
    colorAtts.reserve(info.colorAttachments.size());
    for (const auto& ca : info.colorAttachments) {
        const auto view = detail::RhiAccess::impl(*m_impl->images).resolveView(ca.view);
        AR_ASSERT(view.has_value(), "ColorAttachmentInfo has invalid ImageViewHandle");
        if (!view) {
            return;
        }
        m_impl->pin(view->retireId);
        if (const auto parent =
                detail::RhiAccess::impl(*m_impl->images).resolveImage(view->parentImage)) {
            m_impl->pin(parent->retireId);
        }
        VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        att.imageView = view->view;
        att.imageLayout = detail::toVkImageLayout(ca.layout);
        att.loadOp = toVkLoadOp(ca.loadOp);
        att.storeOp = toVkStoreOp(ca.storeOp);
        att.clearValue.color.float32[0] = ca.clearValue.rgba[0];
        att.clearValue.color.float32[1] = ca.clearValue.rgba[1];
        att.clearValue.color.float32[2] = ca.clearValue.rgba[2];
        att.clearValue.color.float32[3] = ca.clearValue.rgba[3];
        colorAtts.push_back(att);
    }

    VkRenderingAttachmentInfo depthAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    const VkRenderingAttachmentInfo* pDepth = nullptr;
    if (info.depthAttachment.has_value()) {
        const auto view =
            detail::RhiAccess::impl(*m_impl->images).resolveView(info.depthAttachment->view);
        AR_ASSERT(view.has_value(), "DepthAttachmentInfo has invalid ImageViewHandle");
        if (view) {
            m_impl->pin(view->retireId);
            if (const auto parent =
                    detail::RhiAccess::impl(*m_impl->images).resolveImage(view->parentImage)) {
                m_impl->pin(parent->retireId);
            }
            depthAtt.imageView = view->view;
            depthAtt.imageLayout = detail::toVkImageLayout(info.depthAttachment->layout);
            depthAtt.loadOp = toVkLoadOp(info.depthAttachment->loadOp);
            depthAtt.storeOp = toVkStoreOp(info.depthAttachment->storeOp);
            depthAtt.clearValue.depthStencil.depth = info.depthAttachment->clearValue.depth;
            depthAtt.clearValue.depthStencil.stencil = info.depthAttachment->clearValue.stencil;
            pDepth = &depthAtt;
        }
    }

    VkRenderingAttachmentInfo stencilAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    const VkRenderingAttachmentInfo* pStencil = nullptr;
    if (info.stencilAttachment.has_value()) {
        const auto view =
            detail::RhiAccess::impl(*m_impl->images).resolveView(info.stencilAttachment->view);
        if (view) {
            m_impl->pin(view->retireId);
            if (const auto parent =
                    detail::RhiAccess::impl(*m_impl->images).resolveImage(view->parentImage)) {
                m_impl->pin(parent->retireId);
            }
            stencilAtt.imageView = view->view;
            stencilAtt.imageLayout = detail::toVkImageLayout(info.stencilAttachment->layout);
            stencilAtt.loadOp = toVkLoadOp(info.stencilAttachment->loadOp);
            stencilAtt.storeOp = toVkStoreOp(info.stencilAttachment->storeOp);
            stencilAtt.clearValue.depthStencil.depth = info.stencilAttachment->clearValue.depth;
            stencilAtt.clearValue.depthStencil.stencil = info.stencilAttachment->clearValue.stencil;
            pStencil = &stencilAtt;
        }
    }

    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {
        {info.renderArea.offset.x, info.renderArea.offset.y},
        {info.renderArea.extent.width, info.renderArea.extent.height}};
    ri.layerCount = info.layerCount;
    ri.viewMask = info.viewMask;
    ri.colorAttachmentCount = static_cast<std::uint32_t>(colorAtts.size());
    ri.pColorAttachments = colorAtts.empty() ? nullptr : colorAtts.data();
    ri.pDepthAttachment = pDepth;
    ri.pStencilAttachment = pStencil;

    m_impl->vulkan->table().vkCmdBeginRendering(m_impl->currentCmd(), &ri);
    m_impl->renderingActive = true;
}

void CommandContext::endRendering() {
    AR_ASSERT(m_impl->recording, "CommandContext::endRendering requires active recording");
    if (!m_impl->renderingActive) {
        return;
    }
    m_impl->vulkan->table().vkCmdEndRendering(m_impl->currentCmd());
    m_impl->renderingActive = false;
}

void CommandContext::bindPipeline(PipelineHandle pipeline) {
    AR_ASSERT(m_impl->recording, "CommandContext::bindPipeline requires active recording");
    if (m_impl->hasBoundPipeline && m_impl->boundPipeline == pipeline) {
        return;
    }
    const auto resolved = detail::RhiAccess::impl(*m_impl->pipelines).resolve(pipeline);
    AR_ASSERT(resolved.has_value(), "CommandContext::bindPipeline called with invalid handle");
    if (!resolved) {
        return;
    }
    m_impl->pin(resolved->retireId);
    m_impl->vulkan->table().vkCmdBindPipeline(
        m_impl->currentCmd(), resolved->bindPoint, resolved->pipeline);
    m_impl->boundPipeline = pipeline;
    m_impl->boundBindPoint = resolved->bindPoint;
    m_impl->hasBoundPipeline = true;
    m_impl->wantsGlobalBind = true;
    m_impl->ensureGlobalBoundFor(resolved->bindPoint);
}

void CommandContext::bindGlobalResources() {
    AR_ASSERT(m_impl->recording, "CommandContext::bindGlobalResources requires active recording");
    m_impl->wantsGlobalBind = true;
    if (m_impl->hasBoundPipeline) {
        m_impl->ensureGlobalBoundFor(m_impl->boundBindPoint);
    } else {
        const VkPipelineBindPoint defaultBp = (m_impl->queueType == QueueType::AsyncCompute)
                                                  ? VK_PIPELINE_BIND_POINT_COMPUTE
                                                  : VK_PIPELINE_BIND_POINT_GRAPHICS;
        m_impl->ensureGlobalBoundFor(defaultBp);
    }
}

void CommandContext::pushConstants(std::span<const std::byte> bytes, std::uint32_t offset) {
    AR_ASSERT(m_impl->recording, "CommandContext::pushConstants requires active recording");
    if (bytes.empty()) {
        return;
    }
    detail::RhiAccess::impl(*m_impl->binding).pushConstants(m_impl->currentCmd(), bytes, offset);
}

void CommandContext::setViewport(const Viewport& viewport) {
    AR_ASSERT(m_impl->recording, "CommandContext::setViewport requires active recording");
    const VkViewport vp{
        viewport.x,
        viewport.y,
        viewport.width,
        viewport.height,
        viewport.minDepth,
        viewport.maxDepth};
    m_impl->vulkan->table().vkCmdSetViewport(m_impl->currentCmd(), 0u, 1u, &vp);
}

void CommandContext::setScissor(const Rect2D& scissor) {
    AR_ASSERT(m_impl->recording, "CommandContext::setScissor requires active recording");
    const VkRect2D rc{
        {scissor.offset.x, scissor.offset.y}, {scissor.extent.width, scissor.extent.height}};
    m_impl->vulkan->table().vkCmdSetScissor(m_impl->currentCmd(), 0u, 1u, &rc);
}

void CommandContext::setDepthBias(float constantFactor, float clamp, float slopeFactor) {
    AR_ASSERT(m_impl->recording, "CommandContext::setDepthBias requires active recording");
    m_impl->vulkan->table().vkCmdSetDepthBias(
        m_impl->currentCmd(), constantFactor, clamp, slopeFactor);
}

void CommandContext::bindVertexBuffer(
    std::uint32_t binding, BufferHandle buffer, std::uint64_t offset) {
    AR_ASSERT(m_impl->recording, "CommandContext::bindVertexBuffer requires active recording");
    const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(buffer);
    AR_ASSERT(resolved.has_value(), "bindVertexBuffer called with invalid BufferHandle");
    if (!resolved) {
        return;
    }
    m_impl->pin(resolved->retireId);
    const VkDeviceSize vkOff = offset;
    m_impl->vulkan->table().vkCmdBindVertexBuffers(
        m_impl->currentCmd(), binding, 1u, &resolved->buffer, &vkOff);
}

void CommandContext::bindIndexBuffer(
    BufferHandle buffer, std::uint64_t offset, IndexType indexType) {
    AR_ASSERT(m_impl->recording, "CommandContext::bindIndexBuffer requires active recording");
    if (m_impl->boundIndexBuffer == buffer && m_impl->boundIndexOffset == offset &&
        m_impl->boundIndexType == indexType) {
        return;
    }
    const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(buffer);
    AR_ASSERT(resolved.has_value(), "bindIndexBuffer called with invalid BufferHandle");
    if (!resolved) {
        return;
    }
    m_impl->pin(resolved->retireId);
    m_impl->vulkan->table().vkCmdBindIndexBuffer(
        m_impl->currentCmd(),
        resolved->buffer,
        offset,
        indexType == IndexType::Uint16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    m_impl->boundIndexBuffer = buffer;
    m_impl->boundIndexOffset = offset;
    m_impl->boundIndexType = indexType;
}

void CommandContext::draw(
    std::uint32_t vertexCount,
    std::uint32_t instanceCount,
    std::uint32_t firstVertex,
    std::uint32_t firstInstance) {
    AR_ASSERT(m_impl->recording, "CommandContext::draw requires active recording");
    m_impl->vulkan->table().vkCmdDraw(
        m_impl->currentCmd(), vertexCount, instanceCount, firstVertex, firstInstance);
}

void CommandContext::drawIndexed(
    std::uint32_t indexCount,
    std::uint32_t instanceCount,
    std::uint32_t firstIndex,
    std::int32_t vertexOffset,
    std::uint32_t firstInstance) {
    AR_ASSERT(m_impl->recording, "CommandContext::drawIndexed requires active recording");
    m_impl->vulkan->table().vkCmdDrawIndexed(
        m_impl->currentCmd(), indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

void CommandContext::drawIndirect(
    BufferHandle buffer, std::uint64_t offset, std::uint32_t drawCount, std::uint32_t stride) {
    AR_ASSERT(m_impl->recording, "CommandContext::drawIndirect requires active recording");
    const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(buffer);
    if (!resolved) {
        return;
    }
    m_impl->pin(resolved->retireId);
    m_impl->vulkan->table().vkCmdDrawIndirect(
        m_impl->currentCmd(), resolved->buffer, offset, drawCount, stride);
}

void CommandContext::drawIndexedIndirect(
    BufferHandle buffer, std::uint64_t offset, std::uint32_t drawCount, std::uint32_t stride) {
    AR_ASSERT(m_impl->recording, "CommandContext::drawIndexedIndirect requires active recording");
    const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(buffer);
    if (!resolved) {
        return;
    }
    m_impl->pin(resolved->retireId);
    m_impl->vulkan->table().vkCmdDrawIndexedIndirect(
        m_impl->currentCmd(), resolved->buffer, offset, drawCount, stride);
}

void CommandContext::drawIndexedIndirectCount(
    BufferHandle buffer,
    std::uint64_t offset,
    BufferHandle countBuffer,
    std::uint64_t countOffset,
    std::uint32_t maxDrawCount,
    std::uint32_t stride) {
    AR_ASSERT(
        m_impl->recording, "CommandContext::drawIndexedIndirectCount requires active recording");
    const auto drawRes = detail::RhiAccess::impl(*m_impl->buffers).resolve(buffer);
    const auto cntRes = detail::RhiAccess::impl(*m_impl->buffers).resolve(countBuffer);
    if (!drawRes || !cntRes) {
        return;
    }
    m_impl->pin(drawRes->retireId);
    m_impl->pin(cntRes->retireId);
    m_impl->vulkan->table().vkCmdDrawIndexedIndirectCount(
        m_impl->currentCmd(),
        drawRes->buffer,
        offset,
        cntRes->buffer,
        countOffset,
        maxDrawCount,
        stride);
}

std::uint32_t CommandContext::recordedDispatchCount() const noexcept {
    return m_impl != nullptr ? m_impl->dispatchCount : 0u;
}

void CommandContext::dispatch(
    std::uint32_t groupCountX, std::uint32_t groupCountY, std::uint32_t groupCountZ) {
    AR_ASSERT(m_impl->recording, "CommandContext::dispatch requires active recording");
    m_impl->vulkan->table().vkCmdDispatch(
        m_impl->currentCmd(), groupCountX, groupCountY, groupCountZ);
    ++m_impl->dispatchCount;
}

void CommandContext::dispatchThreads(
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t depth,
    std::uint32_t groupSizeX,
    std::uint32_t groupSizeY,
    std::uint32_t groupSizeZ) {
    AR_ASSERT(
        groupSizeX > 0u && groupSizeY > 0u && groupSizeZ > 0u,
        "dispatchThreads requires positive workgroup dimensions");
    if (groupSizeX == 0u || groupSizeY == 0u || groupSizeZ == 0u || width == 0u || height == 0u ||
        depth == 0u) {
        return;
    }
    const std::uint32_t gx = computeDispatchGroupCount(width, groupSizeX);
    const std::uint32_t gy = computeDispatchGroupCount(height, groupSizeY);
    const std::uint32_t gz = computeDispatchGroupCount(depth, groupSizeZ);
    dispatch(gx, gy, gz);
}

void CommandContext::dispatchIndirect(BufferHandle buffer, std::uint64_t offset) {
    AR_ASSERT(m_impl->recording, "CommandContext::dispatchIndirect requires active recording");
    const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(buffer);
    if (!resolved) {
        return;
    }
    m_impl->pin(resolved->retireId);
    m_impl->vulkan->table().vkCmdDispatchIndirect(m_impl->currentCmd(), resolved->buffer, offset);
    ++m_impl->dispatchCount;
}

void CommandContext::copyBuffer(
    BufferHandle src, BufferHandle dst, std::span<const BufferCopyRegion> regions) {
    AR_ASSERT(m_impl->recording, "CommandContext::copyBuffer requires active recording");
    if (regions.empty()) {
        return;
    }
    const auto srcRes = detail::RhiAccess::impl(*m_impl->buffers).resolve(src);
    const auto dstRes = detail::RhiAccess::impl(*m_impl->buffers).resolve(dst);
    if (!srcRes || !dstRes) {
        return;
    }
    m_impl->pin(srcRes->retireId);
    m_impl->pin(dstRes->retireId);

    std::vector<VkBufferCopy2> vkRegs;
    vkRegs.reserve(regions.size());
    for (const auto& r : regions) {
        VkBufferCopy2 vc{VK_STRUCTURE_TYPE_BUFFER_COPY_2};
        vc.srcOffset = r.srcOffset;
        vc.dstOffset = r.dstOffset;
        vc.size = r.size;
        vkRegs.push_back(vc);
    }
    VkCopyBufferInfo2 ci{VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2};
    ci.srcBuffer = srcRes->buffer;
    ci.dstBuffer = dstRes->buffer;
    ci.regionCount = static_cast<std::uint32_t>(vkRegs.size());
    ci.pRegions = vkRegs.data();
    m_impl->vulkan->table().vkCmdCopyBuffer2(m_impl->currentCmd(), &ci);
}

void CommandContext::copyBufferToImage(
    BufferHandle src,
    ImageHandle dst,
    ImageLayout dstLayout,
    std::span<const BufferImageCopyRegion> regions) {
    AR_ASSERT(m_impl->recording, "CommandContext::copyBufferToImage requires active recording");
    if (regions.empty()) {
        return;
    }
    const auto srcRes = detail::RhiAccess::impl(*m_impl->buffers).resolve(src);
    const auto dstRes = detail::RhiAccess::impl(*m_impl->images).resolveImage(dst);
    if (!srcRes || !dstRes) {
        return;
    }
    m_impl->pin(srcRes->retireId);
    m_impl->pin(dstRes->retireId);

    std::vector<VkBufferImageCopy2> vkRegs;
    vkRegs.reserve(regions.size());
    for (const auto& r : regions) {
        VkBufferImageCopy2 vc{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
        vc.bufferOffset = r.bufferOffset;
        vc.bufferRowLength = r.bufferRowLength;
        vc.bufferImageHeight = r.bufferImageHeight;
        vc.imageSubresource = {
            detail::toVkImageAspect(r.aspect), r.mipLevel, r.baseArrayLayer, r.layerCount};
        vc.imageOffset = {r.imageOffset.x, r.imageOffset.y, r.imageOffset.z};
        vc.imageExtent = {r.imageExtent.width, r.imageExtent.height, r.imageExtent.depth};
        vkRegs.push_back(vc);
    }
    VkCopyBufferToImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2};
    ci.srcBuffer = srcRes->buffer;
    ci.dstImage = dstRes->image;
    ci.dstImageLayout = detail::toVkImageLayout(dstLayout);
    ci.regionCount = static_cast<std::uint32_t>(vkRegs.size());
    ci.pRegions = vkRegs.data();
    m_impl->vulkan->table().vkCmdCopyBufferToImage2(m_impl->currentCmd(), &ci);
}

void CommandContext::copyImageToBuffer(
    ImageHandle src,
    ImageLayout srcLayout,
    BufferHandle dst,
    std::span<const BufferImageCopyRegion> regions) {
    AR_ASSERT(m_impl->recording, "CommandContext::copyImageToBuffer requires active recording");
    if (regions.empty()) {
        return;
    }
    const auto srcRes = detail::RhiAccess::impl(*m_impl->images).resolveImage(src);
    const auto dstRes = detail::RhiAccess::impl(*m_impl->buffers).resolve(dst);
    if (!srcRes || !dstRes) {
        return;
    }
    m_impl->pin(srcRes->retireId);
    m_impl->pin(dstRes->retireId);

    std::vector<VkBufferImageCopy2> vkRegs;
    vkRegs.reserve(regions.size());
    for (const auto& r : regions) {
        VkBufferImageCopy2 vc{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
        vc.bufferOffset = r.bufferOffset;
        vc.bufferRowLength = r.bufferRowLength;
        vc.bufferImageHeight = r.bufferImageHeight;
        vc.imageSubresource = {
            detail::toVkImageAspect(r.aspect), r.mipLevel, r.baseArrayLayer, r.layerCount};
        vc.imageOffset = {r.imageOffset.x, r.imageOffset.y, r.imageOffset.z};
        vc.imageExtent = {r.imageExtent.width, r.imageExtent.height, r.imageExtent.depth};
        vkRegs.push_back(vc);
    }
    VkCopyImageToBufferInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2};
    ci.srcImage = srcRes->image;
    ci.srcImageLayout = detail::toVkImageLayout(srcLayout);
    ci.dstBuffer = dstRes->buffer;
    ci.regionCount = static_cast<std::uint32_t>(vkRegs.size());
    ci.pRegions = vkRegs.data();
    m_impl->vulkan->table().vkCmdCopyImageToBuffer2(m_impl->currentCmd(), &ci);
}

void CommandContext::copyImage(
    ImageHandle src,
    ImageLayout srcLayout,
    ImageHandle dst,
    ImageLayout dstLayout,
    std::span<const ImageCopyRegion> regions) {
    AR_ASSERT(m_impl->recording, "CommandContext::copyImage requires active recording");
    if (regions.empty()) {
        return;
    }
    const auto srcRes = detail::RhiAccess::impl(*m_impl->images).resolveImage(src);
    const auto dstRes = detail::RhiAccess::impl(*m_impl->images).resolveImage(dst);
    if (!srcRes || !dstRes) {
        return;
    }
    m_impl->pin(srcRes->retireId);
    m_impl->pin(dstRes->retireId);

    std::vector<VkImageCopy2> vkRegs;
    vkRegs.reserve(regions.size());
    for (const auto& r : regions) {
        VkImageCopy2 vc{VK_STRUCTURE_TYPE_IMAGE_COPY_2};
        vc.srcSubresource = {
            detail::toVkImageAspect(r.srcAspect),
            r.srcMipLevel,
            r.srcBaseArrayLayer,
            r.srcLayerCount};
        vc.srcOffset = {r.srcOffset.x, r.srcOffset.y, r.srcOffset.z};
        vc.dstSubresource = {
            detail::toVkImageAspect(r.dstAspect),
            r.dstMipLevel,
            r.dstBaseArrayLayer,
            r.dstLayerCount};
        vc.dstOffset = {r.dstOffset.x, r.dstOffset.y, r.dstOffset.z};
        vc.extent = {r.extent.width, r.extent.height, r.extent.depth};
        vkRegs.push_back(vc);
    }
    VkCopyImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2};
    ci.srcImage = srcRes->image;
    ci.srcImageLayout = detail::toVkImageLayout(srcLayout);
    ci.dstImage = dstRes->image;
    ci.dstImageLayout = detail::toVkImageLayout(dstLayout);
    ci.regionCount = static_cast<std::uint32_t>(vkRegs.size());
    ci.pRegions = vkRegs.data();
    m_impl->vulkan->table().vkCmdCopyImage2(m_impl->currentCmd(), &ci);
}

void CommandContext::blitImage(
    ImageHandle src,
    ImageLayout srcLayout,
    ImageHandle dst,
    ImageLayout dstLayout,
    std::span<const ImageBlitRegion> regions,
    Filter filter) {
    AR_ASSERT(m_impl->recording, "CommandContext::blitImage requires active recording");
    if (regions.empty()) {
        return;
    }
    const auto srcRes = detail::RhiAccess::impl(*m_impl->images).resolveImage(src);
    const auto dstRes = detail::RhiAccess::impl(*m_impl->images).resolveImage(dst);
    if (!srcRes || !dstRes) {
        return;
    }
    m_impl->pin(srcRes->retireId);
    m_impl->pin(dstRes->retireId);

    std::vector<VkImageBlit2> vkRegs;
    vkRegs.reserve(regions.size());
    for (const auto& r : regions) {
        VkImageBlit2 vb{VK_STRUCTURE_TYPE_IMAGE_BLIT_2};
        vb.srcSubresource = {
            detail::toVkImageAspect(r.srcAspect),
            r.srcMipLevel,
            r.srcBaseArrayLayer,
            r.srcLayerCount};
        vb.srcOffsets[0] = {r.srcOffsets[0].x, r.srcOffsets[0].y, r.srcOffsets[0].z};
        vb.srcOffsets[1] = {r.srcOffsets[1].x, r.srcOffsets[1].y, r.srcOffsets[1].z};
        vb.dstSubresource = {
            detail::toVkImageAspect(r.dstAspect),
            r.dstMipLevel,
            r.dstBaseArrayLayer,
            r.dstLayerCount};
        vb.dstOffsets[0] = {r.dstOffsets[0].x, r.dstOffsets[0].y, r.dstOffsets[0].z};
        vb.dstOffsets[1] = {r.dstOffsets[1].x, r.dstOffsets[1].y, r.dstOffsets[1].z};
        vkRegs.push_back(vb);
    }
    VkBlitImageInfo2 bi{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2};
    bi.srcImage = srcRes->image;
    bi.srcImageLayout = detail::toVkImageLayout(srcLayout);
    bi.dstImage = dstRes->image;
    bi.dstImageLayout = detail::toVkImageLayout(dstLayout);
    bi.regionCount = static_cast<std::uint32_t>(vkRegs.size());
    bi.pRegions = vkRegs.data();
    bi.filter = detail::toVkFilter(filter);
    m_impl->vulkan->table().vkCmdBlitImage2(m_impl->currentCmd(), &bi);
}

void CommandContext::fillBuffer(
    BufferHandle dst, std::uint64_t offset, std::uint64_t size, std::uint32_t data) {
    AR_ASSERT(m_impl->recording, "CommandContext::fillBuffer requires active recording");
    const auto dstRes = detail::RhiAccess::impl(*m_impl->buffers).resolve(dst);
    if (!dstRes) {
        return;
    }
    m_impl->pin(dstRes->retireId);
    m_impl->vulkan->table().vkCmdFillBuffer(
        m_impl->currentCmd(),
        dstRes->buffer,
        offset,
        size == kWholeSize ? VK_WHOLE_SIZE : size,
        data);
}

void CommandContext::clearColorImage(
    ImageHandle dst,
    ImageLayout layout,
    const ClearColorValue& color,
    const SubresourceRange& range) {
    AR_ASSERT(m_impl->recording, "CommandContext::clearColorImage requires active recording");
    const auto dstRes = detail::RhiAccess::impl(*m_impl->images).resolveImage(dst);
    if (!dstRes) {
        return;
    }
    m_impl->pin(dstRes->retireId);
    VkClearColorValue cv{};
    cv.float32[0] = color.rgba[0];
    cv.float32[1] = color.rgba[1];
    cv.float32[2] = color.rgba[2];
    cv.float32[3] = color.rgba[3];
    const VkImageSubresourceRange vkRange = toVkSubresourceRange(range, dstRes->info);
    m_impl->vulkan->table().vkCmdClearColorImage(
        m_impl->currentCmd(), dstRes->image, detail::toVkImageLayout(layout), &cv, 1u, &vkRange);
}

void CommandContext::generateMipmaps(
    ImageHandle image, ImageLayout currentMip0Layout, ImageLayout finalLayout) {
    AR_ASSERT(m_impl->recording, "CommandContext::generateMipmaps requires active recording");
    const auto res = detail::RhiAccess::impl(*m_impl->images).resolveImage(image);
    if (!res || res->info.mipLevels == 0u) {
        return;
    }
    const ImageInfo& info = res->info;
    const ImageAspect aspect = defaultAspectForFormat(info.format);

    if (info.mipLevels == 1u) {
        const ImageBarrier single{
            image,
            SubresourceRange{aspect, 0u, 1u, 0u, info.arrayLayers},
            currentMip0Layout,
            finalLayout,
            PipelineStage::AllCommands,
            AccessFlags::MemoryWrite,
            PipelineStage::AllCommands,
            AccessFlags::ShaderSampledRead | AccessFlags::TransferRead};
        barrier({}, std::span{&single, 1u});
        return;
    }

    // 1. Transition mip 0 -> TransferSrc
    {
        const ImageBarrier mip0ToSrc{
            image,
            SubresourceRange{aspect, 0u, 1u, 0u, info.arrayLayers},
            currentMip0Layout,
            ImageLayout::TransferSrc,
            PipelineStage::AllCommands,
            AccessFlags::MemoryWrite,
            PipelineStage::Blit,
            AccessFlags::TransferRead};
        barrier({}, std::span{&mip0ToSrc, 1u});
    }

    std::int32_t mipW = static_cast<std::int32_t>(info.width);
    std::int32_t mipH = static_cast<std::int32_t>(info.height);
    std::int32_t mipD = static_cast<std::int32_t>(info.depth);

    for (std::uint32_t mip = 1u; mip < info.mipLevels; ++mip) {
        const std::int32_t nextW = (std::max)(1, mipW / 2);
        const std::int32_t nextH = (std::max)(1, mipH / 2);
        const std::int32_t nextD = (std::max)(1, mipD / 2);

        const ImageBarrier dstToTransferDst{
            image,
            SubresourceRange{aspect, mip, 1u, 0u, info.arrayLayers},
            ImageLayout::Undefined,
            ImageLayout::TransferDst,
            PipelineStage::None,
            AccessFlags::None,
            PipelineStage::Blit,
            AccessFlags::TransferWrite};
        barrier({}, std::span{&dstToTransferDst, 1u});

        ImageBlitRegion blit{};
        blit.srcAspect = aspect;
        blit.srcMipLevel = mip - 1u;
        blit.srcBaseArrayLayer = 0u;
        blit.srcLayerCount = info.arrayLayers;
        blit.srcOffsets = {Offset3D{0, 0, 0}, Offset3D{mipW, mipH, mipD}};
        blit.dstAspect = aspect;
        blit.dstMipLevel = mip;
        blit.dstBaseArrayLayer = 0u;
        blit.dstLayerCount = info.arrayLayers;
        blit.dstOffsets = {Offset3D{0, 0, 0}, Offset3D{nextW, nextH, nextD}};
        blitImage(
            image,
            ImageLayout::TransferSrc,
            image,
            ImageLayout::TransferDst,
            std::span{&blit, 1u},
            Filter::Linear);

        const ImageBarrier dstToTransferSrc{
            image,
            SubresourceRange{aspect, mip, 1u, 0u, info.arrayLayers},
            ImageLayout::TransferDst,
            ImageLayout::TransferSrc,
            PipelineStage::Blit,
            AccessFlags::TransferWrite,
            PipelineStage::Blit,
            AccessFlags::TransferRead};
        barrier({}, std::span{&dstToTransferSrc, 1u});

        mipW = nextW;
        mipH = nextH;
        mipD = nextD;
    }

    // Transition all mip levels from TransferSrc -> finalLayout.
    const ImageBarrier allToFinal{
        image,
        SubresourceRange{aspect, 0u, info.mipLevels, 0u, info.arrayLayers},
        ImageLayout::TransferSrc,
        finalLayout,
        PipelineStage::Blit,
        AccessFlags::TransferRead,
        PipelineStage::AllCommands,
        AccessFlags::ShaderSampledRead | AccessFlags::TransferRead};
    barrier({}, std::span{&allToFinal, 1u});
}

void CommandContext::beginDebugLabel(std::string_view name, std::array<float, 4> rgba) {
    AR_ASSERT(m_impl->recording, "CommandContext::beginDebugLabel requires active recording");
    const auto fn = m_impl->vulkan->debugDispatch().cmdBeginLabel;
    if (fn == nullptr || name.empty()) {
        return;
    }
    const std::string nullTerminated(name);
    VkDebugUtilsLabelEXT label{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
    label.pLabelName = nullTerminated.c_str();
    label.color[0] = rgba[0];
    label.color[1] = rgba[1];
    label.color[2] = rgba[2];
    label.color[3] = rgba[3];
    fn(m_impl->currentCmd(), &label);
}

void CommandContext::endDebugLabel() {
    AR_ASSERT(m_impl->recording, "CommandContext::endDebugLabel requires active recording");
    const auto fn = m_impl->vulkan->debugDispatch().cmdEndLabel;
    if (fn == nullptr) {
        return;
    }
    fn(m_impl->currentCmd());
}

void CommandContext::insertDebugLabel(std::string_view name, std::array<float, 4> rgba) {
    AR_ASSERT(m_impl->recording, "CommandContext::insertDebugLabel requires active recording");
    const auto fn = m_impl->vulkan->debugDispatch().cmdInsertLabel;
    if (fn == nullptr || name.empty()) {
        return;
    }
    const std::string nullTerminated(name);
    VkDebugUtilsLabelEXT label{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
    label.pLabelName = nullTerminated.c_str();
    label.color[0] = rgba[0];
    label.color[1] = rgba[1];
    label.color[2] = rgba[2];
    label.color[3] = rgba[3];
    fn(m_impl->currentCmd(), &label);
}

void CommandContext::beginGpuPass(core::NameId passName, std::string_view debugName) {
    AR_ASSERT(m_impl->recording, "CommandContext::beginGpuPass requires active recording");
    if (m_impl->queueType != QueueType::Graphics || m_impl->timestamps == nullptr ||
        !m_impl->timestamps->supported() || m_impl->activePassOpen) {
        return;
    }
    if (!m_impl->tsRecording.has_value()) {
        m_impl->tsRecording =
            m_impl->timestamps->acquireForRecording(m_impl->queues->completedValues());
        if (!m_impl->tsRecording.has_value()) {
            return;
        }
    }
    auto& ts = *m_impl->tsRecording;
    if (!ts.poolResetEmitted) {
        m_impl->vulkan->table().vkCmdResetQueryPool(
            m_impl->currentCmd(), ts.queryPool, 0u, detail::kTimestampQueriesPerPool);
        ts.poolResetEmitted = true;
    }
    if (ts.nextQuery + 2u > detail::kTimestampQueriesPerPool) {
        ts.overflowed = true;
        return;
    }
    const std::uint32_t beginQ = ts.nextQuery;
    const std::uint32_t endQ = ts.nextQuery + 1u;
    ts.nextQuery += 2u;
    m_impl->vulkan->table().vkCmdWriteTimestamp2(
        m_impl->currentCmd(), VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, ts.queryPool, beginQ);
    m_impl->openPassIndex = static_cast<std::uint32_t>(ts.passes.size());
    ts.passes.push_back(detail::RecordedPassSpan{passName, std::string(debugName), beginQ, endQ});
    m_impl->activePassOpen = true;
}

void CommandContext::endGpuPass() {
    AR_ASSERT(m_impl->recording, "CommandContext::endGpuPass requires active recording");
    if (!m_impl->activePassOpen || !m_impl->tsRecording.has_value()) {
        return;
    }
    auto& ts = *m_impl->tsRecording;
    const std::uint32_t endQ = ts.passes[m_impl->openPassIndex].endQuery;
    m_impl->vulkan->table().vkCmdWriteTimestamp2(
        m_impl->currentCmd(), VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, ts.queryPool, endQ);
    m_impl->activePassOpen = false;
}

} // namespace ar::rhi
