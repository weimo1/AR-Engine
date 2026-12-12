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
#include "render/EnvironmentResources.h"
#include "render/FrameCapture.h"
#include "render/FrameTelemetry.h"
#include "render/OverlayResources.h"
#include "render/PresentationSpec.h"
#include "render/Renderer.h"
#include "render/RenderWorld.h"
#include "render/ViewPreparation.h"
#include "render/ViewportTargets.h"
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

render::DebugViewMode toRenderDebugView(rhi::DebugViewMode mode) noexcept {
    return static_cast<render::DebugViewMode>(static_cast<std::uint32_t>(mode));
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

rhi::CapabilityReport
buildCapabilityReport(const rhi::DeviceCaps& caps, const rhi::QueryConfig& query) {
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
    rhi::QueryConfig query{};
    rhi::CapabilityReport report{};
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<rhi::Swapchain> swapchain;
    std::unique_ptr<render::Renderer> renderer;
    render::ViewportTargets viewportTargets;
    render::OverlayResources overlayResources;
    render::FrameCapture frameCapture;
    render::FrameTelemetry frameTelemetry;

    std::shared_ptr<render::RenderWorld> world;

    rhi::AttachmentProbeLayout probeLayout = render::defaultGBufferProbeLayout();
    std::uint64_t staticSceneUploads = 0u;
    render::WorldUploadStats lastWorldUpdate{};

    bool shadowsEnabled = false;
    std::uint32_t shadowResolution = 2048u;
    rhi::StaticCullMode cullMode = rhi::StaticCullMode::GpuCompute;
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
        bool useGpuCull = false;
        bool enableShadows = false;
        bool enableIbl = false;
        bool enableSkybox = false;
        rhi::Extent2D preSceneExtent{};
        render::CameraData cameraData{};
        std::shared_ptr<const render::EnvironmentResources> environment;
        std::optional<double> cpuCullMs;
        std::optional<std::uint32_t> cpuVisibleCount;
        std::optional<std::uint32_t> cpuDrawCount;
        bool cpuOverflowed = false;
        std::vector<render::SceneDrawCommand> mainCpuDraws;
        std::vector<render::SceneDrawCommand> shadowCpuDraws;
        std::vector<render::SceneDrawCommand> shadowMaskCpuDraws;
        std::vector<render::TransparentDraw> transparentDraws;
        std::optional<double> transparentSortMs;
        std::uint32_t transparentTotalCount = 0u;
        std::uint32_t transparentVisibleCount = 0u;
        std::optional<render::WorldFrame> worldFrame;
        std::optional<render::RenderPipelineOutputs> sceneOut;
        render::CaptureTicket captureTicket{};
        bool scheduledGpuCounts = false;
    };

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
    [[nodiscard]] std::expected<std::optional<rhi::PresentStatus>, core::Error>
    validateSurface(const FrameParams& params, FrameWorkState& work) {
        work.editorMode = (params.outputMode == rhi::SceneOutputMode::EditorViewport);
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
                return std::optional<rhi::PresentStatus>{rhi::PresentStatus::Retry};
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
            work.cameraData = *cam;
        }
        return std::optional<rhi::PresentStatus>{std::nullopt};
    }

    void prepareCpuCull(
        const FrameParams& params, const render::CameraData& camData, FrameWorkState& work) {
        if (!work.useGpuCull) {
            const auto cullStart = std::chrono::steady_clock::now();
            const auto instances = world->instances(false);
            const std::uint32_t cap =
                (std::min)(indirectCapacity, static_cast<std::uint32_t>(instances.size()));
            auto mainResult = render::cpuCullReference(instances, camData.viewProj, cap);
            work.cpuVisibleCount = mainResult.visibleCount;
            work.cpuDrawCount = static_cast<std::uint32_t>(mainResult.commands.size());
            work.cpuOverflowed = (mainResult.visibleCount > cap);
            work.mainCpuDraws = std::move(mainResult.commands);
            if (!query.enableGBuffer && query.enableStaticScene) {
                const auto ids = world->objectIds();
                std::ranges::sort(
                    work.mainCpuDraws, {}, [ids](const render::SceneDrawCommand& draw) {
                        return ids[draw.firstInstance];
                    });
            }

            if (work.enableShadows) {
                glm::mat4 lightVp{1.F};
                std::memcpy(&lightVp, params.lighting.lightViewProj.data(), sizeof(lightVp));
                const auto casters = world->instances(true);
                const std::uint32_t casterCap =
                    (std::min)(indirectCapacity, static_cast<std::uint32_t>(casters.size()));
                auto shadowResult = render::cpuCullReference(casters, lightVp, casterCap);
                work.shadowCpuDraws = std::move(shadowResult.commands);
                const auto maskCasters = world->maskShadowInstances();
                if (!maskCasters.empty()) {
                    const std::uint32_t maskCap =
                        (std::min)(indirectCapacity,
                                   static_cast<std::uint32_t>(maskCasters.size()));
                    auto maskShadowResult = render::cpuCullReference(maskCasters, lightVp, maskCap);
                    work.shadowMaskCpuDraws = std::move(maskShadowResult.commands);
                } else {
                    work.shadowMaskCpuDraws.clear();
                }
            }
            const auto cullEnd = std::chrono::steady_clock::now();
            work.cpuCullMs = std::chrono::duration<double, std::milli>(cullEnd - cullStart).count();
        }
        const auto transparentInstances = world->transparentInstances();
        if (!transparentInstances.empty()) {
            const bool sortFarToNear =
                (params.transparencyMode == render::TransparencyMode::SortedAlpha);
            const auto sortStart = std::chrono::steady_clock::now();
            AR_PROFILE_SCOPE_N("Transparent.Sort");
            auto sorted = render::cullAndSortTransparentDraws(
                transparentInstances,
                world->transparentObjectIds(),
                world->materials(),
                camData.view,
                camData.viewProj,
                sortFarToNear);
            const auto sortEnd = std::chrono::steady_clock::now();
            work.transparentSortMs =
                std::chrono::duration<double, std::milli>(sortEnd - sortStart).count();
            work.transparentTotalCount = sorted.totalCount;
            work.transparentVisibleCount = sorted.visibleCount;
            work.transparentDraws = std::move(sorted.draws);
        } else {
            work.transparentSortMs.reset();
            work.transparentTotalCount = 0u;
            work.transparentVisibleCount = 0u;
            work.transparentDraws.clear();
        }
    }

    [[nodiscard]] render::RenderPipelineInputs
    makeScenePipelineInputs(const FrameParams& params, const FrameWorkState& work) {
        auto& graph = renderer->graph();
        const render::RgBufferSyncState ready{
            rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
        const auto importedGeom = work.worldFrame->import(
            graph,
            *device,
            work.mainCpuDraws,
            work.shadowCpuDraws,
            indirectCapacity,
            work.shadowMaskCpuDraws);

        render::RenderPipelineInputs pipeInputs{};
        pipeInputs.geometry = importedGeom.main;
        pipeInputs.light =
            graph.importBuffer("LightGpu", device->buffers(), work.worldFrame->light, ready);
        if (work.worldFrame->localLightCount > 0u) {
            pipeInputs.localLights = graph.importBuffer(
                "LocalLightsGpu", device->buffers(), work.worldFrame->localLights, ready);
            pipeInputs.localLightCount = work.worldFrame->localLightCount;
        }
        if (work.worldFrame->transparentCount > 0u) {
            pipeInputs.transparentGeometry = importedGeom.transparent;
            pipeInputs.transparentDraws = work.transparentDraws;
        }
        if (work.enableShadows) {
            pipeInputs.shadowCasters = importedGeom.casters;
            if (importedGeom.maskCasters.instanceCount != 0u) {
                pipeInputs.shadowMaskCasters = importedGeom.maskCasters;
            }
            pipeInputs.shadowView.lightViewProj = params.lighting.lightViewProj;
            pipeInputs.shadowView.resolution = shadowResolution;
            pipeInputs.shadowView.normalBias = params.lighting.normalBias;
            pipeInputs.shadowView.depthBias = params.lighting.depthBias;
            pipeInputs.shadowView.pcfRadiusTexels = params.lighting.pcfRadiusTexels;
        }
        if (work.enableIbl) {
            pipeInputs.environment =
                work.worldFrame->environment->importLighting(graph, params.sky.rotationRadians);
            pipeInputs.environmentIntensity = params.sky.intensity;
            pipeInputs.environmentRotation = params.sky.rotationRadians;
        }
        if (work.enableSkybox) {
            pipeInputs.skybox = work.worldFrame->environment->importSkybox(graph);
        }
        return pipeInputs;
    }

    // Stage 2 helper: harvest slot telemetry, prepare RenderWorld frame data, and (in
    // EditorViewport mode) record the swapchain-independent 3D viewport prior to acquire.
    [[nodiscard]] std::expected<void, core::Error>
    prepareViewAndWorld(const FrameParams& params, std::uint32_t slotIdx, FrameWorkState& work) {
        frameTelemetry.onSlotReady(*device, slotIdx);
        frameTelemetry.ingestGpuTiming(renderer->lastGpuTimings(), device.get());

        work.environment = world->environment();
        work.useGpuCull = (cullMode == rhi::StaticCullMode::GpuCompute);
        work.enableShadows =
            shadowsEnabled && params.lighting.shadowEnabled && !params.lighting.legacyViewSpace;
        work.enableIbl = (work.environment != nullptr);
        work.enableSkybox = (work.environment != nullptr && params.sky.renderSkybox);

        if (!work.renderScene) {
            return {};
        }

        prepareCpuCull(params, work.cameraData, work);
        const std::uint32_t specMips = work.environment ? work.environment->specularMipCount() : 0u;
        const render::PackedLightGpu packedLight =
            render::packLightGpu(params.lighting, work.cameraData, params.sky.intensity, specMips);
        if (auto waited = world->waitForSlot(slotIdx); !waited) {
            return std::unexpected(waited.error());
        }
        auto completed = device->queues().refreshCompletedValues();
        if (!completed) {
            return std::unexpected(completed.error());
        }
        auto preparedWorld = world->prepareFrame(slotIdx, packedLight, *completed);
        if (!preparedWorld) {
            return std::unexpected(preparedWorld.error());
        }
        work.worldFrame.emplace(std::move(*preparedWorld));
        lastWorldUpdate.mainInstanceBytes = work.worldFrame->uploaded.mainInstanceBytes;
        lastWorldUpdate.shadowInstanceBytes = work.worldFrame->uploaded.shadowInstanceBytes;
        lastWorldUpdate.materialBytes = work.worldFrame->uploaded.materialBytes;
        lastWorldUpdate.lightBytes = work.worldFrame->uploaded.lightBytes;

        if (work.editorMode) {
            render::ViewDesc view{};
            view.viewId = 0u;
            view.camera = work.cameraData;
            view.renderExtent = work.preSceneExtent;
            view.output = viewportTargets.makeOutputTarget();
            view.config.enableShadows = work.enableShadows;
            view.config.enableIbl = work.enableIbl;
            view.config.enableSkybox = work.enableSkybox;
            view.config.enableGpuCull = work.useGpuCull;
            view.config.exposureEV = params.exposureEV;
            view.config.postProcess = params.postProcess;
            view.config.transparencyMode = params.transparencyMode;
            view.config.debugView = toRenderDebugView(params.debugView);
            view.config.enableOverlay = false;

            auto out = renderer->renderView(view, makeScenePipelineInputs(params, work));
            if (!out) {
                return std::unexpected(out.error());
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
        std::uint32_t slotIdx,
        std::uint64_t frameIndex,
        FrameWorkState& work) {
        auto& graph = renderer->graph();
        const rhi::Extent2D sceneExtent = work.editorMode ? work.preSceneExtent : acquired.extent;
        if (work.renderScene && !work.editorMode &&
            (sceneExtent.width != work.preSceneExtent.width ||
             sceneExtent.height != work.preSceneExtent.height)) {
            auto cam = render::buildCameraData(*params.camera, sceneExtent);
            if (!cam) {
                return std::unexpected(cam.error());
            }
            work.cameraData = *cam;
            // Extent changes projection, not view; packLightGpu therefore remains byte-identical.
            prepareCpuCull(params, work.cameraData, work);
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
            const auto clear = rhi::ClearColorValue{rhi::PresentationSpec{}.clearColor};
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

            render::RenderPipelineInputs pipeInputs = makeScenePipelineInputs(params, work);
            render::ViewDesc view{};
            view.viewId = 0u;
            view.camera = work.cameraData;
            view.renderExtent = sceneExtent;
            view.output = swapchainTarget;
            view.output.clearBeforeOverlay = false;
            view.config.enableShadows = work.enableShadows;
            view.config.enableIbl = work.enableIbl;
            view.config.enableSkybox = work.enableSkybox;
            view.config.enableGpuCull = work.useGpuCull;
            view.config.exposureEV = params.exposureEV;
            view.config.postProcess = params.postProcess;
            view.config.transparencyMode = params.transparencyMode;
            view.config.debugView = toRenderDebugView(params.debugView);
            view.config.enableOverlay = overlayInputs->has_value();
            if (overlayInputs->has_value()) {
                pipeInputs.overlay = *(*overlayInputs);
            }

            auto out = renderer->renderView(view, std::move(pipeInputs));
            if (!out) {
                return std::unexpected(out.error());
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

        if (params.screenshot != nullptr && screenshotEnabled) {
            render::CaptureRequest captureReq{};
            captureReq.viewId = 0u;
            captureReq.submittedFrame = frameIndex;
            captureReq.colorTarget = finalSwapchainTex;
            captureReq.outputExtent = acquired.extent;
            captureReq.outputFormat = acquired.format;
            captureReq.sceneExtent = sceneExtent;
            captureReq.camera = work.cameraData;
            captureReq.sceneOutputs = work.sceneOut.has_value() ? &(*work.sceneOut) : nullptr;
            captureReq.probeLayout = &probeLayout;
            captureReq.scene = work.worldFrame ? work.worldFrame->scene : nullptr;
            captureReq.indirectCapacity = indirectCapacity;
            if (!work.useGpuCull && work.cpuVisibleCount.has_value()) {
                captureReq.cpuVisibleCountOverride = *work.cpuVisibleCount;
            }

            auto ticket = frameCapture.addToGraph(*device, graph, captureReq);
            if (!ticket) {
                return std::unexpected(ticket.error());
            }
            work.captureTicket = std::move(*ticket);
        }

        if (work.useGpuCull && work.sceneOut && work.sceneOut->visible.has_value()) {
            auto scheduled = frameTelemetry.addIndirectCountsReadback(
                *device, graph, slotIdx, work.sceneOut->visible->counts);
            if (!scheduled) {
                return std::unexpected(scheduled.error());
            }
            work.scheduledGpuCounts = *scheduled;
        }
        return {};
    }

    // Stage 5 helper: classify present status, record frame CPU telemetry, and decode any
    // requested synchronous screenshot readback.
    [[nodiscard]] std::expected<rhi::PresentStatus, core::Error> collectPresentedFrame(
        const FrameParams& params,
        std::uint32_t slotIdx,
        std::uint64_t frameIndex,
        rhi::SwapchainStatus presentStatus,
        std::chrono::steady_clock::time_point cpuStart,
        std::chrono::steady_clock::time_point recordSubmitStart,
        std::chrono::steady_clock::time_point cpuEnd,
        FrameWorkState& work) {
        if (presentStatus == rhi::SwapchainStatus::OutOfDate ||
            presentStatus == rhi::SwapchainStatus::Minimized) {
            frameCapture.discardSubmitted(*device, work.captureTicket);
            return rhi::PresentStatus::Retry;
        }
        if (presentStatus == rhi::SwapchainStatus::Suboptimal) {
            swapchainSuboptimal = true;
        }

        // Note: recordSubmitMs preserves the established benchmark contract measuring both GPU
        // recording/submission and swapchain present wait (recordSubmitStart .. cpuEnd).
        render::CpuFrameTimingInput cpuTiming{};
        cpuTiming.cullMs = work.cpuCullMs;
        cpuTiming.transparentSortMs = work.transparentSortMs;
        cpuTiming.recordSubmitMs =
            std::chrono::duration<double, std::milli>(cpuEnd - recordSubmitStart).count();
        cpuTiming.totalCpuMs = std::chrono::duration<double, std::milli>(cpuEnd - cpuStart).count();
        cpuTiming.visibleCount = work.cpuVisibleCount;
        cpuTiming.drawCount = work.cpuDrawCount;
        cpuTiming.transparentInstanceCount = work.transparentTotalCount;
        cpuTiming.transparentDrawCount = work.transparentVisibleCount;
        cpuTiming.overflowed = work.cpuOverflowed;
        cpuTiming.scheduledGpuCountsReadback = work.scheduledGpuCounts;
        cpuTiming.indirectCapacity = indirectCapacity;
        frameTelemetry.recordPresentedFrame(frameIndex, slotIdx, cpuTiming);

        if (work.captureTicket.valid() && params.screenshot != nullptr) {
            auto decoded = frameCapture.waitAndDecode(*device, work.captureTicket);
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
        return rhi::PresentStatus::Presented;
    }
};

RuntimeRenderer::RuntimeRenderer(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

RuntimeRenderer::~RuntimeRenderer() {
    static_cast<void>(close());
}

std::optional<core::Error> validateQueryConfig(const rhi::QueryConfig& config) {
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
        const auto probe = config.presentationSpec->buildDisplayPush(rhi::DisplayPushParams{});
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
    const RuntimeConfig& config,
    const rhi::QueryConfig& query,
    core::DiagnosticSession& diagnostics) {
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
        impl->cullMode = rhi::StaticCullMode::CpuFrustum;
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

std::expected<rhi::PresentStatus, core::Error>
RuntimeRenderer::presentFrame(const FrameParams& params) {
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
        return rhi::PresentStatus::Retry;
    }

    const auto cpuStart = std::chrono::steady_clock::now();
    Impl::FrameWorkState work{};

    // Stage 1: Validate overlay/surface, negotiate swapchain resize, and build initial camera.
    auto surfaceStatus = m_impl->validateSurface(params, work);
    if (!surfaceStatus) {
        return std::unexpected(surfaceStatus.error());
    }
    if (surfaceStatus->has_value()) {
        return *(*surfaceStatus);
    }

    // Stage 2: Prepare frame slot, keep outer RAII cleanup guards visible, prepare world/viewport.
    auto slotInfo = m_impl->renderer->prepareFrame();
    if (!slotInfo) {
        return std::unexpected(slotInfo.error());
    }
    struct PreAcquireFrameGuard {
        render::Renderer* renderer = nullptr;
        bool armed = true;

        void disarm() noexcept {
            armed = false;
        }
        ~PreAcquireFrameGuard() {
            if (armed && renderer != nullptr) {
                renderer->cancelFrame();
            }
        }
    };
    PreAcquireFrameGuard preAcquireGuard{m_impl->renderer.get()};

    struct WorldFrameGuard {
        render::RenderWorld& world;
        ~WorldFrameGuard() {
            world.cancelFrame();
        }
    } worldGuard{*m_impl->world};

    const std::uint32_t slotIdx = slotInfo->slotIndex;
    if (auto prepared = m_impl->prepareViewAndWorld(params, slotIdx, work); !prepared) {
        return std::unexpected(prepared.error());
    }

    // Stage 3: Acquire swapchain output image.
    auto acquired = m_impl->swapchain->acquireNextImage();
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (acquired->status == rhi::SwapchainStatus::OutOfDate) {
        preAcquireGuard.disarm();
        m_impl->renderer->cancelFrame();
        if (auto rebuilt = m_impl->swapchain->resize({params.width, params.height}); !rebuilt) {
            m_impl->swapchainUnrecoverable = true;
            return std::unexpected(rebuilt.error());
        }
        return rhi::PresentStatus::Retry;
    }
    if (!acquired->usable()) {
        return rhi::PresentStatus::Retry;
    }

    // Stage 4: Post-acquire composition & submission.
    // RAII guard aborts unsubmitted capture, cancels the active frame, and rebuilds the swapchain
    // if any error occurs before endFrame() submits.
    preAcquireGuard.disarm();
    struct PostAcquireRecoveryGuard {
        rhi::Device* device = nullptr;
        rhi::Swapchain* swapchain = nullptr;
        render::Renderer* renderer = nullptr;
        render::FrameCapture* capture = nullptr;
        render::CaptureTicket* ticket = nullptr;
        bool* unrecoverable = nullptr;
        rhi::Extent2D extent{};
        bool armed = true;

        void disarm() noexcept {
            armed = false;
        }
        ~PostAcquireRecoveryGuard() {
            if (!armed) {
                return;
            }
            if (capture != nullptr && device != nullptr && ticket != nullptr && ticket->valid()) {
                capture->onAborted(*device, *ticket);
            }
            if (renderer != nullptr) {
                renderer->cancelFrame();
            }
            if (swapchain != nullptr) {
                if (auto rec = swapchain->resize(extent); !rec && unrecoverable != nullptr) {
                    *unrecoverable = true;
                }
            }
        }
    };
    PostAcquireRecoveryGuard postAcquireGuard{
        m_impl->device.get(),
        m_impl->swapchain.get(),
        m_impl->renderer.get(),
        &m_impl->frameCapture,
        &work.captureTicket,
        &m_impl->swapchainUnrecoverable,
        acquired->extent};

#ifdef AR_ENABLE_TEST_HOOKS
    if (gFailNextPresentAfterAcquire.exchange(false, std::memory_order_relaxed)) {
        return std::unexpected(makeError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Validation,
            "injected post-acquire failure to verify swapchain recovery"));
    }
#endif

    if (auto composed =
            m_impl->composeSwapchainGraph(params, *acquired, slotIdx, slotInfo->frameIndex, work);
        !composed) {
        return std::unexpected(composed.error());
    }

    const auto recordSubmitStart = std::chrono::steady_clock::now();
    auto submitted = m_impl->renderer->endFrame(m_impl->swapchain.get());
    if (!submitted) {
        return std::unexpected(submitted.error());
    }

    // Submission succeeded: publish GPU ownership to RenderWorld and FrameCapture, then disarm the
    // pre-submit recovery guard so post-submit present issues never double-submit or drop GPU use.
    m_impl->world->onSubmitted(*submitted);
    postAcquireGuard.disarm();
    m_impl->frameCapture.onSubmitted(work.captureTicket, *submitted);

    // Stage 5: Present to swapchain & collect frame telemetry / capture output.
    auto presented = m_impl->swapchain->present(acquired->imageIndex);
    const auto cpuEnd = std::chrono::steady_clock::now();
    if (!presented) {
        m_impl->frameCapture.discardSubmitted(*m_impl->device, work.captureTicket);
        m_impl->swapchainUnrecoverable = true;
        return std::unexpected(presented.error());
    }

    return m_impl->collectPresentedFrame(
        params,
        slotIdx,
        slotInfo->frameIndex,
        *presented,
        cpuStart,
        recordSubmitStart,
        cpuEnd,
        work);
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

std::expected<rhi::ViewportSnapshot, core::Error>
RuntimeRenderer::configureViewport(rhi::ViewportRequest request) {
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

rhi::ViewportSnapshot RuntimeRenderer::viewportSnapshot() const noexcept {
    return m_impl->viewportTargets.snapshot();
}

std::expected<void, core::Error>
RuntimeRenderer::uploadOverlayFont(const rhi::OverlayFontAtlas& atlas) {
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

std::expected<rhi::OverlayTextureId, core::Error>
RuntimeRenderer::registerOverlayTexture(const rhi::OverlayTextureDesc& desc) {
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
RuntimeRenderer::unregisterOverlayTexture(rhi::OverlayTextureId id) {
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
RuntimeRenderer::replaceEnvironment(const rhi::EnvironmentUpload& upload, bool verifyRollback) {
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

rhi::CpuFrameTimings RuntimeRenderer::lastCpuTimings() const noexcept {
    return m_impl->frameTelemetry.lastCpuTimings();
}

rhi::GpuFrameTimings RuntimeRenderer::latestGpuTimings() const noexcept {
    return m_impl->frameTelemetry.latestGpuTimings();
}

std::vector<rhi::GpuFrameTimings> RuntimeRenderer::takeCompletedGpuTimings() {
    if (!m_impl->closed && m_impl->renderer) {
        m_impl->frameTelemetry.ingestGpuTiming(
            m_impl->renderer->harvestGpuTimings(), m_impl->device.get());
    }
    return m_impl->frameTelemetry.takeCompletedGpuTimings();
}

std::expected<std::vector<rhi::GpuFrameTimings>, core::Error>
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

std::uint64_t RuntimeRenderer::staticSceneUploadCount() const noexcept {
    return m_impl->staticSceneUploads;
}

render::WorldUploadStats RuntimeRenderer::lastWorldUpdateStats() const noexcept {
    return m_impl->lastWorldUpdate;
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
    for (const auto& src : sources) {
        const rhi::ShaderMeta* activeMeta = m_impl->device->shaders().findMeta(src.handle);
        if (!src.metaPath.empty()) {
            const auto diskMeta = rhi::ShaderLibrary::parseMetaFile(src.metaPath);
            if (diskMeta && activeMeta != nullptr && activeMeta->contentHash64 != 0u &&
                diskMeta->contentHash64 == activeMeta->contentHash64) {
                continue;
            }
        }
        auto reloaded =
            m_impl->device->reloadShaderFromFiles(src.handle, src.spvPath, src.metaPath);
        if (!reloaded) {
            const std::string errText = src.debugId + ": " + reloaded.error().message;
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
        summary.reloadedIds.push_back(src.debugId);
        if (m_impl->diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Info;
            evt.module = "runtime";
            evt.eventId = "runtime.shader.reloaded";
            evt.message = src.debugId + " (rebuilt " +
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
#endif

} // namespace ar::runtime::detail
