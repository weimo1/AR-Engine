#include "render/Renderer.h"
#include "render/frame/RenderFrame.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "FrameGpu.h"
#include "RenderTestHooks.h"
#include "SdsmGpu.h"
#include "ShadowCascadeGpu.h"
#include "core/Memory.h"
#include "core/Profile.h"
#include "frame/OcclusionHistoryStore.h"
#include "frame/ShadowRangeHistoryStore.h"
#include "frame/TemporalViewPreparation.h"
#include "frame/ViewHistoryStore.h"
#include "passes/lighting/CascadePreparePass.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "rhi/Device.h"

namespace ar::render {

namespace {

#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<bool> gFailNextRendererCloseWait{false};
#endif

std::unexpected<core::Error> stateError(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidState, core::ErrorStage::Validation, message});
}

std::unexpected<core::Error> argError(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message});
}

bool finite(const glm::mat4& matrix) {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            if (!std::isfinite(matrix[c][r])) {
                return false;
            }
        }
    }
    return true;
}

bool validateDirectDraws(const SceneGeometryInputs& geometry) noexcept {
    for (const auto& draw : geometry.directDraws) {
        if (draw.firstIndex > geometry.indexCount ||
            draw.indexCount > geometry.indexCount - draw.firstIndex ||
            draw.firstInstance > geometry.instanceCount ||
            draw.instanceCount > geometry.instanceCount - draw.firstInstance) {
            return false;
        }
    }
    return true;
}

} // namespace

#ifdef AR_ENABLE_TEST_HOOKS
namespace detail {
void failNextRendererCloseWaitForTesting() noexcept {
    gFailNextRendererCloseWait.store(true, std::memory_order_relaxed);
}
} // namespace detail
#endif

struct Renderer::Impl {
    struct CpuIndirectBuffers {
        rhi::Device& device;
        rhi::BufferHandle commands{};
        rhi::BufferHandle counts{};
        std::uint32_t commandCapacity = 0u;

        explicit CpuIndirectBuffers(rhi::Device& owner) : device(owner) {}
        CpuIndirectBuffers(const CpuIndirectBuffers&) = delete;
        CpuIndirectBuffers& operator=(const CpuIndirectBuffers&) = delete;

        ~CpuIndirectBuffers() {
            if (commands.valid()) {
                static_cast<void>(device.buffers().destroy(commands));
            }
            if (counts.valid()) {
                static_cast<void>(device.buffers().destroy(counts));
            }
        }

        std::expected<void, core::Error> upload(std::span<const SceneDrawCommand> draws) {
            if (!counts.valid()) {
                auto created = device.buffers().create(
                    {8u,
                     rhi::BufferUsage::IndirectBuffer | rhi::BufferUsage::TransferSrc,
                     rhi::MemoryDomain::CpuToGpu});
                if (!created) {
                    return std::unexpected(created.error());
                }
                counts = *created;
            }
            const auto drawCount = static_cast<std::uint32_t>(draws.size());
            const std::uint32_t needed = (std::max)(1u, drawCount);
            if (!commands.valid() || commandCapacity < needed) {
                const std::uint32_t nextCapacity = (std::max)(needed, commandCapacity * 2u);
                auto created = device.buffers().create(
                    {std::uint64_t{nextCapacity} * sizeof(SceneDrawCommand),
                     rhi::BufferUsage::IndirectBuffer | rhi::BufferUsage::TransferSrc,
                     rhi::MemoryDomain::CpuToGpu});
                if (!created) {
                    return std::unexpected(created.error());
                }
                if (commands.valid()) {
                    static_cast<void>(device.buffers().destroy(commands));
                }
                commands = *created;
                commandCapacity = nextCapacity;
            }
            const std::array<std::uint32_t, 2> countValues{drawCount, drawCount};
            if (auto written =
                    device.buffers().write(counts, 0u, std::as_bytes(std::span{countValues}));
                !written) {
                return std::unexpected(written.error());
            }
            if (!draws.empty()) {
                if (auto written = device.buffers().write(commands, 0u, std::as_bytes(draws));
                    !written) {
                    return std::unexpected(written.error());
                }
            }
            return {};
        }
    };

    struct ViewBuffers {
        rhi::Device& device;
        rhi::BufferHandle frame{}, shadow{}, shadowCascadeData{}, frozenCullFrame{};
        rhi::BufferHandle sdsmPrepareParams{}, sdsmEmptyHistory{};
        std::array<rhi::BufferHandle, kMaxShadowCascades> shadowCascadeFrames{};
        TemporalViewGpuBuffers temporal;
        CpuIndirectBuffers mainIndirect;
        CpuIndirectBuffers shadowIndirect;
        CpuIndirectBuffers shadowMaskIndirect;
        std::array<CpuIndirectBuffers, kMaxShadowCascades> shadowCascadeIndirect;
        std::array<CpuIndirectBuffers, kMaxShadowCascades> shadowCascadeMaskIndirect;

        explicit ViewBuffers(rhi::Device& owner)
            : device(owner), temporal(owner), mainIndirect(owner), shadowIndirect(owner),
              shadowMaskIndirect(owner),
              shadowCascadeIndirect{
                  CpuIndirectBuffers(owner),
                  CpuIndirectBuffers(owner),
                  CpuIndirectBuffers(owner),
                  CpuIndirectBuffers(owner)},
              shadowCascadeMaskIndirect{
                  CpuIndirectBuffers(owner),
                  CpuIndirectBuffers(owner),
                  CpuIndirectBuffers(owner),
                  CpuIndirectBuffers(owner)} {}
        ~ViewBuffers() {
            if (frame.valid()) {
                static_cast<void>(device.buffers().destroy(frame));
            }
            if (shadow.valid()) {
                static_cast<void>(device.buffers().destroy(shadow));
            }
            if (shadowCascadeData.valid()) {
                static_cast<void>(device.buffers().destroy(shadowCascadeData));
            }
            if (frozenCullFrame.valid()) {
                static_cast<void>(device.buffers().destroy(frozenCullFrame));
            }
            if (sdsmPrepareParams.valid()) {
                static_cast<void>(device.buffers().destroy(sdsmPrepareParams));
            }
            if (sdsmEmptyHistory.valid()) {
                static_cast<void>(device.buffers().destroy(sdsmEmptyHistory));
            }
            for (auto& h : shadowCascadeFrames) {
                if (h.valid()) {
                    static_cast<void>(device.buffers().destroy(h));
                }
            }
        }
    };

