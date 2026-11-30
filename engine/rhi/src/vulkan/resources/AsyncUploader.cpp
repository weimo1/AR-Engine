#include "vulkan/resources/AsyncUploader.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

#include <vk_mem_alloc.h>

#include "vulkan/VulkanResult.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/resources/BufferStore.h"
#include "vulkan/resources/ImageStore.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi {

namespace {

core::Error uploadError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult result) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)};
}

std::optional<std::uint64_t> checkedAlignUp(std::uint64_t value, std::uint64_t alignment) noexcept {
    if (alignment == 0u || (alignment & (alignment - 1u)) != 0u) {
        return std::nullopt;
    }
    const std::uint64_t mask = alignment - 1u;
    if (value > (std::numeric_limits<std::uint64_t>::max)() - mask) {
        return std::nullopt;
    }
    return (value + mask) & ~mask;
}

std::optional<std::uint64_t> checkedMulU64(std::uint64_t a, std::uint64_t b) noexcept {
    if (a != 0u && b > (std::numeric_limits<std::uint64_t>::max)() / a) {
        return std::nullopt;
    }
    return a * b;
}

std::optional<std::uint64_t>
expectedImageUploadBytes(const ImageInfo& info, const ImageUploadRegion& region) noexcept {
    const std::uint32_t bpp = formatBytesPerPixel(info.format);
    if (bpp == 0u) {
        return std::nullopt;
    }
    auto p1 = checkedMulU64(region.imageExtent.width, region.imageExtent.height);
    if (!p1) {
        return std::nullopt;
    }
    auto p2 = checkedMulU64(*p1, region.imageExtent.depth);
    if (!p2) {
        return std::nullopt;
    }
    auto p3 = checkedMulU64(*p2, region.layerCount);
    if (!p3) {
        return std::nullopt;
    }
    return checkedMulU64(*p3, bpp);
}

// Explicit RAII owner for an extracted unsubmitted batch. On any validation/record/submit error
// before commit(), destroys every unsubmitted DynamicStaging VMA allocation and returns static
// ring bytes. On a partial-submit failure (transferOps submitted, graphicsPartialOps failed),
// commit() moves submitted DynamicStaging items to RetireQueue and clears them from items so
// ~PendingBatchGuard() still destroys any remaining unsubmitted DynamicStaging allocations.
struct PendingBatchGuard {
    AsyncUploader::Impl* impl = nullptr;
    std::vector<AsyncUploader::Impl::QueuedUpload> items;
    std::uint64_t staticBytes = 0u;
    bool staticCommitted = false;

    ~PendingBatchGuard() {
        if (impl == nullptr) {
            return;
        }
        if (impl->vulkan != nullptr && impl->vulkan->allocator() != nullptr) {
            for (auto& item : items) {
                if (item.isDynamic && item.dynamic.buffer != VK_NULL_HANDLE) {
                    vmaDestroyBuffer(
                        impl->vulkan->allocator(), item.dynamic.buffer, item.dynamic.allocation);
                    item.dynamic = {};
                    item.isDynamic = false;
                    impl->activeDynamicCount.fetch_sub(1u, std::memory_order_relaxed);
                }
            }
        }
        if (!staticCommitted && staticBytes > 0u) {
            const auto completed = impl->queues->completedValues();
            std::scoped_lock lock(impl->queueMutex);
            // Push an already-satisfied SyncPointSet so FIFO ring order stays intact even if
            // concurrent worker threads enqueued new items after flush() unlocked queueMutex.
            impl->inFlightStatic.push_back(
                AsyncUploader::Impl::SubmittedStaticRegion{staticBytes, SyncPointSet{}});
            impl->reclaimStaticLocked(completed);
        }
    }

    void commit(
        SyncPoint transferPoint,
        SyncPoint graphicsPoint,
        const std::vector<std::pair<std::size_t, SyncPoint>>& committedDynamicIndices) {
        staticCommitted = true;
        VmaAllocator allocator = impl->vulkan->allocator();
        std::atomic<std::uint64_t>* activeCounter = &impl->activeDynamicCount;
        for (const auto& [itemIndex, pt] : committedDynamicIndices) {
            auto& item = items[itemIndex];
            if (!item.isDynamic || item.dynamic.buffer == VK_NULL_HANDLE) {
                continue;
            }
            const AsyncUploader::Impl::DynamicStaging dyn = item.dynamic;
            item.dynamic = {};
            item.isDynamic = false;
            const RetireRecordId dynId = impl->retireQueue->track(
                RetireResourceKind::StagingAllocation, [allocator, dyn, activeCounter]() noexcept {
                    vmaDestroyBuffer(allocator, dyn.buffer, dyn.allocation);
                    activeCounter->fetch_sub(1u, std::memory_order_relaxed);
                });
            impl->retireQueue->recordUse(dynId, pt);
            impl->retireQueue->retire(dynId);
        }
        if (staticBytes > 0u) {
            SyncPointSet waitSet;
            waitSet.record(transferPoint);
            waitSet.record(graphicsPoint);
            std::scoped_lock lock(impl->queueMutex);
            impl->inFlightStatic.push_back(
                AsyncUploader::Impl::SubmittedStaticRegion{staticBytes, waitSet});
        }
    }
};

} // namespace

