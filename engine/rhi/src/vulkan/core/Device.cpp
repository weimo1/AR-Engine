#include "rhi/Device.h"

#include <fstream>
#include <utility>
#include <vector>

#include "vulkan/binding/BindingSystem.h"
#include "vulkan/core/DeviceInternal.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/execution/CommandContext.h"
#include "vulkan/execution/GpuTimestampPool.h"
#include "vulkan/execution/Swapchain.h"
#include "vulkan/pipeline/DriverPipelineCache.h"
#include "vulkan/pipeline/PipelineCache.h"
#include "vulkan/pipeline/ShaderLibrary.h"
#include "vulkan/pipeline/ShaderValidator.h"
#include "vulkan/resources/AsyncUploader.h"
#include "vulkan/resources/BufferStore.h"
#include "vulkan/resources/FrameStagingRing.h"
#include "vulkan/resources/ImageStore.h"
#include "vulkan/resources/ReadbackChannel.h"
#include "vulkan/resources/SamplerLibrary.h"
#include "vulkan/resources/TransientBufferPool.h"
#include "vulkan/resources/TransientImagePool.h"

namespace ar::rhi {

std::expected<std::unique_ptr<Device>, DeviceCreateFailure>
Device::create(const DeviceDesc& desc, core::DiagnosticSession& diagnostics) {
    auto vulkan = detail::VulkanDevice::create(desc, diagnostics);
    if (!vulkan) {
        return std::unexpected(std::move(vulkan.error()));
    }

    auto impl = std::make_unique<Impl>();
    impl->vulkan = std::move(*vulkan);
    impl->frameClock = FrameClock(desc.maxFramesInFlight);

    const auto rollbackImpl = [&](core::Error primary) -> DeviceCreateFailure {
        if (impl->uploader != nullptr) {
            impl->uploader->stopAccepting();
        }
        if (impl->timestamps != nullptr) {
            impl->timestamps->shutdown(false);
            impl->timestamps.reset();
        }
        impl->pipelines.reset();
        impl->shaders.reset();
        if (impl->driverPipelineCache != nullptr) {
            impl->driverPipelineCache->saveAndDestroy(true);
            impl->driverPipelineCache.reset();
        }
        if (impl->binding != nullptr) {
            detail::RhiAccess::impl(*impl->binding).releaseDefaultResources();
        }
        impl->readback.reset();
        impl->uploader.reset();
        impl->staging.reset();
        if (impl->transientImages != nullptr) {
            detail::RhiAccess::impl(*impl->transientImages).releaseAll();
            impl->transientImages.reset();
        }
        if (impl->transientBuffers != nullptr) {
            detail::RhiAccess::impl(*impl->transientBuffers).releaseAll();
            impl->transientBuffers.reset();
        }
        impl->retireQueue.reclaimAllForShutdown();
        if (impl->binding != nullptr) {
            detail::RhiAccess::impl(*impl->binding).shutdownBackend(false);
            impl->binding.reset();
        }
        impl->samplers.reset();
        impl->images.reset();
        impl->buffers.reset();
        impl->retireQueue.reclaimAllForShutdown();
        impl->queues.reset();
        const CloseResult cleaned = impl->vulkan.close(false);
        return DeviceCreateFailure{std::move(primary), cleaned.errors, cleaned.residualResources};
    };

    auto queues = QueueScheduler::Impl::create(impl->vulkan);
    if (!queues) {
        return std::unexpected(rollbackImpl(std::move(queues.error())));
    }
    impl->queues = std::move(*queues);

    impl->buffers = BufferStore::Impl::create(impl->vulkan, impl->retireQueue);
    impl->images = ImageStore::Impl::create(impl->vulkan, impl->retireQueue);

    auto samplers = SamplerLibrary::Impl::create(impl->vulkan, impl->retireQueue);
    if (!samplers) {
        return std::unexpected(rollbackImpl(std::move(samplers.error())));
    }
    impl->samplers = std::move(*samplers);

    impl->transientBuffers = TransientBufferPool::Impl::create(*impl->buffers);
    impl->transientImages = TransientImagePool::Impl::create(impl->vulkan, *impl->images);

    auto staging = FrameStagingRing::Impl::create(
        impl->vulkan, *impl->queues, impl->retireQueue, *impl->buffers, desc.stagingRingBytes);
    if (!staging) {
        return std::unexpected(rollbackImpl(std::move(staging.error())));
    }
    impl->staging = std::move(*staging);

    auto uploader = AsyncUploader::Impl::create(
        impl->vulkan,
        *impl->queues,
        impl->retireQueue,
        *impl->buffers,
        *impl->images,
        desc.asyncUploadStaticRingBytes);
    if (!uploader) {
        return std::unexpected(rollbackImpl(std::move(uploader.error())));
    }
    impl->uploader = std::move(*uploader);

    impl->readback = ReadbackChannel::Impl::create(
        impl->vulkan, *impl->queues, impl->retireQueue, *impl->buffers, *impl->images);

    auto binding = BindingSystem::Impl::create(
        impl->vulkan,
        *impl->queues,
        impl->retireQueue,
        *impl->buffers,
        *impl->images,
        *impl->samplers,
        desc.bindingLimits);
    if (!binding) {
        return std::unexpected(rollbackImpl(std::move(binding.error())));
    }
    impl->binding = std::move(*binding);

    impl->shaders = ShaderLibrary::Impl::create(impl->vulkan, impl->retireQueue);

    auto driverCache =
        detail::DriverPipelineCache::create(impl->vulkan, desc.pipelineCacheDirectory);
    if (!driverCache) {
        return std::unexpected(rollbackImpl(std::move(driverCache.error())));
    }
    impl->driverPipelineCache = std::move(*driverCache);

    impl->pipelines = PipelineCache::Impl::create(
        impl->vulkan,
        impl->retireQueue,
        *impl->binding,
        *impl->shaders,
        impl->driverPipelineCache.get());

    auto timestamps = detail::GpuTimestampPool::create(impl->vulkan, desc.maxFramesInFlight);
    if (!timestamps) {
        return std::unexpected(rollbackImpl(std::move(timestamps.error())));
    }
    impl->timestamps = std::move(*timestamps);

    const DeviceCaps& caps = impl->vulkan.caps();
    if (caps.validationEnabled) {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.validation.enabled",
             "Vulkan validation layers enabled",
             std::nullopt}));
    }
    if (caps.bindingBackend == BindingBackend::DescriptorHeap14) {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.device.descriptor-heap.enabled",
             "Vulkan 1.4 VK_EXT_descriptor_heap enabled",
             std::nullopt}));
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.binding.heap.ready",
             "Descriptor Heap binding backend ready",
             std::nullopt}));
    } else {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.binding.set.ready",
             "Descriptor Set binding backend ready",
             std::nullopt}));
    }

    return std::unique_ptr<Device>(new Device(std::move(impl)));
}

