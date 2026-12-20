#include "vulkan/binding/BindingSystem.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#include "vulkan/VulkanResult.h"
#include "vulkan/binding/DescriptorHeapBackend.h"
#include "vulkan/binding/SetBindingBackend.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/RhiAccess.h"

namespace ar::rhi {

namespace {

core::Error bindError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult res) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)};
}

std::expected<void, core::Error> initializeDefaultImages(
    const detail::VulkanDevice& vulkan,
    QueueScheduler& queues,
    BufferStore& buffers,
    ImageStore& images,
    ImageHandle defaultSampled,
    ImageHandle defaultStorage) {
    const auto sampledRes = detail::RhiAccess::impl(images).resolveImage(defaultSampled);
    const auto storageRes = detail::RhiAccess::impl(images).resolveImage(defaultStorage);
    if (!sampledRes || !storageRes) {
        return std::unexpected(bindError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "failed to resolve built-in default bindless images"));
    }

    auto staging = buffers.create(
        BufferDesc{
            4u,
            BufferUsage::TransferSrc,
            MemoryDomain::CpuToGpu,
            "rhi.bindless.defaultPixelStaging"});
    if (!staging) {
        return std::unexpected(std::move(staging.error()));
    }
    const std::array<std::uint8_t, 4> whitePixel{255u, 255u, 255u, 255u};
    if (auto wrote = buffers.write(*staging, 0u, std::as_bytes(std::span{whitePixel})); !wrote) {
        static_cast<void>(buffers.destroy(*staging));
        return std::unexpected(std::move(wrote.error()));
    }
    const auto stagingRes = detail::RhiAccess::impl(buffers).resolve(*staging);

    const QueueInfo graphicsInfo = queues.queueInfo(QueueType::Graphics);
    const auto& tbl = vulkan.table();
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pci.queueFamilyIndex = graphicsInfo.familyIndex;
    VkResult res = tbl.vkCreateCommandPool(vulkan.vkDevice(), &pci, nullptr, &pool);
    if (res != VK_SUCCESS) {
        static_cast<void>(buffers.destroy(*staging));
        return std::unexpected(bindError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateCommandPool(bindless defaults) failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    auto cleanupPool = [&]() noexcept {
        if (pool != VK_NULL_HANDLE) {
            tbl.vkDestroyCommandPool(vulkan.vkDevice(), pool, nullptr);
            pool = VK_NULL_HANDLE;
        }
    };

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1u;
    res = tbl.vkAllocateCommandBuffers(vulkan.vkDevice(), &cbai, &cmd);
    if (res != VK_SUCCESS) {
        cleanupPool();
        static_cast<void>(buffers.destroy(*staging));
        return std::unexpected(bindError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkAllocateCommandBuffers(bindless defaults) failed",
            vkOrigin(res)));
    }

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    res = tbl.vkBeginCommandBuffer(cmd, &bi);
    if (res != VK_SUCCESS) {
        cleanupPool();
        static_cast<void>(buffers.destroy(*staging));
        return std::unexpected(bindError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkBeginCommandBuffer(bindless defaults) failed",
            vkOrigin(res)));
    }

    const VkImageSubresourceRange colorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    std::array<VkImageMemoryBarrier2, 2> preBarriers{};
    preBarriers[0] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    preBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_NONE;
    preBarriers[0].srcAccessMask = VK_ACCESS_2_NONE;
    preBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    preBarriers[0].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    preBarriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    preBarriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    preBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBarriers[0].image = sampledRes->image;
    preBarriers[0].subresourceRange = colorRange;

    preBarriers[1] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    preBarriers[1].srcStageMask = VK_PIPELINE_STAGE_2_NONE;
    preBarriers[1].srcAccessMask = VK_ACCESS_2_NONE;
    preBarriers[1].dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
    preBarriers[1].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    preBarriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    preBarriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    preBarriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBarriers[1].image = storageRes->image;
    preBarriers[1].subresourceRange = colorRange;

    VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    preDep.imageMemoryBarrierCount = static_cast<std::uint32_t>(preBarriers.size());
    preDep.pImageMemoryBarriers = preBarriers.data();
    tbl.vkCmdPipelineBarrier2(cmd, &preDep);

    VkBufferImageCopy2 copyReg{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
    copyReg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    copyReg.imageExtent = {1u, 1u, 1u};
    VkCopyBufferToImageInfo2 copyInfo{VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2};
    copyInfo.srcBuffer = stagingRes->buffer;
    copyInfo.dstImage = sampledRes->image;
    copyInfo.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    copyInfo.regionCount = 1u;
    copyInfo.pRegions = &copyReg;
    tbl.vkCmdCopyBufferToImage2(cmd, &copyInfo);

    VkClearColorValue zeroColor{};
    tbl.vkCmdClearColorImage(
        cmd, storageRes->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zeroColor, 1u, &colorRange);

    std::array<VkImageMemoryBarrier2, 2> postBarriers{};
    postBarriers[0] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    postBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    postBarriers[0].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    postBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    postBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    postBarriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    postBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    postBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postBarriers[0].image = sampledRes->image;
    postBarriers[0].subresourceRange = colorRange;

    postBarriers[1] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    postBarriers[1].srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
    postBarriers[1].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    postBarriers[1].dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    postBarriers[1].dstAccessMask =
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    postBarriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    postBarriers[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    postBarriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postBarriers[1].image = storageRes->image;
    postBarriers[1].subresourceRange = colorRange;

    VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    postDep.imageMemoryBarrierCount = static_cast<std::uint32_t>(postBarriers.size());
    postDep.pImageMemoryBarriers = postBarriers.data();
    tbl.vkCmdPipelineBarrier2(cmd, &postDep);

    res = tbl.vkEndCommandBuffer(cmd);
    if (res != VK_SUCCESS) {
        cleanupPool();
        static_cast<void>(buffers.destroy(*staging));
        return std::unexpected(bindError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkEndCommandBuffer(bindless defaults) failed",
            vkOrigin(res)));
    }

    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    auto submitted =
        detail::RhiAccess::impl(queues).submitCommands(QueueType::Graphics, std::span{&cbi, 1u});
    if (!submitted) {
        cleanupPool();
        static_cast<void>(buffers.destroy(*staging));
        return std::unexpected(std::move(submitted.error()));
    }

    auto waited = queues.wait(*submitted);
    cleanupPool();
    static_cast<void>(buffers.destroy(*staging));
    if (!waited) {
        return std::unexpected(std::move(waited.error()));
    }

    const std::array<ImageStateDelta, 2> deltas{{
        ImageStateDelta{
            defaultSampled,
            SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
            SubresourceState{
                ImageLayout::ShaderReadOnly,
                PipelineStage::AllCommands,
                AccessFlags::ShaderSampledRead,
                graphicsInfo.familyIndex,
                *submitted}},
        ImageStateDelta{
            defaultStorage,
            SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
            SubresourceState{
                ImageLayout::General,
                PipelineStage::AllCommands,
                AccessFlags::ShaderStorageRead | AccessFlags::ShaderStorageWrite,
                graphicsInfo.familyIndex,
                *submitted}},
    }};
    detail::RhiAccess::impl(images).publishSubmittedStates(deltas);
    return {};
}

} // namespace

