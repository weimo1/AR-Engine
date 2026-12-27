#include "render/frame/FrameTelemetry.h"
#include "passes/common/CheckedGraphPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <string_view>
#include <utility>

namespace ar::render {
namespace {

constexpr std::size_t kMaxCachedFrames = 64u;
constexpr std::size_t kMaxCompletedQueueFrames = 256u;

[[nodiscard]] core::Error
makeTelemetryError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

[[nodiscard]] FrameProfile buildFrameProfile(
    const rhi::GpuTimingFrame& raw,
    const std::optional<std::uint64_t>& presentationFrameNumber,
    const std::optional<std::uint32_t>& visibleCount,
    const std::optional<std::uint32_t>& drawCount,
    bool overflowed,
    std::uint64_t droppedFrameCount,
    std::uint64_t historyOverwrites) {
    FrameProfile profile{};
    profile.submittedFrame = raw.submittedFrame;
    profile.presentedFrame = presentationFrameNumber;
    profile.visibleCount = visibleCount;
    profile.drawCount = drawCount;
    profile.overflowed = overflowed;
    profile.available = raw.available;
    profile.unavailableReason = raw.unavailableReason;
    profile.droppedFrameCount = droppedFrameCount;
    profile.historyOverwrites = historyOverwrites;

    if (!raw.available) {
        return profile;
    }

    profile.passes.reserve(raw.passes.size());
    for (const auto& pass : raw.passes) {
        const std::string label =
            pass.debugName.empty() ? std::string("UnnamedPass") : pass.debugName;
        std::uint32_t occurrence = 0u;
        for (const auto& existing : profile.passes) {
            if (existing.label == label && existing.viewId == 0u) {
                ++occurrence;
            }
        }
        PassSample sample{};
        sample.name = pass.passName;
        sample.viewId = 0u;
        sample.occurrence = occurrence;
        sample.label = label;
        if (std::isfinite(pass.durationMs) && pass.durationMs >= 0.0) {
            sample.gpuMs = pass.durationMs;
        }
        profile.passes.push_back(std::move(sample));
    }

    if (std::isfinite(raw.totalGpuMs) && raw.totalGpuMs >= 0.0) {
        profile.gpuTotalMs = raw.totalGpuMs;
    }
    return profile;
}

[[nodiscard]] GpuFrameTimings mapGpuTimingFromProfile(const FrameProfile& profile) {
    GpuFrameTimings out{};
    out.frameNumber = profile.presentedFrame.value_or(profile.submittedFrame);
    out.available = profile.available;
    out.unavailableReason = profile.unavailableReason;
    out.visibleCount = profile.visibleCount;
    out.drawCount = profile.drawCount;
    out.overflowed = profile.overflowed;

    if (!profile.available) {
        return out;
    }
    const auto accumulate = [](std::optional<double>& dst, double value) {
        dst = dst.value_or(0.0) + value;
    };
    for (const auto& pass : profile.passes) {
        if (!pass.gpuMs.has_value()) {
            continue;
        }
        const std::string_view name = pass.label;
        const double ms = *pass.gpuMs;
        if (name == "CullClear" || name == "GpuCull" || name == "SceneGpuCull") {
            accumulate(out.cullMs, ms);
        } else if (name.starts_with("CullCascade") || name.starts_with("CullMaskCascade")) {
            const std::size_t digitPos =
                name.starts_with("CullMaskCascade") ? std::size_t{15u} : std::size_t{11u};
            if (digitPos < name.size() && name[digitPos] >= '0' && name[digitPos] <= '3') {
                const auto idx = static_cast<std::size_t>(name[digitPos] - '0');
                accumulate(out.shadowCascadeCullMs[idx], ms);
            }
            accumulate(out.cullMs, ms);
        } else if (name == "Shadow" || name == "DirectionalShadow") {
            accumulate(out.shadowMs, ms);
        } else if (name.starts_with("ShadowCascade")) {
            if (name.size() >= 14u && name[13] >= '0' && name[13] <= '3') {
                const auto idx = static_cast<std::size_t>(name[13] - '0');
                accumulate(out.shadowCascadeDrawMs[idx], ms);
            }
            accumulate(out.shadowMs, ms);
        } else if (name == "GBuffer" || name == "GBufferMotion") {
            accumulate(out.geometryMs, ms);
        } else if (name == "DeferredLighting") {
            accumulate(out.lightingMs, ms);
        } else if (name == "Skybox") {
            accumulate(out.skyboxMs, ms);
        } else if (name == "TransparentForward") {
            accumulate(out.transparentMs, ms);
        } else if (name == "OitAccumulation") {
            accumulate(out.oitAccumMs, ms);
            accumulate(out.transparentMs, ms);
        } else if (name == "OitComposite") {
            accumulate(out.oitCompositeMs, ms);
            accumulate(out.transparentMs, ms);
        } else if (name == "GtaoDepthCompute" || name.starts_with("GtaoDepth.")) {
            accumulate(out.gtaoDepthMs, ms);
            accumulate(out.gtaoTotalMs, ms);
        } else if (name == "GtaoMain" || name == "GtaoMainCompute") {
            accumulate(out.gtaoMainMs, ms);
            accumulate(out.gtaoTotalMs, ms);
        } else if (name == "GtaoBlur" || name == "GtaoBlurCompute") {
            accumulate(out.gtaoBlurMs, ms);
            accumulate(out.gtaoTotalMs, ms);
        } else if (name == "GtaoTemporal") {
            accumulate(out.gtaoTemporalMs, ms);
            accumulate(out.gtaoTotalMs, ms);
        } else if (name.starts_with("BloomDown.") || name.starts_with("BloomUp.")) {
            accumulate(out.bloomMs, ms);
        } else if (name == "TaaResolve") {
            accumulate(out.taaMs, ms);
        } else if (name == "Sharpen") {
            accumulate(out.sharpenMs, ms);
        } else if (name == "FxaaPass" || name == "Fxaa") {
            accumulate(out.fxaaMs, ms);
        } else if (name == "DisplayPass" || name == "Display") {
            accumulate(out.displayMs, ms);
        } else if (name == "OverlayPass" || name == "Overlay") {
            accumulate(out.overlayMs, ms);
        }
    }
    out.totalGpuMs = profile.gpuTotalMs;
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
    const auto passResult = addCheckedTransferPass<AsyncCountsData>(
        graph,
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
    if (!passResult) {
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
    m_lastCpu = CpuFrameTimings{};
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

bool FrameTelemetry::hasIngestedFrame(std::uint64_t submittedFrame) const noexcept {
    return std::ranges::find(m_ingestedFrames, submittedFrame) != m_ingestedFrames.end();
}

void FrameTelemetry::recordIngestedFrame(std::uint64_t submittedFrame) {
    m_ingestedFrames.push_back(submittedFrame);
    while (m_ingestedFrames.size() > kMaxCachedFrames) {
        // Evict the smallest submittedFrame rather than arrival-order front() so out-of-order
        // arrival of a newer frame never prematurely advances the eviction watermark past still-
        // pending older frames.
        const auto minIt = std::ranges::min_element(m_ingestedFrames);
        const std::uint64_t evicted = *minIt;
        m_ingestedFrames.erase(minIt);
        m_evictedSubmittedWatermark = std::max(m_evictedSubmittedWatermark, evicted);
    }
}

void FrameTelemetry::ingestGpuTiming(const rhi::GpuTimingFrame& raw, rhi::Device* device) {
    if (!raw.available) {
        if (!m_latestGpu.available && !raw.unavailableReason.empty()) {
            m_latestGpu.unavailableReason = raw.unavailableReason;
        }
        if (!m_latestProfile.available && !raw.unavailableReason.empty()) {
            m_latestProfile.unavailableReason = raw.unavailableReason;
        }
        return;
    }
    if (raw.submittedFrame == 0u || hasIngestedFrame(raw.submittedFrame)) {
        return;
    }
    // Reject late frames whose submittedFrame has already been evicted from the bounded cache
    // window: never overwrite m_latestProfile/m_latestGpu or enqueue stale/duplicate entries.
    if (raw.submittedFrame <= m_evictedSubmittedWatermark) {
        ++m_droppedFrameCount;
        m_lastLateDropReason = "late GPU timing frame #" + std::to_string(raw.submittedFrame) +
                               " evicted beyond bounded cache watermark #" +
                               std::to_string(m_evictedSubmittedWatermark);
        m_latestProfile.droppedFrameCount = m_droppedFrameCount;
        if (!m_latestProfile.available) {
            m_latestProfile.unavailableReason = m_lastLateDropReason;
        }
        if (!m_latestGpu.available) {
            m_latestGpu.unavailableReason = m_lastLateDropReason;
        }
        return;
    }
    recordIngestedFrame(raw.submittedFrame);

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

    FrameProfile profile = buildFrameProfile(
        raw,
        presentationFrameNumber,
        visibleCount,
        drawCount,
        overflowed,
        m_droppedFrameCount,
        m_historyOverwrites);
    GpuFrameTimings mapped = mapGpuTimingFromProfile(profile);
    const bool advancesLatest =
        !m_latestProfile.available || raw.submittedFrame >= m_latestProfile.submittedFrame;
    if (advancesLatest) {
        m_latestRawGpu = raw;
        m_latestProfile = profile;
        m_latestGpu = mapped;
    }
    if (m_completedGpu.size() >= kMaxCompletedQueueFrames) {
        m_completedGpu.pop_front();
    }
    m_completedGpu.push_back(std::move(mapped));
    if (m_completedProfiles.size() >= kMaxCompletedQueueFrames) {
        m_completedProfiles.pop_front();
        ++m_historyOverwrites;
        profile.historyOverwrites = m_historyOverwrites;
        m_latestProfile.historyOverwrites = m_historyOverwrites;
    }
    m_completedProfiles.push_back(std::move(profile));
}

std::vector<GpuFrameTimings> FrameTelemetry::takeCompletedGpuTimings() {
    std::vector<GpuFrameTimings> out;
    out.reserve(m_completedGpu.size());
    for (auto& entry : m_completedGpu) {
        out.push_back(std::move(entry));
    }
    m_completedGpu.clear();
    return out;
}

std::vector<FrameProfile> FrameTelemetry::takeCompletedFrameProfiles() {
    std::vector<FrameProfile> out;
    out.reserve(m_completedProfiles.size());
    for (auto& entry : m_completedProfiles) {
        out.push_back(std::move(entry));
    }
    m_completedProfiles.clear();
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
        m_evictedSubmittedWatermark = std::max(m_evictedSubmittedWatermark, oldest->first);
        m_pendingMetaByFrame.erase(oldest);
        ++m_droppedFrameCount;
    }
    while (m_slotCountsByFrame.size() > kMaxCachedFrames) {
        auto oldest = m_slotCountsByFrame.begin();
        for (auto it = m_slotCountsByFrame.begin(); it != m_slotCountsByFrame.end(); ++it) {
            if (it->first < oldest->first) {
                oldest = it;
            }
        }
        m_evictedSubmittedWatermark = std::max(m_evictedSubmittedWatermark, oldest->first);
        m_slotCountsByFrame.erase(oldest);
        ++m_droppedFrameCount;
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
    m_ingestedFrames.clear();
    m_completedGpu.clear();
    m_completedProfiles.clear();
    m_presentedFrameCounter = 0u;
    m_lastCpu = {};
    m_latestGpu = {};
    m_latestRawGpu = {};
    m_latestProfile = {};
    m_evictedSubmittedWatermark = 0u;
    m_droppedFrameCount = 0u;
    m_historyOverwrites = 0u;
    m_lastLateDropReason.clear();
}

} // namespace ar::render