Device::Device(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

Device::~Device() {
    if (m_impl != nullptr && !m_impl->closed) {
        static_cast<void>(close());
    }
}

const DeviceCaps& Device::caps() const noexcept {
    return m_impl->vulkan.caps();
}

FormatFeatures Device::formatFeatures(Format format) const noexcept {
    const auto idx = static_cast<std::size_t>(format);
    if (idx >= kFormatCount) {
        return FormatFeatures::None;
    }
    return m_impl->vulkan.caps().formatFeatures[idx];
}

std::expected<ImageFormatSupport, core::Error>
Device::queryImageFormatSupport(const ImageFormatQuery& query) const {
    if (m_impl->closed) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "Device::queryImageFormatSupport called on a closed device"});
    }
    return m_impl->vulkan.queryImageFormatSupport(query);
}

QueueScheduler& Device::queues() noexcept {
    return *m_impl->queues;
}

const QueueScheduler& Device::queues() const noexcept {
    return *m_impl->queues;
}

FrameClock& Device::frameClock() noexcept {
    return m_impl->frameClock;
}

const FrameClock& Device::frameClock() const noexcept {
    return m_impl->frameClock;
}

RetireQueue& Device::retireQueue() noexcept {
    return m_impl->retireQueue;
}

const RetireQueue& Device::retireQueue() const noexcept {
    return m_impl->retireQueue;
}

BufferStore& Device::buffers() noexcept {
    return *m_impl->buffers;
}

