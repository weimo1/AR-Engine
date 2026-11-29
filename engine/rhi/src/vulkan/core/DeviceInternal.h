#pragma once

#include <memory>

#include "core/ThreadAffinity.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/BufferPool.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/ImagePool.h"
#include "rhi/Pipeline.h"
#include "rhi/Queue.h"
#include "rhi/Readback.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"
#include "rhi/Swapchain.h"
#include "rhi/Uploader.h"
#include "vulkan/core/DeviceChildRegistry.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/VulkanDevice.h"
#include "vulkan/execution/GpuTimestampPool.h"
#include "vulkan/pipeline/DriverPipelineCache.h"

namespace ar::rhi {

// Device::Impl teardown contract (enforced explicitly in Device::close()):
//   Phase 1: Stop accepting async uploads + waitIdle() (unless deviceLost).
//   Phase 2: Close all surviving child objects (CommandContext, Swapchain) via `children.closeAll`
//            so VkCommandPools, VkSwapchainKHR, imported images, and recording borrows release
//            while ImageStore and RetireQueue are still alive.
//   Phase 3: Persist DriverPipelineCache (normal close only) and destroy Layer 5/4 managers
//            (timestamps -> pipelines -> shaders -> driverPipelineCache -> binding defaults ->
//             readback -> uploader -> staging -> transient pools).
//   Phase 4: Drain RetireQueue (or abandonAll on deviceLost), shut down BindingSystem backend,
//            destroy Layer 2 stores (samplers -> images -> buffers), drain RetireQueue again,
//            destroy QueueScheduler.
//   Phase 5: Close VulkanDevice (VmaAllocator -> VkDevice -> DebugMessenger -> VkInstance -> DLL).
struct Device::Impl {
    core::ThreadOwnerGuard ownerThread;
    detail::VulkanDevice vulkan;
    detail::DeviceChildRegistry children;
    std::unique_ptr<QueueScheduler> queues;
    FrameClock frameClock{2u};
    RetireQueue retireQueue;
    std::unique_ptr<BufferStore> buffers;
    std::unique_ptr<ImageStore> images;
    std::unique_ptr<SamplerLibrary> samplers;
    std::unique_ptr<TransientBufferPool> transientBuffers;
    std::unique_ptr<TransientImagePool> transientImages;
    std::unique_ptr<FrameStagingRing> staging;
    std::unique_ptr<AsyncUploader> uploader;
    std::unique_ptr<ReadbackChannel> readback;
    std::unique_ptr<BindingSystem> binding;
    std::unique_ptr<ShaderLibrary> shaders;
    std::unique_ptr<detail::DriverPipelineCache> driverPipelineCache;
    std::unique_ptr<PipelineCache> pipelines;
    std::unique_ptr<detail::GpuTimestampPool> timestamps;
    bool closed = false;
    CloseResult cachedCloseResult{};
};

} // namespace ar::rhi
