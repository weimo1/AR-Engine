#include "RuntimeRenderer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string_view>
#include <utility>

#include <glm/mat4x4.hpp>

#include "core/Profile.h"
#include "render/lighting/EnvironmentResources.h"
#include "render/frame/FrameCapture.h"
#include "render/frame/FrameTelemetry.h"
#include "render/presentation/OverlayResources.h"
#include "render/presentation/PresentationSpec.h"
#include "render/Renderer.h"
#include "render/RenderWorld.h"
#include "render/frame/ViewPreparation.h"
#include "render/frame/RenderFrame.h"
#include "render/presentation/ViewportTargets.h"
#include "rhi/Device.h"
#include "rhi/Swapchain.h"

#ifdef AR_ENABLE_TEST_HOOKS
#include <atomic>
#include "RenderTestHooks.h"
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ar::runtime::detail {
namespace {

#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<bool> gFailNextPresentAfterAcquire{false};
std::atomic<PresentFaultInjection> gNextPresentFault{PresentFaultInjection::None};
#endif

core::Error makeError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

core::ResultKind resultKindFor(core::ErrorCategory category) noexcept {
    switch (category) {
    case core::ErrorCategory::InvalidArguments:
    case core::ErrorCategory::InvalidState:
        return core::ResultKind::InvalidArguments;
    case core::ErrorCategory::ApiVersionUnsupported:
    case core::ErrorCategory::ApiVariantUnsupported:
    case core::ErrorCategory::RequestedApiUnsupported:
        return core::ResultKind::Unsupported;
    case core::ErrorCategory::OutputFailed:
        return core::ResultKind::OutputFailed;
    default:
        return core::ResultKind::InitializationFailed;
    }
}

bool isSrgbFormat(rhi::Format format) noexcept {
    return format == rhi::Format::Rgba8Srgb || format == rhi::Format::Bgra8Srgb;
}

// Single-owner phased recovery guard for pre-submit failures. Never implicitly submits or
// presents; transitions explicitly from PreAcquire -> PostAcquire -> Disarmed.
// Call abortAndRecover() explicitly on post-acquire error paths so blocking swapchain
// recreation (waitIdle) happens at a visible control-flow point; the destructor remains a
// no-throw safety fallback if an early exit bypasses the explicit call.
class SwapchainFrameRecoveryGuard {
public:
    enum class Phase : std::uint8_t { PreAcquire, PostAcquire, Disarmed };

    SwapchainFrameRecoveryGuard(
        rhi::Device& device,
        rhi::Swapchain& swapchain,
        render::RenderFrame& frame,
        render::FrameCapture& capture,
        render::CaptureTicket& ticket,
        bool& unrecoverable) noexcept
        : m_device(device), m_swapchain(swapchain), m_frame(frame), m_capture(capture),
          m_ticket(ticket), m_unrecoverable(unrecoverable) {}
    SwapchainFrameRecoveryGuard(const SwapchainFrameRecoveryGuard&) = delete;
    SwapchainFrameRecoveryGuard& operator=(const SwapchainFrameRecoveryGuard&) = delete;
    SwapchainFrameRecoveryGuard(SwapchainFrameRecoveryGuard&&) = delete;
    SwapchainFrameRecoveryGuard& operator=(SwapchainFrameRecoveryGuard&&) = delete;

    void cancelBeforeResize() noexcept {
        if (m_phase == Phase::PreAcquire) {
            m_phase = Phase::Disarmed;
            m_frame.cancel();
        }
    }

    void transitionToPostAcquire(rhi::Extent2D acquiredExtent) noexcept {
        m_acquiredExtent = acquiredExtent;
        m_phase = Phase::PostAcquire;
    }

    // Explicitly aborts unsubmitted capture, cancels the frame, and triggers blocking swapchain
    // recreation to recover the acquired image. May allocate error diagnostics; not noexcept.
    [[nodiscard]] std::optional<core::Error> abortAndRecover() {
        if (m_phase == Phase::Disarmed) {
            return std::nullopt;
        }
        const Phase phase = m_phase;
        m_phase = Phase::Disarmed;
        if (phase == Phase::PreAcquire) {
            m_frame.cancel();
            return std::nullopt;
        }
        if (m_ticket.valid()) {
            m_capture.onAborted(m_device, m_ticket);
        }
        m_frame.cancel();
        if (auto rec = m_swapchain.resize(m_acquiredExtent); !rec) {
            m_unrecoverable = true;
            return rec.error();
        }
        return std::nullopt;
    }

    void markSubmitted() noexcept {
        m_phase = Phase::Disarmed;
    }

    ~SwapchainFrameRecoveryGuard() noexcept {
        try {
            static_cast<void>(abortAndRecover());
        } catch (...) {
            m_unrecoverable = true;
        }
    }

private:
    rhi::Device& m_device;
    rhi::Swapchain& m_swapchain;
    render::RenderFrame& m_frame;
    render::FrameCapture& m_capture;
    render::CaptureTicket& m_ticket;
    bool& m_unrecoverable;
    rhi::Extent2D m_acquiredExtent{};
    Phase m_phase = Phase::PreAcquire;
};

std::expected<render::DebugViewMode, core::Error>
toRenderDebugView(render::DebugViewMode mode) noexcept {
    if (static_cast<std::uint32_t>(mode) < render::kDebugViewModeCount) {
        return mode;
    }
    return std::unexpected(makeError(
        core::ErrorCategory::InvalidArguments,
        core::ErrorStage::Validation,
        "unknown DebugViewMode value"));
}

std::filesystem::path resolveShaderDirectory(const std::filesystem::path& configured) {
    if (!configured.empty() && std::filesystem::is_directory(configured)) {
        return configured;
    }
#if defined(_WIN32)
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0u) {
            break;
        }
        if (len < buf.size() - 1u) {
            buf.resize(len);
            const std::filesystem::path exeDir = std::filesystem::path(buf).parent_path();
            if (std::filesystem::is_directory(exeDir / "shaders")) {
                return exeDir / "shaders";
            }
            // Also check Visual Studio multi-config build layout: <build>/<Config>/ar_engine.exe
            // where shaders may sit in <build>/shaders/<Config>.
            const std::filesystem::path configName = exeDir.filename();
            const std::filesystem::path buildRoot = exeDir.parent_path();
            if (!buildRoot.empty() &&
                std::filesystem::is_directory(buildRoot / "shaders" / configName)) {
                return buildRoot / "shaders" / configName;
            }
            if (!buildRoot.empty() &&
                std::filesystem::is_directory(buildRoot.parent_path() / "shaders" / configName)) {
                return buildRoot.parent_path() / "shaders" / configName;
            }
            break;
        }
        buf.resize(buf.size() * 2u);
    }
#endif
    if (std::filesystem::is_directory("shaders")) {
        return std::filesystem::path("shaders");
    }
    return configured;
}