const BufferStore& Device::buffers() const noexcept {
    return *m_impl->buffers;
}

ImageStore& Device::images() noexcept {
    return *m_impl->images;
}

const ImageStore& Device::images() const noexcept {
    return *m_impl->images;
}

SamplerLibrary& Device::samplers() noexcept {
    return *m_impl->samplers;
}

const SamplerLibrary& Device::samplers() const noexcept {
    return *m_impl->samplers;
}

TransientBufferPool& Device::transientBuffers() noexcept {
    return *m_impl->transientBuffers;
}

const TransientBufferPool& Device::transientBuffers() const noexcept {
    return *m_impl->transientBuffers;
}

TransientImagePool& Device::transientImages() noexcept {
    return *m_impl->transientImages;
}

const TransientImagePool& Device::transientImages() const noexcept {
    return *m_impl->transientImages;
}

FrameStagingRing& Device::staging() noexcept {
    return *m_impl->staging;
}

const FrameStagingRing& Device::staging() const noexcept {
    return *m_impl->staging;
}

AsyncUploader& Device::uploader() noexcept {
    return *m_impl->uploader;
}

const AsyncUploader& Device::uploader() const noexcept {
    return *m_impl->uploader;
}

ReadbackChannel& Device::readback() noexcept {
    return *m_impl->readback;
}

const ReadbackChannel& Device::readback() const noexcept {
    return *m_impl->readback;
}

BindingSystem& Device::binding() noexcept {
    return *m_impl->binding;
}

const BindingSystem& Device::binding() const noexcept {
    return *m_impl->binding;
}

ShaderLibrary& Device::shaders() noexcept {
    return *m_impl->shaders;
}

const ShaderLibrary& Device::shaders() const noexcept {
    return *m_impl->shaders;
}

PipelineCache& Device::pipelines() noexcept {
    return *m_impl->pipelines;
}

const PipelineCache& Device::pipelines() const noexcept {
    return *m_impl->pipelines;
}

std::expected<std::unique_ptr<CommandContext>, core::Error>
Device::createCommandContext(QueueType queue) {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Output,
                "Device::createCommandContext called on a closed device"});
    }
    auto created = CommandContext::Impl::create(
        m_impl->vulkan,
        *m_impl->queues,
        m_impl->frameClock,
        m_impl->retireQueue,
        *m_impl->buffers,
        *m_impl->images,
        *m_impl->binding,
        *m_impl->pipelines,
        *m_impl->timestamps,
        queue,
        m_impl->frameClock.maxFramesInFlight());
    if (created) {
        auto& childImpl = detail::RhiAccess::impl(**created);
        childImpl.childRegistry = &m_impl->children;
        m_impl->children.registerChild(&childImpl, &CommandContext::Impl::closeFromDevice);
    }
    return created;
}

std::expected<std::unique_ptr<Swapchain>, core::Error>
Device::createSwapchain(const SwapchainDesc& desc) {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Output,
                "Device::createSwapchain called on a closed device"});
    }
    auto created = Swapchain::Impl::create(
        m_impl->vulkan,
        *m_impl->queues,
        m_impl->retireQueue,
        *m_impl->images,
        desc,
        m_impl->frameClock.maxFramesInFlight());
    if (created) {
        auto& childImpl = detail::RhiAccess::impl(**created);
        childImpl.childRegistry = &m_impl->children;
        m_impl->children.registerChild(&childImpl, &Swapchain::Impl::closeFromDevice);
    }
    return created;
}

const GpuTimingFrame& Device::lastGpuTimings() const noexcept {
    return m_impl->timestamps->lastTimingFrame();
}

const GpuTimingFrame& Device::harvestGpuTimings() {
    m_impl->ownerThread.assertOwnerThread();
    if (!m_impl->closed && m_impl->timestamps != nullptr && m_impl->queues != nullptr) {
        static_cast<void>(m_impl->queues->refreshCompletedValues());
        m_impl->timestamps->harvest(m_impl->queues->completedValues());
    }
    return m_impl->timestamps->lastTimingFrame();
}

