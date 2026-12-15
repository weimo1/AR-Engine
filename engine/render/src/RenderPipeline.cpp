#include "render/RenderPipeline.h"

#include <algorithm>
#include <array>
#ifdef AR_ENABLE_TEST_HOOKS
#include <atomic>
#include "RenderTestHooks.h"
#endif

namespace ar::render {

#ifdef AR_ENABLE_TEST_HOOKS
namespace {
std::atomic<const char*> gForceNextOitUnsupportedReason{nullptr};
} // namespace

namespace detail {
void forceNextOitUnsupportedForTesting(const char* reason) noexcept {
    gForceNextOitUnsupportedReason.store(reason, std::memory_order_release);
}
} // namespace detail
#endif

namespace {

std::unexpected<core::Error> invalidArg(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message});
}

std::unexpected<core::Error> invalidState(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidState, core::ErrorStage::Validation, message});
}

} // namespace

std::expected<void, core::Error> RenderPipeline::prepareCore(PassPrepareContext& context) {
    if (m_coreReady) {
        return {};
    }

    if (auto ok = m_samplers.prepare(context); !ok) {
        return std::unexpected(ok.error());
    }

    PassPrepareContext sharedCtx = context.withSharedSamplers(m_samplers.slots());
    for (auto result :
         {m_cull.prepare(sharedCtx),
          m_shadow.prepare(sharedCtx),
          m_gbuffer.prepare(sharedCtx),
          m_lighting.prepare(sharedCtx),
          m_skybox.prepare(sharedCtx),
          m_transparentForward.prepare(sharedCtx),
          m_shaderLab.prepare(sharedCtx),
          m_gtao.prepare(sharedCtx),
          m_bloom.prepare(sharedCtx)}) {
        if (!result) {
            m_bloom.release(context.binding());
            m_gtao.release();
            m_shaderLab.release();
            m_transparentForward.release(context.binding());
            m_skybox.release(context.binding());
            m_lighting.release(context.binding());
            m_gbuffer.release(context.binding());
            m_shadow.release(context.binding());
            m_samplers.release(context.binding());
            return std::unexpected(result.error());
        }
    }

    m_oitSupport = evaluateOitSupport(context.caps());
#ifdef AR_ENABLE_TEST_HOOKS
    if (const char* forced =
            gForceNextOitUnsupportedReason.exchange(nullptr, std::memory_order_acq_rel);
        forced != nullptr) {
        m_oitSupport = OitSupport{false, forced};
    }
#endif
    if (m_oitSupport.supported) {
        auto accumOk = m_oitAccum.prepare(sharedCtx);
        auto compOk = accumOk ? m_oitComposite.prepare(sharedCtx) : accumOk;
        if (!compOk) {
            m_oitComposite.release();
            m_oitAccum.release(context.binding());
            m_oitSupport = OitSupport{false, compOk.error().message};
        }
    }

    m_indirect = context.caps().supportsMultiDrawIndirect &&
                 context.caps().supportsMultiDrawIndirectCount &&
                 context.caps().supportsDrawIndirectFirstInstance;
    m_maxIndirect = context.caps().maxDrawIndirectCount;
    m_coreReady = true;
    return {};
}

std::expected<void, core::Error>
RenderPipeline::prepare(PassPrepareContext& context, rhi::Format outputFormat) {
    const auto index = static_cast<std::size_t>(outputFormat);
    if (outputFormat == rhi::Format::Undefined || index >= m_outputs.size()) {
        return invalidArg("RenderPipeline invalid output format");
    }
    if (auto coreReady = prepareCore(context); !coreReady) {
        return std::unexpected(coreReady.error());
    }
    if (m_outputs[index] && m_outputs[index]->prepared) {
        return {};
    }

    PassPrepareContext sharedCtx = context.withSharedSamplers(m_samplers.slots());
    auto out = std::make_unique<FormatOutputs>();
    if (auto display = out->display.prepare(sharedCtx, outputFormat); !display) {
        out->display.release(context.binding());
        return std::unexpected(display.error());
    }
    if (auto fxaa = out->fxaa.prepare(sharedCtx, outputFormat); !fxaa) {
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(fxaa.error());
    }
    if (auto overlay = out->overlay.prepare(sharedCtx, outputFormat); !overlay) {
        out->overlay.release(context.binding());
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(overlay.error());
    }
    out->prepared = true;
    m_outputs[index] = std::move(out);
    return {};
}

bool RenderPipeline::isOutputPrepared(rhi::Format format) const noexcept {
    const auto index = static_cast<std::size_t>(format);
    return m_coreReady && format != rhi::Format::Undefined && index < m_outputs.size() &&
           m_outputs[index] && m_outputs[index]->prepared;
}

