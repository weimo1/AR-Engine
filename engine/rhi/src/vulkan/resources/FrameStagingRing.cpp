#include "vulkan/resources/FrameStagingRing.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

#include "vulkan/VulkanResult.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/resources/BufferStore.h"

namespace ar::rhi {

namespace {

core::Error stagingError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult result) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)};
}

constexpr bool isPowerOfTwo(std::uint64_t value) noexcept {
    return value != 0u && (value & (value - 1u)) == 0u;
}

std::optional<std::uint64_t> checkedAlignUp(std::uint64_t value, std::uint64_t alignment) noexcept {
    if (!isPowerOfTwo(alignment)) {
        return std::nullopt;
    }
    const std::uint64_t mask = alignment - 1u;
    if (value > (std::numeric_limits<std::uint64_t>::max)() - mask) {
        return std::nullopt;
    }
    return (value + mask) & ~mask;
}

} // namespace

std::expected<std::unique_ptr<FrameStagingRing>, core::Error> FrameStagingRing::Impl::create(
    const detail::VulkanDevice& vulkan,
    QueueScheduler& queues,
    RetireQueue& retireQueue,
    BufferStore& buffers,
    std::uint64_t capacityBytes) {
    if (capacityBytes < 256u) {
        return std::unexpected(stagingError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "FrameStagingRing capacityBytes must be >= 256"));
    }

    BufferDesc desc;
    desc.size = capacityBytes;
    desc.usage = BufferUsage::TransferSrc;
    desc.memory = MemoryDomain::CpuToGpu;
    desc.debugName = "FrameStagingRing";
    auto buf = buffers.create(desc);
    if (!buf) {
        return std::unexpected(std::move(buf.error()));
    }

    auto impl = std::make_unique<FrameStagingRing::Impl>();
    impl->vulkan = &vulkan;
    impl->queues = &queues;
    impl->retireQueue = &retireQueue;
    impl->buffers = &buffers;
    impl->ringBuffer = *buf;
    impl->capacity = capacityBytes;
    return std::make_unique<FrameStagingRing>(std::move(impl));
}

FrameStagingRing::Impl::~Impl() {
    destroyCommandPools(queues != nullptr && queues->isDeviceLost());
    if (buffers != nullptr && ringBuffer.valid() && buffers->isValid(ringBuffer)) {
        static_cast<void>(buffers->destroy(ringBuffer));
    }
}

void FrameStagingRing::Impl::destroyCommandPools(bool abandoned) noexcept {
    if (vulkan == nullptr || vulkan->vkDevice() == VK_NULL_HANDLE) {
        cmdSlots.clear();
        return;
    }
    if (!abandoned && vulkan->table().vkDestroyCommandPool != nullptr) {
        for (CmdSlot& slot : cmdSlots) {
            if (slot.pool != VK_NULL_HANDLE) {
                vulkan->table().vkDestroyCommandPool(vulkan->vkDevice(), slot.pool, nullptr);
            }
        }
    }
    cmdSlots.clear();
}

