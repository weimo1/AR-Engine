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
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/VulkanDevice.h"
#include "vulkan/execution/GpuTimestampPool.h"

namespace ar::rhi {

struct Device::Impl {
    core::ThreadOwnerGuard ownerThread;
    detail::VulkanDevice vulkan;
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
    std::unique_ptr<PipelineCache> pipelines;
    std::unique_ptr<detail::GpuTimestampPool> timestamps;
    bool closed = false;
    CloseResult cachedCloseResult{};
};

} // namespace ar::rhi
