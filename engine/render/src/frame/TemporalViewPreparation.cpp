#include "frame/TemporalViewPreparation.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <utility>

#include "FrameGpu.h"
#include "render/frame/TemporalCamera.h"
#include "render/graph/RenderGraph.h"
#include "rhi/Device.h"

namespace ar::render {

TemporalRequirements deriveTemporalRequirements(const ViewDesc& view) noexcept {
    TemporalRequirements req{};
    const auto& pp = view.config.postProcess;
    const auto& tCfg = pp.temporal;
    const auto& gtao = pp.gtao;
    const bool isFinal = (view.config.debugView == DebugViewMode::Final);
    const bool taaActive = pp.usesTaa() && isFinal && tCfg.debugView == TemporalDebugView::None;
    const bool gtaoTemporalActive = gtao.usesTemporalAccumulation() && isFinal;
    const bool gtaoPhaseActive = gtao.usesTemporalSampling() && isFinal;

    req.taaResolve = taaActive;
    req.gtaoTemporal = gtaoTemporalActive;
    req.aoPhase = gtaoPhaseActive;
    req.motionVectors = taaActive || gtaoTemporalActive || tCfg.needsMotionVectors();
    req.projectionJitter = (taaActive || tCfg.jitterEnabled) && isFinal;
    req.objectHistory = req.motionVectors;
    // Independent GPU history pool demand:
    // - Color History (Rgba16Float): ONLY TAA or explicit captureHistory (0 B when only Temporal
    // GTAO).
    // - Geometry History (R32Float RefDepth): shared by TAA, Temporal GTAO, or captureHistory.
    // - AO History (R8Unorm): ONLY Temporal GTAO (0 B when only TAA).
    const bool captureColor = (taaActive || tCfg.captureHistory ||
                               (pp.usesTaa() && tCfg.debugView != TemporalDebugView::None)) &&
                              isFinal && view.historyKey.valid();
    req.colorHistory = captureColor;
    req.depthHistory = (captureColor || gtaoTemporalActive) && isFinal && view.historyKey.valid();
    req.aoHistory = gtaoTemporalActive && isFinal && view.historyKey.valid();
    return req;
}

TemporalViewGpuBuffers::~TemporalViewGpuBuffers() {
    if (cullFrame.valid()) {
        static_cast<void>(device.buffers().destroy(cullFrame));
    }
    if (temporalView.valid()) {
        static_cast<void>(device.buffers().destroy(temporalView));
    }
    if (prevTransforms.valid()) {
        static_cast<void>(device.buffers().destroy(prevTransforms));
    }
}

PreparedTemporalView::PreparedTemporalView(
    ViewDesc effectiveView,
    TemporalRequirements requirements,
    ViewHistoryLease lease,
    ViewHistoryStore* store,
    ViewHistoryKey pendingKey,
    bool armed) noexcept
    : m_effectiveView(effectiveView), m_requirements(requirements), m_lease(lease), m_store(store),
      m_pendingKey(pendingKey), m_armed(armed) {}

PreparedTemporalView::~PreparedTemporalView() {
    if (m_armed && m_store != nullptr && m_pendingKey.valid()) {
        m_store->abortView(m_pendingKey);
    }
}

PreparedTemporalView::PreparedTemporalView(PreparedTemporalView&& other) noexcept
    : m_effectiveView(other.m_effectiveView), m_requirements(other.m_requirements),
      m_lease(other.m_lease), m_store(std::exchange(other.m_store, nullptr)),
      m_pendingKey(other.m_pendingKey), m_armed(std::exchange(other.m_armed, false)) {}

PreparedTemporalView& PreparedTemporalView::operator=(PreparedTemporalView&& other) noexcept {
    if (this != &other) {
        if (m_armed && m_store != nullptr && m_pendingKey.valid()) {
            m_store->abortView(m_pendingKey);
        }
        m_effectiveView = other.m_effectiveView;
        m_requirements = other.m_requirements;
        m_lease = other.m_lease;
        m_store = std::exchange(other.m_store, nullptr);
        m_pendingKey = other.m_pendingKey;
        m_armed = std::exchange(other.m_armed, false);
    }
    return *this;
}

std::expected<PreparedTemporalView, core::Error> prepareTemporalView(
    ViewHistoryStore& historyStore,
    const ViewDesc& view,
    std::span<const gpu::InstanceGpu> cpuInstances,
    std::span<const std::uint64_t> cpuObjectIds,
    std::vector<gpu::InstancePrevTransformGpu>& scratchPrevTransforms) {
    const TemporalRequirements req = deriveTemporalRequirements(view);
    ViewDesc effectiveView = view;

    if (!req.active()) {
        // O(1) disabled path: zero O(N) instance traversal, zero hash-table allocation.
        // If this view previously owned published temporal state, stage a lightweight deferred
        // disable so images retire ONLY on submit() and remain intact on cancel().
        auto staged = historyStore.stageViewDisabled(view.historyKey);
        if (!staged) {
            return std::unexpected(std::move(staged.error()));
        }
        return PreparedTemporalView(
            effectiveView, req, ViewHistoryLease{}, &historyStore, view.historyKey, *staged);
    }

    const auto& pp = view.config.postProcess;
    const auto& tCfg = pp.temporal;
    const auto& gtao = pp.gtao;
    const bool isFinal = (view.config.debugView == DebugViewMode::Final);

    CameraData unjitteredCam = view.camera;
    unjitteredCam.proj = view.camera.effectiveUnjitteredProj();
    unjitteredCam.viewProj = view.camera.effectiveUnjitteredViewProj();
    unjitteredCam.unjitteredProj = unjitteredCam.proj;
    unjitteredCam.unjitteredViewProj = unjitteredCam.viewProj;

    // Distinct tag when TAA is bypassed by TemporalDebugView != None ensures transitioning from
    // MotionDirection/InvalidMotion debug export back to Final TAA cleanly resets Color History
    // instead of consuming raw jittered HDR exported during debug visualization.
    const std::uint32_t aaModeTag =
        static_cast<std::uint32_t>(pp.resolvedAntiAliasingMode()) |
        ((tCfg.enabled || tCfg.debugView != TemporalDebugView::None) ? 8u : 0u) |
        ((pp.usesTaa() && tCfg.debugView != TemporalDebugView::None) ? 16u : 0u);
    const std::uint32_t gtaoModeTag = (gtao.usesTemporalAccumulation() ? 1u : 0u) |
                                      (static_cast<std::uint32_t>(gtao.sampling) << 1u) |
                                      (gtao.depthMips ? 8u : 0u) |
                                      (static_cast<std::uint32_t>(gtao.thicknessMode) << 4u);

    ViewHistoryBeginRequest histReq{};
    histReq.key = view.historyKey;
    histReq.sceneGeneration = view.sceneGeneration;
    histReq.extent = view.renderExtent;
    histReq.unjitteredCamera = unjitteredCam;
    histReq.settings = tCfg;
    histReq.cameraCut = view.cameraCut;
    histReq.isFinalView = isFinal;
    histReq.aaModeTag = aaModeTag;
    histReq.gtaoModeTag = gtaoModeTag;
    histReq.needsObjectHistory = req.objectHistory;
    histReq.needsJitter = req.projectionJitter;
    histReq.needsColorHistory = req.colorHistory;
    histReq.needsDepthHistory = req.depthHistory;
    histReq.needsAoHistory = req.aoHistory;
    histReq.needsAoPhase = req.aoPhase;
    histReq.aoPhasePaused = gtao.temporalPhasePaused;
    histReq.fixedAoPhase = gtao.fixedTemporalPhase;
    histReq.currentInstances = cpuInstances;
    histReq.currentObjectIds = cpuObjectIds;

    auto lease = historyStore.beginView(histReq, scratchPrevTransforms);
    if (!lease) {
        return std::unexpected(std::move(lease.error()));
    }

    if (req.projectionJitter) {
        effectiveView.camera =
            applyCameraJitter(unjitteredCam, view.renderExtent, lease->activeJitterPixels, 1.0F);
    }

    return PreparedTemporalView(
        effectiveView, req, *lease, &historyStore, view.historyKey, view.historyKey.valid());
}

std::expected<void, core::Error> populateTemporalPipelineInputs(
    rhi::Device& device,
    RenderGraph& graph,
    TemporalViewGpuBuffers& buffers,
    const PreparedTemporalView& temporal,
    std::span<const gpu::InstancePrevTransformGpu> scratchPrevTransforms,
    RenderPipelineInputs& inputs) {
    const TemporalRequirements& req = temporal.requirements();
    if (!req.active()) {
        return {};
    }

    const ViewDesc& effectiveView = temporal.effectiveView();
    const ViewHistoryLease& lease = temporal.lease();
    const RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};

