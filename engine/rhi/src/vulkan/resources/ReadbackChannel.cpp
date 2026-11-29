#include "vulkan/resources/ReadbackChannel.h"

#include <algorithm>
#include <utility>

#include "vulkan/VulkanResult.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/resources/BufferStore.h"
#include "vulkan/resources/ImageStore.h"

namespace ar::rhi {

namespace {

core::Error readbackError(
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

std::unique_ptr<ReadbackChannel> ReadbackChannel::Impl::create(
    const detail::VulkanDevice& vulkan,
    QueueScheduler& queues,
    RetireQueue& retireQueue,
    BufferStore& buffers,
    ImageStore& images) {
    auto impl = std::make_unique<ReadbackChannel::Impl>();
    impl->vulkan = &vulkan;
    impl->queues = &queues;
    impl->retireQueue = &retireQueue;
    impl->buffers = &buffers;
    impl->images = &images;
    return std::make_unique<ReadbackChannel>(std::move(impl));
}

ReadbackChannel::Impl::~Impl() {
    shutdown(queues != nullptr && queues->isDeviceLost());
}

void ReadbackChannel::Impl::shutdown(bool abandoned) noexcept {
    if (buffers != nullptr) {
        pool.forEach([this](ReadbackHandle, Entry& entry) {
            if (entry.stagingBuffer.valid() && buffers->isValid(entry.stagingBuffer)) {
                static_cast<void>(buffers->destroy(entry.stagingBuffer));
            }
        });
    }
    pool.clear();
    if (vulkan != nullptr && vulkan->vkDevice() != VK_NULL_HANDLE && !abandoned &&
        vulkan->table().vkDestroyCommandPool != nullptr) {
        for (CmdSlot& slot : cmdSlots) {
            if (slot.pool != VK_NULL_HANDLE) {
                vulkan->table().vkDestroyCommandPool(vulkan->vkDevice(), slot.pool, nullptr);
            }
        }
    }
    cmdSlots.clear();
}

std::expected<ReadbackChannel::Impl::CmdSlot*, core::Error>
ReadbackChannel::Impl::acquireCmdSlot() {
    const auto completed = queues->completedValues();
    for (CmdSlot& slot : cmdSlots) {
        if (!slot.inUseUntil.valid() ||
            completed[slot.inUseUntil.queueId] >= slot.inUseUntil.value) {
            const VkResult res =
                vulkan->table().vkResetCommandPool(vulkan->vkDevice(), slot.pool, 0u);
            if (res != VK_SUCCESS) {
                return std::unexpected(readbackError(
                    core::ErrorCategory::OutputFailed,
                    core::ErrorStage::Output,
                    "vkResetCommandPool (Readback) failed",
                    vkOrigin(res)));
            }
            slot.inUseUntil = {};
            return &slot;
        }
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pci.queueFamilyIndex = queues->queueInfo(QueueType::Graphics).familyIndex;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkResult res = vulkan->table().vkCreateCommandPool(vulkan->vkDevice(), &pci, nullptr, &cmdPool);
    if (res != VK_SUCCESS) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Output,
            "vkCreateCommandPool (Readback) failed",
            vkOrigin(res)));
    }

    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = cmdPool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1u;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    res = vulkan->table().vkAllocateCommandBuffers(vulkan->vkDevice(), &ai, &cmd);
    if (res != VK_SUCCESS) {
        vulkan->table().vkDestroyCommandPool(vulkan->vkDevice(), cmdPool, nullptr);
        return std::unexpected(readbackError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Output,
            "vkAllocateCommandBuffers (Readback) failed",
            vkOrigin(res)));
    }

    cmdSlots.push_back(CmdSlot{cmdPool, cmd, {}});
    return &cmdSlots.back();
}

