#include "render/FrameTelemetry.h"

#include <array>
#include <span>
#include <string_view>
#include <utility>

namespace ar::render {
namespace {

constexpr std::size_t kMaxCachedFrames = 64u;

[[nodiscard]] core::Error
makeTelemetryError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

[[nodiscard]] rhi::GpuFrameTimings mapGpuTimingFrame(
    const rhi::GpuTimingFrame& raw,
    const std::optional<std::uint64_t>& presentationFrameNumber,
    const std::optional<std::uint32_t>& visibleCount,
    const std::optional<std::uint32_t>& drawCount,
    bool overflowed) {
    rhi::GpuFrameTimings out{};
    out.frameNumber = presentationFrameNumber.value_or(raw.submittedFrame);
    out.available = raw.available;
    out.unavailableReason = raw.unavailableReason;
    out.visibleCount = visibleCount;
    out.drawCount = drawCount;
    out.overflowed = overflowed;

    if (!raw.available) {
        return out;
    }
    const auto accumulate = [](std::optional<double>& dst, double value) {
        dst = dst.value_or(0.0) + value;
    };
    for (const auto& pass : raw.passes) {
        const std::string_view name = pass.debugName;
        if (name == "CullClear" || name == "GpuCull" || name == "SceneGpuCull") {
            accumulate(out.cullMs, pass.durationMs);
        } else if (name == "Shadow" || name == "DirectionalShadow") {
            accumulate(out.shadowMs, pass.durationMs);
        } else if (name == "GBuffer") {
            accumulate(out.geometryMs, pass.durationMs);
        } else if (name == "DeferredLighting") {
            accumulate(out.lightingMs, pass.durationMs);
        } else if (name == "Skybox") {
            accumulate(out.skyboxMs, pass.durationMs);
        } else if (name == "TransparentForward") {
            accumulate(out.transparentMs, pass.durationMs);
        } else if (name == "OitAccumulation") {
            accumulate(out.oitAccumMs, pass.durationMs);
            accumulate(out.transparentMs, pass.durationMs);
        } else if (name == "OitComposite") {
            accumulate(out.oitCompositeMs, pass.durationMs);
            accumulate(out.transparentMs, pass.durationMs);
        } else if (name == "DisplayPass" || name == "Display") {
            accumulate(out.displayMs, pass.durationMs);
        } else if (name == "OverlayPass" || name == "Overlay") {
            accumulate(out.overlayMs, pass.durationMs);
        }
    }
    out.totalGpuMs = raw.totalGpuMs;
    return out;
}

} // namespace

std::expected<void, core::Error>
FrameTelemetry::init(rhi::Device& device, std::uint32_t frameSlotCount, bool readIndirectCounts) {
    release(device);
    m_readIndirectCounts = readIndirectCounts;
    m_slots.resize(frameSlotCount);
    if (!readIndirectCounts) {
        return {};
    }
    for (auto& slot : m_slots) {
        auto cntBuf = device.buffers().create(
            {8u,
             rhi::BufferUsage::TransferDst,
             rhi::MemoryDomain::GpuToCpu,
             "IndirectCountsReadback"});
        if (!cntBuf) {
            release(device);
            return std::unexpected(cntBuf.error());
        }
        slot.indirectCountsReadback = *cntBuf;
    }
    return {};
}

void FrameTelemetry::harvestSlot(rhi::Device& device, SlotState& slot) noexcept {
    if (!slot.hasPendingReadback) {
        return;
    }
    if (slot.indirectCountsReadback.valid() && slot.pendingSubmittedFrame != 0u) {
        std::array<std::uint32_t, 2> counts{};
        if (device.buffers().read(
                slot.indirectCountsReadback, 0u, std::as_writable_bytes(std::span{counts}))) {
            m_slotCountsByFrame[slot.pendingSubmittedFrame] =
                HarvestedSlotCounts{counts[0], counts[1], counts[0] > slot.pendingIndirectCapacity};
        }
    }
    slot.hasPendingReadback = false;
    slot.pendingSubmittedFrame = 0u;
    slot.pendingIndirectCapacity = 0u;
    pruneMaps();
}

void FrameTelemetry::onSlotReady(rhi::Device& device, std::uint32_t slotIndex) noexcept {
    if (slotIndex >= m_slots.size()) {
        return;
    }
    harvestSlot(device, m_slots[slotIndex]);
}

void FrameTelemetry::harvestAllPendingSlots(rhi::Device& device) noexcept {
    for (auto& slot : m_slots) {
        harvestSlot(device, slot);
    }
}

std::expected<bool, core::Error> FrameTelemetry::addIndirectCountsReadback(
    rhi::Device& device, RenderGraph& graph, std::uint32_t slotIndex, RgBuffer countsBuffer) {
    if (!m_readIndirectCounts || slotIndex >= m_slots.size() || !countsBuffer.valid()) {
        return false;
    }
    const auto& slot = m_slots[slotIndex];
    if (!slot.indirectCountsReadback.valid()) {
        return false;
    }
    const RgBuffer dstCounts = graph.importBuffer(
        "AsyncIndirectCountsDst",
        device.buffers(),
        slot.indirectCountsReadback,
        RgBufferSyncState{},
        RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
    struct AsyncCountsData {
        RgTransferBuffer src{};
        RgTransferBuffer dst{};
    };
    const std::uint16_t passId = graph.addTransferPass<AsyncCountsData>(
        "IndirectCountsReadback",
        [&](TransferPassBuilder& b, AsyncCountsData& d) {
            b.markSideEffect();
            d.src = b.readBuffer(countsBuffer);
            d.dst = b.writeBuffer(dstCounts).token;
        },
        [](TransferContext& ctx, const AsyncCountsData& d) {
            const rhi::BufferCopyRegion region{0u, 0u, 8u};
            ctx.copyBuffer(d.src, d.dst, std::span{&region, 1u});
        });
    if (passId == kInvalidRgResourceId) {
        return std::unexpected(makeTelemetryError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "FrameTelemetry failed to register IndirectCountsReadback transfer pass"));
    }
    return true;
}

void FrameTelemetry::recordPresentedFrame(
    std::uint64_t submittedFrame, std::uint32_t slotIndex, const CpuFrameTimingInput& input) {
    ++m_presentedFrameCounter;
    m_lastCpu = rhi::CpuFrameTimings{};
    m_lastCpu.frameNumber = m_presentedFrameCounter;
    m_lastCpu.cullMs = input.cullMs;
    m_lastCpu.transparentCullMs = input.transparentCullMs;
    m_lastCpu.transparentSortMs = input.transparentSortMs;
    m_lastCpu.recordSubmitMs = input.recordSubmitMs;
    m_lastCpu.totalCpuMs = input.totalCpuMs;
    m_lastCpu.visibleCount = input.visibleCount;
    m_lastCpu.drawCount = input.drawCount;
    m_lastCpu.transparentInstanceCount = input.transparentInstanceCount;
    m_lastCpu.transparentDrawCount = input.transparentDrawCount;
    m_lastCpu.overflowed = input.overflowed;

    m_pendingMetaByFrame[submittedFrame] = FrameMeta{
        submittedFrame,
        m_presentedFrameCounter,
        input.visibleCount,
        input.drawCount,
        input.overflowed};

    if (input.scheduledGpuCountsReadback && slotIndex < m_slots.size()) {
        auto& slot = m_slots[slotIndex];
        slot.pendingSubmittedFrame = submittedFrame;
        slot.pendingIndirectCapacity = input.indirectCapacity;
        slot.hasPendingReadback = true;
    }
    pruneMaps();
}

void FrameTelemetry::recordHarvestedSlotCountsForFrame(
    std::uint64_t submittedFrame, HarvestedSlotCounts counts) {
    if (submittedFrame == 0u) {
        return;
    }
    m_slotCountsByFrame[submittedFrame] = counts;
    pruneMaps();
}

void FrameTelemetry::ingestGpuTiming(const rhi::GpuTimingFrame& raw, rhi::Device* device) {
    if (!raw.available) {
        if (!m_latestGpu.available && !raw.unavailableReason.empty()) {
            m_latestGpu.unavailableReason = raw.unavailableReason;
        }
        return;
    }
    if (raw.submittedFrame == 0u || raw.submittedFrame == m_lastHarvestedSubmittedFrame) {
        return;
    }
    m_lastHarvestedSubmittedFrame = raw.submittedFrame;
    m_latestRawGpu = raw;

    // If GPU timing arrived before the slot was recycled by onSlotReady(), harvest the exact slot
    // belonging to this now-completed submittedFrame before correlating.
    if (device != nullptr && !m_slotCountsByFrame.contains(raw.submittedFrame)) {
        for (auto& slot : m_slots) {
            if (slot.hasPendingReadback && slot.pendingSubmittedFrame == raw.submittedFrame) {
                harvestSlot(*device, slot);
                break;
            }
        }
    }

    std::optional<std::uint64_t> presentationFrameNumber;
    std::optional<std::uint32_t> visibleCount;
    std::optional<std::uint32_t> drawCount;
    bool overflowed = false;

    if (const auto metaIt = m_pendingMetaByFrame.find(raw.submittedFrame);
        metaIt != m_pendingMetaByFrame.end()) {
        presentationFrameNumber = metaIt->second.presentationFrameNumber;
        visibleCount = metaIt->second.visibleCount;
        drawCount = metaIt->second.drawCount;
        overflowed = metaIt->second.overflowed;
        m_pendingMetaByFrame.erase(metaIt);
    }

    if (const auto countsIt = m_slotCountsByFrame.find(raw.submittedFrame);
        countsIt != m_slotCountsByFrame.end()) {
        visibleCount = countsIt->second.visibleCount;
        drawCount = countsIt->second.drawCount;
        overflowed = countsIt->second.overflowed;
        m_slotCountsByFrame.erase(countsIt);
    }

    rhi::GpuFrameTimings mapped =
        mapGpuTimingFrame(raw, presentationFrameNumber, visibleCount, drawCount, overflowed);
    m_latestGpu = mapped;
    m_completedGpu.push_back(std::move(mapped));
}

std::vector<rhi::GpuFrameTimings> FrameTelemetry::takeCompletedGpuTimings() {
    std::vector<rhi::GpuFrameTimings> out;
    out.swap(m_completedGpu);
    return out;
}

void FrameTelemetry::pruneMaps() noexcept {
    while (m_pendingMetaByFrame.size() > kMaxCachedFrames) {
        auto oldest = m_pendingMetaByFrame.begin();
        for (auto it = m_pendingMetaByFrame.begin(); it != m_pendingMetaByFrame.end(); ++it) {
            if (it->first < oldest->first) {
                oldest = it;
            }
        }
        m_pendingMetaByFrame.erase(oldest);
    }
    while (m_slotCountsByFrame.size() > kMaxCachedFrames) {
        auto oldest = m_slotCountsByFrame.begin();
        for (auto it = m_slotCountsByFrame.begin(); it != m_slotCountsByFrame.end(); ++it) {
            if (it->first < oldest->first) {
                oldest = it;
            }
        }
        m_slotCountsByFrame.erase(oldest);
    }
}

void FrameTelemetry::release(rhi::Device& device) noexcept {
    for (auto& slot : m_slots) {
        if (slot.indirectCountsReadback.valid()) {
            static_cast<void>(device.buffers().destroy(slot.indirectCountsReadback));
            slot.indirectCountsReadback = {};
        }
        slot.hasPendingReadback = false;
        slot.pendingSubmittedFrame = 0u;
        slot.pendingIndirectCapacity = 0u;
    }
    m_slots.clear();
    m_pendingMetaByFrame.clear();
    m_slotCountsByFrame.clear();
}

} // namespace ar::render