rhi::CapabilityReport buildCapabilityReport(const rhi::DeviceCaps& caps, const QueryConfig& query) {
    rhi::CapabilityReport report{};
    const std::uint32_t loaderApi = caps.loaderApiVersion;
    const std::uint32_t requestedApi =
        caps.requestedApiVersion != 0u ? caps.requestedApiVersion : query.requestedApi;
    const std::uint32_t effectiveApi = (std::min)({loaderApi, caps.apiVersion, requestedApi});
    report.loaderApi = loaderApi;
    report.deviceApi = caps.apiVersion;
    report.effectiveApi = effectiveApi;
    report.apiVariants.loader = static_cast<std::int32_t>(loaderApi >> 29u);
    report.apiVariants.requested = static_cast<std::int32_t>(requestedApi >> 29u);
    report.apiVariants.device = static_cast<std::int32_t>(caps.apiVersion >> 29u);
    report.instanceCreate.requested = requestedApi;
    report.instanceCreate.status = rhi::InstanceCreateStatus::Success;
    report.instanceExtensionQuery.status = rhi::QueryStatus::Success;
    report.deviceExtensionQuery.status = rhi::QueryStatus::Success;
    report.variantSupported = rhi::VariantSupport::True;
    report.deviceName = caps.deviceName;
    report.driverVersion = caps.driverVersion;
    const bool heapSupported =
        caps.descriptorHeap.has_value() || caps.physicalDeviceSupportsDescriptorHeap;
    report.descriptorHeap = heapSupported ? rhi::DescriptorHeapStatus::Supported
                                          : rhi::DescriptorHeapStatus::Unsupported;
    report.judgments.apiVersionSupported = (caps.apiVersion >= requestedApi);
    report.judgments.requiredCapabilitiesSupported = true;
    report.productTargetSupported =
        (loaderApi >= rhi::kApiVersion1_4 && caps.apiVersion >= rhi::kApiVersion1_4 &&
         heapSupported);
    if (const auto* explicitLoader = std::get_if<rhi::ExplicitLoaderPath>(&query.loader)) {
        const auto name = explicitLoader->path.filename().u8string();
        const std::string id =
            name.empty() ? std::string("explicit_loader") : std::string(name.begin(), name.end());
        report.capabilitySource = {"fixture_loader", id, true};
    } else {
        report.capabilitySource = {"system_loader", "device", false};
    }
    report.result = core::ResultKind::Success;
    return report;
}

} // namespace

struct RuntimeRenderer::Impl {
    core::DiagnosticSession* diagnostics = nullptr;
    QueryConfig query{};
    rhi::CapabilityReport report{};
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<rhi::Swapchain> swapchain;
    std::unique_ptr<render::Renderer> renderer;
    render::ViewportTargets viewportTargets;
    render::OverlayResources overlayResources;
    render::FrameCapture frameCapture;
    render::FrameTelemetry frameTelemetry;

    std::shared_ptr<render::RenderWorld> world;

    render::AttachmentProbeLayout probeLayout = render::defaultGBufferProbeLayout();
    std::uint64_t staticSceneUploads = 0u;
    render::ViewHistoryKey mainViewHistoryKey{1u, 1u};
    render::WorldUploadStats lastWorldUpdate{};

    bool shadowsEnabled = false;
    std::uint32_t shadowResolution = 2048u;
    render::StaticCullMode cullMode = render::StaticCullMode::GpuCompute;
    std::uint32_t indirectCapacity = UINT32_MAX;
    bool readIndirectCounts = false;
    bool screenshotEnabled = false;
    bool swapchainUnrecoverable = false;
    bool swapchainSuboptimal = false;
    bool closed = false;
    rhi::CloseResult cachedClose{};

    struct FrameWorkState {
        bool editorMode = false;
        bool renderScene = false;
        rhi::Extent2D preSceneExtent{};
        render::ViewWorkInput viewInput{};
        render::PreparedView preparedView{};
        std::optional<render::RenderPipelineOutputs> sceneOut;
        render::CaptureTicket captureTicket{};
        bool scheduledGpuCounts = false;
        bool scheduledHzbStats = false;
        bool scheduledSdsmStats = false;
    };

    // Private post-submit handoff correlating the GPU SyncPoint, frame slot, submitted frame
    // number, capture ticket, and CPU timestamps after RenderFrame::submit() succeeds.
    // Ownership of the submitted frame remains exclusively with RenderFrame prior to submit.
    struct SubmittedFrameHandoff {
        rhi::SyncPoint completion{};
        std::uint32_t slotIndex = 0u;
        std::uint64_t submittedFrame = 0u;
        render::CaptureTicket captureTicket{};
        bool scheduledGpuCounts = false;
        bool scheduledHzbStats = false;
        bool scheduledSdsmStats = false;
        std::uint64_t additionalHzbMemoryBytes = 0u;
        std::uint64_t additionalSdsmMemoryBytes = 0u;
        std::array<float, 4> fixedCascadeSplitFar{};
        std::array<float, 4> fixedCascadeWorldTexelSize{};
        std::chrono::steady_clock::time_point cpuStart{};
        std::chrono::steady_clock::time_point recordSubmitStart{};

        SubmittedFrameHandoff() = default;
        SubmittedFrameHandoff(const SubmittedFrameHandoff&) = delete;
        SubmittedFrameHandoff& operator=(const SubmittedFrameHandoff&) = delete;
        SubmittedFrameHandoff(SubmittedFrameHandoff&&) noexcept = default;
        SubmittedFrameHandoff& operator=(SubmittedFrameHandoff&&) noexcept = default;
    };

    // Completes post-submit handoff in a single place:
    // 1. RenderFrame::submit() has already notified RenderWorld::onSubmitted() exactly once.
    // 2. Move the CaptureTicket into SubmittedFrameHandoff and bind its GPU completion point once.
    // 3. Disarm the pre-submit recovery guard only after ownership has been handed off.
    [[nodiscard]] SubmittedFrameHandoff handoffSubmittedFrame(
        rhi::SyncPoint completion,
        render::FrameSlotInfo slotInfo,
        std::chrono::steady_clock::time_point cpuStart,
        std::chrono::steady_clock::time_point recordSubmitStart,
        FrameWorkState& work,
        SwapchainFrameRecoveryGuard& frameGuard) noexcept {
        SubmittedFrameHandoff handoff{};
        handoff.completion = completion;
        handoff.slotIndex = slotInfo.slotIndex;
        handoff.submittedFrame = slotInfo.frameIndex;
        handoff.captureTicket = std::move(work.captureTicket);
        work.captureTicket = {};
        handoff.scheduledGpuCounts = work.scheduledGpuCounts;
        handoff.scheduledHzbStats = work.scheduledHzbStats;
        handoff.scheduledSdsmStats = work.scheduledSdsmStats;
        handoff.additionalHzbMemoryBytes =
            work.sceneOut ? work.sceneOut->additionalHzbMemoryBytes : 0u;
        handoff.additionalSdsmMemoryBytes =
            work.sceneOut ? work.sceneOut->additionalSdsmMemoryBytes : 0u;
        if (const auto& csm = work.preparedView.input().shadowCascades; csm.has_value()) {
            for (std::uint32_t c = 0u; c < csm->cascadeCount && c < 4u; ++c) {
                handoff.fixedCascadeSplitFar[c] = csm->cascades[c].splitFar;
                handoff.fixedCascadeWorldTexelSize[c] = csm->cascades[c].worldTexelSize;
            }
        }
        handoff.cpuStart = cpuStart;
        handoff.recordSubmitStart = recordSubmitStart;

        frameCapture.onSubmitted(handoff.captureTicket, handoff.completion);
        frameGuard.markSubmitted();
        return handoff;
    }

    void destroyOwnedGpuResources() noexcept {
        if (!device) {
            return;
        }
        viewportTargets.release(*device);
        overlayResources.release(*device);
        frameTelemetry.release(*device);
        world.reset();
    }