    // TA-02: Supply GPU frustum culling with a dedicated conservative unjittered FrameGpu so edge
    // objects never pop in/out across jitter phases.
    const bool hasJitter = std::abs(effectiveView.camera.jitterPixels.x) > 0.0F ||
                           std::abs(effectiveView.camera.jitterPixels.y) > 0.0F;
    if (hasJitter && effectiveView.config.enableGpuCull) {
        if (!buffers.cullFrame.valid()) {
            auto created = device.buffers().create(
                {sizeof(gpu::FrameGpu),
                 rhi::BufferUsage::StorageBuffer,
                 rhi::MemoryDomain::CpuToGpu,
                 "ConservativeCullFrame"});
            if (!created) {
                return std::unexpected(std::move(created.error()));
            }
            buffers.cullFrame = *created;
        }
        gpu::FrameGpu cullFrame{};
        cullFrame.view = effectiveView.camera.view;
        cullFrame.proj = effectiveView.camera.effectiveUnjitteredProj();
        cullFrame.viewProj = effectiveView.camera.effectiveCullViewProj();
        cullFrame.invViewProj = glm::inverse(cullFrame.viewProj);
        if (auto written = device.buffers().write(
                buffers.cullFrame, 0u, std::as_bytes(std::span{&cullFrame, 1u}));
            !written) {
            return std::unexpected(std::move(written.error()));
        }
        inputs.cullFrame =
            graph.importBuffer("CullFrameView", device.buffers(), buffers.cullFrame, host);
    }

