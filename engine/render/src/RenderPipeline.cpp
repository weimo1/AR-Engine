#include "render/RenderPipeline.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

#include "passes/atmosphere/SkyboxPass.h"
#include "passes/geometry/GBufferPass.h"
#include "passes/geometry/GpuCullPass.h"
#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/GtaoPass.h"
#include "passes/lighting/ShadowPass.h"
#include "passes/output/DisplayPass.h"
#include "passes/output/OverlayPass.h"
#include "passes/postprocess/BloomPass.h"
#include "passes/postprocess/FxaaPass.h"
#include "passes/postprocess/ShaderLabPass.h"
#include "passes/transparency/OitPasses.h"
#include "passes/transparency/TransparentForwardPass.h"
#ifdef AR_ENABLE_TEST_HOOKS
#include <atomic>
#include "RenderTestHooks.h"
#endif

namespace ar::render {

#ifdef AR_ENABLE_TEST_HOOKS
namespace {
std::atomic<const char*> gForceNextOitUnsupportedReason{nullptr};
std::atomic<const char*> gFailNextPipelinePrepareStep{nullptr};

[[nodiscard]] std::expected<void, core::Error>
maybeFailPrepareStepForTesting(std::string_view stepName) {
    const char* target = gFailNextPipelinePrepareStep.load(std::memory_order_acquire);
    if (target != nullptr && stepName == target &&
        gFailNextPipelinePrepareStep.compare_exchange_strong(
            target, nullptr, std::memory_order_acq_rel)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "RenderPipeline injected prepare failure: " + std::string(stepName)});
    }
    return {};
}
} // namespace

namespace detail {
void forceNextOitUnsupportedForTesting(const char* reason) noexcept {
    gForceNextOitUnsupportedReason.store(reason, std::memory_order_release);
}

void failNextPipelinePrepareStepForTesting(const char* stepName) noexcept {
    gFailNextPipelinePrepareStep.store(stepName, std::memory_order_release);
}
} // namespace detail
#else
namespace {
[[nodiscard]] std::expected<void, core::Error>
maybeFailPrepareStepForTesting(std::string_view) noexcept {
    return {};
}
} // namespace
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

struct RenderPipeline::Impl {
    struct FormatOutputs {
        DisplayPass display;
        FxaaPass fxaa;
        OverlayPass overlay;
        bool prepared = false;
    };

    SharedSamplers samplers{};
    GpuCullPass cull;
    ShadowPass shadow;
    GBufferPass gbuffer;
    DeferredLightingPass lighting;
    SkyboxPass skybox;
    TransparentForwardPass transparentForward;
    OitAccumulationPass oitAccum;
    OitCompositePass oitComposite;
    OitSupport oitSupport{};
    ShaderLabPass shaderLab;
    GtaoPass gtao;
    BloomPass bloom;
    std::array<std::unique_ptr<FormatOutputs>, rhi::kFormatCount> outputs{};
    bool coreReady = false;
    bool indirect = false;
    std::uint32_t maxIndirect = 0u;

    [[nodiscard]] std::expected<void, core::Error> prepareCore(PassPrepareContext& context);
    void releaseCore(rhi::BindingSystem& binding) noexcept;
};

void RenderPipeline::Impl::releaseCore(rhi::BindingSystem& binding) noexcept {
    bloom.release(binding);
    gtao.release();
    shaderLab.release();
    oitComposite.release();
    oitAccum.release(binding);
    oitSupport = {};
    transparentForward.release(binding);
    skybox.release(binding);
    lighting.release(binding);
    gbuffer.release(binding);
    shadow.release(binding);
    cull.release();
    samplers.release(binding);
    coreReady = false;
    indirect = false;
    maxIndirect = 0u;
}