    // Stage 1 helper: validate overlay/surface, negotiate swapchain resize, and build initial
    // camera parameters. Returns std::nullopt to continue, or PresentStatus::Retry when paused.
    [[nodiscard]] std::expected<std::optional<render::PresentStatus>, core::Error>
    validateSurface(const FrameParams& params, FrameWorkState& work) {
        work.editorMode = (params.outputMode == render::SceneOutputMode::EditorViewport);
        const bool hasScene = (world != nullptr && world->hasScene() && params.camera.has_value());
        work.renderScene = hasScene && (!work.editorMode || viewportTargets.available());

        if (params.overlay != nullptr) {
            if (auto ok = overlayResources.validateDrawList(
                    *params.overlay, viewportTargets, work.editorMode && work.renderScene);
                !ok) {
                return std::unexpected(ok.error());
            }
        }

        const rhi::Extent2D currentExtent = swapchain->extent();
        if (currentExtent.width != params.width || currentExtent.height != params.height ||
            swapchainSuboptimal) {
            auto resized = swapchain->resize({params.width, params.height});
            if (!resized) {
                return std::unexpected(resized.error());
            }
            swapchainSuboptimal = false;
            if (*resized == rhi::SwapchainStatus::Minimized ||
                *resized == rhi::SwapchainStatus::OutOfDate) {
                return std::optional<render::PresentStatus>{render::PresentStatus::Retry};
            }
            if (query.enableGBuffer) {
                if (auto prepared = renderer->prepareOutput(swapchain->format()); !prepared) {
                    return std::unexpected(prepared.error());
                }
            }
        }

        work.preSceneExtent = work.editorMode ? viewportTargets.extent() : swapchain->extent();
        if (work.renderScene) {
            auto cam = render::buildCameraData(*params.camera, work.preSceneExtent);
            if (!cam) {
                return std::unexpected(cam.error());
            }
            std::optional<render::CameraData> frozenCam;
            if (params.frozenShadowCamera.has_value()) {
                auto builtFrozen =
                    render::buildCameraData(*params.frozenShadowCamera, work.preSceneExtent);
                if (builtFrozen) {
                    frozenCam = *builtFrozen;
                }
            }
            const auto debugView = toRenderDebugView(params.debugView);
            if (!debugView) {
                return std::unexpected(debugView.error());
            }
            work.viewInput = makeViewWorkInput(params, *cam, frozenCam);
            work.viewInput.renderExtent = work.preSceneExtent;
            work.viewInput.exposureEV = params.exposureEV;
            work.viewInput.postProcess = params.postProcess;
            work.viewInput.hzb = params.hzb;
            work.viewInput.debugView = *debugView;
        }
        return std::optional<render::PresentStatus>{std::nullopt};
    }

    [[nodiscard]] render::ViewWorkInput makeViewWorkInput(
        const FrameParams& params,
        const render::CameraData& camData,
        const std::optional<render::CameraData>& frozenShadowCamera) const noexcept {
        render::ViewWorkInput input{};
        input.camera = camData;
        input.lighting = params.lighting;
        input.lighting.normalBias = params.shadow.normalBias;
        input.lighting.depthBias = params.shadow.depthBias;
        input.lighting.pcfRadiusTexels = params.shadow.pcfRadiusTexels;
        input.sky.renderSkybox = params.sky.renderSkybox;
        input.sky.intensity = params.sky.intensity;
        input.sky.rotationRadians = params.sky.rotationRadians;
        input.transparencyMode = params.transparencyMode;
        input.useGpuCull = (cullMode == render::StaticCullMode::GpuCompute);
        input.shadowSettings = params.shadow;
        const std::uint32_t resolvedShadowRes =
            params.shadow.resolution > 0u ? params.shadow.resolution : shadowResolution;
        input.shadowSettings.resolution = resolvedShadowRes;
        input.shadowResolution = resolvedShadowRes;
        input.shadowsPipelineEnabled =
            shadowsEnabled && (params.shadow.mode != render::DirectionalShadowMode::Off);
        if (!input.shadowsPipelineEnabled) {
            input.shadowSettings.mode = render::DirectionalShadowMode::Off;
            input.lighting.shadowEnabled = false;
        }
        input.sceneBounds = params.sceneBounds;
        input.frozenShadowCamera = frozenShadowCamera;
        input.indirectCapacity = indirectCapacity;
        input.sortMainDrawsByObjectId = (!query.enableGBuffer && query.enableStaticScene);
        input.viewId = mainViewHistoryKey.viewId;
        input.historyKey = mainViewHistoryKey;
        // True active-scene identity generation (advances ONLY on scene open/replace, never on
        // ordinary node/material/light edits tracked by staticSceneUploads or contentRevision).
        input.sceneGeneration = params.sceneGeneration;
        input.cameraCut = params.cameraCut;
        return input;
    }

    // Stage 2 helper: harvest slot telemetry, prepare RenderWorld frame data via
    // render::RenderFrame, and (in EditorViewport mode) record the swapchain-independent 3D
    // viewport prior to acquire.
    [[nodiscard]] std::expected<void, core::Error>
    prepareViewAndWorld(render::RenderFrame& frame, FrameWorkState& work) {
        const auto slotIdx = frame.slot().slotIndex;
        frameTelemetry.onSlotReady(*device, slotIdx);
        frameTelemetry.ingestGpuTiming(renderer->lastGpuTimings(), device.get());

        if (!work.renderScene) {
            return {};
        }

        if (auto ready = frame.prepareWorld(*world, work.viewInput); !ready) {
            return std::unexpected(std::move(ready.error()));
        }
        auto view = frame.prepareView(work.viewInput);
        if (!view) {
            return std::unexpected(std::move(view.error()));
        }
        work.preparedView = std::move(*view);
        const auto& uploaded = frame.worldFrame()->uploaded;
        lastWorldUpdate.mainInstanceBytes = uploaded.mainInstanceBytes;
        lastWorldUpdate.shadowInstanceBytes = uploaded.shadowInstanceBytes;
        lastWorldUpdate.materialBytes = uploaded.materialBytes;
        lastWorldUpdate.lightBytes = uploaded.lightBytes;

        if (work.editorMode) {
            auto out = frame.appendSceneView(viewportTargets.makeOutputTarget(), work.preparedView);
            if (!out) {
                return std::unexpected(std::move(out.error()));
            }
            work.sceneOut = *out;
        }
        return {};
    }