ReadbackChannel::ReadbackChannel(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

ReadbackChannel::~ReadbackChannel() = default;

std::expected<ReadbackHandle, core::Error> ReadbackChannel::readbackBuffer(
    BufferHandle srcBuffer,
    std::uint64_t offset,
    std::uint64_t size,
    std::span<const QueueWait> waits) {
    m_impl->ownerThread.assertOwnerThread();
    const auto srcResolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(srcBuffer);
    if (!srcResolved.has_value()) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ReadbackChannel::readbackBuffer invalid source BufferHandle"));
    }
    if (size == 0u || offset > srcResolved->info.size || size > srcResolved->info.size - offset) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ReadbackChannel::readbackBuffer range invalid"));
    }

    BufferDesc dstDesc;
    dstDesc.size = size;
    dstDesc.usage = BufferUsage::TransferDst;
    dstDesc.memory = MemoryDomain::GpuToCpu;
    dstDesc.debugName = "ReadbackBufferSlot";
    auto dstHandle = m_impl->buffers->create(dstDesc);
    if (!dstHandle) {
        return std::unexpected(std::move(dstHandle.error()));
    }
    const auto dstResolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(*dstHandle);

    auto slotRes = m_impl->acquireCmdSlot();
    if (!slotRes) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(std::move(slotRes.error()));
    }
    Impl::CmdSlot* slot = *slotRes;

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult res = m_impl->vulkan->table().vkBeginCommandBuffer(slot->cmd, &bi);
    if (res != VK_SUCCESS) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(readbackError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkBeginCommandBuffer (Readback) failed",
            vkOrigin(res)));
    }

    VkMemoryBarrier2 pre{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    pre.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    pre.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    pre.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    pre.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    preDep.memoryBarrierCount = 1u;
    preDep.pMemoryBarriers = &pre;
    m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &preDep);

    VkBufferCopy region{};
    region.srcOffset = offset;
    region.dstOffset = 0u;
    region.size = size;
    m_impl->vulkan->table().vkCmdCopyBuffer(
        slot->cmd, srcResolved->buffer, dstResolved->buffer, 1u, &region);

    VkMemoryBarrier2 post{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    post.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    post.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    post.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    post.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    postDep.memoryBarrierCount = 1u;
    postDep.pMemoryBarriers = &post;
    m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &postDep);

    res = m_impl->vulkan->table().vkEndCommandBuffer(slot->cmd);
    if (res != VK_SUCCESS) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(readbackError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkEndCommandBuffer (Readback) failed",
            vkOrigin(res)));
    }

    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = slot->cmd;
    auto submitted = detail::RhiAccess::impl(*m_impl->queues)
                         .submitCommands(QueueType::Graphics, std::span{&cbi, 1u}, waits);
    if (!submitted) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(std::move(submitted.error()));
    }

    slot->inUseUntil = *submitted;
    m_impl->retireQueue->recordUse(srcResolved->retireId, *submitted);
    m_impl->retireQueue->recordUse(dstResolved->retireId, *submitted);

    const ReadbackHandle handle = m_impl->pool.create(Impl::Entry{*dstHandle, size, *submitted});
    if (!handle.valid()) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(readbackError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Output,
            "ReadbackChannel slot pool exhausted"));
    }
    return handle;
}

