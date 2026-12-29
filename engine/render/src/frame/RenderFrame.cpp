#include "render/frame/RenderFrame.h"

#include <utility>

#include "render/frame/TemporalCamera.h"
#include "render/frame/ViewPreparation.h"
#include "render/graph/RenderGraph.h"
#include "rhi/Device.h"

namespace ar::render {

namespace {
PreparedView prepareCpuView(const RenderWorld& world, const ViewWorkInput& input) {
    return PreparedView(
        {world.instances(false),
         world.objectIds(),
         world.instances(true),
         world.maskShadowInstances(),
         world.transparentInstances(),
         world.transparentObjectIds(),
         world.materials()},
        input);
}
} // namespace

RenderFrame::RenderFrame(Renderer& renderer, rhi::Device& device, FrameSlotInfo slot) noexcept
    : m_renderer(&renderer), m_device(&device), m_slot(slot),
      m_generation(renderer.graph().generation()) {}

RenderFrame::RenderFrame(RenderFrame&& other) noexcept
    : m_renderer(std::exchange(other.m_renderer, nullptr)), m_device(other.m_device),
      m_slot(other.m_slot), m_generation(other.m_generation),
      m_world(std::exchange(other.m_world, nullptr)), m_worldFrame(std::move(other.m_worldFrame)),
      m_lightBytes(other.m_lightBytes) {}

RenderFrame::~RenderFrame() noexcept {
    cancel();
}

bool RenderFrame::active() const noexcept {
    if (!m_renderer) {
        return false;
    }
    const auto slot = m_renderer->activeFrameSlot();
    return slot && slot->frameIndex == m_slot.frameIndex && slot->slotIndex == m_slot.slotIndex &&
           m_renderer->graph().generation() == m_generation;
}

bool RenderFrame::owns(const PreparedView& view) const noexcept {
    return worldFrame() && m_worldFrame->slot == m_slot.slotIndex &&
           view.m_generation == m_generation && m_worldFrame->scene == m_world->snapshot();
}

void RenderFrame::cancel() noexcept {
    // Graph setup can be cleared independently. Cancel the slot we opened even if its graph
    // generation was invalidated, but never cancel a newer frame on the same ring slot.
    if (m_renderer) {
        const auto slot = m_renderer->activeFrameSlot();
        if (slot && slot->frameIndex == m_slot.frameIndex && slot->slotIndex == m_slot.slotIndex) {
            m_renderer->discardFrame();
        }
    }
    if (m_world) {
        m_world->cancelFrame();
    }
    m_renderer = nullptr;
    m_world = nullptr;
}

std::expected<rhi::SyncPoint, core::Error>
RenderFrame::submit(rhi::Swapchain* swapchain, std::span<const rhi::QueueWait> waits) {
    if (!active()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "Cannot submit an inactive frame"});
    }
    auto submitted = m_renderer->finishFrame(swapchain, waits);
    if (!submitted) {
        cancel();
        return std::unexpected(std::move(submitted.error()));
    }
    // Presentation can still fail. GPU reads belong to this completion point regardless.
    if (m_world) {
        m_world->onSubmitted(*submitted);
    }
    m_world = nullptr;
    m_renderer = nullptr;
    return submitted;
}

std::expected<void, core::Error>
RenderFrame::prepareWorld(RenderWorld& world, const ViewWorkInput& firstView) {
    if (!active() || m_world) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "World preparation requires an active frame without a world"});
    }
    const auto env = world.environment();
    const auto light = packLightGpu(
        firstView.lighting,
        firstView.camera,
        firstView.sky.intensity,
        env ? env->specularMipCount() : 0u);
    if (auto waited = world.waitForSlot(m_slot.slotIndex); !waited) {
        return std::unexpected(std::move(waited.error()));
    }
    auto completed = m_device->queues().refreshCompletedValues();
    if (!completed) {
        return std::unexpected(std::move(completed.error()));
    }
    auto prepared = world.prepareFrame(m_slot.slotIndex, light, *completed);
    if (!prepared) {
        return std::unexpected(std::move(prepared.error()));
    }
    m_lightBytes = light.bytes;
    m_world = &world;
    m_worldFrame.emplace(std::move(*prepared));
    return {};
}

