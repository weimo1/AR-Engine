#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <unordered_set>
#include <vector>

#include <volk.h>

#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Image.h"
#include "rhi/Pipeline.h"
#include "rhi/Queue.h"
#include "vulkan/core/DeviceChildRegistry.h"
#include "vulkan/core/VulkanDevice.h"
#include "vulkan/execution/GpuTimestampPool.h"

namespace ar::rhi {

struct CommandContext::Impl {
    struct PoolSlot {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        SyncPoint inUseUntil{};
    };

    detail::DeviceChildRegistry* childRegistry = nullptr;
    const detail::VulkanDevice* vulkan = nullptr;
    QueueScheduler* queues = nullptr;
    FrameClock* frameClock = nullptr;
    RetireQueue* retireQueue = nullptr;
    BufferStore* buffers = nullptr;
    ImageStore* images = nullptr;
    BindingSystem* binding = nullptr;
    PipelineCache* pipelines = nullptr;
    detail::GpuTimestampPool* timestamps = nullptr;

    QueueType queueType = QueueType::Graphics;
    std::uint32_t queueFamilyIndex = 0u;
    std::vector<PoolSlot> slots;
    std::uint32_t activeSlot = 0u;
    bool recording = false;
    bool renderingActive = false;
    bool destroyed = false;

    // Recording-scoped hazard tracking & uncommitted image state deltas
    std::vector<RetireRecordId> pinnedIds;
    std::unordered_set<RetireRecordId> pinnedSet;
    std::vector<ImageStateDelta> pendingImageDeltas;
    std::optional<std::uint64_t> globalRecordingToken;

    // Lightweight state deduplication
    PipelineHandle boundPipeline{};
    VkPipelineBindPoint boundBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    bool hasBoundPipeline = false;
    std::uint8_t globalBoundMask = 0u; // bit0=Heap, bit1=SetGraphics, bit2=SetCompute
    bool wantsGlobalBind = false;
    BufferHandle boundIndexBuffer{};
    std::uint64_t boundIndexOffset = 0u;
    IndexType boundIndexType = IndexType::Uint32;

    // Optional GPU timestamp pass recording
    std::optional<detail::GpuTimestampPool::RecordingHandle> tsRecording;
    bool activePassOpen = false;
    std::uint32_t openPassIndex = 0u;
    std::uint32_t dispatchCount = 0u;

    [[nodiscard]] static std::expected<std::unique_ptr<CommandContext>, core::Error> create(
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
        std::uint32_t maxFramesInFlight);

    ~Impl();

    void pin(RetireRecordId id);
    void ensureGlobalBoundFor(VkPipelineBindPoint bindPoint);
    void releaseRecordingState(std::optional<SyncPoint> submittedPoint) noexcept;
    void destroyPools(bool deviceLost) noexcept;
    static void closeFromDevice(void* raw, bool deviceLost) noexcept;

    [[nodiscard]] VkCommandBuffer currentCmd() const noexcept {
        return slots[activeSlot].cmd;
    }
};

} // namespace ar::rhi