    struct Slot {
        core::FrameLinearArena arena;
        std::unique_ptr<rhi::CommandContext> command;
        std::vector<std::unique_ptr<ViewBuffers>> views;
        std::size_t usedViews = 0u;
        rhi::SyncPoint submitted{};
    };

    rhi::Device& device;
    // Graph callbacks must die before their arenas. Member destruction follows reverse order.
    std::vector<std::unique_ptr<Slot>> slots;
    RenderGraph graph;
    TransientBindingCache bindings;
    RenderPipeline pipeline;
    ViewHistoryStore historyStore;
    OcclusionHistoryStore occlusionHistoryStore;
    ShadowRangeHistoryStore shadowRangeHistoryStore;
    std::unordered_map<std::uint32_t, CameraData> frozenCullCamerasByView;
    std::vector<gpu::InstancePrevTransformGpu> scratchPrevTransforms;
    Slot* current = nullptr;
    std::uint64_t frameIndex = 0u;
    std::uint32_t currentSlotIndex = 0u;
    bool active = false, closed = false;
    bool scoped = false;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    explicit Impl(rhi::Device& owner)
        : device(owner), historyStore(owner), occlusionHistoryStore(owner),
          shadowRangeHistoryStore(owner) {}
};

Renderer::Renderer(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

Renderer::~Renderer() {
    // RHI retirement protects submitted records even if a queue wait fails.
    // Owner must keep Device alive through this destruction and close Device afterwards.
    static_cast<void>(close());
}

std::expected<std::unique_ptr<Renderer>, core::Error>
Renderer::create(rhi::Device& device, const std::filesystem::path& shaders) {
    if (device.isClosed()) {
        return stateError("Renderer requires a live Device");
    }
    if (!shaders.empty()) {
        if (auto loaded = device.shaders().loadManifest(shaders); !loaded) {
            return std::unexpected(loaded.error());
        }
    }
    auto impl = std::make_unique<Impl>(device);
    for (std::uint32_t i = 0u; i < device.frameClock().maxFramesInFlight(); ++i) {
        auto slot = std::make_unique<Impl::Slot>();
        auto command = device.createCommandContext();
        if (!command) {
            return std::unexpected(command.error());
        }
        slot->command = std::move(*command);
        impl->slots.push_back(std::move(slot));
    }
    return std::unique_ptr<Renderer>(new Renderer(std::move(impl)));
}

std::expected<void, core::Error> Renderer::prepareOutput(rhi::Format format) {
    if (m_impl->active || m_impl->closed) {
        return stateError("Renderer output preparation requires an idle live renderer");
    }
    PassPrepareContext context(m_impl->device);
    return m_impl->pipeline.prepare(context, format);
}

std::expected<RenderFrame, core::Error> RenderFrame::begin(Renderer& renderer) {
    auto slot = renderer.prepareFrame();
    if (!slot) {
        return std::unexpected(std::move(slot.error()));
    }
    renderer.m_impl->scoped = true;
    return RenderFrame(renderer, renderer.m_impl->device, *slot);
}

std::expected<FrameSlotInfo, core::Error> Renderer::prepareFrame() {
    if (m_impl->active || m_impl->closed) {
        return stateError("Renderer frame already active or closed");
    }
    auto frame = m_impl->device.beginFrame();
    if (!frame) {
        return std::unexpected(frame.error());
    }
    m_impl->frameIndex = *frame;
    const std::uint32_t slotIndex = m_impl->device.frameClock().currentFrameSlot();
    m_impl->currentSlotIndex = slotIndex;
    m_impl->current = m_impl->slots[slotIndex].get();
    auto& slot = *m_impl->current;
    slot.usedViews = 0u;
    m_impl->graph.clear();
    slot.arena.reset();
    m_impl->graph.reset(slot.arena);
    m_impl->active = true;
    return FrameSlotInfo{*frame, slotIndex};
}

std::optional<FrameSlotInfo> Renderer::activeFrameSlot() const noexcept {
    if (m_impl == nullptr || !m_impl->active || m_impl->closed) {
        return std::nullopt;
    }
    return FrameSlotInfo{m_impl->frameIndex, m_impl->currentSlotIndex};
}

RenderGraph& Renderer::graph() noexcept {
    return m_impl->graph;
}

std::expected<RgBuffer, core::Error> Renderer::prepareViewFrame(const ViewDesc& view) {
    if (!m_impl->active || m_impl->closed) {
        return stateError("Renderer requires an active frame");
    }
    const auto image = m_impl->device.images().info(view.output.image);
    if (view.renderExtent.width == 0 || view.renderExtent.height == 0 || !image ||
        image->format != view.output.format || image->width != view.output.extent.width ||
        image->height != view.output.extent.height || !finite(view.camera.view) ||
        !finite(view.camera.proj) || !finite(view.camera.viewProj) ||
        !finite(view.camera.invViewProj) || !std::isfinite(view.camera.position.x) ||
        !std::isfinite(view.camera.position.y) || !std::isfinite(view.camera.position.z) ||
        !std::isfinite(view.config.exposureEV)) {
        return argError("Renderer invalid output image or camera");
    }

    auto& slot = *m_impl->current;
    if (slot.usedViews == slot.views.size()) {
        auto buffers = std::make_unique<Impl::ViewBuffers>(m_impl->device);
        auto frame = m_impl->device.buffers().create(
            {sizeof(gpu::FrameGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        if (!frame) {
            return std::unexpected(frame.error());
        }
        buffers->frame = *frame;
        auto shadow = m_impl->device.buffers().create(
            {sizeof(gpu::FrameGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        if (!shadow) {
            return std::unexpected(shadow.error());
        }
        buffers->shadow = *shadow;
        auto cascadeData = m_impl->device.buffers().create(
            {sizeof(gpu::ShadowCascadeGpu),
             rhi::BufferUsage::StorageBuffer,
             rhi::MemoryDomain::CpuToGpu});
        if (!cascadeData) {
            return std::unexpected(cascadeData.error());
        }
        buffers->shadowCascadeData = *cascadeData;
        for (std::uint32_t c = 0u; c < kMaxShadowCascades; ++c) {
            auto cFrame = m_impl->device.buffers().create(
                {sizeof(gpu::FrameGpu),
                 rhi::BufferUsage::StorageBuffer,
                 rhi::MemoryDomain::CpuToGpu});
            if (!cFrame) {
                return std::unexpected(cFrame.error());
            }
            buffers->shadowCascadeFrames[c] = *cFrame;
        }
        slot.views.push_back(std::move(buffers));
    }
    auto& buffers = *slot.views[slot.usedViews++];

    gpu::FrameGpu frame{};
    frame.view = view.camera.view;
    frame.proj = view.camera.proj;
    frame.viewProj = view.camera.viewProj;
    frame.invViewProj = view.camera.invViewProj;
    frame.cameraPosAndTime = glm::vec4(
        view.camera.position,
        std::chrono::duration<float>(std::chrono::steady_clock::now() - m_impl->start).count());
    frame.viewportAndInvExtent = {
        float(view.renderExtent.width),
        float(view.renderExtent.height),
        view.renderExtent.width ? 1.F / float(view.renderExtent.width) : 0.F,
        view.renderExtent.height ? 1.F / float(view.renderExtent.height) : 0.F};
    frame.nearFarAndFlags = {
        view.camera.nearPlane,
        view.camera.farPlane,
        view.camera.reverseZ ? 1.F : 0.F,
        view.config.exposureEV};
    frame.frameMeta = {
        static_cast<std::uint32_t>(m_impl->frameIndex),
        static_cast<std::uint32_t>(view.config.debugView),
        0u,
        0u};
    if (auto written =
            m_impl->device.buffers().write(buffers.frame, 0u, std::as_bytes(std::span{&frame, 1u}));
        !written) {
        return std::unexpected(written.error());
    }

    const RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
    return m_impl->graph.importBuffer("FrameView", m_impl->device.buffers(), buffers.frame, host);
}

std::expected<RenderPipelineOutputs, core::Error> Renderer::renderView(
    const ViewDesc& view,
    RenderPipelineInputs inputs,
    std::span<const gpu::InstanceGpu> cpuInstances,
    std::span<const std::uint64_t> cpuObjectIds,
    std::span<const gpu::MaterialGpu> cpuMaterials) {
    if (!m_impl->active || m_impl->closed) {
        return stateError("Renderer requires an active frame");
    }
    if (!m_impl->pipeline.isOutputPrepared(view.output.format)) {
        return stateError("Renderer output format must be prepared before the frame");
    }
    if (!isValidPostProcessSettings(view.config.postProcess)) {
        return argError("Renderer received invalid post-process settings");
    }

    // 1. Prepare consumer-driven temporal view state (requirements, history lease, jitter).
    auto temporalRes = prepareTemporalView(
        m_impl->historyStore, view, cpuInstances, cpuObjectIds, m_impl->scratchPrevTransforms);
    if (!temporalRes) {
        return std::unexpected(std::move(temporalRes.error()));
    }
    PreparedTemporalView temporal = std::move(*temporalRes);
    const ViewDesc& effectiveView = temporal.effectiveView();

    // 2. Upload per-view main camera FrameGpu into the current safe ring slot.
    auto prepared = prepareViewFrame(effectiveView);
    if (!prepared) {
        return std::unexpected(prepared.error());
    }
    inputs.geometry.frame = *prepared;
    if (inputs.transparentGeometry) {
        inputs.transparentGeometry->frame = *prepared;
    }
    auto& slot = *m_impl->current;
    auto& buffers = *slot.views[slot.usedViews - 1u];
    const RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};

    // 3. Upload temporal GPU buffers (cullFrame / TemporalViewGpu / prevTransforms) and import
    //    cross-frame history images only when demanded by TemporalRequirements.
    if (auto ok = populateTemporalPipelineInputs(
            m_impl->device,
            m_impl->graph,
            buffers.temporal,
            temporal,
            m_impl->scratchPrevTransforms,
            inputs);
        !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    // 3b. Optional diagnostic culling-camera freeze (T143): latches unjittered culling camera so
    //     the user can orbit freely and inspect frustum/HZB culling results in real time.
    if (effectiveView.config.hzb.freezeCullingCamera) {
        auto [fit, finserted] =
            m_impl->frozenCullCamerasByView.try_emplace(effectiveView.viewId, effectiveView.camera);
        const CameraData& frozenCam = fit->second;
        if (!buffers.frozenCullFrame.valid()) {
            auto created = m_impl->device.buffers().create(
                {sizeof(gpu::FrameGpu),
                 rhi::BufferUsage::StorageBuffer,
                 rhi::MemoryDomain::CpuToGpu});
            if (!created) {
                return std::unexpected(created.error());
            }
            buffers.frozenCullFrame = *created;
        }
        gpu::FrameGpu frozenGpu{};
        frozenGpu.view = frozenCam.view;
        frozenGpu.proj = frozenCam.effectiveUnjitteredProj();
        frozenGpu.viewProj = frozenCam.effectiveUnjitteredViewProj();
        frozenGpu.invViewProj = glm::inverse(frozenGpu.viewProj);
        frozenGpu.cameraPosAndTime = glm::vec4(frozenCam.position, 0.0F);
        frozenGpu.viewportAndInvExtent = {
            float(effectiveView.renderExtent.width),
            float(effectiveView.renderExtent.height),
            effectiveView.renderExtent.width ? 1.F / float(effectiveView.renderExtent.width) : 0.F,
            effectiveView.renderExtent.height ? 1.F / float(effectiveView.renderExtent.height)
                                              : 0.F};
        frozenGpu.nearFarAndFlags = {
            frozenCam.nearPlane, frozenCam.farPlane, frozenCam.reverseZ ? 1.F : 0.F, 0.0F};
        if (auto written = m_impl->device.buffers().write(
                buffers.frozenCullFrame, 0u, std::as_bytes(std::span{&frozenGpu, 1u}));
            !written) {
            return std::unexpected(written.error());
        }
        inputs.cullFrame = m_impl->graph.importBuffer(
            "FrozenCullView", m_impl->device.buffers(), buffers.frozenCullFrame, host);
    } else {
        m_impl->frozenCullCamerasByView.erase(effectiveView.viewId);
    }

    // 3c. T142 independent Two-Pass occlusion history preparation (strictly decoupled from
    // TAA/GTAO).
    bool armedOcclusionHistory = false;
    struct OcclusionHistoryGuard {
        OcclusionHistoryStore* store = nullptr;
        ViewHistoryKey key{};
        bool armed = false;
        ~OcclusionHistoryGuard() {
            if (armed && store != nullptr) {
                store->abortView(key);
            }
        }
    } occlusionGuard{&m_impl->occlusionHistoryStore, effectiveView.historyKey, false};

    if (effectiveView.config.hzb.usesTwoPass()) {
        auto occLease = m_impl->occlusionHistoryStore.beginView(
            OcclusionHistoryBeginRequest{
                .key = effectiveView.historyKey,
                .frameSlot = m_impl->currentSlotIndex,
                .gpuInstanceCount = inputs.geometry.instanceCount,
                .sceneGeneration = effectiveView.sceneGeneration,
                .extent = effectiveView.renderExtent,
                .unjitteredProj = effectiveView.camera.effectiveUnjitteredProj(),
                .cameraCut = effectiveView.cameraCut,
                .freezeHistory = effectiveView.config.hzb.freezeHistory,
                .currentInstances = cpuInstances,
                .currentObjectIds = cpuObjectIds,
                .currentMaterials = cpuMaterials,
            });
        if (!occLease) {
            return std::unexpected(std::move(occLease.error()));
        }
        armedOcclusionHistory =
            effectiveView.historyKey.valid() && occLease->curVisibilityBuffer.valid();
        occlusionGuard.armed = armedOcclusionHistory;

        if (occLease->prevSlotMapBuffer.valid()) {
            inputs.occlusionPrevSlotMap = m_impl->graph.importBuffer(
                "TwoPassPrevSlotMap", m_impl->device.buffers(), occLease->prevSlotMapBuffer, host);
        }
        const RgBufferSyncState computePrev{
            rhi::PipelineStage::ComputeShader, rhi::AccessFlags::ShaderStorageWrite};
        const RgBufferSyncState computeEnd{
            rhi::PipelineStage::ComputeShader,
            rhi::AccessFlags::ShaderStorageRead | rhi::AccessFlags::ShaderStorageWrite};
        if (occLease->hasValidHistory && occLease->prevVisibilityBuffer.valid()) {
            inputs.occlusionPrevVisibility = m_impl->graph.importBuffer(
                "TwoPassPrevVisibility",
                m_impl->device.buffers(),
                occLease->prevVisibilityBuffer,
                computePrev);
            inputs.occlusionPrevVisibilityCount = occLease->prevVisibilityCount;
            inputs.occlusionHasValidHistory = true;
        }
        if (occLease->curVisibilityBuffer.valid()) {
            inputs.occlusionCurVisibility = m_impl->graph.importBuffer(
                "TwoPassCurVisibility",
                m_impl->device.buffers(),
                occLease->curVisibilityBuffer,
                {},
                computeEnd);
        }
        inputs.occlusionHistoryVramBytes = occLease->estimatedVramBytes;
    } else if (effectiveView.historyKey.valid()) {
        auto disabled = m_impl->occlusionHistoryStore.stageViewDisabled(effectiveView.historyKey);
        if (!disabled) {
            return std::unexpected(std::move(disabled.error()));
        }
        occlusionGuard.armed = *disabled;
    }

    // 4. Prepare CPU-cull indirect draw commands and directional shadow inputs.
    const auto uploadCpuIndirect = [&](SceneGeometryInputs& geom,
                                       Impl::CpuIndirectBuffers& indirectBuf,
                                       const char* commandsName,
                                       const char* countsName) -> std::expected<void, core::Error> {
        if (view.config.enableGpuCull || !m_impl->pipeline.supportsIndirect() ||
            geom.indirect.has_value()) {
            return {};
        }
        if (!validateDirectDraws(geom)) {
            return argError("Renderer CPU-cull draw range is outside geometry");
        }
        if (auto uploaded = indirectBuf.upload(geom.directDraws); !uploaded) {
            return std::unexpected(uploaded.error());
        }
        const auto drawCount = static_cast<std::uint32_t>(geom.directDraws.size());
        geom.indirect = GpuCullOutputs{
            m_impl->graph.importBuffer(
                commandsName, m_impl->device.buffers(), indirectBuf.commands, host),
            m_impl->graph.importBuffer(
                countsName, m_impl->device.buffers(), indirectBuf.counts, host)};
        geom.capacity = drawCount;
        geom.indirectDrawCount = drawCount;
        return {};
    };

    if (auto ok = uploadCpuIndirect(
            inputs.geometry, buffers.mainIndirect, "CpuIndirectCommands", "CpuIndirectCounts");
        !ok) {
        return std::unexpected(ok.error());
    }

    const DirectionalShadowMode effectiveShadow = effectiveView.config.effectiveShadowMode();
    if (effectiveShadow == DirectionalShadowMode::Csm) {
        if (!inputs.shadowCascades.has_value() || inputs.shadowCascades->cascadeCount < 1u ||
            inputs.shadowCascades->cascadeCount > kMaxShadowCascades) {
            return argError("Renderer CSM mode requires valid CascadeShadowSet inputs");
        }
        const auto& csm = *inputs.shadowCascades;
        gpu::ShadowCascadeGpu gpuCsm{};
        gpuCsm.meta = {
            csm.cascadeCount,
            effectiveView.config.shadow.visualizeCascades
                ? (gpu::kShadowFlagEnabled | gpu::kShadowFlagCsm |
                   gpu::kShadowFlagVisualizeCascades)
                : (gpu::kShadowFlagEnabled | gpu::kShadowFlagCsm),
            csm.resolution,
            0u};
        gpuCsm.params = {
            csm.maxShadowDistance, csm.farFadeStart, csm.pcfRadiusTexels, csm.cascadeBlendFraction};
        const float invRes =
            csm.resolution > 0u ? (1.0F / static_cast<float>(csm.resolution)) : 0.0F;

        constexpr std::array<const char*, kMaxShadowCascades> kCascadeViewNames{
            "ShadowCascadeView0", "ShadowCascadeView1", "ShadowCascadeView2", "ShadowCascadeView3"};
        constexpr std::array<const char*, kMaxShadowCascades> kCascadeCmdNames{
            "CpuCascadeCmds0", "CpuCascadeCmds1", "CpuCascadeCmds2", "CpuCascadeCmds3"};
        constexpr std::array<const char*, kMaxShadowCascades> kCascadeCntNames{
            "CpuCascadeCnts0", "CpuCascadeCnts1", "CpuCascadeCnts2", "CpuCascadeCnts3"};
        constexpr std::array<const char*, kMaxShadowCascades> kMaskCmdNames{
            "CpuMaskCascadeCmds0",
            "CpuMaskCascadeCmds1",
            "CpuMaskCascadeCmds2",
            "CpuMaskCascadeCmds3"};
        constexpr std::array<const char*, kMaxShadowCascades> kMaskCntNames{
            "CpuMaskCascadeCnts0",
            "CpuMaskCascadeCnts1",
            "CpuMaskCascadeCnts2",
            "CpuMaskCascadeCnts3"};

        for (std::uint32_t c = 0u; c < csm.cascadeCount; ++c) {
            const auto& cascade = csm.cascades[c];
            std::memcpy(&gpuCsm.lightViewProj[c], cascade.lightViewProj.data(), sizeof(glm::mat4));
            gpuCsm.splitAndBias[c] = {
                cascade.splitNear, cascade.splitFar, cascade.normalBiasWorld, cascade.depthBias};
            gpuCsm.texelAndBlend[c] = {
                cascade.worldTexelSize,
                invRes,
                cascade.blendWidth,
                std::max(cascade.zFar - cascade.zNear, 1e-3F)};

            if (!effectiveView.config.shadow.usesAdaptiveRange()) {
                gpu::FrameGpu lightFrame{};
                std::memcpy(&lightFrame.view, cascade.lightView.data(), sizeof(lightFrame.view));
                std::memcpy(&lightFrame.proj, cascade.lightProj.data(), sizeof(lightFrame.proj));
                std::memcpy(
                    &lightFrame.viewProj,
                    cascade.lightViewProj.data(),
                    sizeof(lightFrame.viewProj));
                if (auto written = m_impl->device.buffers().write(
                        buffers.shadowCascadeFrames[c],
                        0u,
                        std::as_bytes(std::span{&lightFrame, 1u}));
                    !written) {
                    return std::unexpected(written.error());
                }
                inputs.shadowCascadeFrames[c] = m_impl->graph.importBuffer(
                    kCascadeViewNames[c],
                    m_impl->device.buffers(),
                    buffers.shadowCascadeFrames[c],
                    host);
            }

            if (!inputs.shadowCascadeCasters[c].has_value() && inputs.shadowCasters.has_value()) {
                inputs.shadowCascadeCasters[c] = *inputs.shadowCasters;
            }
            if (inputs.shadowCascadeCasters[c].has_value()) {
                if (auto ok = uploadCpuIndirect(
                        *inputs.shadowCascadeCasters[c],
                        buffers.shadowCascadeIndirect[c],
                        kCascadeCmdNames[c],
                        kCascadeCntNames[c]);
                    !ok) {
                    return std::unexpected(ok.error());
                }
            }
            if (!inputs.shadowCascadeMaskCasters[c].has_value() &&
                inputs.shadowMaskCasters.has_value() &&
                inputs.shadowMaskCasters->instanceCount != 0u) {
                inputs.shadowCascadeMaskCasters[c] = *inputs.shadowMaskCasters;
            }
            if (inputs.shadowCascadeMaskCasters[c].has_value() &&
                inputs.shadowCascadeMaskCasters[c]->instanceCount != 0u) {
                if (auto ok = uploadCpuIndirect(
                        *inputs.shadowCascadeMaskCasters[c],
                        buffers.shadowCascadeMaskIndirect[c],
                        kMaskCmdNames[c],
                        kMaskCntNames[c]);
                    !ok) {
                    return std::unexpected(ok.error());
                }
            }
        }
        if (auto written = m_impl->device.buffers().write(
                buffers.shadowCascadeData, 0u, std::as_bytes(std::span{&gpuCsm, 1u}));
            !written) {
            return std::unexpected(written.error());
        }
        inputs.shadowCascadeBuffer = m_impl->graph.importBuffer(
            "ShadowCascadeGpu", m_impl->device.buffers(), buffers.shadowCascadeData, host);
    } else if (effectiveShadow == DirectionalShadowMode::Single) {
        gpu::FrameGpu lightFrame{};
        std::memcpy(
            &lightFrame.viewProj,
            inputs.shadowView.lightViewProj.data(),
            sizeof(lightFrame.viewProj));
        if (auto written = m_impl->device.buffers().write(
                buffers.shadow, 0u, std::as_bytes(std::span{&lightFrame, 1u}));
            !written) {
            return std::unexpected(written.error());
        }
        inputs.shadowFrame = m_impl->graph.importBuffer(
            "ShadowView", m_impl->device.buffers(), buffers.shadow, host);
        if (inputs.shadowCasters) {
            if (auto ok = uploadCpuIndirect(
                    *inputs.shadowCasters,
                    buffers.shadowIndirect,
                    "CpuShadowIndirectCommands",
                    "CpuShadowIndirectCounts");
                !ok) {
                return std::unexpected(ok.error());
            }
        }
        if (inputs.shadowMaskCasters && inputs.shadowMaskCasters->instanceCount != 0u) {
            if (auto ok = uploadCpuIndirect(
                    *inputs.shadowMaskCasters,
                    buffers.shadowMaskIndirect,
                    "CpuShadowMaskIndirectCommands",
                    "CpuShadowMaskIndirectCounts");
                !ok) {
                return std::unexpected(ok.error());
            }
        }
    }

    // 4b. T145 AdaptiveRange shadow history & GPU prepare parameter upload (zero cost when Fixed).
    struct ShadowRangeHistoryGuard {
        ShadowRangeHistoryStore* store = nullptr;
        ViewHistoryKey key{};
        bool armed = false;
        ~ShadowRangeHistoryGuard() {
            if (armed && store != nullptr && key.valid()) {
                store->abortView(key);
            }
        }
    } sdsmHistoryGuard{&m_impl->shadowRangeHistoryStore, effectiveView.historyKey, false};

    if (effectiveShadow == DirectionalShadowMode::Csm &&
        effectiveView.config.shadow.usesAdaptiveRange()) {
        if (!buffers.sdsmPrepareParams.valid()) {
            auto created = m_impl->device.buffers().create(
                {sizeof(gpu::CascadePrepareParamsGpu),
                 rhi::BufferUsage::StorageBuffer,
                 rhi::MemoryDomain::CpuToGpu,
                 "SdsmPrepareParams"});
            if (!created) {
                return std::unexpected(created.error());
            }
            buffers.sdsmPrepareParams = *created;
        }

        const bool effectiveFreezeFrustum =
            effectiveView.config.shadow.freezeFrustum || inputs.frozenShadowCamera.has_value();
        const CameraData& shadowCam = inputs.frozenShadowCamera.has_value()
                                          ? *inputs.frozenShadowCamera
                                          : effectiveView.camera;

        bool hasValidPrevHist = false;
        bool resetHist = true;
        if (effectiveView.historyKey.valid()) {
            auto lease = m_impl->shadowRangeHistoryStore.beginView(
                ShadowRangeHistoryBeginRequest{
                    .key = effectiveView.historyKey,
                    .sceneGeneration = effectiveView.sceneGeneration,
                    .extent = effectiveView.renderExtent,
                    .unjitteredProj = shadowCam.effectiveUnjitteredProj(),
                    .nearPlane = shadowCam.nearPlane,
                    .farPlane = shadowCam.farPlane,
                    .cameraCut = effectiveView.cameraCut,
                    .freezeAdaptiveRange = effectiveView.config.shadow.freezeAdaptiveRange,
                    .freezeFrustum = effectiveFreezeFrustum,
                });
            if (!lease) {
                return std::unexpected(std::move(lease.error()));
            }
            sdsmHistoryGuard.armed = true;
            hasValidPrevHist = lease->hasValidPrevHistory;
            resetHist = lease->resetHistory;
            inputs.sdsmHistoryVramBytes = lease->estimatedVramBytes;
            const RgBufferSyncState computeEnd{
                rhi::PipelineStage::ComputeShader,
                rhi::AccessFlags::ShaderWrite | rhi::AccessFlags::ShaderRead};
            inputs.sdsmPrevHistory = m_impl->graph.importBuffer(
                "SdsmPrevHistory",
                m_impl->device.buffers(),
                lease->prevHistoryBuffer,
                hasValidPrevHist ? computeEnd : host);
            if (lease->nextHistoryBuffer.valid()) {
                inputs.sdsmNextHistory = m_impl->graph.importBuffer(
                    "SdsmNextHistory",
                    m_impl->device.buffers(),
                    lease->nextHistoryBuffer,
                    {},
                    computeEnd);
            } else {
                inputs.sdsmNextHistory = {};
            }
        } else {
            if (!buffers.sdsmEmptyHistory.valid()) {
                auto created = m_impl->device.buffers().create(
                    {sizeof(gpu::ShadowRangeHistoryGpu),
                     rhi::BufferUsage::StorageBuffer,
                     rhi::MemoryDomain::CpuToGpu,
                     "SdsmStatelessEmptyHistory"});
                if (!created) {
                    return std::unexpected(created.error());
                }
                const gpu::ShadowRangeHistoryGpu zero{};
                if (auto written = m_impl->device.buffers().write(
                        *created, 0u, std::as_bytes(std::span{&zero, 1u}));
                    !written) {
                    static_cast<void>(m_impl->device.buffers().destroy(*created));
                    return std::unexpected(written.error());
                }
                buffers.sdsmEmptyHistory = *created;
            }
            inputs.sdsmPrevHistory = m_impl->graph.importBuffer(
                "SdsmPrevHistory", m_impl->device.buffers(), buffers.sdsmEmptyHistory, host);
            inputs.sdsmNextHistory = {};
            inputs.sdsmHistoryVramBytes = 0u;
        }

        DirectionalLight dirLight = inputs.shadowDirectionalLight;
        const float dirLenSq = dirLight.direction[0] * dirLight.direction[0] +
                               dirLight.direction[1] * dirLight.direction[1] +
                               dirLight.direction[2] * dirLight.direction[2];
        if (!std::isfinite(dirLenSq) || dirLenSq <= 1e-12F) {
            dirLight = defaultDirectionalLight();
        }
        DirectionalShadowSettings prepareShadowSettings = effectiveView.config.shadow;
        prepareShadowSettings.freezeFrustum = effectiveFreezeFrustum;
        auto packedParams = buildCascadePrepareParamsGpu(
            CascadePrepareCpuInput{
                .camera = shadowCam,
                .light = dirLight,
                .settings = prepareShadowSettings,
                .sceneBounds = inputs.shadowSceneBounds,
                .transparentLinearDepthBounds = inputs.transparentLinearDepthBounds,
                .hasValidPrevHistory = hasValidPrevHist,
                .resetHistory = resetHist,
            });
        if (!packedParams) {
            return std::unexpected(std::move(packedParams.error()));
        }
        if (auto written = m_impl->device.buffers().write(
                buffers.sdsmPrepareParams, 0u, std::as_bytes(std::span{&(*packedParams), 1u}));
            !written) {
            return std::unexpected(written.error());
        }
        inputs.sdsmPrepareParams = m_impl->graph.importBuffer(
            "SdsmPrepareParams", m_impl->device.buffers(), buffers.sdsmPrepareParams, host);
    } else if (effectiveView.historyKey.valid()) {
        auto disabled = m_impl->shadowRangeHistoryStore.stageViewDisabled(effectiveView.historyKey);
        if (!disabled) {
            return std::unexpected(std::move(disabled.error()));
        }
        sdsmHistoryGuard.armed = *disabled;
    }

    // 5. Import output target and build the RenderPipeline graph.
    auto output = m_impl->graph.importTexture(
        "ViewOutput",
        m_impl->device.images(),
        effectiveView.output.image,
        effectiveView.output.finalLayout);
    auto added = m_impl->pipeline.addToGraph(m_impl->graph, effectiveView, inputs, output);
    if (added) {
        temporal.disarm();
        occlusionGuard.armed = false;
        sdsmHistoryGuard.armed = false;
    }
    return added;
}

std::expected<RgTexture, core::Error>
Renderer::renderOverlay(const RenderOutputTarget& target, const OverlayPassInputs& overlay) {
    if (!m_impl->active || m_impl->closed) {
        return stateError("Renderer requires an active frame");
    }
    if (!m_impl->pipeline.isOutputPrepared(target.format)) {
        return stateError("Renderer overlay output format must be prepared before the frame");
    }
    const auto image = m_impl->device.images().info(target.image);
    if (!image || image->format != target.format || image->width == 0u || image->height == 0u ||
        image->width != target.extent.width || image->height != target.extent.height) {
        return argError("Renderer invalid overlay output image");
    }
    auto output = m_impl->graph.importTexture(
        "OverlayOutput", m_impl->device.images(), target.image, target.finalLayout);
    return m_impl->pipeline.addOverlayToGraph(m_impl->graph, target, overlay, output);
}

std::expected<rhi::SyncPoint, core::Error>
Renderer::endFrame(rhi::Swapchain* swapchain, std::span<const rhi::QueueWait> waits) {
    if (m_impl->scoped) {
        return stateError("RenderFrame owns submission of the active frame");
    }
    return finishFrame(swapchain, waits);
}

std::expected<rhi::SyncPoint, core::Error>
Renderer::finishFrame(rhi::Swapchain* swapchain, std::span<const rhi::QueueWait> waits) {
    if (!m_impl->active || m_impl->closed) {
        return stateError("Renderer has no active frame");
    }
    {
        AR_PROFILE_SCOPE_N("Renderer.GraphCompile");
        if (auto compiled = m_impl->graph.compile(); !compiled) {
            discardFrame();
            return std::unexpected(compiled.error());
        }
    }
    auto submitted = [&]() {
        AR_PROFILE_SCOPE_N("Renderer.RecordAndSubmit");
        return m_impl->graph.executeAndSubmit(
            m_impl->device, *m_impl->current->command, m_impl->bindings, waits, swapchain);
    }();
    if (!submitted) {
        discardFrame();
        return std::unexpected(submitted.error());
    }
    m_impl->current->submitted = *submitted;
    m_impl->historyStore.commitPendingFrame(*submitted);
    m_impl->occlusionHistoryStore.commitPendingFrame(*submitted);
    m_impl->shadowRangeHistoryStore.commitPendingFrame(*submitted);
    m_impl->device.endFrame(*submitted);
    m_impl->active = false;
    m_impl->scoped = false;
    return *submitted;
}

void Renderer::cancelFrame() noexcept {
    if (!m_impl->scoped) {
        discardFrame();
    }
}

void Renderer::discardFrame() noexcept {
    if (m_impl->active) {
        m_impl->historyStore.abortPendingFrame();
        m_impl->occlusionHistoryStore.abortPendingFrame();
        m_impl->shadowRangeHistoryStore.abortPendingFrame();
        m_impl->graph.clear();
        m_impl->device.endFrame({});
        m_impl->active = false;
        m_impl->scoped = false;
    }
}

const rhi::GpuTimingFrame& Renderer::lastGpuTimings() const noexcept {
    return m_impl->device.lastGpuTimings();
}

const rhi::GpuTimingFrame& Renderer::harvestGpuTimings() {
    return m_impl->device.harvestGpuTimings();
}

const OitSupport& Renderer::oitSupport() const noexcept {
    return m_impl->pipeline.oitSupport();
}

const GtaoDepthComputeSupport& Renderer::gtaoDepthComputeSupport() const noexcept {
    return m_impl->pipeline.gtaoDepthComputeSupport();
}

const GtaoComputeSupport& Renderer::gtaoComputeSupport() const noexcept {
    return m_impl->pipeline.gtaoComputeSupport();
}

const GtaoComputeSupport& Renderer::gtaoTemporalSupport() const noexcept {
    return m_impl->pipeline.gtaoTemporalSupport();
}

const MotionVectorSupport& Renderer::motionVectorSupport() const noexcept {
    return m_impl->pipeline.motionVectorSupport();
}

const TaaSupport& Renderer::taaSupport() const noexcept {
    return m_impl->pipeline.taaSupport();
}

const SharpenSupport& Renderer::sharpenSupport() const noexcept {
    return m_impl->pipeline.sharpenSupport();
}

const HzbSupport& Renderer::hzbSupport() const noexcept {
    return m_impl->pipeline.hzbSupport();
}

void Renderer::destroyViewHistory(ViewHistoryKey key) noexcept {
    if (m_impl != nullptr && !m_impl->closed) {
        m_impl->historyStore.destroyView(key);
        m_impl->occlusionHistoryStore.destroyView(key);
        m_impl->shadowRangeHistoryStore.destroyView(key);
        m_impl->frozenCullCamerasByView.erase(key.viewId);
    }
}

ViewHistoryStats Renderer::viewHistoryStats(ViewHistoryKey key) const noexcept {
    if (m_impl == nullptr || m_impl->closed) {
        return {};
    }
    return m_impl->historyStore.stats(key);
}

std::size_t Renderer::activeViewHistoryCount() const noexcept {
    if (m_impl == nullptr || m_impl->closed) {
        return 0u;
    }
    return m_impl->historyStore.activeViewCount();
}

std::uint64_t Renderer::totalViewHistoryVramBytes() const noexcept {
    if (m_impl == nullptr || m_impl->closed) {
        return 0u;
    }
    return m_impl->historyStore.totalEstimatedVramBytes();
}

std::uint64_t Renderer::totalOcclusionHistoryVramBytes() const noexcept {
    if (m_impl == nullptr || m_impl->closed) {
        return 0u;
    }
    return m_impl->occlusionHistoryStore.totalEstimatedVramBytes();
}

std::uint64_t Renderer::totalShadowRangeHistoryVramBytes() const noexcept {
    if (m_impl == nullptr || m_impl->closed) {
        return 0u;
    }
    return m_impl->shadowRangeHistoryStore.totalEstimatedVramBytes();
}

std::uint64_t Renderer::totalTemporalObjectHistoryCopies() const noexcept {
    if (m_impl == nullptr || m_impl->closed) {
        return 0u;
    }
    return m_impl->historyStore.totalObjectHistoryCopies();
}

std::expected<void, core::Error> Renderer::close() {
    if (m_impl->closed) {
        return {};
    }
    if (m_impl->scoped) {
        return stateError("Close requires the RenderFrame scope to finish first");
    }
    cancelFrame();
    std::optional<core::Error> firstWaitError;
    for (auto& slot : m_impl->slots) {
        if (slot->submitted.valid()) {
            std::expected<void, core::Error> waited{};
#ifdef AR_ENABLE_TEST_HOOKS
            if (gFailNextRendererCloseWait.exchange(false, std::memory_order_relaxed)) {
                waited = std::unexpected(
                    core::Error{
                        core::ErrorCategory::OutputFailed,
                        core::ErrorStage::Output,
                        "Injected Renderer::close queue wait failure"});
            } else {
                waited = m_impl->device.queues().wait(slot->submitted);
            }
#else
            waited = m_impl->device.queues().wait(slot->submitted);
#endif
            if (!waited && !firstWaitError.has_value()) {
                firstWaitError = std::move(waited.error());
            }
        }
    }
    m_impl->historyStore.releaseAll();
    m_impl->occlusionHistoryStore.releaseAll();
    m_impl->shadowRangeHistoryStore.releaseAll();
    m_impl->frozenCullCamerasByView.clear();
    m_impl->graph.clear();
    m_impl->bindings.clear(m_impl->device.binding());
    m_impl->pipeline.release(m_impl->device.binding());
    for (auto& slot : m_impl->slots) {
        slot->command.reset();
        slot->views.clear();
        slot->submitted = {};
    }
    m_impl->current = nullptr;
    m_impl->closed = true;
    if (firstWaitError.has_value()) {
        return std::unexpected(std::move(*firstWaitError));
    }
    return {};
}

} // namespace ar::render