    // Stage 4 helper: compose swapchain output passes (clear / direct scene / editor overlay),
    // optional synchronous capture, and optional async GPU indirect count readback.
    [[nodiscard]] std::expected<void, core::Error> composeSwapchainGraph(
        const FrameParams& params,
        const rhi::SwapchainAcquireResult& acquired,
        render::RenderFrame& frame,
        FrameWorkState& work) {
        const auto [frameIndex, slotIdx] = frame.slot();
        auto& graph = renderer->graph();
        const rhi::Extent2D sceneExtent = work.editorMode ? work.preSceneExtent : acquired.extent;
        if (work.renderScene && !work.editorMode &&
            (sceneExtent.width != work.preSceneExtent.width ||
             sceneExtent.height != work.preSceneExtent.height)) {
            auto cam = render::buildCameraData(*params.camera, sceneExtent);
            if (!cam) {
                return std::unexpected(cam.error());
            }
            if (auto resized = frame.resizeProjection(work.preparedView, *cam, sceneExtent);
                !resized) {
                return std::unexpected(resized.error());
            }
        }

        render::RgTexture finalSwapchainTex{};
        const render::RenderOutputTarget swapchainTarget{
            acquired.image,
            acquired.format,
            acquired.extent,
            rhi::ImageLayout::PresentSrc,
            isSrgbFormat(acquired.format),
            true};

        if (!query.enableGBuffer) {
            auto target = graph.importTexture(
                "ClearOutput", device->images(), acquired.image, rhi::ImageLayout::PresentSrc);
            const auto clear = rhi::ClearColorValue{render::PresentationSpec{}.clearColor};
            graph.addRasterPass<int>(
                "ClearOnly",
                [&](render::RasterPassBuilder& b, int&) {
                    target =
                        b.writeColor(0u, target, rhi::LoadOp::Clear, rhi::StoreOp::Store, clear);
                },
                [](render::RasterContext&, const int&) {});
            finalSwapchainTex = target;
        } else if (work.renderScene && !work.editorMode) {
            auto overlayInputs = overlayResources.preparePassInputs(
                *device, graph, slotIdx, params.overlay, viewportTargets, std::nullopt);
            if (!overlayInputs) {
                return std::unexpected(overlayInputs.error());
            }

            auto target = swapchainTarget;
            target.clearBeforeOverlay = false;
            auto out = frame.appendSceneView(target, work.preparedView, std::move(*overlayInputs));
            if (!out) {
                return std::unexpected(std::move(out.error()));
            }
            work.sceneOut = *out;
            finalSwapchainTex = work.sceneOut->color;
        } else {
            const std::optional<render::RgTexture> viewportTex =
                (work.editorMode && work.sceneOut.has_value())
                    ? std::optional<render::RgTexture>{work.sceneOut->color}
                    : std::nullopt;
            auto overlayInputs = overlayResources.preparePassInputs(
                *device, graph, slotIdx, params.overlay, viewportTargets, viewportTex);
            if (!overlayInputs) {
                return std::unexpected(overlayInputs.error());
            }
            render::OverlayPassInputs compositeInputs{};
            if (overlayInputs->has_value()) {
                compositeInputs = *(*overlayInputs);
            }
            auto comp = renderer->renderOverlay(swapchainTarget, compositeInputs);
            if (!comp) {
                return std::unexpected(comp.error());
            }
            finalSwapchainTex = *comp;
        }

        const auto& prepared = work.preparedView;
        if (params.screenshot != nullptr && screenshotEnabled) {
            render::CaptureRequest captureReq{};
            captureReq.viewId = prepared.input().viewId;
            captureReq.submittedFrame = frameIndex;
            captureReq.colorTarget = finalSwapchainTex;
            captureReq.outputExtent = acquired.extent;
            captureReq.outputFormat = acquired.format;
            captureReq.sceneExtent = sceneExtent;
            captureReq.camera = prepared.input().camera;
            captureReq.sceneOutputs = work.sceneOut.has_value() ? &(*work.sceneOut) : nullptr;
            captureReq.probeLayout = &probeLayout;
            captureReq.scene = frame.worldFrame() ? frame.worldFrame()->scene : nullptr;
            captureReq.indirectCapacity = indirectCapacity;
            if (!prepared.input().useGpuCull && prepared.stats().visibleCount.has_value()) {
                captureReq.cpuVisibleCountOverride = *prepared.stats().visibleCount;
            }

            auto ticket = frameCapture.addToGraph(*device, graph, captureReq);
            if (!ticket) {
                return std::unexpected(ticket.error());
            }
            work.captureTicket = std::move(*ticket);
        }

        if (prepared.input().useGpuCull && work.sceneOut && work.sceneOut->visible.has_value()) {
            auto scheduled = frameTelemetry.addIndirectCountsReadback(
                *device, graph, slotIdx, work.sceneOut->visible->counts);
            if (!scheduled) {
                return std::unexpected(scheduled.error());
            }
            work.scheduledGpuCounts = *scheduled;
        }
        if (work.sceneOut && work.sceneOut->hzbCullStats.valid()) {
            auto scheduledStats = frameTelemetry.addHzbCullStatsReadback(
                *device, graph, slotIdx, work.sceneOut->hzbCullStats);
            if (!scheduledStats) {
                return std::unexpected(scheduledStats.error());
            }
            work.scheduledHzbStats = *scheduledStats;
        }
        if (work.sceneOut && work.sceneOut->sdsmStats.valid()) {
            auto scheduledSdsm = frameTelemetry.addSdsmStatsReadback(
                *device, graph, slotIdx, work.sceneOut->sdsmStats);
            if (!scheduledSdsm) {
                return std::unexpected(scheduledSdsm.error());
            }
            work.scheduledSdsmStats = *scheduledSdsm;
        }
        return {};
    }

    // Stage 5 helper: classify present status, record frame CPU telemetry, and decode any
    // requested synchronous screenshot readback.
    [[nodiscard]] std::expected<render::PresentStatus, core::Error> collectPresentedFrame(
        const FrameParams& params,
        SubmittedFrameHandoff& handoff,
        rhi::SwapchainStatus presentStatus,
        std::chrono::steady_clock::time_point cpuEnd,
        const FrameWorkState& work) {
        if (presentStatus == rhi::SwapchainStatus::OutOfDate ||
            presentStatus == rhi::SwapchainStatus::Minimized) {
            if (presentStatus == rhi::SwapchainStatus::OutOfDate) {
                swapchainSuboptimal = true;
            }
            frameCapture.discardSubmitted(*device, handoff.captureTicket);
            return render::PresentStatus::Retry;
        }
        if (presentStatus == rhi::SwapchainStatus::Suboptimal) {
            swapchainSuboptimal = true;
        }

        // Note: recordSubmitMs preserves the established benchmark contract measuring both GPU
        // recording/submission and swapchain present wait (recordSubmitStart .. cpuEnd).
        const auto& stats = work.preparedView.stats();
        render::CpuFrameTimingInput cpuTiming{};
        cpuTiming.cullMs = stats.cpuCullMs;
        cpuTiming.transparentCullMs = stats.transparentCullMs;
        cpuTiming.transparentSortMs = stats.transparentSortMs;
        cpuTiming.recordSubmitMs =
            std::chrono::duration<double, std::milli>(cpuEnd - handoff.recordSubmitStart).count();
        cpuTiming.totalCpuMs =
            std::chrono::duration<double, std::milli>(cpuEnd - handoff.cpuStart).count();
        cpuTiming.visibleCount = stats.visibleCount;
        cpuTiming.drawCount = stats.drawCount;
        cpuTiming.transparentInstanceCount = stats.transparentTotalCount;
        cpuTiming.transparentDrawCount = stats.transparentVisibleCount;
        cpuTiming.overflowed = stats.overflowed;
        cpuTiming.scheduledGpuCountsReadback = handoff.scheduledGpuCounts;
        cpuTiming.scheduledHzbStatsReadback = handoff.scheduledHzbStats;
        cpuTiming.scheduledSdsmStatsReadback = handoff.scheduledSdsmStats;
        cpuTiming.indirectCapacity = indirectCapacity;
        cpuTiming.additionalHzbMemoryBytes = handoff.additionalHzbMemoryBytes;
        cpuTiming.additionalSdsmMemoryBytes = handoff.additionalSdsmMemoryBytes;
        cpuTiming.fixedCascadeSplitFar = handoff.fixedCascadeSplitFar;
        cpuTiming.fixedCascadeWorldTexelSize = handoff.fixedCascadeWorldTexelSize;
        cpuTiming.occlusionMode =
            static_cast<std::uint8_t>(work.preparedView.input().hzb.cullingMode);
        if (world != nullptr && world->hasScene()) {
            const auto insts = world->instances(false);
            cpuTiming.totalInstanceCount = static_cast<std::uint32_t>(insts.size());
            std::uint64_t tris = 0u;
            for (const auto& inst : insts) {
                tris += inst.indexCount / 3u;
            }
            cpuTiming.totalTriangleCount = tris;
        }
        frameTelemetry.recordPresentedFrame(handoff.submittedFrame, handoff.slotIndex, cpuTiming);

        if (handoff.captureTicket.valid() && params.screenshot != nullptr) {
            auto decoded = frameCapture.waitAndDecode(*device, handoff.captureTicket);
            if (!decoded) {
                return std::unexpected(decoded.error());
            }
            params.screenshot->width = decoded->width;
            params.screenshot->height = decoded->height;
            params.screenshot->rgba = std::move(decoded->rgba);
            params.screenshot->rawProbes = std::move(decoded->rawProbes);
            if (decoded->indirect.has_value()) {
                auto& vis = params.screenshot->indirect.emplace();
                vis.visible = decoded->indirect->visible;
                vis.drawnIds = std::move(decoded->indirect->drawnIds);
            }
        }
        return render::PresentStatus::Presented;
    }
};

