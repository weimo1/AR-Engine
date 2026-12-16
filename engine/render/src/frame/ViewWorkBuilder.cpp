#include "render/frame/ViewWork.h"

#include <utility>

#include "render/graph/RenderGraph.h"
#include "render/frame/ViewPreparation.h"
#include "rhi/Device.h"

namespace ar::render {

std::expected<void, core::Error> prepareViewWork(
    RenderWorld& world,
    rhi::Device& device,
    std::uint32_t slotIndex,
    const ViewWorkInput& input,
    ViewWork& out) {
    ViewWork candidate{};
    candidate.slotIndex = slotIndex;
    candidate.frameIndex = input.frameIndex;
    candidate.preparedTransparencyMode = input.transparencyMode;
    candidate.useGpuCull = input.useGpuCull;
    candidate.enableShadows = input.shadowsPipelineEnabled && input.lighting.shadowEnabled &&
                              !input.lighting.legacyViewSpace;
    const auto env = world.environment();
    candidate.enableIbl = (env != nullptr);
    candidate.enableSkybox = (env != nullptr && input.sky.renderSkybox);
    candidate.indirectCapacity = input.indirectCapacity;
    candidate.shadowResolution = input.shadowResolution;
    candidate.lighting = input.lighting;
    candidate.sky = input.sky;

    buildViewDrawLists(world, input, candidate.draws, candidate.cpu);

    const std::uint32_t specMips = env ? env->specularMipCount() : 0u;
    const PackedLightGpu packedLight =
        packLightGpu(input.lighting, input.camera, input.sky.intensity, specMips);

    if (auto waited = world.waitForSlot(slotIndex); !waited) {
        return std::unexpected(std::move(waited.error()));
    }
    auto completed = device.queues().refreshCompletedValues();
    if (!completed) {
        return std::unexpected(std::move(completed.error()));
    }
    auto preparedWorld = world.prepareFrame(slotIndex, packedLight, *completed);
    if (!preparedWorld) {
        return std::unexpected(std::move(preparedWorld.error()));
    }
    candidate.worldFrame.emplace(std::move(*preparedWorld));
    out = std::move(candidate);
    return {};
}

std::expected<RenderPipelineOutputs, core::Error> appendSceneView(
    Renderer& renderer,
    rhi::Device& device,
    ViewDesc view,
    const ViewWork& work,
    std::optional<OverlayPassInputs> overlay) {
    if (!work.worldFrame.has_value()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "appendSceneView requires a prepared WorldFrame in ViewWork"});
    }
    if (work.slotIndex != work.worldFrame->slot) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "appendSceneView ViewWork slotIndex does not match WorldFrame slot"});
    }
    const auto activeSlot = renderer.activeFrameSlot();
    if (!activeSlot.has_value()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "appendSceneView requires an active Renderer frame"});
    }
    if (activeSlot->slotIndex != work.slotIndex) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "appendSceneView ViewWork slotIndex does not match active Renderer frame slot"});
    }
    if (work.frameIndex.has_value() && *work.frameIndex != activeSlot->frameIndex) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "appendSceneView rejected stale ViewWork from a prior frame"});
    }
    if (view.config.transparencyMode != work.preparedTransparencyMode) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "appendSceneView transparencyMode does not match prepared ViewWork"});
    }

    auto& graph = renderer.graph();
    const RgBufferSyncState ready{rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
    const auto importedGeom = work.worldFrame->import(
        graph,
        device,
        work.draws.mainCpuDraws,
        work.draws.shadowCpuDraws,
        work.indirectCapacity,
        work.draws.shadowMaskCpuDraws);

    RenderPipelineInputs pipeInputs{};
    pipeInputs.geometry = importedGeom.main;
    pipeInputs.light =
        graph.importBuffer("LightGpu", device.buffers(), work.worldFrame->light, ready);
    if (work.worldFrame->localLightCount > 0u) {
        pipeInputs.localLights = graph.importBuffer(
            "LocalLightsGpu", device.buffers(), work.worldFrame->localLights, ready);
        pipeInputs.localLightCount = work.worldFrame->localLightCount;
    }
    if (work.worldFrame->transparentCount > 0u) {
        pipeInputs.transparentGeometry = importedGeom.transparent;
        pipeInputs.transparentDraws = work.draws.transparentDraws;
    }
    if (work.enableShadows) {
        pipeInputs.shadowCasters = importedGeom.casters;
        if (importedGeom.maskCasters.instanceCount != 0u) {
            pipeInputs.shadowMaskCasters = importedGeom.maskCasters;
        }
        pipeInputs.shadowView.lightViewProj = work.lighting.lightViewProj;
        pipeInputs.shadowView.resolution = work.shadowResolution;
        pipeInputs.shadowView.normalBias = work.lighting.normalBias;
        pipeInputs.shadowView.depthBias = work.lighting.depthBias;
        pipeInputs.shadowView.pcfRadiusTexels = work.lighting.pcfRadiusTexels;
    }
    if (work.enableIbl && work.worldFrame->environment != nullptr) {
        pipeInputs.environment =
            work.worldFrame->environment->importLighting(graph, work.sky.rotationRadians);
        pipeInputs.environmentIntensity = work.sky.intensity;
        pipeInputs.environmentRotation = work.sky.rotationRadians;
    }
    if (work.enableSkybox && work.worldFrame->environment != nullptr) {
        pipeInputs.skybox = work.worldFrame->environment->importSkybox(graph);
    }

    view.config.enableShadows = work.enableShadows;
    view.config.enableIbl = work.enableIbl && work.worldFrame->environment != nullptr;
    view.config.enableSkybox = work.enableSkybox && work.worldFrame->environment != nullptr;
    view.config.enableGpuCull = work.useGpuCull;
    view.config.enableOverlay = overlay.has_value();
    if (overlay.has_value()) {
        pipeInputs.overlay = std::move(*overlay);
    }

    return renderer.renderView(view, std::move(pipeInputs));
}

} // namespace ar::render
