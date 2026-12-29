#pragma once

#include <cstdint>
#include <deque>
#include <expected>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "HzbOcclusionGpu.h"
#include "SdsmGpu.h"
#include "core/Error.h"
#include "render/frame/FrameProfile.h"
#include "render/frame/FrameTimings.h"
#include "render/graph/RenderGraph.h"
#include "rhi/Buffer.h"
#include "rhi/Device.h"
#include "rhi/GpuTimings.h"

namespace ar::render {

struct CpuFrameTimingInput {
    std::optional<double> cullMs{};
    double recordSubmitMs = 0.0;
    double totalCpuMs = 0.0;
    std::optional<std::uint32_t> visibleCount{};
    std::optional<std::uint32_t> drawCount{};
    bool overflowed = false;
    bool scheduledGpuCountsReadback = false;
    bool scheduledHzbStatsReadback = false;
    bool scheduledSdsmStatsReadback = false;
    std::uint32_t indirectCapacity = 0u;
    std::uint32_t totalInstanceCount = 0u;
    std::uint64_t totalTriangleCount = 0u;
    std::uint64_t additionalHzbMemoryBytes = 0u;
    std::uint64_t additionalSdsmMemoryBytes = 0u;
    std::array<float, 4> fixedCascadeSplitFar{};
    std::array<float, 4> fixedCascadeWorldTexelSize{};
    std::optional<std::uint8_t> occlusionMode{};
    std::optional<double> transparentCullMs{};
    std::optional<double> transparentSortMs{};
    std::uint32_t transparentInstanceCount = 0u;
    std::uint32_t transparentDrawCount = 0u;
};

struct HarvestedSlotCounts {
    std::optional<std::uint32_t> visibleCount{};
    std::optional<std::uint32_t> drawCount{};
    std::optional<bool> overflowed{};
    std::optional<gpu::HzbCullStatsGpu> hzbStats{};
    std::optional<gpu::SdsmReadbackStatsGpu> sdsmStats{};
};

// Peer component in `ar_render` managing per-frame-slot indirect count readback buffers,
// decoupled GPU timing harvesting, and correlation by `submittedFrame`.
// Never assumes `lastGpuTimings()` belongs to the currently recycled frame slot.
class FrameTelemetry {
public:
    FrameTelemetry() = default;
    ~FrameTelemetry() = default;
    FrameTelemetry(const FrameTelemetry&) = delete;
    FrameTelemetry& operator=(const FrameTelemetry&) = delete;

    [[nodiscard]] std::expected<void, core::Error>
    init(rhi::Device& device, std::uint32_t frameSlotCount, bool readIndirectCounts);

    // Called right after `Renderer::prepareFrame()` confirms the old submission for `slotIndex`
    // has completed on the GPU and BEFORE the new frame overwrites that slot. Reads any pending
    // 8B indirect count buffer and caches it keyed by the slot's old `submittedFrame`.
    void onSlotReady(rhi::Device& device, std::uint32_t slotIndex) noexcept;

    // Reads all pending slot count buffers after `device.waitIdle()` (used by drain).
    void harvestAllPendingSlots(rhi::Device& device) noexcept;

    // Appends the lightweight 8B "IndirectCountsReadback" transfer pass when enabled.
    // Returns true if the pass was scheduled, false if disabled/not applicable, or error if
    // RenderGraph registration fails.
    [[nodiscard]] std::expected<bool, core::Error> addIndirectCountsReadback(
        rhi::Device& device, RenderGraph& graph, std::uint32_t slotIndex, RgBuffer countsBuffer);

    [[nodiscard]] std::expected<bool, core::Error> addHzbCullStatsReadback(
        rhi::Device& device, RenderGraph& graph, std::uint32_t slotIndex, RgBuffer statsBuffer);

    [[nodiscard]] std::expected<bool, core::Error> addSdsmStatsReadback(
        rhi::Device& device, RenderGraph& graph, std::uint32_t slotIndex, RgBuffer statsBuffer);

    // Records CPU timings and frame metadata after a frame has been presented.
    void recordPresentedFrame(
        std::uint64_t submittedFrame, std::uint32_t slotIndex, const CpuFrameTimingInput& input);