RuntimeRenderer::RuntimeRenderer(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

RuntimeRenderer::~RuntimeRenderer() {
    static_cast<void>(close());
}

std::optional<core::Error> validateQueryConfig(const QueryConfig& config) {
    const auto validSpirv = [](const auto& words) {
        return words.size() >= 5u && words.front() == 0x07230203u;
    };
    const std::uint32_t version = config.requestedApi;
    const std::uint32_t major = (version >> 22u) & 0x7Fu;
    const std::uint32_t minor = (version >> 12u) & 0x3FFu;
    if (version == 0u || (version >> 29u) != 0u || major != 1u || minor > 4u) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "requested_api must name a valid Vulkan 1.x (<= 1.4) version");
    }
    if (config.createGraphicsDevice && version < rhi::makeApiVersion(1, 3)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "a graphics device requires a Vulkan API request of at least 1.3");
    }
    if (config.enableSetBinding && config.enableDescriptorHeap) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "descriptor set binding and descriptor heap cannot be enabled together");
    }
    if (config.enableDescriptorHeap &&
        (!config.createGraphicsDevice || version < rhi::kApiVersion1_4)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "descriptor heap requires a Vulkan 1.4 graphics device");
    }
    if (config.enableDescriptorHeap && config.presentation &&
        (!config.enableGBuffer || !config.enableStaticScene)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "descriptor heap presentation requires GBuffer and static scene");
    }
    if (config.staticIndirect) {
        const auto& si = *config.staticIndirect;
        const bool badSpirv =
            (!si.graphics.vertex.empty() && !validSpirv(si.graphics.vertex)) ||
            (!si.graphics.fragment.empty() && !validSpirv(si.graphics.fragment)) ||
            (!si.compute.empty() && !validSpirv(si.compute));
        if (!config.enableGBuffer || !config.enableStaticScene || badSpirv) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "static indirect requires GBuffer, static scene and valid SPIR-V");
        }
    }
    if (config.deferredLighting) {
        const auto& lighting = *config.deferredLighting;
        const bool badSpirv =
            (!lighting.vertex.empty() && !validSpirv(lighting.vertex)) ||
            (!lighting.directFragment.empty() && !validSpirv(lighting.directFragment)) ||
            (!lighting.displayFragment.empty() && !validSpirv(lighting.displayFragment));
        if (!config.enableGBuffer || badSpirv || !std::isfinite(lighting.exposureEV) ||
            std::abs(lighting.exposureEV) > 16.F) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "deferred lighting requires GBuffer, valid SPIR-V and EV in [-16, 16]");
        }
        if (!lighting.skyboxFragment.empty() &&
            (!lighting.environmentLighting || !validSpirv(lighting.skyboxFragment))) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "skybox pass requires environment lighting and valid fragment SPIR-V");
        }
        if (lighting.shadow) {
            const auto& sh = *lighting.shadow;
            const bool pow2 = sh.resolution >= 256u && sh.resolution <= 4096u &&
                              (sh.resolution & (sh.resolution - 1u)) == 0u;
            const bool hasLegacyIndirect =
                config.staticIndirect.has_value() && !config.staticIndirect->compute.empty();
            const bool badShadowSpirv =
                (!sh.directVertex.empty() && !validSpirv(sh.directVertex)) ||
                (hasLegacyIndirect && !validSpirv(sh.indirectVertex)) ||
                (!sh.indirectVertex.empty() && !validSpirv(sh.indirectVertex));
            if (!pow2 || badShadowSpirv || !std::isfinite(sh.normalBias) || sh.normalBias < 0.F ||
                !std::isfinite(sh.depthBias) || sh.depthBias < 0.F ||
                !std::isfinite(sh.pcfRadiusTexels) || sh.pcfRadiusTexels < 0.F) {
                return makeError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "invalid shadow map configuration");
            }
        }
    }
    if (config.presentationSpec && config.presentationSpec->buildDisplayPush) {
        const auto probe = config.presentationSpec->buildDisplayPush(render::DisplayPushParams{});
        if (probe.size > 20u) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "display push constant size exceeds 20-byte contract");
        }
    }
    if (config.presentation &&
        (!config.createGraphicsDevice || config.presentation->windowHandle == nullptr ||
         config.presentation->width == 0u || config.presentation->height == 0u)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "presentation requires a graphics device and a nonempty window");
    }
    return std::nullopt;
}

std::expected<std::unique_ptr<RuntimeRenderer>, rhi::QueryFailure> RuntimeRenderer::open(
    const RuntimeConfig& config, const QueryConfig& query, core::DiagnosticSession& diagnostics) {
    if (auto invalid = validateQueryConfig(query)) {
        rhi::QueryFailure failure{};
        failure.error = std::move(*invalid);
        failure.report.result = resultKindFor(failure.error.category);
        return std::unexpected(std::move(failure));
    }
    auto impl = std::make_unique<Impl>();
    impl->diagnostics = &diagnostics;
    impl->query = query;
    impl->screenshotEnabled = query.enableScreenshot;
    if (query.presentationSpec) {
        impl->probeLayout = query.presentationSpec->probes;
    }
    if (query.deferredLighting && query.deferredLighting->shadow) {
        impl->shadowsEnabled = true;
        impl->shadowResolution = query.deferredLighting->shadow->resolution;
    }
    if (!query.enableGBuffer && query.enableStaticScene) {
        impl->cullMode = render::StaticCullMode::CpuFrustum;
    }
    if (query.staticIndirect) {
        impl->cullMode = query.staticIndirect->cullMode;
        impl->indirectCapacity = query.staticIndirect->capacity;
        impl->readIndirectCounts = query.staticIndirect->readIndirectCounts;
    }

    static_cast<void>(diagnostics.emit(
        {core::LogLevel::Info,
         "rhi",
         "rhi.query.start",
         "starting modern RHI device initialization",
         std::nullopt}));

    rhi::DeviceDesc desc{};
    desc.loader = query.loader;
    desc.deviceSelection = query.device;
    desc.requestedApi = query.requestedApi;
    if (query.enableDescriptorHeap) {
        desc.bindingBackend = rhi::BindingBackendPreference::DescriptorHeap14;
    } else if (query.enableSetBinding || query.requestedApi < rhi::kApiVersion1_4) {
        desc.bindingBackend = rhi::BindingBackendPreference::DescriptorSet13;
    } else {
        desc.bindingBackend = rhi::BindingBackendPreference::Auto;
    }
    desc.enableSwapchain = query.presentation.has_value();
    if (query.presentation) {
        desc.requiredInstanceExtensions = query.presentation->instanceExtensions;
    }
    desc.requiredDeviceExtensions = query.requiredDeviceExtensions;
    desc.maxFramesInFlight = 2u;

    auto dev = rhi::Device::create(desc, diagnostics);
    if (!dev) {
        rhi::QueryFailure failure{};
        failure.error = std::move(dev.error().error);
        if (query.enableDescriptorHeap &&
            failure.error.category == core::ErrorCategory::RequestedApiUnsupported &&
            failure.error.message.find("VK_EXT_descriptor_heap") != std::string::npos) {
            failure.error.category = core::ErrorCategory::QueryFailed;
        }
        failure.cleanupErrors = std::move(dev.error().cleanupErrors);
        failure.residualResources = std::move(dev.error().residualResources);
        failure.report.result = resultKindFor(failure.error.category);
        return std::unexpected(std::move(failure));
    }
    impl->device = std::move(*dev);
    impl->report = buildCapabilityReport(impl->device->caps(), query);

    const auto failAfterDevice = [&](core::Error err) -> rhi::QueryFailure {
        impl->renderer.reset();
        impl->destroyOwnedGpuResources();
        if (impl->swapchain) {
            impl->swapchain->close();
            impl->swapchain.reset();
        }
        const rhi::CloseResult closed = impl->device->close();
        impl->device.reset();
        rhi::QueryFailure failure{};
        failure.error = std::move(err);
        failure.cleanupErrors = closed.errors;
        failure.residualResources = closed.residualResources;
        failure.report = impl->report;
        failure.report.result = resultKindFor(failure.error.category);
        return failure;
    };

    if (query.presentation) {
        rhi::SwapchainDesc scDesc{};
        scDesc.window = rhi::NativeWindowHandle{query.presentation->windowHandle};
        scDesc.extent = {query.presentation->width, query.presentation->height};
        scDesc.preferredPresentMode = query.presentation->presentMode;
        scDesc.preferredFormat = rhi::Format::Bgra8Srgb;
        if (query.enableScreenshot) {
            scDesc.extraUsage = rhi::ImageUsage::TransferSrc;
        }
        auto sc = impl->device->createSwapchain(scDesc);
        if (!sc) {
            return std::unexpected(failAfterDevice(std::move(sc.error())));
        }
        impl->swapchain = std::move(*sc);
    }

    const std::filesystem::path shaderDir = query.enableGBuffer
                                                ? resolveShaderDirectory(config.shaderDirectory)
                                                : std::filesystem::path{};
    auto renderer = render::Renderer::create(*impl->device, shaderDir);
    if (!renderer) {
        return std::unexpected(failAfterDevice(std::move(renderer.error())));
    }
    impl->renderer = std::move(*renderer);

    if (impl->swapchain && query.enableGBuffer) {
        if (auto prepared = impl->renderer->prepareOutput(impl->swapchain->format()); !prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
    }
    if (query.enableGBuffer) {
        if (auto prepared = impl->renderer->prepareOutput(rhi::Format::Rgba8Srgb); !prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
    }

    const std::uint32_t slotCount = impl->device->frameClock().maxFramesInFlight();
    impl->overlayResources.init(slotCount);
    if (auto ok = impl->frameTelemetry.init(*impl->device, slotCount, impl->readIndirectCounts);
        !ok) {
        return std::unexpected(failAfterDevice(std::move(ok.error())));
    }
    auto world = render::RenderWorld::create(*impl->device);
    if (!world) {
        return std::unexpected(failAfterDevice(std::move(world.error())));
    }
    impl->world = std::move(*world);

    if (!query.enableGBuffer && impl->swapchain) {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.presentation.ready",
             "Vulkan swapchain ready for RenderGraph clear",
             std::nullopt}));
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "runtime",
             "runtime.renderer.graph-clear",
             "clear-only presentation uses RenderGraph",
             std::nullopt}));
    }
    return std::unique_ptr<RuntimeRenderer>(new RuntimeRenderer(std::move(impl)));
}