std::expected<std::unique_ptr<BindingSystem>, core::Error> BindingSystem::Impl::create(
    const detail::VulkanDevice& vulkan,
    QueueScheduler& queues,
    RetireQueue& retireQueue,
    BufferStore& buffers,
    ImageStore& images,
    SamplerLibrary& samplers,
    const BindingPoolLimits& requestedLimits) {
    auto impl = std::make_unique<Impl>();
    impl->vulkan = &vulkan;
    impl->queues = &queues;
    impl->retireQueue = &retireQueue;
    impl->buffers = &buffers;
    impl->images = &images;
    impl->samplers = &samplers;

    if (vulkan.caps().bindingBackend == BindingBackend::DescriptorHeap14) {
        auto heap = detail::DescriptorHeapBackend::create(vulkan, requestedLimits);
        if (!heap) {
            return std::unexpected(std::move(heap.error()));
        }
        impl->backend = std::move(*heap);
    } else {
        auto setBackend = detail::SetBindingBackend::create(vulkan, requestedLimits);
        if (!setBackend) {
            return std::unexpected(std::move(setBackend.error()));
        }
        impl->backend = std::move(*setBackend);
    }

    // Create built-in slot 0 default resources.
    auto defSampledImg = images.create(
        ImageDesc{
            ImageType::Image2D,
            Format::Rgba8Unorm,
            1u,
            1u,
            1u,
            1u,
            1u,
            SampleCount::Count1,
            ImageUsage::Sampled | ImageUsage::TransferDst,
            "rhi.bindless.defaultSampledImage"});
    if (!defSampledImg) {
        impl->shutdownBackend(false);
        return std::unexpected(std::move(defSampledImg.error()));
    }
    impl->defaultSampledImage = *defSampledImg;

    auto defSampledView = images.getDefaultView(impl->defaultSampledImage);
    if (!defSampledView) {
        impl->releaseDefaultResources();
        impl->shutdownBackend(false);
        return std::unexpected(std::move(defSampledView.error()));
    }
    impl->defaultSampledView = *defSampledView;

    auto defStorageImg = images.create(
        ImageDesc{
            ImageType::Image2D,
            Format::Rgba8Unorm,
            1u,
            1u,
            1u,
            1u,
            1u,
            SampleCount::Count1,
            ImageUsage::Storage | ImageUsage::TransferDst,
            "rhi.bindless.defaultStorageImage"});
    if (!defStorageImg) {
        impl->releaseDefaultResources();
        impl->shutdownBackend(false);
        return std::unexpected(std::move(defStorageImg.error()));
    }
    impl->defaultStorageImage = *defStorageImg;

    auto defStorageView = images.getDefaultView(impl->defaultStorageImage);
    if (!defStorageView) {
        impl->releaseDefaultResources();
        impl->shutdownBackend(false);
        return std::unexpected(std::move(defStorageView.error()));
    }
    impl->defaultStorageView = *defStorageView;

    if (auto initImgs = initializeDefaultImages(
            vulkan, queues, buffers, images, impl->defaultSampledImage, impl->defaultStorageImage);
        !initImgs) {
        impl->releaseDefaultResources();
        impl->shutdownBackend(false);
        return std::unexpected(std::move(initImgs.error()));
    }

    auto defBuf = buffers.create(
        BufferDesc{
            256u,
            BufferUsage::StorageBuffer | BufferUsage::UniformBuffer | BufferUsage::TransferDst,
            MemoryDomain::CpuToGpu,
            "rhi.bindless.defaultBuffer"});
    if (!defBuf) {
        impl->releaseDefaultResources();
        impl->shutdownBackend(false);
        return std::unexpected(std::move(defBuf.error()));
    }
    impl->defaultBuffer = *defBuf;
    const std::array<std::byte, 256> zeros{};
    if (auto wrote = buffers.write(impl->defaultBuffer, 0u, zeros); !wrote) {
        impl->releaseDefaultResources();
        impl->shutdownBackend(false);
        return std::unexpected(std::move(wrote.error()));
    }

    impl->defaultSampler = samplers.preset(SamplerPreset::LinearRepeat);

    const auto rSampled = detail::RhiAccess::impl(images).resolveView(impl->defaultSampledView);
    const auto rStorage = detail::RhiAccess::impl(images).resolveView(impl->defaultStorageView);
    const auto rBuf = detail::RhiAccess::impl(buffers).resolve(impl->defaultBuffer);
    const auto rSamp = detail::RhiAccess::impl(samplers).resolve(impl->defaultSampler);
    if (!rSampled || !rStorage || !rBuf || !rSamp) {
        impl->releaseDefaultResources();
        impl->shutdownBackend(false);
        return std::unexpected(bindError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "failed to resolve built-in default bindless resources"));
    }
    impl->defaultSampledResolved = *rSampled;
    impl->defaultStorageResolved = *rStorage;
    impl->defaultBufferResolved = *rBuf;
    impl->defaultSamplerResolved = *rSamp;

    if (auto pop = impl->backend->populateDefaults(
            impl->defaultSampledResolved,
            impl->defaultStorageResolved,
            impl->defaultBufferResolved,
            impl->defaultSamplerResolved);
        !pop) {
        impl->releaseDefaultResources();
        impl->shutdownBackend(false);
        return std::unexpected(std::move(pop.error()));
    }

    const BindingPoolLimits& lim = impl->backend->effectiveLimits();
    const auto initPool = [](CategoryPool& pool, std::uint32_t capacity) {
        pool.capacity = capacity;
        pool.activeCount = 0u;
        pool.retiredPending = 0u;
        pool.freeSlots.clear();
        pool.freeSlots.reserve(capacity > 1u ? capacity - 1u : 0u);
        for (std::uint32_t s = capacity; s > 1u; --s) {
            pool.freeSlots.push_back(s - 1u);
        }
    };
    initPool(impl->categoryPools[kindIndex(BindlessKind::SampledImage)], lim.sampledImageCapacity);
    initPool(impl->categoryPools[kindIndex(BindlessKind::StorageImage)], lim.storageImageCapacity);
    initPool(
        impl->categoryPools[kindIndex(BindlessKind::StorageBuffer)], lim.storageBufferCapacity);
    initPool(
        impl->categoryPools[kindIndex(BindlessKind::UniformBuffer)], lim.uniformBufferCapacity);
    initPool(impl->categoryPools[kindIndex(BindlessKind::Sampler)], lim.samplerCapacity);

    // Register cascade destroy hooks so destroying any Image/ImageView/Buffer automatically
    // retires every dependent BindlessHandle safely before the underlying GPU object dies.
    Impl* rawImpl = impl.get();
    std::weak_ptr<AliveState> weakAlive = impl->aliveState;

    detail::RhiAccess::impl(images).registerImageDestroyHook(
        [rawImpl, weakAlive](ImageHandle img, std::span<const ImageViewHandle> /*views*/) {
            auto alive = weakAlive.lock();
            if (!alive || !alive->alive) {
                return;
            }
            const auto it = rawImpl->imageToHandles.find(img.raw);
            if (it == rawImpl->imageToHandles.end()) {
                return;
            }
            const std::vector<BindlessHandle> handles = it->second;
            for (const BindlessHandle h : handles) {
                rawImpl->unregisterHandleInternal(h);
            }
        });

    detail::RhiAccess::impl(images).registerViewDestroyHook(
        [rawImpl, weakAlive](ImageViewHandle view) {
            auto alive = weakAlive.lock();
            if (!alive || !alive->alive) {
                return;
            }
            const auto it = rawImpl->viewToHandles.find(view.raw);
            if (it == rawImpl->viewToHandles.end()) {
                return;
            }
            const std::vector<BindlessHandle> handles = it->second;
            for (const BindlessHandle h : handles) {
                rawImpl->unregisterHandleInternal(h);
            }
        });

    detail::RhiAccess::impl(buffers).registerDestroyHook([rawImpl, weakAlive](BufferHandle buf) {
        auto alive = weakAlive.lock();
        if (!alive || !alive->alive) {
            return;
        }
        const auto it = rawImpl->bufferToHandles.find(buf.raw);
        if (it == rawImpl->bufferToHandles.end()) {
            return;
        }
        const std::vector<BindlessHandle> handles = it->second;
        for (const BindlessHandle h : handles) {
            rawImpl->unregisterHandleInternal(h);
        }
    });

    // Reclaim the already-completed one-shot default-image staging buffer so a freshly
    // constructed Device begins with zero pending RetireQueue entries.
    static_cast<void>(retireQueue.reclaim(queues.completedValues()));

    return std::unique_ptr<BindingSystem>(new BindingSystem(std::move(impl)));
}