std::expected<std::unique_ptr<AsyncUploader>, core::Error> AsyncUploader::Impl::create(
    const detail::VulkanDevice& vulkan,
    QueueScheduler& queues,
    RetireQueue& retireQueue,
    BufferStore& buffers,
    ImageStore& images,
    std::uint64_t staticRingBytes) {
    if (staticRingBytes < 256u) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "AsyncUploader staticRingBytes must be >= 256"));
    }

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = staticRingBytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags =
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    VmaAllocationInfo allocInfo{};
    const VkResult res = vmaCreateBuffer(vulkan.allocator(), &bci, &aci, &buf, &alloc, &allocInfo);
    if (res != VK_SUCCESS) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "AsyncUploader static ring vmaCreateBuffer failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    vulkan.setObjectName(
        VK_OBJECT_TYPE_BUFFER, reinterpret_cast<std::uint64_t>(buf), "AsyncUploaderStaticRing");

    auto impl = std::make_unique<AsyncUploader::Impl>();
    impl->vulkan = &vulkan;
    impl->queues = &queues;
    impl->retireQueue = &retireQueue;
    impl->buffers = &buffers;
    impl->images = &images;
    impl->staticBuffer = buf;
    impl->staticAllocation = alloc;
    impl->staticMapped = static_cast<std::byte*>(allocInfo.pMappedData);
    impl->staticCapacity = staticRingBytes;
    return std::make_unique<AsyncUploader>(std::move(impl));
}

AsyncUploader::Impl::~Impl() {
    shutdown(queues != nullptr && queues->isDeviceLost());
}

void AsyncUploader::Impl::shutdown(bool abandoned) noexcept {
    accepting.store(false, std::memory_order_release);
    {
        std::scoped_lock lock(queueMutex);
        if (!abandoned && vulkan != nullptr && vulkan->allocator() != nullptr) {
            for (const auto& q : queued) {
                if (q.isDynamic && q.dynamic.buffer != VK_NULL_HANDLE) {
                    vmaDestroyBuffer(vulkan->allocator(), q.dynamic.buffer, q.dynamic.allocation);
                    activeDynamicCount.fetch_sub(1u, std::memory_order_relaxed);
                }
            }
        }
        queued.clear();
        inFlightStatic.clear();
    }

    if (vulkan != nullptr && vulkan->vkDevice() != VK_NULL_HANDLE && !abandoned) {
        if (vulkan->table().vkDestroyCommandPool != nullptr) {
            for (CmdSlot& s : transferCmdSlots) {
                if (s.pool != VK_NULL_HANDLE) {
                    vulkan->table().vkDestroyCommandPool(vulkan->vkDevice(), s.pool, nullptr);
                }
            }
            for (CmdSlot& s : graphicsCmdSlots) {
                if (s.pool != VK_NULL_HANDLE) {
                    vulkan->table().vkDestroyCommandPool(vulkan->vkDevice(), s.pool, nullptr);
                }
            }
        }
        if (staticBuffer != VK_NULL_HANDLE && vulkan->allocator() != nullptr) {
            vmaDestroyBuffer(vulkan->allocator(), staticBuffer, staticAllocation);
        }
    }
    transferCmdSlots.clear();
    graphicsCmdSlots.clear();
    staticBuffer = VK_NULL_HANDLE;
    staticAllocation = nullptr;
    staticMapped = nullptr;
}