const rhi::CapabilityReport& RuntimeRenderer::report() const noexcept {
    return m_impl->report;
}

std::expected<render::PresentStatus, core::Error>
RuntimeRenderer::presentFrame(const FrameParams& params, bool* sceneSubmitted) {
    if (sceneSubmitted) {
        *sceneSubmitted = false;
    }
    AR_PROFILE_SCOPE_N("RuntimeRenderer.PresentFrame");
    if (m_impl->closed || !m_impl->device || !m_impl->swapchain || !m_impl->renderer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "RuntimeRenderer is closed or has no swapchain"));
    }
    if (m_impl->swapchainUnrecoverable) {
        return std::unexpected(makeError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "RuntimeRenderer swapchain is in an unrecoverable error state"));
    }
    if (params.width == 0u || params.height == 0u) {
        return render::PresentStatus::Retry;
    }

    const auto cpuStart = std::chrono::steady_clock::now();
    Impl::FrameWorkState work{};

    // Stage 1: Validate overlay/surface, negotiate swapchain resize, and build initial camera.
    auto surfaceStatus = [&]() {
        AR_PROFILE_SCOPE_N("RuntimeRenderer.ValidateSurface");
        return m_impl->validateSurface(params, work);
    }();
    if (!surfaceStatus) {
        return std::unexpected(surfaceStatus.error());
    }
    if (surfaceStatus->has_value()) {
        return *(*surfaceStatus);
    }

    // Stage 2: Prepare frame slot, keep outer RAII cleanup guards visible, prepare world/viewport.
    auto frame = render::RenderFrame::begin(*m_impl->renderer);
    if (!frame) {
        return std::unexpected(std::move(frame.error()));
    }
    const auto slotInfo = frame->slot();
    SwapchainFrameRecoveryGuard frameGuard{
        *m_impl->device,
        *m_impl->swapchain,
        *frame,
        m_impl->frameCapture,
        work.captureTicket,
        m_impl->swapchainUnrecoverable};

    {
        AR_PROFILE_SCOPE_N("RuntimeRenderer.PrepareViewAndWorld");
        if (auto prepared = m_impl->prepareViewAndWorld(*frame, work); !prepared) {
            return std::unexpected(prepared.error());
        }
    }

    // Stage 3: Acquire swapchain output image.
    auto acquired = [&]() {
        AR_PROFILE_SCOPE_N("RuntimeRenderer.AcquireNextImage");
        return m_impl->swapchain->acquireNextImage();
    }();
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (acquired->status == rhi::SwapchainStatus::OutOfDate) {
        frameGuard.cancelBeforeResize();
        if (auto rebuilt = m_impl->swapchain->resize({params.width, params.height}); !rebuilt) {
            m_impl->swapchainUnrecoverable = true;
            return std::unexpected(rebuilt.error());
        }
        return render::PresentStatus::Retry;
    }
    if (!acquired->usable()) {
        return render::PresentStatus::Retry;
    }

    // Stage 4: Post-acquire composition & submission.
    // Guard now aborts unsubmitted capture, cancels the active frame, and rebuilds the swapchain
    // if any error occurs before endFrame() submits.
    frameGuard.transitionToPostAcquire(acquired->extent);

    const auto failWithRecovery = [&](core::Error primary) {
        if (auto recoveryError = frameGuard.abortAndRecover(); recoveryError) {
            primary.message += " (swapchain recovery failed: " + recoveryError->message + ")";
        }
        return std::unexpected(std::move(primary));
    };

#ifdef AR_ENABLE_TEST_HOOKS
    if (gFailNextPresentAfterAcquire.exchange(false, std::memory_order_relaxed)) {
        return failWithRecovery(makeError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Validation,
            "injected post-acquire failure to verify swapchain recovery"));
    }
#endif

    if (auto composed = m_impl->composeSwapchainGraph(params, *acquired, *frame, work); !composed) {
        return failWithRecovery(composed.error());
    }

    const auto recordSubmitStart = std::chrono::steady_clock::now();
    auto submitted = frame->submit(m_impl->swapchain.get());
    if (!submitted) {
        return failWithRecovery(submitted.error());
    }

    if (sceneSubmitted) {
        *sceneSubmitted = work.renderScene;
    }

    // Submission succeeded: RenderFrame::submit() already notified RenderWorld::onSubmitted() once.
    // Bind capture ownership to the completion point and disarm pre-submit recovery in one handoff
    // so post-submit present failures never invoke pre-submit rollback or drop in-flight GPU use.
    auto handoff = m_impl->handoffSubmittedFrame(
        *submitted, slotInfo, cpuStart, recordSubmitStart, work, frameGuard);

    // Stage 5: Present to swapchain & collect frame telemetry / capture output.
    auto presented = [&]() {
        AR_PROFILE_SCOPE_N("RuntimeRenderer.Present");
        return m_impl->swapchain->present(acquired->imageIndex);
    }();
#ifdef AR_ENABLE_TEST_HOOKS
    switch (gNextPresentFault.exchange(PresentFaultInjection::None, std::memory_order_relaxed)) {
    case PresentFaultInjection::None:
        break;
    case PresentFaultInjection::PostSubmitOutOfDate:
        presented = rhi::SwapchainStatus::OutOfDate;
        break;
    case PresentFaultInjection::PostSubmitFatalError:
        presented = std::unexpected(makeError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "injected post-submit present fatal failure to verify retirement"));
        break;
    }