std::expected<ShaderReloadResult, core::Error> Device::reloadShader(
    ShaderHandle target, std::span<const std::uint32_t> newSpirv, const ShaderMeta& newMeta) {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Output,
                "Device::reloadShader called on a closed device"});
    }
    if (isDeviceLost()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Output,
                "Device::reloadShader rejected after VK_ERROR_DEVICE_LOST"});
    }

    auto& shaderImpl = detail::RhiAccess::impl(*m_impl->shaders);
    const auto oldShader = shaderImpl.resolve(target);
    if (!oldShader) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Device::reloadShader target ShaderHandle is invalid or destroyed"});
    }
    if (newMeta.stage != oldShader->meta.stage) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Device::reloadShader cannot change shader stage across reload"});
    }

    ShaderMeta effectiveMeta = newMeta;
    if (!effectiveMeta.id.valid()) {
        effectiveMeta.id = oldShader->meta.id;
    }
    if (effectiveMeta.debugId.empty()) {
        effectiveMeta.debugId = oldShader->meta.debugId;
    }

    if (auto valid =
            detail::ShaderValidator::validateShaderBindings(effectiveMeta, *m_impl->binding);
        !valid) {
        return std::unexpected(std::move(valid.error()));
    }

    auto cand = shaderImpl.createCandidate(newSpirv, effectiveMeta);
    if (!cand) {
        return std::unexpected(std::move(cand.error()));
    }

    auto& pipeImpl = detail::RhiAccess::impl(*m_impl->pipelines);
    auto prepared = pipeImpl.prepareShaderReload(target, cand->module, cand->meta);
    if (!prepared) {
        shaderImpl.discardCandidate(*cand);
        return std::unexpected(std::move(prepared.error()));
    }

    const std::uint64_t newHash = cand->meta.contentHash64;
    const std::size_t rebuilt = pipeImpl.commitShaderReload(std::move(*prepared));
    if (auto committed = shaderImpl.commitCandidate(target, std::move(*cand)); !committed) {
        return std::unexpected(std::move(committed.error()));
    }
    return ShaderReloadResult{rebuilt, newHash};
}

std::expected<ShaderReloadResult, core::Error> Device::reloadShaderFromFiles(
    ShaderHandle target,
    const std::filesystem::path& spvPath,
    const std::filesystem::path& metaPath) {
    m_impl->ownerThread.assertOwnerThread();
    std::ifstream file(spvPath, std::ios::binary | std::ios::ate);
    if (!file) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "unable to open reload SPIR-V file: " + spvPath.string()});
    }
    const std::streamsize byteSize = file.tellg();
    if (byteSize <= 0 || (byteSize % 4) != 0) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "reload SPIR-V file size is zero or not 4-byte aligned: " + spvPath.string()});
    }
    file.seekg(0, std::ios::beg);
    std::vector<std::uint32_t> words(static_cast<std::size_t>(byteSize) / 4u);
    if (!file.read(reinterpret_cast<char*>(words.data()), byteSize)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "failed reading reload SPIR-V file: " + spvPath.string()});
    }

    ShaderMeta meta{};
    if (!metaPath.empty()) {
        auto parsed = ShaderLibrary::parseMetaFile(metaPath);
        if (!parsed) {
            return std::unexpected(std::move(parsed.error()));
        }
        meta = std::move(*parsed);
    } else if (const ShaderMeta* existing = m_impl->shaders->findMeta(target);
               existing != nullptr) {
        meta = *existing;
        meta.contentHash64 = 0u;
    }
    return reloadShader(target, words, meta);
}

std::expected<std::uint64_t, core::Error> Device::beginFrame() {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Output,
                "Device::beginFrame called on a closed device"});
    }
    if (isDeviceLost()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Output,
                "Device::beginFrame rejected after VK_ERROR_DEVICE_LOST"});
    }
    auto frame = m_impl->frameClock.beginFrame(*m_impl->queues);
    if (!frame) {
        return std::unexpected(std::move(frame.error()));
    }
    const auto completed = m_impl->queues->completedValues();
    m_impl->timestamps->harvest(completed);
    m_impl->staging->reclaimCompleted(completed);
    m_impl->uploader->reclaimCompleted(completed);
    m_impl->transientBuffers->beginFrame(*frame, completed);
    m_impl->transientImages->beginFrame(*frame, completed);
    m_impl->retireQueue.reclaim(completed);
    return *frame;
}