    // Independently ingests a completed dynamic GPU timing frame keyed by `raw.submittedFrame`
    // and correlates it with cached CPU metadata and slot counts for that exact `submittedFrame`.
    // When `device` is non-null and the matching slot still holds unharvested counts for this
    // now-completed `submittedFrame`, harvests that slot before correlation.
    void ingestGpuTiming(const rhi::GpuTimingFrame& raw, rhi::Device* device = nullptr);

    // Pure CPU helper exposed for unit testing: directly registers harvested slot counts for a
    // specific `submittedFrame`.
    void
    recordHarvestedSlotCountsForFrame(std::uint64_t submittedFrame, HarvestedSlotCounts counts);

    [[nodiscard]] CpuFrameTimings lastCpuTimings() const noexcept {
        return m_lastCpu;
    }
    [[nodiscard]] GpuFrameTimings latestGpuTimings() const noexcept {
        return m_latestGpu;
    }
    [[nodiscard]] const rhi::GpuTimingFrame& latestRawGpuTimings() const noexcept {
        return m_latestRawGpu;
    }
    [[nodiscard]] const FrameProfile& latestFrameProfile() const noexcept {
        return m_latestProfile;
    }
    [[nodiscard]] std::vector<GpuFrameTimings> takeCompletedGpuTimings();
    [[nodiscard]] std::vector<FrameProfile> takeCompletedFrameProfiles();
    [[nodiscard]] std::uint64_t droppedFrameCount() const noexcept {
        return m_droppedFrameCount;
    }
    [[nodiscard]] std::uint64_t historyOverwrites() const noexcept {
        return m_historyOverwrites;
    }
    [[nodiscard]] std::size_t pendingCompletedGpuCount() const noexcept {
        return m_completedGpu.size();
    }
    [[nodiscard]] std::size_t pendingCompletedProfileCount() const noexcept {
        return m_completedProfiles.size();
    }
    [[nodiscard]] const std::string& lastLateDropReason() const noexcept {
        return m_lastLateDropReason;
    }

    void release(rhi::Device& device) noexcept;

private:
    struct FrameMeta {
        std::uint64_t submittedFrame = 0u;
        std::uint64_t presentationFrameNumber = 0u;
        std::optional<std::uint32_t> visibleCount{};
        std::optional<std::uint32_t> drawCount{};
        bool overflowed = false;
        std::uint32_t totalInstanceCount = 0u;
        std::uint64_t totalTriangleCount = 0u;
        std::uint64_t additionalHzbMemoryBytes = 0u;
        std::uint64_t additionalSdsmMemoryBytes = 0u;
        std::array<float, 4> fixedCascadeSplitFar{};
        std::array<float, 4> fixedCascadeWorldTexelSize{};
        std::optional<std::uint8_t> occlusionMode{};
    };

    struct SlotState {
        rhi::BufferHandle indirectCountsReadback{};
        rhi::BufferHandle hzbStatsReadback{};
        rhi::BufferHandle sdsmStatsReadback{};
        std::uint64_t pendingSubmittedFrame = 0u;
        std::uint32_t pendingIndirectCapacity = 0u;
        bool hasPendingReadback = false;
        bool hasPendingHzbStats = false;
        bool hasPendingSdsmStats = false;
    };

    void harvestSlot(rhi::Device& device, SlotState& slot) noexcept;
    void pruneMaps() noexcept;
    [[nodiscard]] bool hasIngestedFrame(std::uint64_t submittedFrame) const noexcept;
    void recordIngestedFrame(std::uint64_t submittedFrame);

    std::vector<SlotState> m_slots;
    bool m_readIndirectCounts = false;
    std::uint64_t m_presentedFrameCounter = 0u;
    CpuFrameTimings m_lastCpu{};
    GpuFrameTimings m_latestGpu{};
    rhi::GpuTimingFrame m_latestRawGpu{};
    FrameProfile m_latestProfile{};
    std::deque<GpuFrameTimings> m_completedGpu;
    std::deque<FrameProfile> m_completedProfiles;
    std::unordered_map<std::uint64_t, FrameMeta> m_pendingMetaByFrame;
    std::unordered_map<std::uint64_t, HarvestedSlotCounts> m_slotCountsByFrame;
    std::deque<std::uint64_t> m_ingestedFrames;
    std::uint64_t m_evictedSubmittedWatermark = 0u;
    std::uint64_t m_droppedFrameCount = 0u;
    std::uint64_t m_historyOverwrites = 0u;
    std::string m_lastLateDropReason;
};

} // namespace ar::render