void BindingSystem::Impl::bindGlobalResources(
    VkCommandBuffer cmd, VkPipelineBindPoint bindPoint) const noexcept {
    if (backend != nullptr && !shutdownDone) {
        backend->bindGlobalResources(cmd, bindPoint);
    }
}

void BindingSystem::Impl::pushConstants(
    VkCommandBuffer cmd, std::span<const std::byte> data, std::uint32_t offset) const noexcept {
    if (backend != nullptr && !shutdownDone) {
        backend->pushConstants(cmd, data, offset);
    }
}

VkPipelineLayout BindingSystem::Impl::pipelineLayout() const noexcept {
    return backend != nullptr ? backend->pipelineLayout() : VK_NULL_HANDLE;
}

std::span<const VkDescriptorSetAndBindingMappingEXT>
BindingSystem::Impl::heapMappings() const noexcept {
    return backend != nullptr ? backend->heapMappings()
                              : std::span<const VkDescriptorSetAndBindingMappingEXT>{};
}

std::uint64_t BindingSystem::Impl::backendLayoutHash() const noexcept {
    return backend != nullptr ? backend->backendLayoutHash() : 0u;
}

std::uint64_t BindingSystem::Impl::beginGlobalRecordingUse() {
    ownerThread.assertOwnerThread();
    const std::uint64_t token = nextRecordingToken++;
    activeRecordings.push_back(ActiveGlobalRecording{token, {}});
    return token;
}