std::expected<FrameStagingRing::Impl::CmdSlot*, core::Error>
FrameStagingRing::Impl::acquireCmdSlot() {
    const auto completed = queues->completedValues();
    for (CmdSlot& slot : cmdSlots) {
        if (!slot.inUseUntil.valid() ||
            completed[slot.inUseUntil.queueId] >= slot.inUseUntil.value) {
            const VkResult resetRes =
                vulkan->table().vkResetCommandPool(vulkan->vkDevice(), slot.pool, 0u);
            if (resetRes != VK_SUCCESS) {
                return std::unexpected(stagingError(
                    core::ErrorCategory::OutputFailed,
                    core::ErrorStage::Output,
                    "vkResetCommandPool failed: " + detail::vkResultName(resetRes),
                    vkOrigin(resetRes)));
            }
            slot.inUseUntil = {};
            return &slot;
        }
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pci.queueFamilyIndex = queues->queueInfo(QueueType::Graphics).familyIndex;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkResult res = vulkan->table().vkCreateCommandPool(vulkan->vkDevice(), &pci, nullptr, &pool);
    if (res != VK_SUCCESS) {
        return std::unexpected(stagingError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Output,
            "vkCreateCommandPool failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1u;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    res = vulkan->table().vkAllocateCommandBuffers(vulkan->vkDevice(), &ai, &cmd);
    if (res != VK_SUCCESS) {
        vulkan->table().vkDestroyCommandPool(vulkan->vkDevice(), pool, nullptr);
        return std::unexpected(stagingError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Output,
            "vkAllocateCommandBuffers failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    cmdSlots.push_back(CmdSlot{pool, cmd, {}});
    return &cmdSlots.back();
}

FrameStagingRing::FrameStagingRing(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

FrameStagingRing::~FrameStagingRing() = default;

std::expected<StagingAllocation, core::Error>
FrameStagingRing::allocate(std::uint64_t size, std::uint64_t alignment) {
    m_impl->ownerThread.assertOwnerThread();
    if (size == 0u || !isPowerOfTwo(alignment)) {
        return std::unexpected(stagingError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "FrameStagingRing::allocate requires positive size and power-of-two alignment"));
    }
    if (size > m_impl->capacity) {
        return std::unexpected(stagingError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "FrameStagingRing::allocate size exceeds total ring capacity"));
    }

    std::uint64_t allocOffset = 0u;
    std::uint64_t consumed = 0u;
    bool wrapped = false;

    if (m_impl->used == 0u) {
        m_impl->head = 0u;
        m_impl->tail = 0u;
    }

    if (m_impl->head >= m_impl->tail && m_impl->used < m_impl->capacity) {
        const auto aligned = checkedAlignUp(m_impl->head, alignment);
        if (aligned.has_value() && *aligned <= m_impl->capacity &&
            size <= m_impl->capacity - *aligned) {
            allocOffset = *aligned;
            consumed = (*aligned - m_impl->head) + size;
            m_impl->head = allocOffset + size;
            if (m_impl->head == m_impl->capacity) {
                m_impl->head = 0u;
                wrapped = true;
            }
        } else if (m_impl->head > 0u && size <= m_impl->tail) {
            allocOffset = 0u;
            consumed = (m_impl->capacity - m_impl->head) + size;
            m_impl->head = size % m_impl->capacity;
            wrapped = true;
        } else {
            return std::unexpected(stagingError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "FrameStagingRing exhausted; flush or wait for in-flight frames to complete"));
        }
    } else if (m_impl->head < m_impl->tail) {
        const auto aligned = checkedAlignUp(m_impl->head, alignment);
        if (aligned.has_value() && *aligned <= m_impl->tail && size <= m_impl->tail - *aligned) {
            allocOffset = *aligned;
            consumed = (*aligned - m_impl->head) + size;
            m_impl->head = allocOffset + size;
        } else {
            return std::unexpected(stagingError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "FrameStagingRing exhausted while wrapped; wait for in-flight frames"));
        }
    } else {
        return std::unexpected(stagingError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "FrameStagingRing is full"));
    }

    m_impl->used += consumed;
    m_impl->unsubmittedBytes += consumed;
    if (wrapped) {
        ++m_impl->wrapCount;
    }

    auto fullSpan = m_impl->buffers->mappedSpan(m_impl->ringBuffer);
    return StagingAllocation{
        m_impl->ringBuffer,
        allocOffset,
        size,
        fullSpan.subspan(static_cast<std::size_t>(allocOffset), static_cast<std::size_t>(size))};
}

std::expected<void, core::Error> FrameStagingRing::stageBufferCopy(
    BufferHandle dstBuffer, std::uint64_t dstOffset, std::span<const std::byte> data) {
    m_impl->ownerThread.assertOwnerThread();
    const auto dstInfo = m_impl->buffers->info(dstBuffer);
    if (!dstInfo.has_value()) {
        return std::unexpected(stagingError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "FrameStagingRing::stageBufferCopy destination BufferHandle is invalid"));
    }
    if (dstOffset > dstInfo->size || data.size() > dstInfo->size - dstOffset) {
        return std::unexpected(stagingError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "FrameStagingRing::stageBufferCopy range exceeds destination buffer size"));
    }
    if (data.empty()) {
        return {};
    }
    struct Reservation {
        Impl& owner;
        std::uint64_t head, tail, used, pending, wraps;
        bool committed = false;
        ~Reservation() {
            if (committed) {
                return;
            }
            owner.head = head;
            owner.tail = tail;
            owner.used = used;
            owner.unsubmittedBytes = pending;
            owner.wrapCount = wraps;
        }
    } reservation{
        *m_impl,
        m_impl->head,
        m_impl->tail,
        m_impl->used,
        m_impl->unsubmittedBytes,
        m_impl->wrapCount};
    auto alloc = allocate(data.size(), 16u);
    if (!alloc) {
        return std::unexpected(std::move(alloc.error()));
    }
    std::memcpy(alloc->mapped.data(), data.data(), data.size());
#ifdef AR_ENABLE_TEST_HOOKS
    if (std::exchange(m_impl->failNextStageFlushOnce, false)) {
        return std::unexpected(stagingError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "injected staging flush failure"));
    }
