#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include <volk.h>

#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/Image.h"
#include "rhi/Queue.h"
#include "rhi/Sampler.h"
#include "vulkan/binding/BindingBackend.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi {

struct BindingSystem::Impl {
    struct AliveState {
        bool alive = true;
    };

    struct CategoryPool {
        std::uint32_t capacity = 0u;
        std::uint32_t activeCount = 0u;
        std::uint32_t retiredPending = 0u;
        std::vector<std::uint32_t> freeSlots;
    };

    struct SlotRecord {
        BindlessKind kind = BindlessKind::SampledImage;
        std::uint32_t slot = 0u;
        RetireRecordId slotRetireId = kInvalidRetireRecordId;
        std::array<RetireRecordId, 2> underlyingRetireIds{
            kInvalidRetireRecordId, kInvalidRetireRecordId};
        ImageHandle imageHandle{};
        ImageViewHandle viewHandle{};
        BufferHandle bufferHandle{};
        SamplerHandle samplerHandle{};
    };

    struct ActiveGlobalRecording {
        std::uint64_t token = 0u;
        std::vector<RetireRecordId> pinnedRetiredIds;
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    QueueScheduler* queues = nullptr;
    RetireQueue* retireQueue = nullptr;
    BufferStore* buffers = nullptr;
    ImageStore* images = nullptr;
    SamplerLibrary* samplers = nullptr;

    std::shared_ptr<AliveState> aliveState = std::make_shared<AliveState>();
    std::unique_ptr<detail::IBindingBackend> backend;
    std::array<CategoryPool, 5> categoryPools{};
    core::SlotPool<SlotRecord, BindlessTag> handlePool;

    // Reverse lookup indexes for O(1) cascade unregister when underlying resources are destroyed.
    std::unordered_map<std::uint64_t, std::vector<BindlessHandle>> viewToHandles;
    std::unordered_map<std::uint64_t, std::vector<BindlessHandle>> imageToHandles;
    std::unordered_map<std::uint64_t, std::vector<BindlessHandle>> bufferToHandles;

    // Built-in slot 0 default resources (owned for Device lifetime).
    ImageHandle defaultSampledImage{};
    ImageViewHandle defaultSampledView{};
    ImageHandle defaultStorageImage{};
    ImageViewHandle defaultStorageView{};
    BufferHandle defaultBuffer{};
    SamplerHandle defaultSampler{};
    ResolvedImageView defaultSampledResolved{};
    ResolvedImageView defaultStorageResolved{};
    ResolvedBuffer defaultBufferResolved{};
    ResolvedSampler defaultSamplerResolved{};

    // Cross-queue global bindless hazard tracking.
    SyncPointSet lastGlobalSubmit{};
    std::uint64_t nextRecordingToken = 1u;
    std::vector<ActiveGlobalRecording> activeRecordings;
    bool shutdownDone = false;

    [[nodiscard]] static std::expected<std::unique_ptr<BindingSystem>, core::Error> create(
        const detail::VulkanDevice& vulkan,
        QueueScheduler& queues,
        RetireQueue& retireQueue,
        BufferStore& buffers,
        ImageStore& images,
        SamplerLibrary& samplers,
        const BindingPoolLimits& requestedLimits);

    // CommandContext / execution hooks:
    void bindGlobalResources(VkCommandBuffer cmd, VkPipelineBindPoint bindPoint) const noexcept;
    void pushConstants(
        VkCommandBuffer cmd,
        std::span<const std::byte> data,
        std::uint32_t offset = 0u) const noexcept;
    [[nodiscard]] VkPipelineLayout pipelineLayout() const noexcept;
    [[nodiscard]] std::span<const VkDescriptorSetAndBindingMappingEXT>
    heapMappings() const noexcept;
    [[nodiscard]] std::uint64_t backendLayoutHash() const noexcept;

    [[nodiscard]] std::uint64_t beginGlobalRecordingUse();
    void
    endGlobalRecordingUse(std::uint64_t token, std::optional<SyncPoint> submittedPoint) noexcept;
    void notifyGlobalSubmit(SyncPoint point) noexcept;

    // Deterministic teardown (called before RetireQueue::reclaimAllForShutdown() in
    // Device::close()).
    void releaseDefaultResources() noexcept;
    void shutdownBackend(bool deviceLost) noexcept;

    // Internal helpers
    [[nodiscard]] static constexpr std::size_t kindIndex(BindlessKind kind) noexcept {
        return static_cast<std::size_t>(kind);
    }
    void unregisterHandleInternal(BindlessHandle handle);
    void resetSlotToDefaultLocked(BindlessKind kind, std::uint32_t slot) noexcept;
    void eraseReverseMapping(
        std::unordered_map<std::uint64_t, std::vector<BindlessHandle>>& map,
        std::uint64_t key,
        BindlessHandle handle) noexcept;
};

} // namespace ar::rhi