void BindingSystem::Impl::endGlobalRecordingUse(
    std::uint64_t token, std::optional<SyncPoint> submittedPoint) noexcept {
    ownerThread.assertOwnerThread();
    if (submittedPoint.has_value() && submittedPoint->valid()) {
        lastGlobalSubmit.record(*submittedPoint);
    }
    const auto it = std::ranges::find_if(
        activeRecordings, [token](const ActiveGlobalRecording& rec) { return rec.token == token; });
    if (it == activeRecordings.end()) {
        return;
    }
    for (const RetireRecordId id : it->pinnedRetiredIds) {
        if (id == kInvalidRetireRecordId) {
            continue;
        }
        if (submittedPoint.has_value() && submittedPoint->valid()) {
            retireQueue->unpinAndRecordUse(id, *submittedPoint);
        } else {
            retireQueue->unpinWithoutSubmit(id);
        }
    }
    activeRecordings.erase(it);
}

void BindingSystem::Impl::notifyGlobalSubmit(SyncPoint point) noexcept {
    ownerThread.assertOwnerThread();
    if (point.valid()) {
        lastGlobalSubmit.record(point);
    }
}

void BindingSystem::Impl::eraseReverseMapping(
    std::unordered_map<std::uint64_t, std::vector<BindlessHandle>>& map,
    std::uint64_t key,
    BindlessHandle handle) noexcept {
    const auto it = map.find(key);
    if (it == map.end()) {
        return;
    }
    auto& vec = it->second;
    std::erase(vec, handle);
    if (vec.empty()) {
        map.erase(it);
    }
}

void BindingSystem::Impl::resetSlotToDefaultLocked(BindlessKind kind, std::uint32_t slot) noexcept {
    if (shutdownDone || backend == nullptr || slot == kBindlessDefaultSlot) {
        return;
    }
    switch (kind) {
    case BindlessKind::SampledImage:
        static_cast<void>(backend->writeSampledImage(slot, defaultSampledResolved));
        break;
    case BindlessKind::StorageImage:
        static_cast<void>(backend->writeStorageImage(slot, defaultStorageResolved));
        break;
    case BindlessKind::StorageBuffer:
        static_cast<void>(backend->writeStorageBuffer(
            slot, defaultBufferResolved, 0u, defaultBufferResolved.info.size));
        break;
    case BindlessKind::UniformBuffer:
        static_cast<void>(backend->writeUniformBuffer(
            slot, defaultBufferResolved, 0u, defaultBufferResolved.info.size));
        break;
    case BindlessKind::Sampler:
        static_cast<void>(backend->writeSampler(slot, defaultSamplerResolved));
        break;
    }
}