void RenderPipeline::release(rhi::BindingSystem& binding) noexcept {
    for (auto& out : m_outputs) {
        if (out) {
            out->overlay.release(binding);
            out->fxaa.release(binding);
            out->display.release(binding);
            out.reset();
        }
    }
    m_bloom.release(binding);
    m_gtao.release();
    m_shaderLab.release();
    m_oitComposite.release();
    m_oitAccum.release(binding);
    m_oitSupport = {};
    m_transparentForward.release(binding);
    m_skybox.release(binding);
    m_lighting.release(binding);
    m_gbuffer.release(binding);
    m_shadow.release(binding);
    m_samplers.release(binding);
    m_coreReady = false;
    m_indirect = false;
    m_maxIndirect = 0u;
}

std::expected<RenderPipelineOutputs, core::Error> RenderPipeline::addToGraph(
    RenderGraph& graph,
    const ViewDesc& view,
    const RenderPipelineInputs& inputs,
    RgTexture output) {
    if (!isOutputPrepared(view.output.format)) {
        return invalidState("RenderPipeline requires prepare for output format");
    }
    auto target = graph.textureDesc(output);
    if (!target || target->format != view.output.format || view.renderExtent.width == 0u ||
        view.renderExtent.height == 0u) {
        return invalidArg("RenderPipeline output or render extent mismatch");
    }
    if (view.config.enableShadows && !inputs.shadowCasters) {
        return invalidArg("RenderPipeline requires separate shadow casters");
    }
    if (view.config.enableIbl && !inputs.environment) {
        return invalidArg("RenderPipeline requires IBL inputs");
    }
    if (view.config.enableSkybox && !inputs.skybox) {
        return invalidArg("RenderPipeline requires skybox input");
    }
    if (view.config.enableOverlay && !inputs.overlay) {
        return invalidArg("RenderPipeline requires overlay input");
    }
    if (!isValidTransparencyMode(view.config.transparencyMode)) {
        return invalidArg("RenderPipeline invalid transparency mode");
    }
    if (view.config.transparencyMode == TransparencyMode::WeightedBlendedOIT &&
        !m_oitSupport.supported) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_oitSupport.reason.empty()
                    ? std::string("Weighted Blended OIT is unsupported on this device")
                    : m_oitSupport.reason});
    }

    auto& formatOut = *m_outputs[static_cast<std::size_t>(view.output.format)];
    RenderPipelineOutputs result{};

    // Per-frame resource blackboard flowing cleanly across all render stages:
    //   1. GpuCull   -> visible indirect draws
    //   2. Shadow    -> bb.shadow.directionalDepth
    //   3. GBuffer   -> bb.gbuffer (baseColor, normal, material, emissiveAo, depth)
    //   4. Lighting  -> bb.post.hdrSceneColor  (reads bb.gbuffer + bb.shadow + IBL)
    //   5. Skybox    -> bb.post.hdrSceneColor  (reads bb.gbuffer.depth)
    //   6. ShaderLab -> bb.post.hdrSceneColor  (optional HDR experiment pass, zero cost when off)
    //   7. Bloom     -> bb.post.bloom          (reads bb.post.hdrSceneColor)
    //   8. Display   -> bb.post.ldrTonemapped  (ACES tone map + Bloom + 8-channel DebugView)
    //   9. Fxaa      -> output                 (reads bb.post.ldrTonemapped)
    //  10. Overlay   -> output                 (ImGui / Gizmo on top of crisp LDR)
    FrameBlackboard bb{};
    bb.samplers = m_samplers.slots();
    bb.frameCameraUbo = inputs.geometry.frame;
    bb.lightUbo = inputs.light;
    bb.localLightsBuffer = inputs.localLights;
    bb.localLightCount = inputs.localLightCount;
    auto geometry = inputs.geometry;

    // Stage 1: Main-camera GPU frustum culling.
    if (view.config.enableGpuCull && m_indirect) {
        const std::uint32_t requested = (std::min)(geometry.capacity, geometry.instanceCount);
        if (requested > m_maxIndirect) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Capability,
                    "RenderPipeline GPU-cull capacity exceeds device maxDrawIndirectCount"});
        }
        geometry.capacity = requested;
        geometry.indirectDrawCount.reset();
        geometry.indirect = m_cull.addToGraph(
            graph, {geometry.instances, geometry.frame, geometry.instanceCount, geometry.capacity});
        result.visible = geometry.indirect;
        result.gpuCulled = true;
    } else if (geometry.indirect.has_value()) {
        result.visible = geometry.indirect;
        result.gpuCulled = false;
    }

    // Stage 2: Directional shadow map.
    if (view.config.enableShadows) {
        auto casters = *inputs.shadowCasters;
        if (view.config.enableGpuCull && m_indirect) {
            const std::uint32_t requested = (std::min)(casters.capacity, casters.instanceCount);
            if (requested > m_maxIndirect) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Capability,
                        "RenderPipeline shadow GPU-cull capacity exceeds device "
                        "maxDrawIndirectCount"});
            }
            casters.capacity = requested;
            casters.indirectDrawCount.reset();
            casters.indirect = m_cull.addToGraph(
                graph,
                {casters.instances, inputs.shadowFrame, casters.instanceCount, casters.capacity});
        }
        result.shadowVisible = casters.indirect;
        std::optional<SceneGeometryInputs> maskCasters;
        if (inputs.shadowMaskCasters.has_value() && inputs.shadowMaskCasters->instanceCount != 0u) {
            maskCasters = *inputs.shadowMaskCasters;
            if (view.config.enableGpuCull && m_indirect) {
                const std::uint32_t requested =
                    (std::min)(maskCasters->capacity, maskCasters->instanceCount);
                if (requested > m_maxIndirect) {
                    return std::unexpected(
                        core::Error{
                            core::ErrorCategory::InvalidArguments,
                            core::ErrorStage::Capability,
                            "RenderPipeline mask shadow GPU-cull capacity exceeds device "
                            "maxDrawIndirectCount"});
                }
                maskCasters->capacity = requested;
                maskCasters->indirectDrawCount.reset();
                maskCasters->indirect = m_cull.addToGraph(
                    graph,
                    {maskCasters->instances,
                     inputs.shadowFrame,
                     maskCasters->instanceCount,
                     maskCasters->capacity});
            }
            result.shadowMaskVisible = maskCasters->indirect;
        }
        auto depth = m_shadow.addToGraph(graph, casters, inputs.shadowView, maskCasters);
        if (!depth) {
            return std::unexpected(depth.error());
        }
        result.shadow = *depth;
        bb.shadow.directionalDepth = *depth;
    }

    // Stage 3: Opaque G-Buffer geometry pass.
    auto gbuffer = m_gbuffer.addToGraph(graph, geometry, view.renderExtent);
    if (!gbuffer) {
        return std::unexpected(gbuffer.error());
    }
    result.gbuffer = *gbuffer;
    bb.gbuffer = *gbuffer;

    // Stage 3.5: Optional spatial GTAO + bilateral blur -> bb.post.screenSpaceAo.
    // Disabled GTAO registers zero passes and allocates zero transient textures.
    const bool runGtao = view.config.debugView == DebugViewMode::Final &&
                         view.config.postProcess.gtaoEnabled &&
                         view.config.postProcess.gtaoStrength > 0.0F;
    if (runGtao) {
        auto ao = m_gtao.addToGraph(graph, bb, view.config.postProcess);
        if (!ao) {
            return std::unexpected(std::move(ao.error()));
        }
    }
    const bool gtaoDebugVis = runGtao && view.config.postProcess.gtaoDebugVisualize;

    // Stage 4: Deferred PBR + IBL + shadow lighting -> bb.post.hdrSceneColor.
    auto hdr = m_lighting.addToGraph(
        graph,
        bb,
        view.renderExtent,
        view.config.enableIbl ? inputs.environment : std::nullopt,
        view.config.enableShadows ? inputs.shadowView.depthBias : 0.0005F,
        view.config.enableShadows ? inputs.shadowView.pcfRadiusTexels : 1.0F,
        gtaoDebugVis);
    if (!hdr) {
        return std::unexpected(hdr.error());
    }
    result.hdr = bb.post.hdrSceneColor;

    // Stage 5: Background skybox composited behind opaque geometry.
    if (view.config.enableSkybox && !gtaoDebugVis) {
        auto sky = m_skybox.addToGraph(
            graph, bb, *inputs.skybox, inputs.environmentIntensity, inputs.environmentRotation);
        if (!sky) {
            return std::unexpected(sky.error());
        }
        result.hdr = bb.post.hdrSceneColor;
    }

    // Stage 5.5: Transparency (Sorted Forward or Weighted Blended OIT; skipped completely when
    // visible Blend draws == 0 or GTAO debug visualization is active).
    result.usedTransparencyMode = view.config.transparencyMode;
    result.transparentInstanceCount =
        inputs.transparentGeometry ? inputs.transparentGeometry->instanceCount : 0u;
    result.transparentDrawCount = static_cast<std::uint32_t>(inputs.transparentDraws.size());
    if (!gtaoDebugVis && inputs.transparentGeometry.has_value() &&
        !inputs.transparentDraws.empty()) {
        if (view.config.transparencyMode == TransparencyMode::WeightedBlendedOIT) {
            auto accum = m_oitAccum.addToGraph(
                graph,
                bb,
                *inputs.transparentGeometry,
                inputs.transparentDraws,
                view.config.enableIbl ? inputs.environment : std::nullopt,
                view.config.enableShadows ? inputs.shadowView.depthBias : 0.0005F,
                view.config.enableShadows ? inputs.shadowView.pcfRadiusTexels : 1.0F);
            if (!accum) {
                return std::unexpected(accum.error());
            }
            auto comp = m_oitComposite.addToGraph(graph, bb);
            if (!comp) {
                return std::unexpected(comp.error());
            }
            result.hdr = bb.post.hdrSceneColor;
            result.ranTransparentPass = true;
            result.ranOitPass = true;
        } else {
            auto transHdr = m_transparentForward.addToGraph(
                graph,
                bb,
                *inputs.transparentGeometry,
                inputs.transparentDraws,
                view.config.enableIbl ? inputs.environment : std::nullopt,
                view.config.enableShadows ? inputs.shadowView.depthBias : 0.0005F,
                view.config.enableShadows ? inputs.shadowView.pcfRadiusTexels : 1.0F);
            if (!transHdr) {
                return std::unexpected(transHdr.error());
            }
            result.hdr = bb.post.hdrSceneColor;
            result.ranTransparentPass = true;
        }
    }

    // Stage 6: Optional Shader Lab HDR experiment pass (before Bloom; zero passes when disabled).
    if (!gtaoDebugVis && view.config.debugView == DebugViewMode::Final &&
        view.config.postProcess.shaderLab.enabled) {
        auto labOut = m_shaderLab.addToGraph(graph, bb, view.config.postProcess.shaderLab);
        if (!labOut) {
            return std::unexpected(std::move(labOut.error()));
        }
        result.hdr = bb.post.hdrSceneColor;
    }

    // Stage 7: HDR multi-mip Bloom -> bb.post.bloom.
    if (!gtaoDebugVis && view.config.debugView == DebugViewMode::Final &&
        view.config.postProcess.bloomEnabled && view.config.postProcess.bloomIntensity > 0.0F) {
        auto bloom = m_bloom.addToGraph(graph, bb, view.config.postProcess);
        if (!bloom) {
            return std::unexpected(bloom.error());
        }
    }

    // Stage 7 & 8: Tone-mapping / DebugView -> optional FXAA.
    if (!gtaoDebugVis && view.config.debugView == DebugViewMode::Final &&
        view.config.postProcess.fxaaEnabled) {
        RgTextureDesc ldrDesc{};
        ldrDesc.type = rhi::ImageType::Image2D;
        ldrDesc.format = view.output.format;
        ldrDesc.width = target->width;
        ldrDesc.height = target->height;
        ldrDesc.mipLevels = 1u;
        ldrDesc.arrayLayers = 1u;
        ldrDesc.samples = rhi::SampleCount::Count1;
        const RgTexture displayLdr = graph.createTexture("PostProcess.DisplayLdr", ldrDesc);
        static_cast<void>(formatOut.display.addToGraph(graph, view, bb, displayLdr));
        if (graph.hasSetupError()) {
            return std::unexpected(*graph.setupError());
        }
        auto fxaaOut = formatOut.fxaa.addToGraph(graph, bb, output);
        if (!fxaaOut) {
            return std::unexpected(std::move(fxaaOut.error()));
        }
        result.color = *fxaaOut;
    } else {
        result.color = formatOut.display.addToGraph(graph, view, bb, output);
        if (graph.hasSetupError()) {
            return std::unexpected(*graph.setupError());
        }
    }
    // Stage 9: Editor/UI overlay.
    if (view.config.enableOverlay) {
        result.color = formatOut.overlay.addToGraph(
            graph, *inputs.overlay, result.color, false, view.output.isSrgbFormat);
    }
    return result;
}

std::expected<RgTexture, core::Error> RenderPipeline::addOverlayToGraph(
    RenderGraph& graph,
    const RenderOutputTarget& target,
    const OverlayPassInputs& overlay,
    RgTexture output) const {
    if (!isOutputPrepared(target.format)) {
        return invalidState("RenderPipeline requires prepare for overlay output format");
    }
    const auto desc = graph.textureDesc(output);
    if (!desc || desc->format != target.format || desc->width == 0u || desc->height == 0u) {
        return invalidArg("RenderPipeline overlay output target mismatch");
    }
    const auto& formatOut = *m_outputs[static_cast<std::size_t>(target.format)];
    return formatOut.overlay.addToGraph(
        graph, overlay, output, target.clearBeforeOverlay, target.isSrgbFormat);
}

} // namespace ar::render