std::expected<PreparedView, core::Error>
RenderFrame::prepareView(const ViewWorkInput& input) const {
    if (!worldFrame() || m_worldFrame->scene != m_world->snapshot()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "View preparation requires this frame's world snapshot"});
    }
    if (!input.renderExtent.width || !input.renderExtent.height) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "View preparation requires a non-empty render extent"});
    }
    const auto& env = m_worldFrame->environment;
    const auto light = packLightGpu(
        input.lighting, input.camera, input.sky.intensity, env ? env->specularMipCount() : 0u);
    if (light.bytes != m_lightBytes) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Views sharing a WorldFrame must use compatible packed lighting"});
    }
    ViewWorkInput effectiveInput = input;
    if (!effectiveInput.shadowSettings.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "View preparation received invalid DirectionalShadowSettings"});
    }
    if ((effectiveInput.postProcess.temporal.jitterEnabled ||
         effectiveInput.postProcess.usesTaa()) &&
        effectiveInput.debugView == DebugViewMode::Final) {
        const glm::mat4 baseProj = effectiveInput.camera.effectiveUnjitteredProj();
        const glm::mat4 cullProj =
            makeConservativeCullProjection(baseProj, effectiveInput.renderExtent, 1.0F);
        effectiveInput.camera.unjitteredProj = baseProj;
        effectiveInput.camera.unjitteredViewProj = baseProj * effectiveInput.camera.view;
        effectiveInput.camera.cullViewProj = cullProj * effectiveInput.camera.view;
        effectiveInput.camera.frustum =
            core::Frustum::fromViewProjectionReverseZ(effectiveInput.camera.cullViewProj);
    }
    bool autoBuiltCascades = false;
    if (effectiveInput.effectiveShadowMode() == DirectionalShadowMode::Csm &&
        !effectiveInput.shadowCascades.has_value()) {
        const auto& s = effectiveInput.shadowSettings;
        CascadeShadowConfig csmCfg{};
        csmCfg.cascadeCount = s.cascadeCount;
        csmCfg.resolution = s.resolution;
        csmCfg.maxShadowDistance = s.maxDistance;
        csmCfg.splitLambda = s.splitLambda;
        csmCfg.cascadeBlendFraction = s.cascadeBlendFraction;
        csmCfg.farFadeFraction = s.farFadeFraction;
        csmCfg.normalBiasTexels = s.csmNormalBiasTexels;
        csmCfg.depthBias = s.depthBias;
        csmCfg.pcfRadiusTexels = s.pcfRadiusTexels;

        DirectionalLight dirLight{};
        dirLight.direction = effectiveInput.lighting.directionWorld;
        dirLight.color = effectiveInput.lighting.color;
        dirLight.intensity = effectiveInput.lighting.intensity;
        dirLight.castShadows = true;

        const CameraData& shadowCamera = effectiveInput.frozenShadowCamera.has_value()
                                             ? *effectiveInput.frozenShadowCamera
                                             : effectiveInput.camera;
        auto built =
            CascadeBuilder::build(shadowCamera, dirLight, csmCfg, effectiveInput.sceneBounds);
        if (!built) {
            return std::unexpected(std::move(built.error()));
        }
        effectiveInput.shadowCascades = *built;
        autoBuiltCascades = true;
    }
    auto view = prepareCpuView(*m_world, effectiveInput);
    view.m_generation = m_generation;
    view.m_autoBuiltShadowCascades = autoBuiltCascades;
    return view;
}

std::expected<void, core::Error> RenderFrame::resizeProjection(
    PreparedView& view, const CameraData& camera, rhi::Extent2D extent) const {
    if (!owns(view)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "View resize requires a view prepared in this frame"});
    }
    auto next = view.input();
    if (camera.view != next.camera.view || camera.position != next.camera.position ||
        camera.nearPlane != next.camera.nearPlane || camera.farPlane != next.camera.farPlane ||
        camera.reverseZ != next.camera.reverseZ) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Late resize can only change the projection and render extent"});
    }
    next.camera = camera;
    next.renderExtent = extent;
    if (view.m_autoBuiltShadowCascades && !next.frozenShadowCamera.has_value()) {
        next.shadowCascades.reset();
    }
    auto candidate = prepareView(next);
    if (!candidate) {
        return std::unexpected(std::move(candidate.error()));
    }
    view = std::move(*candidate);
    return {};
}