void BindingSystem::Impl::unregisterHandleInternal(BindlessHandle handle) {
    ownerThread.assertOwnerThread();
    SlotRecord* rec = handlePool.tryGet(handle);
    if (rec == nullptr) {
        return;
    }

    const SlotRecord copy = *rec;
    static_cast<void>(handlePool.destroy(handle));

    if (copy.viewHandle.valid()) {
        eraseReverseMapping(viewToHandles, copy.viewHandle.raw, handle);
    }
    if (copy.imageHandle.valid()) {
        eraseReverseMapping(imageToHandles, copy.imageHandle.raw, handle);
    }
    if (copy.bufferHandle.valid()) {
        eraseReverseMapping(bufferToHandles, copy.bufferHandle.raw, handle);
    }

    CategoryPool& pool = categoryPools[kindIndex(copy.kind)];
    if (pool.activeCount > 0u) {
        --pool.activeCount;
    }
    ++pool.retiredPending;

    // Protect slot AND its underlying GPU resource(s) against all submitted global-bound work
    // AND every currently recording global-bound command buffer!
    const auto protectId = [&](RetireRecordId id) {
        if (id == kInvalidRetireRecordId) {
            return;
        }
        if (!lastGlobalSubmit.empty()) {
            retireQueue->recordUseSet(id, lastGlobalSubmit);
        }
        for (auto& activeRec : activeRecordings) {
            retireQueue->pinForRecording(id);
            activeRec.pinnedRetiredIds.push_back(id);
        }
    };

    protectId(copy.slotRetireId);
    for (const RetireRecordId depId : copy.underlyingRetireIds) {
        protectId(depId);
    }

    if (copy.slotRetireId != kInvalidRetireRecordId) {
        retireQueue->retire(copy.slotRetireId);
    }
}

void BindingSystem::Impl::releaseDefaultResources() noexcept {
    if (aliveState != nullptr) {
        aliveState->alive = false;
    }
    // Unpin any leaked active recordings before shutdown reclaim.
    for (auto& rec : activeRecordings) {
        for (const RetireRecordId id : rec.pinnedRetiredIds) {
            if (id != kInvalidRetireRecordId && retireQueue != nullptr) {
                retireQueue->unpinWithoutSubmit(id);
            }
        }
    }
    activeRecordings.clear();

    if (images != nullptr) {
        if (defaultSampledImage.valid()) {
            static_cast<void>(images->destroy(defaultSampledImage));
            defaultSampledImage = {};
            defaultSampledView = {};
        }
        if (defaultStorageImage.valid()) {
            static_cast<void>(images->destroy(defaultStorageImage));
            defaultStorageImage = {};
            defaultStorageView = {};
        }
    }
    if (buffers != nullptr && defaultBuffer.valid()) {
        static_cast<void>(buffers->destroy(defaultBuffer));
        defaultBuffer = {};
    }
}

void BindingSystem::Impl::shutdownBackend(bool deviceLost) noexcept {
    if (shutdownDone) {
        return;
    }
    shutdownDone = true;
    if (aliveState != nullptr) {
        aliveState->alive = false;
    }
    if (backend != nullptr) {
        backend->shutdown(deviceLost);
    }
}

BindingSystem::BindingSystem(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

BindingSystem::~BindingSystem() {
    if (m_impl != nullptr) {
        m_impl->shutdownBackend(false);
    }
}

BindingBackend BindingSystem::backend() const noexcept {
    return m_impl->backend->kind();
}

const BindingPoolLimits& BindingSystem::limits() const noexcept {
    return m_impl->backend->effectiveLimits();
}

std::expected<BindingInfo, core::Error> BindingSystem::registerSampledImage(ImageViewHandle view) {
    m_impl->ownerThread.assertOwnerThread();
    const auto resolvedView = detail::RhiAccess::impl(*m_impl->images).resolveView(view);
    if (!resolvedView) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerSampledImage called with invalid ImageViewHandle"));
    }
    const auto resolvedImg =
        detail::RhiAccess::impl(*m_impl->images).resolveImage(resolvedView->parentImage);
    if (!resolvedImg || !core::hasAny(resolvedImg->info.usage, ImageUsage::Sampled)) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "image view does not belong to an Image created with ImageUsage::Sampled"));
    }

    auto& pool = m_impl->categoryPools[Impl::kindIndex(BindlessKind::SampledImage)];
    if (pool.freeSlots.empty()) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "SampledImage Bindless slot pool exhausted"));
    }
    const std::uint32_t slot = pool.freeSlots.back();

    if (auto wrote = m_impl->backend->writeSampledImage(slot, *resolvedView); !wrote) {
        return std::unexpected(std::move(wrote.error()));
    }
    pool.freeSlots.pop_back();

    Impl* rawImpl = m_impl.get();
    std::weak_ptr<Impl::AliveState> weakAlive = m_impl->aliveState;
    const RetireRecordId slotRetireId = m_impl->retireQueue->track(
        RetireResourceKind::BindlessSlot, [rawImpl, weakAlive, slot]() noexcept {
            auto alive = weakAlive.lock();
            if (!alive || !alive->alive) {
                return;
            }
            rawImpl->resetSlotToDefaultLocked(BindlessKind::SampledImage, slot);
            auto& p = rawImpl->categoryPools[Impl::kindIndex(BindlessKind::SampledImage)];
            if (p.retiredPending > 0u) {
                --p.retiredPending;
            }
            p.freeSlots.push_back(slot);
        });

    Impl::SlotRecord rec{};
    rec.kind = BindlessKind::SampledImage;
    rec.slot = slot;
    rec.slotRetireId = slotRetireId;
    rec.underlyingRetireIds = {resolvedView->retireId, resolvedImg->retireId};
    rec.imageHandle = resolvedView->parentImage;
    rec.viewHandle = view;

    const BindlessHandle handle = m_impl->handlePool.create(rec);
    if (!handle.valid()) {
        m_impl->retireQueue->retire(slotRetireId);
        return std::unexpected(bindError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "BindingSystem handle pool exhausted"));
    }
    ++pool.activeCount;
    m_impl->viewToHandles[view.raw].push_back(handle);
    m_impl->imageToHandles[resolvedView->parentImage.raw].push_back(handle);
    return BindingInfo{handle, slot, BindlessKind::SampledImage};
}