void Device::endFrame(SyncPoint graphicsSubmitPoint) noexcept {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return;
    }
    m_impl->frameClock.recordFrameSubmission(graphicsSubmitPoint);
}

bool Device::isDeviceLost() const noexcept {
    return m_impl->queues != nullptr && m_impl->queues->isDeviceLost();
}

bool Device::isClosed() const noexcept {
    return m_impl->closed;
}

std::expected<void, core::Error> Device::waitIdle() {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Cleanup,
                "Device::waitIdle called on a closed device"});
    }
    return m_impl->queues->waitIdle();
}

CloseResult Device::close() {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return m_impl->cachedCloseResult;
    }
    m_impl->closed = true;

    CloseResult finalResult;
    finalResult.closed = true;

    if (m_impl->uploader != nullptr) {
        m_impl->uploader->stopAccepting();
    }

    bool deviceLost = isDeviceLost();
    if (!deviceLost && m_impl->queues != nullptr) {
        if (auto idle = m_impl->queues->waitIdle(); !idle) {
            finalResult.errors.push_back(std::move(idle.error()));
            deviceLost = isDeviceLost();
        }
    }

    // Phase 2: Close all surviving child CommandContexts and Swapchains while ImageStore &
    // RetireQueue are still alive, turning surviving caller unique_ptrs into safe inert handles.
    m_impl->children.closeAll(deviceLost);

    // Phase 3: Tear down sub-managers in strict reverse dependency order while VMA & VkDevice live.
    if (m_impl->timestamps != nullptr) {
        m_impl->timestamps->shutdown(deviceLost);
        m_impl->timestamps.reset();
    }
    m_impl->pipelines.reset();
    m_impl->shaders.reset();
    if (m_impl->driverPipelineCache != nullptr) {
        m_impl->driverPipelineCache->saveAndDestroy(deviceLost);
        m_impl->driverPipelineCache.reset();
    }
    if (m_impl->binding != nullptr && !deviceLost) {
        detail::RhiAccess::impl(*m_impl->binding).releaseDefaultResources();
    }
    m_impl->readback.reset();
    m_impl->uploader.reset();
    m_impl->staging.reset();
    if (m_impl->transientImages != nullptr) {
        if (!deviceLost) {
            detail::RhiAccess::impl(*m_impl->transientImages).releaseAll();
        }
        m_impl->transientImages.reset();
    }
    if (m_impl->transientBuffers != nullptr) {
        if (!deviceLost) {
            detail::RhiAccess::impl(*m_impl->transientBuffers).releaseAll();
        }
        m_impl->transientBuffers.reset();
    }

    if (deviceLost) {
        m_impl->retireQueue.abandonAll();
        if (m_impl->binding != nullptr) {
            detail::RhiAccess::impl(*m_impl->binding).shutdownBackend(true);
            m_impl->binding.reset();
        }
        m_impl->samplers.reset();
        m_impl->images.reset();
        m_impl->buffers.reset();
        if (m_impl->queues != nullptr) {
            detail::RhiAccess::impl(*m_impl->queues).destroySemaphores(true);
            m_impl->queues.reset();
        }
    } else {
        m_impl->retireQueue.reclaimAllForShutdown();
        if (m_impl->binding != nullptr) {
            detail::RhiAccess::impl(*m_impl->binding).shutdownBackend(false);
            m_impl->binding.reset();
        }
        m_impl->samplers.reset();
        m_impl->images.reset();
        m_impl->buffers.reset();
        m_impl->retireQueue.reclaimAllForShutdown();
        m_impl->queues.reset();
    }

    CloseResult vulkanClose = m_impl->vulkan.close(deviceLost);
    if (!vulkanClose.resourcesReleased) {
        finalResult.resourcesReleased = false;
    }
    for (auto& rr : vulkanClose.residualResources) {
        finalResult.residualResources.push_back(rr);
    }
    for (auto& err : vulkanClose.errors) {
        finalResult.errors.push_back(std::move(err));
    }

    m_impl->cachedCloseResult = finalResult;
    return finalResult;
}

} // namespace ar::rhi