std::expected<ReadbackHandle, core::Error> ReadbackChannel::readbackImage(
    ImageHandle srcImage, const ImageReadbackDesc& desc, std::span<const QueueWait> waits) {
    m_impl->ownerThread.assertOwnerThread();
    const auto srcResolved = detail::RhiAccess::impl(*m_impl->images).resolveImage(srcImage);
    if (!srcResolved.has_value()) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ReadbackChannel::readbackImage invalid source ImageHandle"));
    }
    if (desc.mipLevel >= srcResolved->info.mipLevels ||
        desc.arrayLayer >= srcResolved->info.arrayLayers) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ReadbackChannel::readbackImage mipLevel or arrayLayer out of range"));
    }

    const std::uint32_t mipW = (std::max)(1u, srcResolved->info.width >> desc.mipLevel);
    const std::uint32_t mipH = (std::max)(1u, srcResolved->info.height >> desc.mipLevel);
    const Extent2D ext{
        desc.extent.width == 0u ? mipW : desc.extent.width,
        desc.extent.height == 0u ? mipH : desc.extent.height};
    if (ext.width > mipW || ext.height > mipH) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ReadbackChannel::readbackImage extent exceeds mip dimensions"));
    }
    const std::uint32_t bpp = formatBytesPerPixel(srcResolved->info.format);
    if (bpp == 0u) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ReadbackChannel::readbackImage unsupported pixel format"));
    }
    const std::uint64_t byteSize =
        static_cast<std::uint64_t>(ext.width) * static_cast<std::uint64_t>(ext.height) * bpp;

    ImageLayout layout = desc.currentLayout;
    if (layout == ImageLayout::Undefined) {
        if (const auto tracked = m_impl->images->querySubresourceState(
                srcImage, desc.aspect, desc.mipLevel, desc.arrayLayer);
            tracked.has_value()) {
            layout = tracked->layout;
        }
    }
    if (layout == ImageLayout::Undefined) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "ReadbackChannel::readbackImage image subresource layout is Undefined"));
    }

    BufferDesc dstDesc;
    dstDesc.size = byteSize;
    dstDesc.usage = BufferUsage::TransferDst;
    dstDesc.memory = MemoryDomain::GpuToCpu;
    dstDesc.debugName = "ReadbackImageSlot";
    auto dstHandle = m_impl->buffers->create(dstDesc);
    if (!dstHandle) {
        return std::unexpected(std::move(dstHandle.error()));
    }
    const auto dstResolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(*dstHandle);

    auto slotRes = m_impl->acquireCmdSlot();
    if (!slotRes) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(std::move(slotRes.error()));
    }
    Impl::CmdSlot* slot = *slotRes;

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult res = m_impl->vulkan->table().vkBeginCommandBuffer(slot->cmd, &bi);
    if (res != VK_SUCCESS) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(readbackError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkBeginCommandBuffer (Image Readback) failed",
            vkOrigin(res)));
    }

    const VkImageLayout vkOldLayout = detail::toVkImageLayout(layout);
    VkImageSubresourceRange vkRange{};
    vkRange.aspectMask = detail::toVkImageAspect(desc.aspect);
    vkRange.baseMipLevel = desc.mipLevel;
    vkRange.levelCount = 1u;
    vkRange.baseArrayLayer = desc.arrayLayer;
    vkRange.layerCount = 1u;

    if (vkOldLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        VkImageMemoryBarrier2 toSrc{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        toSrc.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        toSrc.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
        toSrc.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        toSrc.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        toSrc.oldLayout = vkOldLayout;
        toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.image = srcResolved->image;
        toSrc.subresourceRange = vkRange;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1u;
        dep.pImageMemoryBarriers = &toSrc;
        m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &dep);
    }

    VkBufferImageCopy copy{};
    copy.bufferOffset = 0u;
    copy.bufferRowLength = 0u;
    copy.bufferImageHeight = 0u;
    copy.imageSubresource.aspectMask = detail::toVkImageAspect(desc.aspect);
    copy.imageSubresource.mipLevel = desc.mipLevel;
    copy.imageSubresource.baseArrayLayer = desc.arrayLayer;
    copy.imageSubresource.layerCount = 1u;
    copy.imageOffset = VkOffset3D{0, 0, 0};
    copy.imageExtent = VkExtent3D{ext.width, ext.height, 1u};
    m_impl->vulkan->table().vkCmdCopyImageToBuffer(
        slot->cmd,
        srcResolved->image,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        dstResolved->buffer,
        1u,
        &copy);

    VkMemoryBarrier2 hostBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    hostBarrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    hostBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    hostBarrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    hostBarrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;

    VkImageMemoryBarrier2 restore{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    postDep.memoryBarrierCount = 1u;
    postDep.pMemoryBarriers = &hostBarrier;
    if (vkOldLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        restore.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        restore.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        restore.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        restore.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        restore.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        restore.newLayout = vkOldLayout;
        restore.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        restore.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        restore.image = srcResolved->image;
        restore.subresourceRange = vkRange;
        postDep.imageMemoryBarrierCount = 1u;
        postDep.pImageMemoryBarriers = &restore;
    }
    m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &postDep);

    res = m_impl->vulkan->table().vkEndCommandBuffer(slot->cmd);
    if (res != VK_SUCCESS) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(readbackError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkEndCommandBuffer (Image Readback) failed",
            vkOrigin(res)));
    }

    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = slot->cmd;
    auto submitted = detail::RhiAccess::impl(*m_impl->queues)
                         .submitCommands(QueueType::Graphics, std::span{&cbi, 1u}, waits);
    if (!submitted) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(std::move(submitted.error()));
    }

    slot->inUseUntil = *submitted;
    if (srcResolved->retireId != kInvalidRetireRecordId) {
        m_impl->retireQueue->recordUse(srcResolved->retireId, *submitted);
    }
    m_impl->retireQueue->recordUse(dstResolved->retireId, *submitted);

    const ReadbackHandle handle =
        m_impl->pool.create(Impl::Entry{*dstHandle, byteSize, *submitted});
    if (!handle.valid()) {
        static_cast<void>(m_impl->buffers->destroy(*dstHandle));
        return std::unexpected(readbackError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Output,
            "ReadbackChannel slot pool exhausted"));
    }
    return handle;
}