std::expected<BindingInfo, core::Error> BindingSystem::registerStorageImage(ImageViewHandle view) {
    m_impl->ownerThread.assertOwnerThread();
    const auto resolvedView = detail::RhiAccess::impl(*m_impl->images).resolveView(view);
    if (!resolvedView) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerStorageImage called with invalid ImageViewHandle"));
    }
    const auto resolvedImg =
        detail::RhiAccess::impl(*m_impl->images).resolveImage(resolvedView->parentImage);
    if (!resolvedImg || !core::hasAny(resolvedImg->info.usage, ImageUsage::Storage)) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "image view does not belong to an Image created with ImageUsage::Storage"));
    }

    auto& pool = m_impl->categoryPools[Impl::kindIndex(BindlessKind::StorageImage)];
    if (pool.freeSlots.empty()) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "StorageImage Bindless slot pool exhausted"));
    }
    const std::uint32_t slot = pool.freeSlots.back();

    if (auto wrote = m_impl->backend->writeStorageImage(slot, *resolvedView); !wrote) {
        return std::unexpected(std::move(wrote.error()));
    }
    pool.freeSlots.pop_back();

    Impl* rawImpl = m_impl.get();
    std::weak_ptr<Impl::AliveState> weakAlive = m_impl->aliveState;
    const RetireRecordId slotRetireId = m_impl->retireQueue->track(
        RetireResourceKind::BindlessSlot, [rawImpl, weakAlive, slot]() noexcept {
            auto alive = weakAlive.lock();
            if (!alive || !alive->alive) {
                return;
            }
            rawImpl->resetSlotToDefaultLocked(BindlessKind::StorageImage, slot);
            auto& p = rawImpl->categoryPools[Impl::kindIndex(BindlessKind::StorageImage)];
            if (p.retiredPending > 0u) {
                --p.retiredPending;
            }
            p.freeSlots.push_back(slot);
        });

    Impl::SlotRecord rec{};
    rec.kind = BindlessKind::StorageImage;
    rec.slot = slot;
    rec.slotRetireId = slotRetireId;
    rec.underlyingRetireIds = {resolvedView->retireId, resolvedImg->retireId};
    rec.imageHandle = resolvedView->parentImage;
    rec.viewHandle = view;

    const BindlessHandle handle = m_impl->handlePool.create(rec);
    if (!handle.valid()) {
        m_impl->retireQueue->retire(slotRetireId);
        return std::unexpected(bindError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "BindingSystem handle pool exhausted"));
    }
    ++pool.activeCount;
    m_impl->viewToHandles[view.raw].push_back(handle);
    m_impl->imageToHandles[resolvedView->parentImage.raw].push_back(handle);
    return BindingInfo{handle, slot, BindlessKind::StorageImage};
}