std::expected<AsyncUploader::Impl::CmdSlot*, core::Error>
AsyncUploader::Impl::acquireCmdSlot(std::vector<CmdSlot>& slots, std::uint32_t queueFamily) {
    const auto completed = queues->completedValues();
    for (CmdSlot& slot : slots) {
        if (!slot.inUseUntil.valid() ||
            completed[slot.inUseUntil.queueId] >= slot.inUseUntil.value) {
            const VkResult res =
                vulkan->table().vkResetCommandPool(vulkan->vkDevice(), slot.pool, 0u);
            if (res != VK_SUCCESS) {
                return std::unexpected(uploadError(
                    core::ErrorCategory::OutputFailed,
                    core::ErrorStage::Output,
                    "vkResetCommandPool failed: " + detail::vkResultName(res),
                    vkOrigin(res)));
            }
            slot.inUseUntil = {};
            return &slot;
        }
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pci.queueFamilyIndex = queueFamily;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkResult res = vulkan->table().vkCreateCommandPool(vulkan->vkDevice(), &pci, nullptr, &cmdPool);
    if (res != VK_SUCCESS) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Output,
            "vkCreateCommandPool failed: " + detail::vkResultName(res),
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
        return std::unexpected(uploadError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Output,
            "vkAllocateCommandBuffers failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    slots.push_back(CmdSlot{cmdPool, cmd, {}});
    return &slots.back();
}

std::optional<std::uint64_t>
AsyncUploader::Impl::tryAllocateStaticLocked(std::uint64_t size, std::uint64_t alignment) noexcept {
    if (size > staticCapacity) {
        return std::nullopt;
    }
    if (staticUsed == 0u) {
        staticHead = 0u;
        staticTail = 0u;
    }

    std::uint64_t allocOffset = 0u;
    std::uint64_t consumed = 0u;

    if (staticHead >= staticTail && staticUsed < staticCapacity) {
        const auto aligned = checkedAlignUp(staticHead, alignment);
        if (aligned.has_value() && *aligned <= staticCapacity &&
            size <= staticCapacity - *aligned) {
            allocOffset = *aligned;
            consumed = (*aligned - staticHead) + size;
            staticHead = (allocOffset + size) % staticCapacity;
        } else if (staticHead > 0u && size <= staticTail) {
            allocOffset = 0u;
            consumed = (staticCapacity - staticHead) + size;
            staticHead = size % staticCapacity;
        } else {
            return std::nullopt;
        }
    } else if (staticHead < staticTail) {
        const auto aligned = checkedAlignUp(staticHead, alignment);
        if (aligned.has_value() && *aligned <= staticTail && size <= staticTail - *aligned) {
            allocOffset = *aligned;
            consumed = (*aligned - staticHead) + size;
            staticHead = allocOffset + size;
        } else {
            return std::nullopt;
        }
    } else {
        return std::nullopt;
    }

    staticUsed += consumed;
    unsubmittedStaticBytes += consumed;
    return allocOffset;
}

void AsyncUploader::Impl::reclaimStaticLocked(
    std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues) noexcept {
    while (!inFlightStatic.empty()) {
        const auto& front = inFlightStatic.front();
        if (!front.syncPoints.isSatisfiedBy(completedValues)) {
            break;
        }
        staticUsed -= front.bytesConsumed;
        staticTail = (staticTail + front.bytesConsumed) % staticCapacity;
        inFlightStatic.pop_front();
    }
    if (staticUsed == 0u) {
        staticHead = 0u;
        staticTail = 0u;
    }
}

std::expected<AsyncUploader::Impl::DynamicStaging, core::Error>
AsyncUploader::Impl::allocateDynamicStaging(std::span<const std::byte> data) const {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = data.size();
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags =
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    VmaAllocationInfo info{};
    const VkResult res = vmaCreateBuffer(vulkan->allocator(), &bci, &aci, &buf, &alloc, &info);
    if (res != VK_SUCCESS) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Output,
            "DynamicStaging vmaCreateBuffer failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    std::memcpy(info.pMappedData, data.data(), data.size());
    const VkResult flushRes = vmaFlushAllocation(vulkan->allocator(), alloc, 0u, data.size());
    if (flushRes != VK_SUCCESS) {
        vmaDestroyBuffer(vulkan->allocator(), buf, alloc);
        return std::unexpected(uploadError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "DynamicStaging vmaFlushAllocation failed: " + detail::vkResultName(flushRes),
            vkOrigin(flushRes)));
    }
    return DynamicStaging{buf, alloc};
}

std::expected<void, core::Error>
AsyncUploader::Impl::enqueueStagedLocked(QueuedUpload item, std::span<const std::byte> data) {
    // queueMutex spans reservation, flush and queue publication. Earlier uploads remain owned.
    struct Reservation {
        Impl& owner;
        QueuedUpload& item;
        std::uint64_t head, tail, used, pending;
        bool committed = false;
        ~Reservation() {
            if (committed) {
                return;
            }
            owner.staticHead = head;
            owner.staticTail = tail;
            owner.staticUsed = used;
            owner.unsubmittedStaticBytes = pending;
            if (item.isDynamic) {
                vmaDestroyBuffer(
                    owner.vulkan->allocator(), item.dynamic.buffer, item.dynamic.allocation);
            }
        }
    } reservation{*this, item, staticHead, staticTail, staticUsed, unsubmittedStaticBytes};
    if (const auto staticOff = tryAllocateStaticLocked(data.size(), 16u); staticOff.has_value()) {
        std::memcpy(staticMapped + *staticOff, data.data(), data.size());
        VkResult fRes =
            vmaFlushAllocation(vulkan->allocator(), staticAllocation, *staticOff, data.size());
#ifdef AR_ENABLE_TEST_HOOKS
        if (std::exchange(failNextStageFlushOnce, false)) {
            fRes = VK_ERROR_MEMORY_MAP_FAILED;
        }
#endif
        if (fRes != VK_SUCCESS) {
            return std::unexpected(uploadError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "AsyncUploader static ring flush failed",
                vkOrigin(fRes)));
        }
        item.srcBuffer = staticBuffer;
        item.srcOffset = *staticOff;
        item.isDynamic = false;
    } else {
        auto dyn = allocateDynamicStaging(data);
        if (!dyn) {
            return std::unexpected(std::move(dyn.error()));
        }
        item.srcBuffer = dyn->buffer;
        item.srcOffset = 0u;
        item.isDynamic = true;
        item.dynamic = *dyn;
    }

    try {
#ifdef AR_ENABLE_TEST_HOOKS
        if (std::exchange(failNextStageRegistrationOnce, false)) {
            throw std::bad_alloc{};
        }
#endif
        queued.push_back(item);
    } catch (const std::bad_alloc&) {
        return std::unexpected(uploadError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "AsyncUploader queue allocation failed"));
    }
    reservation.committed = true;
    if (item.isDynamic) {
        dynamicCount.fetch_add(1u, std::memory_order_relaxed);
        activeDynamicCount.fetch_add(1u, std::memory_order_relaxed);
    }
    return {};
}

AsyncUploader::AsyncUploader(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

AsyncUploader::~AsyncUploader() = default;

std::expected<void, core::Error> AsyncUploader::enqueueBufferUpload(
    BufferHandle dstBuffer,
    std::uint64_t dstOffset,
    std::span<const std::byte> data,
    PipelineStage dstStage,
    AccessFlags dstAccess) {
    if (!m_impl->accepting.load(std::memory_order_acquire)) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "AsyncUploader is stopped and no longer accepting uploads"));
    }
    if (!dstBuffer.valid() || data.empty()) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "enqueueBufferUpload requires a valid BufferHandle and non-empty data"));
    }

    std::scoped_lock lock(m_impl->queueMutex);
    if (!m_impl->accepting.load(std::memory_order_acquire)) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "AsyncUploader is stopped"));
    }

    Impl::QueuedUpload item;
    item.isImage = false;
    item.dstBuffer = dstBuffer;
    item.dstOffset = dstOffset;
    item.dstStage = dstStage;
    item.dstAccess = dstAccess;
    item.size = data.size();

    return m_impl->enqueueStagedLocked(item, data);
}