#endif
    if (auto flushed = m_impl->buffers->flush(m_impl->ringBuffer, alloc->offset, alloc->size);
        !flushed) {
        return flushed;
    }
    try {
#ifdef AR_ENABLE_TEST_HOOKS
        if (std::exchange(m_impl->failNextStageRegistrationOnce, false)) {
            throw std::bad_alloc{};
        }
#endif
        m_impl->pendingCopies.push_back(
            Impl::PendingCopy{dstBuffer, alloc->offset, dstOffset, alloc->size});
    } catch (const std::bad_alloc&) {
        return std::unexpected(stagingError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "FrameStagingRing queue allocation failed"));
    }
    reservation.committed = true;
    return {};
}

std::expected<SyncPoint, core::Error> FrameStagingRing::flushCopies() {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->pendingCopies.empty() && m_impl->unsubmittedBytes == 0u) {
        return SyncPoint{};
    }

    auto slotRes = m_impl->acquireCmdSlot();
    if (!slotRes) {
        return std::unexpected(std::move(slotRes.error()));
    }
    Impl::CmdSlot* slot = *slotRes;

    const auto srcResolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(m_impl->ringBuffer);
    if (!srcResolved.has_value()) {
        return std::unexpected(stagingError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "FrameStagingRing backing buffer is unavailable"));
    }

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult res = m_impl->vulkan->table().vkBeginCommandBuffer(slot->cmd, &bi);
    if (res != VK_SUCCESS) {
        return std::unexpected(stagingError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkBeginCommandBuffer failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    std::vector<RetireRecordId> usedDestinations;
    usedDestinations.reserve(m_impl->pendingCopies.size());
    for (const auto& copy : m_impl->pendingCopies) {
        const auto dstResolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(copy.dstBuffer);
        if (!dstResolved.has_value()) {
            continue;
        }
        VkBufferCopy region{};
        region.srcOffset = copy.srcOffset;
        region.dstOffset = copy.dstOffset;
        region.size = copy.size;
        m_impl->vulkan->table().vkCmdCopyBuffer(
            slot->cmd, srcResolved->buffer, dstResolved->buffer, 1u, &region);
        usedDestinations.push_back(dstResolved->retireId);
    }

    if (!usedDestinations.empty()) {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1u;
        dep.pMemoryBarriers = &mb;
        m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &dep);
    }

    res = m_impl->vulkan->table().vkEndCommandBuffer(slot->cmd);
    if (res != VK_SUCCESS) {
        return std::unexpected(stagingError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkEndCommandBuffer failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = slot->cmd;
    auto submitted = detail::RhiAccess::impl(*m_impl->queues)
                         .submitCommands(QueueType::Graphics, std::span{&cbi, 1u});
    if (!submitted) {
        return std::unexpected(std::move(submitted.error()));
    }

    slot->inUseUntil = *submitted;
    for (const RetireRecordId id : usedDestinations) {
        m_impl->retireQueue->recordUse(id, *submitted);
    }
    m_impl->retireQueue->recordUse(srcResolved->retireId, *submitted);
    if (m_impl->unsubmittedBytes > 0u) {
        m_impl->inFlightRegions.push_back(
            Impl::SubmittedRegion{m_impl->unsubmittedBytes, *submitted});
        m_impl->unsubmittedBytes = 0u;
    }
    m_impl->pendingCopies.clear();
    return *submitted;
}

void FrameStagingRing::reclaimCompleted(
    std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues) {
    m_impl->ownerThread.assertOwnerThread();
    while (!m_impl->inFlightRegions.empty()) {
        const auto& front = m_impl->inFlightRegions.front();
        if (front.syncPoint.valid() &&
            completedValues[front.syncPoint.queueId] < front.syncPoint.value) {
            break;
        }
        m_impl->used -= front.bytesConsumed;
        m_impl->tail = (m_impl->tail + front.bytesConsumed) % m_impl->capacity;
        m_impl->inFlightRegions.pop_front();
    }
    if (m_impl->used == 0u) {
        m_impl->head = 0u;
        m_impl->tail = 0u;
    }
}

std::uint64_t FrameStagingRing::capacityBytes() const noexcept {
    return m_impl->capacity;
}

std::uint64_t FrameStagingRing::usedBytes() const noexcept {
    return m_impl->used;
}

std::uint64_t FrameStagingRing::wrapCount() const noexcept {
    return m_impl->wrapCount;
}

std::size_t FrameStagingRing::pendingCopyCount() const noexcept {
    return m_impl->pendingCopies.size();
}

} // namespace ar::rhi