std::expected<BindingInfo, core::Error> BindingSystem::registerStorageBuffer(
    BufferHandle buffer, std::uint64_t offset, std::uint64_t size) {
    m_impl->ownerThread.assertOwnerThread();
    const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(buffer);
    if (!resolved || !core::hasAny(resolved->info.usage, BufferUsage::StorageBuffer)) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerStorageBuffer requires a valid StorageBuffer handle"));
    }
    if (offset >= resolved->info.size) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerStorageBuffer offset out of bounds"));
    }
    const std::uint64_t resolvedSize = (size == kWholeSize) ? (resolved->info.size - offset) : size;
    if (resolvedSize == 0u || resolvedSize > resolved->info.size - offset) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerStorageBuffer size out of bounds"));
    }
    const std::uint64_t align = m_impl->vulkan->caps().minStorageBufferOffsetAlignment;
    if (align > 1u && (offset % align) != 0u) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerStorageBuffer offset violates minStorageBufferOffsetAlignment"));
    }

    auto& pool = m_impl->categoryPools[Impl::kindIndex(BindlessKind::StorageBuffer)];
    if (pool.freeSlots.empty()) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "StorageBuffer Bindless slot pool exhausted"));
    }
    const std::uint32_t slot = pool.freeSlots.back();

    if (auto wrote = m_impl->backend->writeStorageBuffer(slot, *resolved, offset, resolvedSize);
        !wrote) {
        return std::unexpected(std::move(wrote.error()));
    }
    pool.freeSlots.pop_back();

    Impl* rawImpl = m_impl.get();
    std::weak_ptr<Impl::AliveState> weakAlive = m_impl->aliveState;
    const RetireRecordId slotRetireId = m_impl->retireQueue->track(
        RetireResourceKind::BindlessSlot, [rawImpl, weakAlive, slot]() noexcept {
            auto alive = weakAlive.lock();
            if (!alive || !alive->alive) {
                return;
            }
            rawImpl->resetSlotToDefaultLocked(BindlessKind::StorageBuffer, slot);
            auto& p = rawImpl->categoryPools[Impl::kindIndex(BindlessKind::StorageBuffer)];
            if (p.retiredPending > 0u) {
                --p.retiredPending;
            }
            p.freeSlots.push_back(slot);
        });

    Impl::SlotRecord rec{};
    rec.kind = BindlessKind::StorageBuffer;
    rec.slot = slot;
    rec.slotRetireId = slotRetireId;
    rec.underlyingRetireIds = {resolved->retireId, kInvalidRetireRecordId};
    rec.bufferHandle = buffer;

    const BindlessHandle handle = m_impl->handlePool.create(rec);
    if (!handle.valid()) {
        m_impl->retireQueue->retire(slotRetireId);
        return std::unexpected(bindError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "BindingSystem handle pool exhausted"));
    }
    ++pool.activeCount;
    m_impl->bufferToHandles[buffer.raw].push_back(handle);
    return BindingInfo{handle, slot, BindlessKind::StorageBuffer};
}

std::expected<BindingInfo, core::Error> BindingSystem::registerUniformBuffer(
    BufferHandle buffer, std::uint64_t offset, std::uint64_t size) {
    m_impl->ownerThread.assertOwnerThread();
    const auto resolved = detail::RhiAccess::impl(*m_impl->buffers).resolve(buffer);
    if (!resolved || !core::hasAny(resolved->info.usage, BufferUsage::UniformBuffer)) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerUniformBuffer requires a valid UniformBuffer handle"));
    }
    if (offset >= resolved->info.size) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerUniformBuffer offset out of bounds"));
    }
    const std::uint64_t resolvedSize = (size == kWholeSize) ? (resolved->info.size - offset) : size;
    if (resolvedSize == 0u || resolvedSize > resolved->info.size - offset) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerUniformBuffer size out of bounds"));
    }
    const std::uint64_t align = m_impl->vulkan->caps().minUniformBufferOffsetAlignment;
    if (align > 1u && (offset % align) != 0u) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerUniformBuffer offset violates minUniformBufferOffsetAlignment"));
    }

    auto& pool = m_impl->categoryPools[Impl::kindIndex(BindlessKind::UniformBuffer)];
    if (pool.freeSlots.empty()) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "UniformBuffer Bindless slot pool exhausted"));
    }
    const std::uint32_t slot = pool.freeSlots.back();

    if (auto wrote = m_impl->backend->writeUniformBuffer(slot, *resolved, offset, resolvedSize);
        !wrote) {
        return std::unexpected(std::move(wrote.error()));
    }
    pool.freeSlots.pop_back();

    Impl* rawImpl = m_impl.get();
    std::weak_ptr<Impl::AliveState> weakAlive = m_impl->aliveState;
    const RetireRecordId slotRetireId = m_impl->retireQueue->track(
        RetireResourceKind::BindlessSlot, [rawImpl, weakAlive, slot]() noexcept {
            auto alive = weakAlive.lock();
            if (!alive || !alive->alive) {
                return;
            }
            rawImpl->resetSlotToDefaultLocked(BindlessKind::UniformBuffer, slot);
            auto& p = rawImpl->categoryPools[Impl::kindIndex(BindlessKind::UniformBuffer)];
            if (p.retiredPending > 0u) {
                --p.retiredPending;
            }
            p.freeSlots.push_back(slot);
        });

    Impl::SlotRecord rec{};
    rec.kind = BindlessKind::UniformBuffer;
    rec.slot = slot;
    rec.slotRetireId = slotRetireId;
    rec.underlyingRetireIds = {resolved->retireId, kInvalidRetireRecordId};
    rec.bufferHandle = buffer;

    const BindlessHandle handle = m_impl->handlePool.create(rec);
    if (!handle.valid()) {
        m_impl->retireQueue->retire(slotRetireId);
        return std::unexpected(bindError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "BindingSystem handle pool exhausted"));
    }
    ++pool.activeCount;
    m_impl->bufferToHandles[buffer.raw].push_back(handle);
    return BindingInfo{handle, slot, BindlessKind::UniformBuffer};
}