std::expected<void, core::Error> AsyncUploader::enqueueImageUpload(
    ImageHandle dstImage, const ImageUploadRegion& region, std::span<const std::byte> data) {
    if (!m_impl->accepting.load(std::memory_order_acquire)) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "AsyncUploader is stopped and no longer accepting uploads"));
    }
    if (!dstImage.valid() || data.empty() || region.imageExtent.width == 0u ||
        region.imageExtent.height == 0u || region.imageExtent.depth == 0u ||
        region.layerCount == 0u || region.imageOffset.x < 0 || region.imageOffset.y < 0 ||
        region.imageOffset.z < 0) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "enqueueImageUpload requires valid ImageHandle, non-negative offset, positive extent/"
            "layers, and non-empty data"));
    }

    std::scoped_lock lock(m_impl->queueMutex);
    if (!m_impl->accepting.load(std::memory_order_acquire)) {
        return std::unexpected(uploadError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "AsyncUploader is stopped"));
    }

    Impl::QueuedUpload item;
    item.isImage = true;
    item.dstImage = dstImage;
    item.imageRegion = region;
    item.size = data.size();

    return m_impl->enqueueStagedLocked(item, data);
}

std::expected<AsyncUploadBatch, core::Error> AsyncUploader::flush() {
    m_impl->ownerThread.assertOwnerThread();

    PendingBatchGuard guard;
    guard.impl = m_impl.get();
    {
        std::scoped_lock lock(m_impl->queueMutex);
        if (m_impl->queued.empty()) {
            guard.staticCommitted = true;
            return AsyncUploadBatch{};
        }
        guard.items = std::move(m_impl->queued);
        m_impl->queued.clear();
        guard.staticBytes = m_impl->unsubmittedStaticBytes;
        m_impl->unsubmittedStaticBytes = 0u;
    }

    const QueueInfo transferInfo = m_impl->queues->queueInfo(QueueType::AsyncTransfer);
    const QueueInfo graphicsInfo = m_impl->queues->queueInfo(QueueType::Graphics);
    const bool hasDedicatedTransfer = (transferInfo.familyIndex != graphicsInfo.familyIndex);

    struct ResolvedOp {
        std::size_t itemIndex = 0u;
        bool isImage = false;
        bool routeToGraphics = false;
        VkBuffer dstVkBuffer = VK_NULL_HANDLE;
        VkImage dstVkImage = VK_NULL_HANDLE;
        RetireRecordId dstRetireId = kInvalidRetireRecordId;
        ImageLayout committedOldLayout = ImageLayout::Undefined;
    };

    std::vector<ResolvedOp> transferOps;
    std::vector<ResolvedOp> graphicsPartialOps;
    AsyncUploadBatch batch;

    // 1. Validate EVERY upload upfront before touching command buffers (any error rolls back
    //    all dynamic staging buffers and static ring bytes via PendingBatchGuard).
    for (std::size_t i = 0u; i < guard.items.size(); ++i) {
        const auto& item = guard.items[i];
        if (item.isDynamic) {
            batch.usedDynamicStaging = true;
        }
        if (!item.isImage) {
            const auto dst = detail::RhiAccess::impl(*m_impl->buffers).resolve(item.dstBuffer);
            if (!dst.has_value()) {
                return std::unexpected(uploadError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "AsyncUploader::flush buffer destination handle is invalid or expired"));
            }
            if (item.dstOffset > dst->info.size || item.size > dst->info.size - item.dstOffset) {
                return std::unexpected(uploadError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "AsyncUploader::flush buffer upload range exceeds destination buffer size"));
            }
            transferOps.push_back(
                ResolvedOp{i, false, false, dst->buffer, VK_NULL_HANDLE, dst->retireId, {}});
            batch.bufferTransfers.push_back(
                BufferOwnershipTransfer{
                    item.dstBuffer,
                    item.dstOffset,
                    item.size,
                    transferInfo.familyIndex,
                    graphicsInfo.familyIndex,
                    item.dstStage,
                    item.dstAccess});
        } else {
            const auto dst = detail::RhiAccess::impl(*m_impl->images).resolveImage(item.dstImage);
            if (!dst.has_value()) {
                return std::unexpected(uploadError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "AsyncUploader::flush image destination handle is invalid or expired"));
            }
            const auto& reg = item.imageRegion;
            if (reg.mipLevel >= dst->info.mipLevels ||
                reg.baseArrayLayer >= dst->info.arrayLayers ||
                reg.layerCount > dst->info.arrayLayers - reg.baseArrayLayer) {
                return std::unexpected(uploadError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "AsyncUploader::flush image mipLevel or array layer range out of bounds"));
            }
            const std::uint32_t mipW = (std::max)(1u, dst->info.width >> reg.mipLevel);
            const std::uint32_t mipH = (std::max)(1u, dst->info.height >> reg.mipLevel);
            const std::uint32_t mipD = (std::max)(1u, dst->info.depth >> reg.mipLevel);
            if (static_cast<std::uint64_t>(reg.imageOffset.x) + reg.imageExtent.width > mipW ||
                static_cast<std::uint64_t>(reg.imageOffset.y) + reg.imageExtent.height > mipH ||
                static_cast<std::uint64_t>(reg.imageOffset.z) + reg.imageExtent.depth > mipD) {
                return std::unexpected(uploadError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "AsyncUploader::flush image sub-rect exceeds target mip dimensions"));
            }
            const auto expectedBytes = expectedImageUploadBytes(dst->info, reg);
            if (!expectedBytes.has_value() || item.size != *expectedBytes) {
                return std::unexpected(uploadError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "AsyncUploader::flush image payload byte size does not match format/extent/"
                    "layers"));
            }

            const bool isFullSubresource =
                (reg.imageOffset.x == 0 && reg.imageOffset.y == 0 && reg.imageOffset.z == 0 &&
                 reg.imageExtent.width == mipW && reg.imageExtent.height == mipH &&
                 reg.imageExtent.depth == mipD);

            if (!isFullSubresource) {
                // Partial update MUST preserve existing pixels from committed subresource layout.
                ImageLayout committedLayout = ImageLayout::Undefined;
                for (std::uint32_t layer = reg.baseArrayLayer;
                     layer < reg.baseArrayLayer + reg.layerCount;
                     ++layer) {
                    const auto st = m_impl->images->querySubresourceState(
                        item.dstImage, reg.aspect, reg.mipLevel, layer);
                    if (!st.has_value() || st->layout == ImageLayout::Undefined) {
                        return std::unexpected(uploadError(
                            core::ErrorCategory::InvalidState,
                            core::ErrorStage::Validation,
                            "partial image upload requires previously committed subresource "
                            "layout (!= Undefined)"));
                    }
                    if (layer == reg.baseArrayLayer) {
                        committedLayout = st->layout;
                    } else if (st->layout != committedLayout) {
                        return std::unexpected(uploadError(
                            core::ErrorCategory::InvalidState,
                            core::ErrorStage::Validation,
                            "partial image upload across layers with mismatched committed "
                            "layouts"));
                    }
                }
                graphicsPartialOps.push_back(
                    ResolvedOp{
                        i, true, true, VK_NULL_HANDLE, dst->image, dst->retireId, committedLayout});
            } else {
                transferOps.push_back(
                    ResolvedOp{
                        i,
                        true,
                        false,
                        VK_NULL_HANDLE,
                        dst->image,
                        dst->retireId,
                        ImageLayout::Undefined});
                const SubresourceRange range{
                    reg.aspect, reg.mipLevel, 1u, reg.baseArrayLayer, reg.layerCount};
                batch.imageTransfers.push_back(
                    ImageOwnershipTransfer{
                        item.dstImage,
                        range,
                        ImageLayout::TransferDst,
                        reg.finalLayout,
                        transferInfo.familyIndex,
                        graphicsInfo.familyIndex,
                        reg.finalStage,
                        reg.finalAccess});
                batch.pendingImageStates.push_back(
                    ImageStateDelta{
                        item.dstImage,
                        range,
                        SubresourceState{
                            reg.finalLayout,
                            reg.finalStage,
                            reg.finalAccess,
                            graphicsInfo.familyIndex,
                            {}}});
            }
        }
    }