#endif
    const auto cpuEnd = std::chrono::steady_clock::now();
    if (!presented) {
        m_impl->frameCapture.discardSubmitted(*m_impl->device, handoff.captureTicket);
        m_impl->swapchainUnrecoverable = true;
        return std::unexpected(presented.error());
    }

    return m_impl->collectPresentedFrame(params, handoff, *presented, cpuEnd, work);
}

std::expected<void, core::Error>
RuntimeRenderer::replaceStaticScene(const render::StaticRenderInput& input, bool verifyRollback) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (verifyRollback) {
#ifdef AR_ENABLE_TEST_HOOKS
        render::detail::failNextSceneUploadForTesting();
#else
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "verifyRollback requires AR_ENABLE_TEST_HOOKS"));
#endif
    }
    auto candidate = render::RenderWorld::create(*m_impl->device, input, m_impl->world);
    if (!candidate) {
        core::Error err = candidate.error();
        if (verifyRollback && err.message == "Injected candidate scene upload failure") {
            err.category = core::ErrorCategory::OutputFailed;
            err.stage = core::ErrorStage::Output;
            err.message = "injected failure after world candidate resources were prepared";
        }
        if (m_impl->diagnostics) {
            static_cast<void>(m_impl->diagnostics->emit(
                {verifyRollback ? core::LogLevel::Info : core::LogLevel::Warning,
                 "rhi",
                 "rhi.static-scene.rollback",
                 err.message,
                 std::nullopt}));
        }
        return std::unexpected(std::move(err));
    }
    m_impl->world = std::move(*candidate);
    m_impl->lastWorldUpdate = m_impl->world->candidateUploads();
    ++m_impl->staticSceneUploads;
    if (!m_impl->query.enableGBuffer && m_impl->query.enableStaticScene) {
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.static-scene.ready",
             "draws=" + std::to_string(input.draws.size()),
             std::nullopt}));
    }
    return {};
}

std::expected<void, core::Error> RuntimeRenderer::applyStaticSceneDelta(
    const render::StaticRenderInput& fallback, const render::StaticSceneDelta& delta) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (!m_impl->world->supportsDelta(delta)) {
        return replaceStaticScene(fallback);
    }
    if (auto applied = m_impl->world->applyDelta(delta); !applied) {
        return applied;
    }
    m_impl->lastWorldUpdate = m_impl->world->candidateUploads();
    ++m_impl->staticSceneUploads;
    return {};
}

std::expected<render::ViewportSnapshot, core::Error>
RuntimeRenderer::configureViewport(render::ViewportRequest request) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "offscreen viewport requires deferred lighting, GBuffer, static scene, and overlay "
            "rendering"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    return m_impl->viewportTargets.configure(*m_impl->device, request);
}

render::ViewportSnapshot RuntimeRenderer::viewportSnapshot() const noexcept {
    return m_impl->viewportTargets.snapshot();
}

std::expected<void, core::Error>
RuntimeRenderer::uploadOverlayFont(const render::OverlayFontAtlas& atlas) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    return m_impl->overlayResources.uploadFont(*m_impl->device, atlas);
}

std::expected<render::OverlayTextureId, core::Error>
RuntimeRenderer::registerOverlayTexture(const render::OverlayTextureDesc& desc) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    return m_impl->overlayResources.registerTexture(*m_impl->device, desc);
}

std::expected<void, core::Error>
RuntimeRenderer::unregisterOverlayTexture(render::OverlayTextureId id) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    return m_impl->overlayResources.unregisterTexture(*m_impl->device, id);
}

std::expected<void, core::Error>
RuntimeRenderer::replaceEnvironment(const render::EnvironmentUpload& upload, bool verifyRollback) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "environment lighting is not enabled"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }

    if (verifyRollback) {
#ifdef AR_ENABLE_TEST_HOOKS
        render::detail::failNextEnvironmentUploadForTesting();
#else
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "verifyRollback requires AR_ENABLE_TEST_HOOKS"));
#endif
    }

    auto candidate = m_impl->world->replaceEnvironment(upload);
    if (!candidate) {
        if (m_impl->diagnostics) {
            static_cast<void>(m_impl->diagnostics->emit(
                {verifyRollback ? core::LogLevel::Info : core::LogLevel::Warning,
                 "rhi",
                 "rhi.environment.rollback",
                 candidate.error().message,
                 std::nullopt}));
        }
        return std::unexpected(candidate.error());
    }

    if (m_impl->diagnostics) {
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.environment.ready",
             "published environment IBL resources",
             std::nullopt}));
    }
    return {};
}

rhi::PresentMode RuntimeRenderer::activePresentMode() const noexcept {
    return m_impl->swapchain ? m_impl->swapchain->presentMode() : rhi::PresentMode::Fifo;
}

render::CpuFrameTimings RuntimeRenderer::lastCpuTimings() const noexcept {
    return m_impl->frameTelemetry.lastCpuTimings();
}

render::GpuFrameTimings RuntimeRenderer::latestGpuTimings() const noexcept {
    return m_impl->frameTelemetry.latestGpuTimings();
}

render::FrameProfile RuntimeRenderer::latestFrameProfile() const {
    return m_impl->frameTelemetry.latestFrameProfile();
}

std::vector<render::GpuFrameTimings> RuntimeRenderer::takeCompletedGpuTimings() {
    if (!m_impl->closed && m_impl->renderer) {
        m_impl->frameTelemetry.ingestGpuTiming(
            m_impl->renderer->harvestGpuTimings(), m_impl->device.get());
    }
    return m_impl->frameTelemetry.takeCompletedGpuTimings();
}

std::expected<std::vector<render::GpuFrameTimings>, core::Error>
RuntimeRenderer::drainCompletedGpuTimings() {
    if (m_impl->closed || !m_impl->device || !m_impl->renderer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (auto idle = m_impl->device->waitIdle(); !idle) {
        return std::unexpected(idle.error());
    }
    m_impl->frameTelemetry.harvestAllPendingSlots(*m_impl->device);
    m_impl->frameTelemetry.ingestGpuTiming(
        m_impl->renderer->harvestGpuTimings(), m_impl->device.get());
    return m_impl->frameTelemetry.takeCompletedGpuTimings();
}

bool RuntimeRenderer::shadowMappingEnabled() const noexcept {
    return m_impl->shadowsEnabled;
}

render::OitSupport RuntimeRenderer::oitSupport() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return render::OitSupport{false, "no active render session"};
    }
    if (!m_impl->query.enableGBuffer) {
        return render::OitSupport{false, "Weighted Blended OIT requires deferred lighting"};
    }
    return m_impl->renderer->oitSupport();
}

render::GtaoDepthComputeSupport RuntimeRenderer::gtaoDepthComputeSupport() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return render::GtaoDepthComputeSupport{false, "no active render session"};
    }
    if (!m_impl->query.enableGBuffer) {
        return render::GtaoDepthComputeSupport{
            false, "GTAO Compute depth prefilter requires deferred lighting"};
    }
    return m_impl->renderer->gtaoDepthComputeSupport();
}

render::GtaoComputeSupport RuntimeRenderer::gtaoComputeSupport() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return render::GtaoComputeSupport{false, "no active render session"};
    }
    if (!m_impl->query.enableGBuffer) {
        return render::GtaoComputeSupport{false, "GTAO Compute passes require deferred lighting"};
    }
    return m_impl->renderer->gtaoComputeSupport();
}

render::GtaoComputeSupport RuntimeRenderer::gtaoTemporalSupport() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return render::GtaoComputeSupport{false, "no active render session"};
    }
    if (!m_impl->query.enableGBuffer) {
        return render::GtaoComputeSupport{false, "Temporal GTAO requires deferred lighting"};
    }
    return m_impl->renderer->gtaoTemporalSupport();
}