std::expected<BindingInfo, core::Error> BindingSystem::registerSampler(SamplerHandle sampler) {
    m_impl->ownerThread.assertOwnerThread();
    const auto resolved = detail::RhiAccess::impl(*m_impl->samplers).resolve(sampler);
    if (!resolved) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "registerSampler called with invalid SamplerHandle"));
    }

    auto& pool = m_impl->categoryPools[Impl::kindIndex(BindlessKind::Sampler)];
    if (pool.freeSlots.empty()) {
        return std::unexpected(bindError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "Sampler Bindless slot pool exhausted"));
    }
    const std::uint32_t slot = pool.freeSlots.back();

    if (auto wrote = m_impl->backend->writeSampler(slot, *resolved); !wrote) {
        return std::unexpected(std::move(wrote.error()));
    }
    pool.freeSlots.pop_back();

    Impl* rawImpl = m_impl.get();
    std::weak_ptr<Impl::AliveState> weakAlive = m_impl->aliveState;
    const RetireRecordId slotRetireId = m_impl->retireQueue->track(
        RetireResourceKind::BindlessSlot, [rawImpl, weakAlive, slot]() noexcept {
            auto alive = weakAlive.lock();
            if (!alive || !alive->alive) {
                return;
            }
            rawImpl->resetSlotToDefaultLocked(BindlessKind::Sampler, slot);
            auto& p = rawImpl->categoryPools[Impl::kindIndex(BindlessKind::Sampler)];
            if (p.retiredPending > 0u) {
                --p.retiredPending;
            }
            p.freeSlots.push_back(slot);
        });

    Impl::SlotRecord rec{};
    rec.kind = BindlessKind::Sampler;
    rec.slot = slot;
    rec.slotRetireId = slotRetireId;
    rec.underlyingRetireIds = {resolved->retireId, kInvalidRetireRecordId};
    rec.samplerHandle = sampler;

    const BindlessHandle handle = m_impl->handlePool.create(rec);
    if (!handle.valid()) {
        m_impl->retireQueue->retire(slotRetireId);
        return std::unexpected(bindError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "BindingSystem handle pool exhausted"));
    }
    ++pool.activeCount;
    return BindingInfo{handle, slot, BindlessKind::Sampler};
}

std::optional<std::uint32_t> BindingSystem::resolve(BindlessHandle handle) const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    const Impl::SlotRecord* rec = m_impl->handlePool.tryGet(handle);
    if (rec == nullptr) {
        return std::nullopt;
    }
    return rec->slot;
}

std::optional<BindingInfo> BindingSystem::info(BindlessHandle handle) const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    const Impl::SlotRecord* rec = m_impl->handlePool.tryGet(handle);
    if (rec == nullptr) {
        return std::nullopt;
    }
    return BindingInfo{handle, rec->slot, rec->kind};
}

std::optional<BindingInfo>
BindingSystem::findActiveBySlot(BindlessKind kind, std::uint32_t shaderIndex) const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    std::optional<BindingInfo> found;
    m_impl->handlePool.forEach([&](BindlessHandle handle, const Impl::SlotRecord& rec) noexcept {
        if (!found.has_value() && rec.kind == kind && rec.slot == shaderIndex) {
            found = BindingInfo{handle, rec.slot, rec.kind};
        }
    });
    return found;
}

void BindingSystem::unregister(BindlessHandle handle) {
    m_impl->unregisterHandleInternal(handle);
}

ImageHandle BindingSystem::defaultSampledImage() const noexcept {
    return m_impl->defaultSampledImage;
}

ImageViewHandle BindingSystem::defaultSampledImageView() const noexcept {
    return m_impl->defaultSampledView;
}

ImageHandle BindingSystem::defaultStorageImage() const noexcept {
    return m_impl->defaultStorageImage;
}

ImageViewHandle BindingSystem::defaultStorageImageView() const noexcept {
    return m_impl->defaultStorageView;
}

BufferHandle BindingSystem::defaultBuffer() const noexcept {
    return m_impl->defaultBuffer;
}

SamplerHandle BindingSystem::defaultSampler() const noexcept {
    return m_impl->defaultSampler;
}

std::uint32_t BindingSystem::activeSlotCount(BindlessKind kind) const noexcept {
    return m_impl->categoryPools[Impl::kindIndex(kind)].activeCount;
}

std::uint32_t BindingSystem::retiredPendingCount(BindlessKind kind) const noexcept {
    return m_impl->categoryPools[Impl::kindIndex(kind)].retiredPending;
}

} // namespace ar::rhi