    // TA-01: Upload per-view TemporalViewGpu + per-instance previous transforms only when motion
    // vectors are requested.
    if (req.motionVectors) {
        if (!buffers.temporalView.valid()) {
            auto created = device.buffers().create(
                {sizeof(gpu::TemporalViewGpu),
                 rhi::BufferUsage::StorageBuffer,
                 rhi::MemoryDomain::CpuToGpu,
                 "TemporalViewGpu"});
            if (!created) {
                return std::unexpected(std::move(created.error()));
            }
            buffers.temporalView = *created;
        }
        const std::uint32_t prevCount = static_cast<std::uint32_t>(scratchPrevTransforms.size());
        const std::uint32_t neededPrev = (std::max)(1u, prevCount);
        if (!buffers.prevTransforms.valid() || buffers.prevTransformCapacity < neededPrev) {
            const std::uint32_t nextCap =
                (std::max)(neededPrev, buffers.prevTransformCapacity * 2u);
            auto created = device.buffers().create(
                {std::uint64_t{nextCap} * sizeof(gpu::InstancePrevTransformGpu),
                 rhi::BufferUsage::StorageBuffer,
                 rhi::MemoryDomain::CpuToGpu,
                 "PrevTransformsGpu"});
            if (!created) {
                return std::unexpected(std::move(created.error()));
            }
            if (buffers.prevTransforms.valid()) {
                static_cast<void>(device.buffers().destroy(buffers.prevTransforms));
            }
            buffers.prevTransforms = *created;
            buffers.prevTransformCapacity = nextCap;
        }

        if (scratchPrevTransforms.empty()) {
            gpu::InstancePrevTransformGpu dummy{};
            if (auto written = device.buffers().write(
                    buffers.prevTransforms, 0u, std::as_bytes(std::span{&dummy, 1u}));
                !written) {
                return std::unexpected(std::move(written.error()));
            }
        } else {
            if (auto written = device.buffers().write(
                    buffers.prevTransforms, 0u, std::as_bytes(scratchPrevTransforms));
                !written) {
                return std::unexpected(std::move(written.error()));
            }
        }

        gpu::TemporalViewGpu tv{};
        tv.currentUnjitteredViewProj = effectiveView.camera.effectiveUnjitteredViewProj();
        tv.previousUnjitteredViewProj = lease.previousCamera.effectiveUnjitteredViewProj();
        tv.previousView = lease.previousCamera.view;
        {
            // Rotation-only infinite-sky reprojection:
            //   ndc (nx, ny, 0.5, 1) -> view ray dir (w=0) -> prev view ray dir (zero translation)
            //   -> prev unjittered clip. Identity under pure camera translation.
            glm::mat4 invCurProjNoW = glm::inverse(effectiveView.camera.effectiveUnjitteredProj());
            invCurProjNoW[0][3] = 0.0F;
            invCurProjNoW[1][3] = 0.0F;
            invCurProjNoW[2][3] = 0.0F;
            invCurProjNoW[3][3] = 0.0F;
            const glm::mat3 relRot = glm::mat3(lease.previousCamera.view) *
                                     glm::inverse(glm::mat3(effectiveView.camera.view));
            glm::mat4 relRot4{1.0F};
            relRot4[0] = glm::vec4(relRot[0], 0.0F);
            relRot4[1] = glm::vec4(relRot[1], 0.0F);
            relRot4[2] = glm::vec4(relRot[2], 0.0F);
            relRot4[3] = glm::vec4(0.0F, 0.0F, 0.0F, 1.0F);
            tv.skyReproject =
                lease.previousCamera.effectiveUnjitteredProj() * relRot4 * invCurProjNoW;
        }
        tv.jitterAndPrevJitterPixels = {
            lease.activeJitterPixels.x,
            lease.activeJitterPixels.y,
            lease.previousJitterPixels.x,
            lease.previousJitterPixels.y};
        tv.renderExtentAndInv = {
            static_cast<float>(effectiveView.renderExtent.width),
            static_cast<float>(effectiveView.renderExtent.height),
            effectiveView.renderExtent.width ? 1.0F / float(effectiveView.renderExtent.width)
                                             : 0.0F,
            effectiveView.renderExtent.height ? 1.0F / float(effectiveView.renderExtent.height)
                                              : 0.0F};
        tv.temporalFlags = {
            lease.hasPreviousObjectTransforms ? 1u : 0u,
            prevCount,
            lease.historyAge,
            lease.hasPreviousCamera ? 1u : 0u};
        if (auto written =
                device.buffers().write(buffers.temporalView, 0u, std::as_bytes(std::span{&tv, 1u}));
            !written) {
            return std::unexpected(std::move(written.error()));
        }

        inputs.geometry.temporalView =
            graph.importBuffer("TemporalView", device.buffers(), buffers.temporalView, host);
        inputs.geometry.prevTransforms =
            graph.importBuffer("PrevTransforms", device.buffers(), buffers.prevTransforms, host);
        inputs.geometry.prevTransformCount = prevCount;
    }