#ifdef AR_ENABLE_TEST_HOOKS
    if (m_impl->failNextFlushSubmitOnce) {
        m_impl->failNextFlushSubmitOnce = false;
        return std::unexpected(uploadError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "injected AsyncUploader flush submit failure"));
    }
#endif

    std::vector<std::pair<std::size_t, SyncPoint>> committedDynamics;
    std::vector<ImageStateDelta> graphicsPublishedStates;

    // 2. Record & submit AsyncTransfer batch (buffers + full-subresource image initializations)
    if (!transferOps.empty()) {
        batch.needsQueueFamilyAcquire = hasDedicatedTransfer;
        auto slotRes = m_impl->acquireCmdSlot(m_impl->transferCmdSlots, transferInfo.familyIndex);
        if (!slotRes) {
            return std::unexpected(std::move(slotRes.error()));
        }
        Impl::CmdSlot* slot = *slotRes;

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkResult res = m_impl->vulkan->table().vkBeginCommandBuffer(slot->cmd, &bi);
        if (res != VK_SUCCESS) {
            return std::unexpected(uploadError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "vkBeginCommandBuffer (AsyncTransfer) failed",
                vkOrigin(res)));
        }

        std::vector<VkImageMemoryBarrier2> preImages;
        for (const auto& op : transferOps) {
            if (!op.isImage) {
                continue;
            }
            const auto& reg = guard.items[op.itemIndex].imageRegion;
            VkImageMemoryBarrier2 pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            pre.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
            pre.srcAccessMask = VK_ACCESS_2_NONE;
            pre.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            pre.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            pre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.image = op.dstVkImage;
            pre.subresourceRange = VkImageSubresourceRange{
                detail::toVkImageAspect(reg.aspect),
                reg.mipLevel,
                1u,
                reg.baseArrayLayer,
                reg.layerCount};
            preImages.push_back(pre);
        }
        if (!preImages.empty()) {
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.imageMemoryBarrierCount = static_cast<std::uint32_t>(preImages.size());
            dep.pImageMemoryBarriers = preImages.data();
            m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &dep);
        }

        for (const auto& op : transferOps) {
            const auto& item = guard.items[op.itemIndex];
            if (!op.isImage) {
                VkBufferCopy copy{item.srcOffset, item.dstOffset, item.size};
                m_impl->vulkan->table().vkCmdCopyBuffer(
                    slot->cmd, item.srcBuffer, op.dstVkBuffer, 1u, &copy);
            } else {
                const auto& reg = item.imageRegion;
                VkBufferImageCopy copy{};
                copy.bufferOffset = item.srcOffset;
                copy.imageSubresource = VkImageSubresourceLayers{
                    detail::toVkImageAspect(reg.aspect),
                    reg.mipLevel,
                    reg.baseArrayLayer,
                    reg.layerCount};
                copy.imageOffset =
                    VkOffset3D{reg.imageOffset.x, reg.imageOffset.y, reg.imageOffset.z};
                copy.imageExtent = VkExtent3D{
                    reg.imageExtent.width, reg.imageExtent.height, reg.imageExtent.depth};
                m_impl->vulkan->table().vkCmdCopyBufferToImage(
                    slot->cmd,
                    item.srcBuffer,
                    op.dstVkImage,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1u,
                    &copy);
            }
            ++batch.copyCount;
        }

        // Generate release / post-copy barriers directly from immutable handoff records!
        std::vector<VkBufferMemoryBarrier2> postBuffers;
        postBuffers.reserve(batch.bufferTransfers.size());
        for (const auto& t : batch.bufferTransfers) {
            const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(t.buffer);
            VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            bb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            bb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            if (hasDedicatedTransfer) {
                bb.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
                bb.dstAccessMask = VK_ACCESS_2_NONE;
                bb.srcQueueFamilyIndex = t.srcQueueFamily;
                bb.dstQueueFamilyIndex = t.dstQueueFamily;
            } else {
                bb.dstStageMask = detail::toVkPipelineStage2(t.dstStage);
                bb.dstAccessMask = detail::toVkAccessFlags2(t.dstAccess);
                bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            }
            bb.buffer = resolved->buffer;
            bb.offset = t.offset;
            bb.size = t.size;
            postBuffers.push_back(bb);
        }

        std::vector<VkImageMemoryBarrier2> postImages;
        postImages.reserve(batch.imageTransfers.size());
        for (const auto& t : batch.imageTransfers) {
            const auto resolved = detail::RhiAccess::impl(*m_impl->images).resolveImage(t.image);
            VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ib.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            ib.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            ib.oldLayout = detail::toVkImageLayout(t.oldLayout);
            ib.newLayout = detail::toVkImageLayout(t.finalLayout);
            if (hasDedicatedTransfer) {
                ib.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
                ib.dstAccessMask = VK_ACCESS_2_NONE;
                ib.srcQueueFamilyIndex = t.srcQueueFamily;
                ib.dstQueueFamilyIndex = t.dstQueueFamily;
            } else {
                ib.dstStageMask = detail::toVkPipelineStage2(t.dstStage);
                ib.dstAccessMask = detail::toVkAccessFlags2(t.dstAccess);
                ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            }
            ib.image = resolved->image;
            ib.subresourceRange = VkImageSubresourceRange{
                detail::toVkImageAspect(t.range.aspectMask),
                t.range.baseMipLevel,
                t.range.levelCount,
                t.range.baseArrayLayer,
                t.range.layerCount};
            postImages.push_back(ib);
        }

        if (!postBuffers.empty() || !postImages.empty()) {
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.bufferMemoryBarrierCount = static_cast<std::uint32_t>(postBuffers.size());
            dep.pBufferMemoryBarriers = postBuffers.data();
            dep.imageMemoryBarrierCount = static_cast<std::uint32_t>(postImages.size());
            dep.pImageMemoryBarriers = postImages.data();
            m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &dep);
        }

        res = m_impl->vulkan->table().vkEndCommandBuffer(slot->cmd);
        if (res != VK_SUCCESS) {
            return std::unexpected(uploadError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "vkEndCommandBuffer (AsyncTransfer) failed",
                vkOrigin(res)));
        }

        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = slot->cmd;
        auto submitted = detail::RhiAccess::impl(*m_impl->queues)
                             .submitCommands(QueueType::AsyncTransfer, std::span{&cbi, 1u});
        if (!submitted) {
            return std::unexpected(std::move(submitted.error()));
        }

        batch.transferPoint = *submitted;
        slot->inUseUntil = *submitted;
        for (const auto& op : transferOps) {
            m_impl->retireQueue->recordUse(op.dstRetireId, *submitted);
            const auto& item = guard.items[op.itemIndex];
            if (item.isDynamic) {
                committedDynamics.emplace_back(op.itemIndex, *submitted);
            }
        }
    }

    // 3. Record & submit partial-update image ops on Graphics queue (preserving committed
    // oldLayout!)
    if (!graphicsPartialOps.empty()) {
        auto slotRes = m_impl->acquireCmdSlot(m_impl->graphicsCmdSlots, graphicsInfo.familyIndex);
        if (!slotRes) {
            // If transferOps already submitted, commit transfer dynamics so they aren't freed
            // early!
            if (batch.transferPoint.valid()) {
                guard.commit(batch.transferPoint, SyncPoint{}, committedDynamics);
            }
            return std::unexpected(std::move(slotRes.error()));
        }
        Impl::CmdSlot* slot = *slotRes;

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkResult res = m_impl->vulkan->table().vkBeginCommandBuffer(slot->cmd, &bi);
        if (res != VK_SUCCESS) {
            if (batch.transferPoint.valid()) {
                guard.commit(batch.transferPoint, SyncPoint{}, committedDynamics);
            }
            return std::unexpected(uploadError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "vkBeginCommandBuffer (Partial Image Upload) failed",
                vkOrigin(res)));
        }

        std::vector<VkImageMemoryBarrier2> preBarriers;
        std::vector<VkImageMemoryBarrier2> postBarriers;
        preBarriers.reserve(graphicsPartialOps.size());
        postBarriers.reserve(graphicsPartialOps.size());

        for (const auto& op : graphicsPartialOps) {
            const auto& reg = guard.items[op.itemIndex].imageRegion;
            const VkImageSubresourceRange vkRange{
                detail::toVkImageAspect(reg.aspect),
                reg.mipLevel,
                1u,
                reg.baseArrayLayer,
                reg.layerCount};

            VkImageMemoryBarrier2 pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            pre.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            pre.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            pre.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            pre.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            pre.oldLayout = detail::toVkImageLayout(op.committedOldLayout);
            pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre.image = op.dstVkImage;
            pre.subresourceRange = vkRange;
            preBarriers.push_back(pre);

            VkImageMemoryBarrier2 post{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            post.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            post.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            post.dstStageMask = detail::toVkPipelineStage2(reg.finalStage);
            post.dstAccessMask = detail::toVkAccessFlags2(reg.finalAccess);
            post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            post.newLayout = detail::toVkImageLayout(reg.finalLayout);
            post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.image = op.dstVkImage;
            post.subresourceRange = vkRange;
            postBarriers.push_back(post);
        }

        VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        preDep.imageMemoryBarrierCount = static_cast<std::uint32_t>(preBarriers.size());
        preDep.pImageMemoryBarriers = preBarriers.data();
        m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &preDep);

        for (const auto& op : graphicsPartialOps) {
            const auto& item = guard.items[op.itemIndex];
            const auto& reg = item.imageRegion;
            VkBufferImageCopy copy{};
            copy.bufferOffset = item.srcOffset;
            copy.imageSubresource = VkImageSubresourceLayers{
                detail::toVkImageAspect(reg.aspect),
                reg.mipLevel,
                reg.baseArrayLayer,
                reg.layerCount};
            copy.imageOffset = VkOffset3D{reg.imageOffset.x, reg.imageOffset.y, reg.imageOffset.z};
            copy.imageExtent =
                VkExtent3D{reg.imageExtent.width, reg.imageExtent.height, reg.imageExtent.depth};
            m_impl->vulkan->table().vkCmdCopyBufferToImage(
                slot->cmd,
                item.srcBuffer,
                op.dstVkImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                1u,
                &copy);
            ++batch.copyCount;
        }

        VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        postDep.imageMemoryBarrierCount = static_cast<std::uint32_t>(postBarriers.size());
        postDep.pImageMemoryBarriers = postBarriers.data();
        m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &postDep);

        res = m_impl->vulkan->table().vkEndCommandBuffer(slot->cmd);
        if (res != VK_SUCCESS) {
            if (batch.transferPoint.valid()) {
                guard.commit(batch.transferPoint, SyncPoint{}, committedDynamics);
            }
            return std::unexpected(uploadError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "vkEndCommandBuffer (Partial Image Upload) failed",
                vkOrigin(res)));
        }

        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = slot->cmd;
        auto submitted = detail::RhiAccess::impl(*m_impl->queues)
                             .submitCommands(QueueType::Graphics, std::span{&cbi, 1u});
        if (!submitted) {
            if (batch.transferPoint.valid()) {
                guard.commit(batch.transferPoint, SyncPoint{}, committedDynamics);
            }
            return std::unexpected(std::move(submitted.error()));
        }

        batch.graphicsPoint = *submitted;
        slot->inUseUntil = *submitted;
        for (const auto& op : graphicsPartialOps) {
            m_impl->retireQueue->recordUse(op.dstRetireId, *submitted);
            const auto& item = guard.items[op.itemIndex];
            if (item.isDynamic) {
                committedDynamics.emplace_back(op.itemIndex, *submitted);
            }
            const auto& reg = item.imageRegion;
            graphicsPublishedStates.push_back(
                ImageStateDelta{
                    item.dstImage,
                    SubresourceRange{
                        reg.aspect, reg.mipLevel, 1u, reg.baseArrayLayer, reg.layerCount},
                    SubresourceState{
                        reg.finalLayout,
                        reg.finalStage,
                        reg.finalAccess,
                        graphicsInfo.familyIndex,
                        *submitted}});
        }
    }

    // 4. Commit RAII guard (transfers DynamicStaging to RetireQueue and staticBytes to
    // inFlightStatic)
    guard.commit(batch.transferPoint, batch.graphicsPoint, committedDynamics);

    // Publish states for work already landed on Graphics queue
    if (!graphicsPublishedStates.empty()) {
        detail::RhiAccess::impl(*m_impl->images).publishSubmittedStates(graphicsPublishedStates);
    }
    if (!batch.needsQueueFamilyAcquire && batch.transferPoint.valid() &&
        !batch.pendingImageStates.empty()) {
        for (auto& d : batch.pendingImageStates) {
            d.finalState.lastUse = batch.transferPoint;
        }
        detail::RhiAccess::impl(*m_impl->images).publishSubmittedStates(batch.pendingImageStates);
    }

    return batch;
}

