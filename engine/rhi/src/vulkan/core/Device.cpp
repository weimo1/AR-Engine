#include "rhi/Device.h"

#include <utility>

#include "vulkan/binding/BindingSystem.h"
#include "vulkan/core/DeviceInternal.h"
#include "vulkan/execution/CommandContext.h"
#include "vulkan/execution/GpuTimestampPool.h"
#include "vulkan/execution/Swapchain.h"
#include "vulkan/pipeline/PipelineCache.h"
#include "vulkan/pipeline/ShaderLibrary.h"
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
        if (impl->binding != nullptr) {
            impl->binding->impl().releaseDefaultResources();
        }
        impl->readback.reset();
        impl->uploader.reset();
        impl->staging.reset();
        if (impl->transientImages != nullptr) {
            impl->transientImages->impl().releaseAll();
            impl->transientImages.reset();
        }
        if (impl->transientBuffers != nullptr) {
            impl->transientBuffers->impl().releaseAll();
            impl->transientBuffers.reset();
        }
        impl->retireQueue.reclaimAllForShutdown();
        if (impl->binding != nullptr) {
            impl->binding->impl().shutdownBackend(false);
            impl->binding.reset();
        }
        impl->samplers.reset();
        impl->images.reset();
        impl->buffers.reset();
        impl->retireQueue.reclaimAllForShutdown();
        impl->queues.reset();
        const CloseResult cleaned = impl->vulkan.close(false);
        return DeviceCreateFailure{
            std::move(primary), cleaned.errors, cleaned.residualResources};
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
    impl->pipelines = PipelineCache::Impl::create(
        impl->vulkan, impl->retireQueue, *impl->binding, *impl->shaders);

    auto timestamps = detail::GpuTimestampPool::create(impl->vulkan, desc.maxFramesInFlight);
    if (!timestamps) {
        return std::unexpected(rollbackImpl(std::move(timestamps.error())));
    }
    impl->timestamps = std::move(*timestamps);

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
        return std::unexpected(core::Error{
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "Device::createCommandContext called on a closed device"});
    }
    return CommandContext::Impl::create(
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
}

std::expected<std::unique_ptr<Swapchain>, core::Error>
Device::createSwapchain(const SwapchainDesc& desc) {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return std::unexpected(core::Error{
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "Device::createSwapchain called on a closed device"});
    }
    return Swapchain::Impl::create(
        m_impl->vulkan,
        *m_impl->queues,
        m_impl->retireQueue,
        *m_impl->images,
        desc,
        m_impl->frameClock.maxFramesInFlight());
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

std::expected<std::uint64_t, core::Error> Device::beginFrame() {
    m_impl->ownerThread.assertOwnerThread();
    if (m_impl->closed) {
        return std::unexpected(core::Error{
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "Device::beginFrame called on a closed device"});
    }
    if (isDeviceLost()) {
        return std::unexpected(core::Error{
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
        return std::unexpected(core::Error{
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

    // Tear down sub-managers in strict reverse dependency order while VMA & VkDevice are alive.
    if (m_impl->timestamps != nullptr) {
        m_impl->timestamps->shutdown(deviceLost);
        m_impl->timestamps.reset();
    }
    m_impl->pipelines.reset();
    m_impl->shaders.reset();
    if (m_impl->binding != nullptr && !deviceLost) {
        m_impl->binding->impl().releaseDefaultResources();
    }
    m_impl->readback.reset();
    m_impl->uploader.reset();
    m_impl->staging.reset();
    if (m_impl->transientImages != nullptr) {
        if (!deviceLost) {
            m_impl->transientImages->impl().releaseAll();
        }
        m_impl->transientImages.reset();
    }
    if (m_impl->transientBuffers != nullptr) {
        if (!deviceLost) {
            m_impl->transientBuffers->impl().releaseAll();
        }
        m_impl->transientBuffers.reset();
    }

    if (deviceLost) {
        m_impl->retireQueue.abandonAll();
        if (m_impl->binding != nullptr) {
            m_impl->binding->impl().shutdownBackend(true);
            m_impl->binding.reset();
        }
        m_impl->samplers.reset();
        m_impl->images.reset();
        m_impl->buffers.reset();
        if (m_impl->queues != nullptr) {
            m_impl->queues->impl().destroySemaphores(true);
            m_impl->queues.reset();
        }
    } else {
        m_impl->retireQueue.reclaimAllForShutdown();
        if (m_impl->binding != nullptr) {
            m_impl->binding->impl().shutdownBackend(false);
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