render::MotionVectorSupport RuntimeRenderer::motionVectorSupport() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return render::MotionVectorSupport{false, 0u, "no active render session"};
    }
    if (!m_impl->query.enableGBuffer) {
        return render::MotionVectorSupport{
            false, 0u, "GBuffer motion vectors require deferred lighting"};
    }
    return m_impl->renderer->motionVectorSupport();
}

render::TaaSupport RuntimeRenderer::taaSupport() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return render::TaaSupport{false, "no active render session"};
    }
    if (!m_impl->query.enableGBuffer) {
        return render::TaaSupport{false, "Native TAA requires deferred lighting"};
    }
    return m_impl->renderer->taaSupport();
}

render::SharpenSupport RuntimeRenderer::sharpenSupport() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return render::SharpenSupport{false, "no active render session"};
    }
    if (!m_impl->query.enableGBuffer) {
        return render::SharpenSupport{false, "Adaptive Sharpen requires deferred lighting"};
    }
    return m_impl->renderer->sharpenSupport();
}

render::HzbSupport RuntimeRenderer::hzbSupport() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return render::HzbSupport{false, "no active render session"};
    }
    if (!m_impl->query.enableGBuffer) {
        return render::HzbSupport{false, "HZB occlusion culling requires deferred lighting"};
    }
    return m_impl->renderer->hzbSupport();
}

std::uint64_t RuntimeRenderer::staticSceneUploadCount() const noexcept {
    return m_impl->staticSceneUploads;
}

render::WorldUploadStats RuntimeRenderer::lastWorldUpdateStats() const noexcept {
    return m_impl->lastWorldUpdate;
}

render::ViewHistoryStats RuntimeRenderer::mainViewHistoryStats() const noexcept {
    if (m_impl->closed || !m_impl->renderer) {
        return {};
    }
    return m_impl->renderer->viewHistoryStats(m_impl->mainViewHistoryKey);
}

std::expected<ShaderReloadSummary, core::Error> RuntimeRenderer::reloadChangedShaders() {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    ShaderReloadSummary summary{};
    const auto sources = m_impl->device->shaders().loadedSources();
    summary.checkedCount = sources.size();

    // Stage 1: pre-validate every changed variant on disk before mutating any live pipeline, so
    // a broken sibling variant in a multi-variant batch keeps the entire active set intact.
    struct PendingReload {
        rhi::LoadedShaderSource source{};
        std::vector<std::uint32_t> spirvWords{};
        rhi::ShaderMeta meta{};
    };
    std::vector<PendingReload> pending{};
    pending.reserve(sources.size());

    for (const auto& src : sources) {
        const rhi::ShaderMeta* activeMeta = m_impl->device->shaders().findMeta(src.handle);
        rhi::ShaderMeta candidateMeta{};
        if (!src.metaPath.empty()) {
            auto diskMeta = rhi::ShaderLibrary::parseMetaFile(src.metaPath);
            if (!diskMeta) {
                const std::string errText = src.debugId + ": " + diskMeta.error().message;
                summary.errors.push_back(errText);
                continue;
            }
            if (activeMeta != nullptr && activeMeta->contentHash64 != 0u &&
                diskMeta->contentHash64 == activeMeta->contentHash64) {
                continue;
            }
            if (activeMeta != nullptr && diskMeta->stage != activeMeta->stage) {
                summary.errors.push_back(src.debugId + ": shader stage changed across hot reload");
                continue;
            }
            candidateMeta = std::move(*diskMeta);
        } else if (activeMeta != nullptr) {
            candidateMeta = *activeMeta;
            candidateMeta.contentHash64 = 0u;
        }

        std::ifstream file(src.spvPath, std::ios::binary | std::ios::ate);
        if (!file) {
            summary.errors.push_back(
                src.debugId + ": unable to open reload SPIR-V file: " + src.spvPath.string());
            continue;
        }
        const std::streamsize byteSize = file.tellg();
        if (byteSize <= 0 || (byteSize % 4) != 0) {
            summary.errors.push_back(
                src.debugId +
                ": reload SPIR-V file size is zero or not 4-byte aligned: " + src.spvPath.string());
            continue;
        }
        file.seekg(0, std::ios::beg);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(byteSize) / 4u);
        if (!file.read(reinterpret_cast<char*>(words.data()), byteSize)) {
            summary.errors.push_back(
                src.debugId + ": failed reading reload SPIR-V file: " + src.spvPath.string());
            continue;
        }
        pending.push_back(PendingReload{src, std::move(words), std::move(candidateMeta)});
    }

    if (!summary.errors.empty()) {
        if (m_impl->diagnostics) {
            for (const auto& errText : summary.errors) {
                core::Event evt{};
                evt.level = core::LogLevel::Error;
                evt.module = "runtime";
                evt.eventId = "runtime.shader.reload.failed";
                evt.message = errText;
                static_cast<void>(m_impl->diagnostics->emit(evt));
            }
        }
        return summary;
    }

    // Stage 2: commit validated variants.
    for (const auto& item : pending) {
        auto reloaded =
            m_impl->device->reloadShader(item.source.handle, item.spirvWords, item.meta);
        if (!reloaded) {
            const std::string errText = item.source.debugId + ": " + reloaded.error().message;
            summary.errors.push_back(errText);
            if (m_impl->diagnostics) {
                core::Event evt{};
                evt.level = core::LogLevel::Error;
                evt.module = "runtime";
                evt.eventId = "runtime.shader.reload.failed";
                evt.message = errText;
                static_cast<void>(m_impl->diagnostics->emit(evt));
            }
            continue;
        }
        ++summary.reloadedCount;
        summary.rebuiltPipelines += reloaded->rebuiltPipelineCount;
        summary.reloadedIds.push_back(item.source.debugId);
        if (m_impl->diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Info;
            evt.module = "runtime";
            evt.eventId = "runtime.shader.reloaded";
            evt.message = item.source.debugId + " (rebuilt " +
                          std::to_string(reloaded->rebuiltPipelineCount) + " PSOs)";
            static_cast<void>(m_impl->diagnostics->emit(evt));
        }
    }
    return summary;
}

rhi::CloseResult RuntimeRenderer::close() {
    if (m_impl->closed) {
        return m_impl->cachedClose;
    }
    rhi::CloseResult result{};
    if (m_impl->renderer) {
        if (auto closed = m_impl->renderer->close(); !closed) {
            result.errors.push_back(closed.error());
        }
        m_impl->renderer.reset();
    }
    m_impl->destroyOwnedGpuResources();
    if (m_impl->swapchain) {
        m_impl->swapchain->close();
        m_impl->swapchain.reset();
    }
    if (m_impl->device) {
        const rhi::CloseResult devClose = m_impl->device->close();
        result.errors.insert(result.errors.end(), devClose.errors.begin(), devClose.errors.end());
        result.residualResources = devClose.residualResources;
        result.resourcesReleased = result.errors.empty() && devClose.resourcesReleased;
        m_impl->device.reset();
    } else {
        result.resourcesReleased = result.errors.empty();
    }
    if (!m_impl->query.enableGBuffer && m_impl->query.presentation) {
        static_cast<void>(m_impl->diagnostics->emit(
            {result.resourcesReleased ? core::LogLevel::Info : core::LogLevel::Error,
             "rhi",
             "rhi.close.complete",
             result.resourcesReleased ? "all Vulkan resources were released"
                                      : "some Vulkan resources were retained",
             core::ErrorStage::Cleanup}));
    }
    m_impl->cachedClose = result;
    m_impl->closed = true;
    return m_impl->cachedClose;
}

#ifdef AR_ENABLE_TEST_HOOKS
void failNextPresentAfterAcquireForTesting() noexcept {
    gFailNextPresentAfterAcquire.store(true, std::memory_order_relaxed);
}

void injectNextPresentFaultForTesting(PresentFaultInjection fault) noexcept {
    gNextPresentFault.store(fault, std::memory_order_relaxed);
}
#endif

} // namespace ar::runtime::detail