std::expected<SyncPoint, core::Error>
AsyncUploader::acquireOnGraphics(const AsyncUploadBatch& batch) {
    m_impl->ownerThread.assertOwnerThread();
    if (!batch.transferPoint.valid()) {
        return batch.graphicsPoint;
    }
    if (!batch.needsQueueFamilyAcquire) {
        return batch.graphicsPoint.valid() ? batch.graphicsPoint : batch.transferPoint;
    }

    const QueueInfo graphicsInfo = m_impl->queues->queueInfo(QueueType::Graphics);

    auto slotRes = m_impl->acquireCmdSlot(m_impl->graphicsCmdSlots, graphicsInfo.familyIndex);
    if (!slotRes) {
        return std::unexpected(std::move(slotRes.error()));
    }
    Impl::CmdSlot* slot = *slotRes;

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult res = m_impl->vulkan->table().vkBeginCommandBuffer(slot->cmd, &bi);
    if (res != VK_SUCCESS) {
        return std::unexpected(uploadError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkBeginCommandBuffer (QFOT Acquire) failed",
            vkOrigin(res)));
    }

    std::vector<VkBufferMemoryBarrier2> bufAcquire;
    std::vector<VkImageMemoryBarrier2> imgAcquire;
    std::vector<RetireRecordId> usedRetireIds;

    // Generate Acquire barriers from the EXACT SAME immutable handoff records as Release!
    bufAcquire.reserve(batch.bufferTransfers.size());
    for (const BufferOwnershipTransfer& t : batch.bufferTransfers) {
        const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(t.buffer);
        if (!resolved.has_value()) {
            continue;
        }
        usedRetireIds.push_back(resolved->retireId);
        VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        bb.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        bb.srcAccessMask = VK_ACCESS_2_NONE;
        bb.dstStageMask = detail::toVkPipelineStage2(t.dstStage) | VK_PIPELINE_STAGE_2_COPY_BIT;
        bb.dstAccessMask = detail::toVkAccessFlags2(t.dstAccess) | VK_ACCESS_2_TRANSFER_READ_BIT;
        bb.srcQueueFamilyIndex = t.srcQueueFamily;
        bb.dstQueueFamilyIndex = t.dstQueueFamily;
        bb.buffer = resolved->buffer;
        bb.offset = t.offset;
        bb.size = t.size;
        bufAcquire.push_back(bb);
    }

    imgAcquire.reserve(batch.imageTransfers.size());
    for (const ImageOwnershipTransfer& t : batch.imageTransfers) {
        const auto resolved = detail::RhiAccess::impl(*m_impl->images).resolveImage(t.image);
        if (!resolved.has_value()) {
            continue;
        }
        usedRetireIds.push_back(resolved->retireId);
        VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        ib.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        ib.srcAccessMask = VK_ACCESS_2_NONE;
        ib.dstStageMask = detail::toVkPipelineStage2(t.dstStage) | VK_PIPELINE_STAGE_2_COPY_BIT;
        ib.dstAccessMask = detail::toVkAccessFlags2(t.dstAccess) | VK_ACCESS_2_TRANSFER_READ_BIT;
        ib.oldLayout = detail::toVkImageLayout(t.oldLayout);
        ib.newLayout = detail::toVkImageLayout(t.finalLayout);
        ib.srcQueueFamilyIndex = t.srcQueueFamily;
        ib.dstQueueFamilyIndex = t.dstQueueFamily;
        ib.image = resolved->image;
        ib.subresourceRange = VkImageSubresourceRange{
            detail::toVkImageAspect(t.range.aspectMask),
            t.range.baseMipLevel,
            t.range.levelCount,
            t.range.baseArrayLayer,
            t.range.layerCount};
        imgAcquire.push_back(ib);
    }

    if (!bufAcquire.empty() || !imgAcquire.empty()) {
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.bufferMemoryBarrierCount = static_cast<std::uint32_t>(bufAcquire.size());
        dep.pBufferMemoryBarriers = bufAcquire.data();
        dep.imageMemoryBarrierCount = static_cast<std::uint32_t>(imgAcquire.size());
        dep.pImageMemoryBarriers = imgAcquire.data();
        m_impl->vulkan->table().vkCmdPipelineBarrier2(slot->cmd, &dep);
    }

    res = m_impl->vulkan->table().vkEndCommandBuffer(slot->cmd);
    if (res != VK_SUCCESS) {
        return std::unexpected(uploadError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vkEndCommandBuffer (QFOT Acquire) failed",
            vkOrigin(res)));
    }

    const QueueWait waitTransfer{batch.transferPoint, PipelineStage::AllCommands};
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = slot->cmd;
    auto submitted =
        detail::RhiAccess::impl(*m_impl->queues)
            .submitCommands(QueueType::Graphics, std::span{&cbi, 1u}, std::span{&waitTransfer, 1u});
    if (!submitted) {
        return std::unexpected(std::move(submitted.error()));
    }

    slot->inUseUntil = *submitted;
    for (const RetireRecordId id : usedRetireIds) {
        m_impl->retireQueue->recordUse(id, *submitted);
    }

    // Publish committed image states ONLY AFTER Graphics acquire submit succeeds!
    if (!batch.pendingImageStates.empty()) {
        std::vector<ImageStateDelta> published = batch.pendingImageStates;
        for (auto& d : published) {
            d.finalState.lastUse = *submitted;
            d.finalState.queueFamily = graphicsInfo.familyIndex;
        }
        detail::RhiAccess::impl(*m_impl->images).publishSubmittedStates(published);
    }

    return *submitted;
}

void AsyncUploader::reclaimCompleted(
    std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues) {
    std::scoped_lock lock(m_impl->queueMutex);
    m_impl->reclaimStaticLocked(completedValues);
}

void AsyncUploader::stopAccepting() noexcept {
    m_impl->accepting.store(false, std::memory_order_release);
}

std::uint64_t AsyncUploader::staticRingCapacityBytes() const noexcept {
    return m_impl->staticCapacity;
}

std::uint64_t AsyncUploader::staticRingUsedBytes() const noexcept {
    std::scoped_lock lock(m_impl->queueMutex);
    return m_impl->staticUsed;
}

std::uint64_t AsyncUploader::dynamicStagingCount() const noexcept {
    return m_impl->dynamicCount.load(std::memory_order_relaxed);
}

std::uint64_t AsyncUploader::activeDynamicStagingCount() const noexcept {
    return m_impl->activeDynamicCount.load(std::memory_order_relaxed);
}

std::size_t AsyncUploader::queuedUploadCount() const noexcept {
    std::scoped_lock lock(m_impl->queueMutex);
    return m_impl->queued.size();
}

} // namespace ar::rhi