std::expected<void, core::Error> RenderPipeline::Impl::prepareCore(PassPrepareContext& context) {
    if (coreReady) {
        return {};
    }

    if (auto ok = samplers.prepare(context); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    enum class CoreStep : std::uint8_t {
        Samplers = 0u,
        Cull,
        Shadow,
        GBuffer,
        Lighting,
        Skybox,
        TransparentForward,
        ShaderLab,
        Gtao,
        Bloom,
    };

    CoreStep completed = CoreStep::Samplers;
    const auto rollbackTo = [&](CoreStep step) noexcept {
        auto& binding = context.binding();
        switch (step) {
        case CoreStep::Bloom:
            bloom.release(binding);
            [[fallthrough]];
        case CoreStep::Gtao:
            gtao.release();
            [[fallthrough]];
        case CoreStep::ShaderLab:
            shaderLab.release();
            [[fallthrough]];
        case CoreStep::TransparentForward:
            transparentForward.release(binding);
            [[fallthrough]];
        case CoreStep::Skybox:
            skybox.release(binding);
            [[fallthrough]];
        case CoreStep::Lighting:
            lighting.release(binding);
            [[fallthrough]];
        case CoreStep::GBuffer:
            gbuffer.release(binding);
            [[fallthrough]];
        case CoreStep::Shadow:
            shadow.release(binding);
            [[fallthrough]];
        case CoreStep::Cull:
            cull.release();
            [[fallthrough]];
        case CoreStep::Samplers:
            samplers.release(binding);
            break;
        }
    };

    PassPrepareContext sharedCtx = context.withSharedSamplers(samplers.slots());
    const auto runStep = [&](std::string_view name, CoreStep nextStep, auto&& prepareFn)
        -> std::expected<void, core::Error> {
        if (auto injected = maybeFailPrepareStepForTesting(name); !injected) {
            rollbackTo(completed);
            return std::unexpected(std::move(injected.error()));
        }
        auto res = prepareFn(sharedCtx);
        if (!res) {
            rollbackTo(completed);
            return std::unexpected(std::move(res.error()));
        }
        completed = nextStep;
        return {};
    };

    if (auto ok = runStep("Cull", CoreStep::Cull, [&](PassPrepareContext& c) {
            return cull.prepare(c);
        });
        !ok) {
        return ok;
    }
    if (auto ok = runStep("Shadow", CoreStep::Shadow, [&](PassPrepareContext& c) {
            return shadow.prepare(c);
        });
        !ok) {
        return ok;
    }
    if (auto ok = runStep("GBuffer", CoreStep::GBuffer, [&](PassPrepareContext& c) {
            return gbuffer.prepare(c);
        });
        !ok) {
        return ok;
    }
    if (auto ok = runStep("Lighting", CoreStep::Lighting, [&](PassPrepareContext& c) {
            return lighting.prepare(c);
        });
        !ok) {
        return ok;
    }
    if (auto ok = runStep("Skybox", CoreStep::Skybox, [&](PassPrepareContext& c) {
            return skybox.prepare(c);
        });
        !ok) {
        return ok;
    }
    if (auto ok = runStep("TransparentForward", CoreStep::TransparentForward,
                          [&](PassPrepareContext& c) { return transparentForward.prepare(c); });
        !ok) {
        return ok;
    }
    if (auto ok = runStep("ShaderLab", CoreStep::ShaderLab, [&](PassPrepareContext& c) {
            return shaderLab.prepare(c);
        });
        !ok) {
        return ok;
    }
    if (auto ok = runStep("Gtao", CoreStep::Gtao, [&](PassPrepareContext& c) {
            return gtao.prepare(c);
        });
        !ok) {
        return ok;
    }
    if (auto ok = runStep("Bloom", CoreStep::Bloom, [&](PassPrepareContext& c) {
            return bloom.prepare(c);
        });
        !ok) {
        return ok;
    }

    oitSupport = evaluateOitSupport(context.caps());
#ifdef AR_ENABLE_TEST_HOOKS
    if (const char* forced =
            gForceNextOitUnsupportedReason.exchange(nullptr, std::memory_order_acq_rel);
        forced != nullptr) {
        oitSupport = OitSupport{false, forced};
    }
#endif
    if (oitSupport.supported) {
        auto accumOk = maybeFailPrepareStepForTesting("OitAccum");
        if (accumOk) {
            accumOk = oitAccum.prepare(sharedCtx);
        }
        if (!accumOk) {
            oitAccum.release(context.binding());
            oitSupport = OitSupport{false, accumOk.error().message};
        } else {
            auto compOk = maybeFailPrepareStepForTesting("OitComposite");
            if (compOk) {
                compOk = oitComposite.prepare(sharedCtx);
            }
            if (!compOk) {
                oitComposite.release();
                oitAccum.release(context.binding());
                oitSupport = OitSupport{false, compOk.error().message};
            }
        }
    }

    indirect = context.caps().supportsMultiDrawIndirect &&
               context.caps().supportsMultiDrawIndirectCount &&
               context.caps().supportsDrawIndirectFirstInstance;
    maxIndirect = context.caps().maxDrawIndirectCount;
    coreReady = true;
    return {};
}

RenderPipeline::RenderPipeline() : m_impl(std::make_unique<Impl>()) {}
RenderPipeline::~RenderPipeline() = default;
static_assert(!std::is_move_constructible_v<RenderPipeline>);
static_assert(!std::is_move_assignable_v<RenderPipeline>);

bool RenderPipeline::supportsIndirect() const noexcept {
    return m_impl != nullptr && m_impl->indirect;
}

std::uint32_t RenderPipeline::maxDrawIndirectCount() const noexcept {
    return m_impl != nullptr ? m_impl->maxIndirect : 0u;
}

const OitSupport& RenderPipeline::oitSupport() const noexcept {
    static const OitSupport kEmpty{};
    return m_impl != nullptr ? m_impl->oitSupport : kEmpty;
}

std::expected<void, core::Error>
RenderPipeline::prepare(PassPrepareContext& context, rhi::Format outputFormat) {
    if (m_impl == nullptr) {
        return invalidState("RenderPipeline is moved-from");
    }
    const auto index = static_cast<std::size_t>(outputFormat);
    if (outputFormat == rhi::Format::Undefined || index >= m_impl->outputs.size()) {
        return invalidArg("RenderPipeline invalid output format");
    }
    if (auto coreReady = m_impl->prepareCore(context); !coreReady) {
        return std::unexpected(std::move(coreReady.error()));
    }
    if (m_impl->outputs[index] && m_impl->outputs[index]->prepared) {
        return {};
    }

    PassPrepareContext sharedCtx = context.withSharedSamplers(m_impl->samplers.slots());
    auto out = std::make_unique<Impl::FormatOutputs>();

    if (auto injected = maybeFailPrepareStepForTesting("Display"); !injected) {
        return std::unexpected(std::move(injected.error()));
    }
    if (auto display = out->display.prepare(sharedCtx, outputFormat); !display) {
        out->display.release(context.binding());
        return std::unexpected(std::move(display.error()));
    }

    if (auto injected = maybeFailPrepareStepForTesting("Fxaa"); !injected) {
        out->display.release(context.binding());
        return std::unexpected(std::move(injected.error()));
    }
    if (auto fxaa = out->fxaa.prepare(sharedCtx, outputFormat); !fxaa) {
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(std::move(fxaa.error()));
    }

    if (auto injected = maybeFailPrepareStepForTesting("Overlay"); !injected) {
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(std::move(injected.error()));
    }
    if (auto overlay = out->overlay.prepare(sharedCtx, outputFormat); !overlay) {
        out->overlay.release(context.binding());
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(std::move(overlay.error()));
    }

    out->prepared = true;
    m_impl->outputs[index] = std::move(out);
    return {};
}

bool RenderPipeline::isOutputPrepared(rhi::Format format) const noexcept {
    if (m_impl == nullptr) {
        return false;
    }
    const auto index = static_cast<std::size_t>(format);
    return m_impl->coreReady && format != rhi::Format::Undefined &&
           index < m_impl->outputs.size() && m_impl->outputs[index] &&
           m_impl->outputs[index]->prepared;
}

void RenderPipeline::release(rhi::BindingSystem& binding) noexcept {
    if (m_impl == nullptr) {
        return;
    }
    for (auto& out : m_impl->outputs) {
        if (out) {
            out->overlay.release(binding);
            out->fxaa.release(binding);
            out->display.release(binding);
            out.reset();
        }
    }
    m_impl->releaseCore(binding);
}

std::expected<RenderPipelineOutputs, core::Error> RenderPipeline::addToGraph(
    RenderGraph& graph,
    const ViewDesc& view,
    const RenderPipelineInputs& inputs,
    RgTexture output) {
    if (m_impl == nullptr || !isOutputPrepared(view.output.format)) {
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
        !m_impl->oitSupport.supported) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_impl->oitSupport.reason.empty()
                    ? std::string("Weighted Blended OIT is unsupported on this device")
                    : m_impl->oitSupport.reason});
    }

    auto& formatOut = *m_impl->outputs[static_cast<std::size_t>(view.output.format)];
    RenderPipelineOutputs result{};

    // Per-frame resource blackboard flowing cleanly across all render stages:
    //   1. GpuCull   -> visible indirect draws
    //   2. Shadow    -> bb.shadow.directionalDepth
    //   3. GBuffer   -> bb.gbuffer (baseColor, normal, material, emissiveAo, depth)
    //   3.5 GTAO     -> bb.post.screenSpaceAo
    //   4. Lighting  -> bb.post.hdrSceneColor  (reads bb.gbuffer + bb.shadow + IBL)
    //   5. Skybox    -> bb.post.hdrSceneColor  (reads bb.gbuffer.depth)
    //   5.5 Transp.  -> bb.post.hdrSceneColor  (Sorted Forward or Weighted Blended OIT)
    //   6. ShaderLab -> bb.post.hdrSceneColor  (optional HDR experiment pass, zero cost when off)
    //   7. Bloom     -> bb.post.bloom          (reads bb.post.hdrSceneColor)
    //   8. Display   -> bb.post.ldrTonemapped  (ACES tone map + Bloom + 8-channel DebugView)
    //   9. Fxaa      -> output                 (reads bb.post.ldrTonemapped)
    //  10. Overlay   -> output                 (ImGui / Gizmo on top of crisp LDR)
    FrameBlackboard bb{};
    bb.samplers = m_impl->samplers.slots();
    bb.frameCameraUbo = inputs.geometry.frame;
    bb.lightUbo = inputs.light;
    bb.localLightsBuffer = inputs.localLights;
    bb.localLightCount = inputs.localLightCount;
    auto geometry = inputs.geometry;

    // Stage 1: Main-camera GPU frustum culling.
    if (view.config.enableGpuCull && m_impl->indirect) {
        const std::uint32_t requested = (std::min)(geometry.capacity, geometry.instanceCount);
        if (requested > m_impl->maxIndirect) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Capability,
                    "RenderPipeline GPU-cull capacity exceeds device maxDrawIndirectCount"});
        }
        geometry.capacity = requested;
        geometry.indirectDrawCount.reset();
        geometry.indirect = m_impl->cull.addToGraph(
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
        if (view.config.enableGpuCull && m_impl->indirect) {
            const std::uint32_t requested = (std::min)(casters.capacity, casters.instanceCount);
            if (requested > m_impl->maxIndirect) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Capability,
                        "RenderPipeline shadow GPU-cull capacity exceeds device "
                        "maxDrawIndirectCount"});
            }
            casters.capacity = requested;
            casters.indirectDrawCount.reset();
            casters.indirect = m_impl->cull.addToGraph(
                graph,
                {casters.instances, inputs.shadowFrame, casters.instanceCount, casters.capacity});
        }
        result.shadowVisible = casters.indirect;
        std::optional<SceneGeometryInputs> maskCasters;
        if (inputs.shadowMaskCasters.has_value() && inputs.shadowMaskCasters->instanceCount != 0u) {
            maskCasters = *inputs.shadowMaskCasters;
            if (view.config.enableGpuCull && m_impl->indirect) {
                const std::uint32_t requested =
                    (std::min)(maskCasters->capacity, maskCasters->instanceCount);
                if (requested > m_impl->maxIndirect) {
                    return std::unexpected(
                        core::Error{
                            core::ErrorCategory::InvalidArguments,
                            core::ErrorStage::Capability,
                            "RenderPipeline mask shadow GPU-cull capacity exceeds device "
                            "maxDrawIndirectCount"});
                }
                maskCasters->capacity = requested;
                maskCasters->indirectDrawCount.reset();
                maskCasters->indirect = m_impl->cull.addToGraph(
                    graph,
                    {maskCasters->instances,
                     inputs.shadowFrame,
                     maskCasters->instanceCount,
                     maskCasters->capacity});
            }
            result.shadowMaskVisible = maskCasters->indirect;
        }
        auto depth = m_impl->shadow.addToGraph(graph, casters, inputs.shadowView, maskCasters);
        if (!depth) {
            return std::unexpected(depth.error());
        }
        result.shadow = *depth;
        bb.shadow.directionalDepth = *depth;
    }

    // Stage 3: Opaque G-Buffer geometry pass.
    auto gbuffer = m_impl->gbuffer.addToGraph(graph, geometry, view.renderExtent);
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
        auto ao = m_impl->gtao.addToGraph(graph, bb, view.config.postProcess);
        if (!ao) {
            return std::unexpected(std::move(ao.error()));
        }
    }
    const bool gtaoDebugVis = runGtao && view.config.postProcess.gtaoDebugVisualize;

    // Stage 4: Deferred PBR + IBL + shadow lighting -> bb.post.hdrSceneColor.
    auto hdr = m_impl->lighting.addToGraph(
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
        auto sky = m_impl->skybox.addToGraph(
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
            auto accum = m_impl->oitAccum.addToGraph(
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
            auto comp = m_impl->oitComposite.addToGraph(graph, bb);
            if (!comp) {
                return std::unexpected(comp.error());
            }
            result.hdr = bb.post.hdrSceneColor;
            result.ranTransparentPass = true;
            result.ranOitPass = true;
        } else {
            auto transHdr = m_impl->transparentForward.addToGraph(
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
        auto labOut = m_impl->shaderLab.addToGraph(graph, bb, view.config.postProcess.shaderLab);
        if (!labOut) {
            return std::unexpected(std::move(labOut.error()));
        }
        result.hdr = bb.post.hdrSceneColor;
    }

    // Stage 7: HDR multi-mip Bloom -> bb.post.bloom.
    if (!gtaoDebugVis && view.config.debugView == DebugViewMode::Final &&
        view.config.postProcess.bloomEnabled && view.config.postProcess.bloomIntensity > 0.0F) {
        auto bloom = m_impl->bloom.addToGraph(graph, bb, view.config.postProcess);
        if (!bloom) {
            return std::unexpected(bloom.error());
        }
    }

    // Stage 8 & 9: Tone-mapping / DebugView -> optional FXAA.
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

    // Stage 10: Editor/UI overlay.
    if (view.config.enableOverlay) {
        result.color = formatOut.overlay.addToGraph(
            graph, *inputs.overlay, result.color, false, view.output.isSrgbFormat);
        if (graph.hasSetupError()) {
            return std::unexpected(*graph.setupError());
        }
    }
    return result;
}

std::expected<RgTexture, core::Error> RenderPipeline::addOverlayToGraph(
    RenderGraph& graph,
    const RenderOutputTarget& target,
    const OverlayPassInputs& overlay,
    RgTexture output) const {
    if (m_impl == nullptr || !isOutputPrepared(target.format)) {
        return invalidState("RenderPipeline requires prepare for overlay output format");
    }
    const auto desc = graph.textureDesc(output);
    if (!desc || desc->format != target.format || desc->width == 0u || desc->height == 0u) {
        return invalidArg("RenderPipeline overlay output target mismatch");
    }
    const auto& formatOut = *m_impl->outputs[static_cast<std::size_t>(target.format)];
    const RgTexture out = formatOut.overlay.addToGraph(
        graph, overlay, output, target.clearBeforeOverlay, target.isSrgbFormat);
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    return out;
}

} // namespace ar::render