std::expected<RenderPipelineOutputs, core::Error> RenderFrame::appendSceneView(
    RenderOutputTarget target,
    const PreparedView& prepared,
    std::optional<OverlayPassInputs> overlay) {
    if (!owns(prepared)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "Cannot append a foreign, stale or unprepared view"});
    }
    auto& renderer = *m_renderer;
    auto& device = *m_device;
    const auto& input = prepared.input();
    const auto& draws = prepared.draws();
    auto view = prepared.describe(target);
    view.config.enableIbl = m_worldFrame->environment != nullptr;
    view.config.enableSkybox = view.config.enableIbl && input.sky.renderSkybox;

    auto& graph = renderer.graph();
    const RgBufferSyncState ready{rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
    const auto importedGeom = m_worldFrame->import(
        graph,
        device,
        draws.mainCpuDraws,
        draws.shadowCpuDraws,
        input.indirectCapacity,
        draws.shadowMaskCpuDraws);

    RenderPipelineInputs pipeInputs{};
    pipeInputs.geometry = importedGeom.main;
    pipeInputs.light = graph.importBuffer("LightGpu", device.buffers(), m_worldFrame->light, ready);
    if (m_worldFrame->localLightCount > 0u) {
        pipeInputs.localLights = graph.importBuffer(
            "LocalLightsGpu", device.buffers(), m_worldFrame->localLights, ready);
        pipeInputs.localLightCount = m_worldFrame->localLightCount;
    }
    if (m_worldFrame->transparentCount > 0u) {
        pipeInputs.transparentGeometry = importedGeom.transparent;
        pipeInputs.transparentDraws = draws.transparentDraws;
        pipeInputs.transparentLinearDepthBounds = draws.transparentLinearDepthBounds;
    }
    if (view.config.effectiveShadowMode() == DirectionalShadowMode::Csm &&
        input.shadowCascades.has_value()) {
        pipeInputs.shadowCasters = importedGeom.casters;
        if (importedGeom.maskCasters.instanceCount != 0u) {
            pipeInputs.shadowMaskCasters = importedGeom.maskCasters;
        }
        pipeInputs.shadowCascades = input.shadowCascades;
        pipeInputs.shadowDirectionalLight.direction = input.lighting.directionWorld;
        pipeInputs.shadowDirectionalLight.color = input.lighting.color;
        pipeInputs.shadowDirectionalLight.intensity = input.lighting.intensity;
        pipeInputs.shadowDirectionalLight.castShadows = true;
        pipeInputs.shadowSceneBounds = input.sceneBounds;
        pipeInputs.frozenShadowCamera = input.frozenShadowCamera;
        const std::uint32_t count =
            (std::min)(input.shadowCascades->cascadeCount, kMaxShadowCascades);
        for (std::uint32_t c = 0u; c < count; ++c) {
            SceneGeometryInputs casterC = importedGeom.casters;
            casterC.directDraws = draws.shadowCascadeCpuDraws[c];
            pipeInputs.shadowCascadeCasters[c] = casterC;
            if (importedGeom.maskCasters.instanceCount != 0u) {
                SceneGeometryInputs maskC = importedGeom.maskCasters;
                maskC.directDraws = draws.shadowMaskCascadeCpuDraws[c];
                pipeInputs.shadowCascadeMaskCasters[c] = maskC;
            }
        }
        pipeInputs.shadowView.resolution = input.shadowSettings.resolution;
        pipeInputs.shadowView.normalBias = input.shadowSettings.normalBias;
        pipeInputs.shadowView.depthBias = input.shadowSettings.depthBias;
        pipeInputs.shadowView.pcfRadiusTexels = input.shadowSettings.pcfRadiusTexels;
    } else if (view.config.effectiveShadowMode() == DirectionalShadowMode::Single) {
        pipeInputs.shadowCasters = importedGeom.casters;
        if (importedGeom.maskCasters.instanceCount != 0u) {
            pipeInputs.shadowMaskCasters = importedGeom.maskCasters;
        }
        pipeInputs.shadowView.lightViewProj = input.lighting.lightViewProj;
        pipeInputs.shadowView.resolution = input.shadowResolution;
        pipeInputs.shadowView.normalBias = input.lighting.normalBias;
        pipeInputs.shadowView.depthBias = input.lighting.depthBias;
        pipeInputs.shadowView.pcfRadiusTexels = input.lighting.pcfRadiusTexels;
    }
    if (view.config.enableIbl) {
        pipeInputs.environment =
            m_worldFrame->environment->importLighting(graph, input.sky.rotationRadians);
        pipeInputs.environmentIntensity = input.sky.intensity;
        pipeInputs.environmentRotation = input.sky.rotationRadians;
    }
    if (view.config.enableSkybox) {
        pipeInputs.skybox = m_worldFrame->environment->importSkybox(graph);
    }

    view.config.enableOverlay = overlay.has_value();
    if (overlay.has_value()) {
        pipeInputs.overlay = std::move(*overlay);
    }

    return renderer.renderView(
        view,
        std::move(pipeInputs),
        m_world->instances(false),
        m_world->objectIds(),
        m_world->materials());
}

} // namespace ar::render