std::expected<std::optional<std::vector<std::byte>>, core::Error>
ReadbackChannel::poll(ReadbackHandle handle) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ReadbackHandle is invalid or already consumed"));
    }

    auto ready = m_impl->queues->isComplete(entry->syncPoint);
    if (!ready) {
        return std::unexpected(std::move(ready.error()));
    }
    if (!*ready) {
        return std::optional<std::vector<std::byte>>{std::nullopt};
    }

    std::vector<std::byte> payload(static_cast<std::size_t>(entry->byteSize));
    auto readRes = m_impl->buffers->read(entry->stagingBuffer, 0u, payload);
    const BufferHandle staging = entry->stagingBuffer;
    static_cast<void>(m_impl->pool.destroy(handle));
    static_cast<void>(m_impl->buffers->destroy(staging));
    if (!readRes) {
        return std::unexpected(std::move(readRes.error()));
    }
    return std::optional<std::vector<std::byte>>{std::move(payload)};
}

std::expected<std::vector<std::byte>, core::Error>
ReadbackChannel::wait(ReadbackHandle handle, std::uint64_t timeoutNs) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ReadbackHandle is invalid or already consumed"));
    }
    const SyncPoint sp = entry->syncPoint;
    if (auto waited = m_impl->queues->wait(sp, timeoutNs); !waited) {
        return std::unexpected(std::move(waited.error()));
    }

    // Re-fetch after wait
    entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr) {
        return std::unexpected(readbackError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "ReadbackHandle disappeared during wait"));
    }
    std::vector<std::byte> payload(static_cast<std::size_t>(entry->byteSize));
    auto readRes = m_impl->buffers->read(entry->stagingBuffer, 0u, payload);
    const BufferHandle staging = entry->stagingBuffer;
    static_cast<void>(m_impl->pool.destroy(handle));
    static_cast<void>(m_impl->buffers->destroy(staging));
    if (!readRes) {
        return std::unexpected(std::move(readRes.error()));
    }
    return payload;
}

void ReadbackChannel::release(ReadbackHandle handle) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr) {
        return;
    }
    const BufferHandle staging = entry->stagingBuffer;
    static_cast<void>(m_impl->pool.destroy(handle));
    static_cast<void>(m_impl->buffers->destroy(staging));
}

bool ReadbackChannel::isPending(ReadbackHandle handle) const noexcept {
    return m_impl->pool.tryGet(handle) != nullptr;
}

std::size_t ReadbackChannel::pendingCount() const noexcept {
    return m_impl->pool.size();
}

} // namespace ar::rhi