    // TA-03 / TA-10: Import previous committed physical history (read-only) and candidate write
    // targets (exported to ShaderReadOnly for the next committed frame).
    inputs.historyAge = lease.historyAge;
    inputs.aoHistoryAge = lease.aoHistoryAge;
    inputs.aoTemporalPhase = lease.activeAoPhase;
    if (lease.hasReadableColorHistory && lease.readHdrHistory.valid()) {
        inputs.historyReadHdr =
            graph.importTexture("PrevHistoryHdr", device.images(), lease.readHdrHistory);
    }
    if (lease.hasReadableDepthHistory && lease.readDepthHistory.valid()) {
        inputs.historyReadDepth =
            graph.importTexture("PrevHistoryDepth", device.images(), lease.readDepthHistory);
    }
    if (lease.hasReadableAoHistory && lease.readAoHistory.valid()) {
        inputs.historyReadAo =
            graph.importTexture("PrevHistoryAo", device.images(), lease.readAoHistory);
    }
    if (req.colorHistory && lease.writeHdrHistory.valid()) {
        inputs.historyWriteHdr = graph.importTexture(
            "NextHistoryHdr",
            device.images(),
            lease.writeHdrHistory,
            rhi::ImageLayout::ShaderReadOnly);
    }
    if (req.depthHistory && lease.writeDepthHistory.valid()) {
        inputs.historyWriteDepth = graph.importTexture(
            "NextHistoryDepth",
            device.images(),
            lease.writeDepthHistory,
            rhi::ImageLayout::ShaderReadOnly);
    }
    if (req.aoHistory && lease.writeAoHistory.valid()) {
        inputs.historyWriteAo = graph.importTexture(
            "NextHistoryAo",
            device.images(),
            lease.writeAoHistory,
            rhi::ImageLayout::ShaderReadOnly);
    }

    return {};
}

} // namespace ar::render
