#include "passes/lighting/GtaoPass.h"

#include <utility>

namespace ar::render {

namespace {

struct SamplingPattern {
    std::uint32_t sliceCount = 4u;
    std::uint32_t stepsPerSide = 4u;
};

[[nodiscard]] SamplingPattern samplingPattern(GtaoSampling mode) noexcept {
    switch (mode) {
    case GtaoSampling::Baseline32:
        return {.sliceCount = 4u, .stepsPerSide = 4u};
    case GtaoSampling::Balanced18:
        return {.sliceCount = 3u, .stepsPerSide = 3u};
    case GtaoSampling::Radial16:
        return {.sliceCount = 2u, .stepsPerSide = 4u};
    }
    return {.sliceCount = 4u, .stepsPerSide = 4u};
}

} // namespace

Texture GtaoPass::render(RenderContext& ctx, const GtaoInput& in) const {
    const SurfaceInput surface = ctx.validateSurface(in.surface);
    const auto& depth = surface.depth;   // Current-frame Reverse-Z depth (D32Sfloat)
    const auto& normal = surface.normal; // Current-frame view-space normal (Rgba16Float)
    const auto& camera = surface.camera; // Current-frame FrameGpu buffer
    const auto& settings = in.settings;

    GtaoDepthChain viewDepth{};
    if (settings.depthMips) {
        viewDepth = m_depth.render(
            ctx, depth, camera, settings.radiusMeters, settings.falloff, settings.depthBackend);
    }

    // 1. Spatial horizon-based GTAO evaluation into a new R8 visibility target.
    using Eval = gpu::RenderGtaoPushParams;
    auto evaluate = ctx.fullscreen(viewDepth ? m_evaluateMips : m_evaluate);
    const auto quality = samplingPattern(settings.sampling);
    Eval params{};
    params.radiusMeters = settings.radiusMeters;
    params.strength = settings.strength;
    params.falloff = settings.falloff;
    params.sliceCount = quality.sliceCount;
    params.stepsPerSide = quality.stepsPerSide;

    evaluate.bindDepth(&Eval::depthSlot, depth);
    evaluate.bindTexture(&Eval::normalSlot, normal);
    evaluate.bindBuffer(&Eval::frameSlot, camera);
    if (viewDepth) {
        evaluate.bindTexture(&Eval::mipDepthSlot, viewDepth.viewDepth);
        params.maxDepthMip = viewDepth.levels - 1u;
        params.smoothDepthLod = settings.smoothDepthLod ? 1u : 0u;
    }
    evaluate.pushConstants(params);
    const auto rawAo =
        evaluate.drawToNew("PostProcess.GtaoRaw", rhi::Format::R8Unorm, depth.extent());
    if (settings.debugVisualize && settings.debugRaw) {
        return rawAo;
    }

    // 2. Depth/normal-aware 5x5 bilateral filter reading rawAo into a distinct R8 target.
    using Blur = gpu::RenderGtaoBlurPushParams;
    auto blur = ctx.fullscreen(m_bilateral);
    blur.bindTexture(&Blur::rawAoSlot, rawAo);
    blur.bindDepth(&Blur::depthSlot, depth);
    blur.bindTexture(&Blur::normalSlot, normal);
    blur.bindBuffer(&Blur::frameSlot, camera);
    const auto filteredAo =
        blur.drawToNew("PostProcess.GtaoFiltered", rhi::Format::R8Unorm, depth.extent());
    return filteredAo;
}

std::expected<RgTexture, core::Error>
GtaoPass::addToGraph(RenderGraph& graph, const GtaoInput& input) const {
    if (!input.settings.enabled || input.settings.strength <= 0.0F) {
        return RgTexture{};
    }
    if (m_bindingEpoch != 0u && m_bindingEpoch != input.bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoPass received stale shared samplers"});
    }
    if (!input.settings.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GtaoPass received invalid settings"});
    }
    if (!isPrepared()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoPass requires prepare before addToGraph"});
    }
    if (input.settings.depthMips && input.settings.depthBackend == GtaoDepthBackend::Compute &&
        !m_depth.computeSupport().supported) {
        const auto& support = m_depth.computeSupport();
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty()
                    ? std::string("GTAO Compute depth prefilter is unsupported on this device")
                    : support.reason});
    }
    auto surface = validateSurfaceInput(graph, "GtaoPass", input.surface);
    if (!surface) {
        return std::unexpected(std::move(surface.error()));
    }

    GtaoInput validatedInput = input;
    validatedInput.surface = *surface;
    auto result = buildEffect<Texture>(
        graph, "GtaoPass", {}, [&](RenderContext& ctx) { return render(ctx, validatedInput); });
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return result->rg();
}

std::expected<void, core::Error> GtaoPass::prepare(PassPrepareContext& ctx) {
    GtaoDepthPass nextDepth{};
    if (auto ok = nextDepth.prepare(ctx); !ok) {
        return ok;
    }

    using Eval = gpu::RenderGtaoPushParams;
    using Blur = gpu::RenderGtaoBlurPushParams;
    constexpr auto kAo = rhi::Format::R8Unorm;

    FullscreenProgram<Eval> nextEval{};
    FullscreenProgram<Eval> nextEvalMips{};
    FullscreenProgram<Blur> nextBlur{};
    auto stages = prepareFullscreenStages(
        ctx,
        {
            nextEval.stage("render_gtao.frag", kAo),
            nextEvalMips.stage(
                "render_gtao_mips.frag",
                kAo,
                {
                    .variantLabel = "AR_GTAO_DEPTH_MIPS",
                    .extraRequired = {&Eval::mipDepthSlot},
                }),
            nextBlur.stage("render_gtao_blur.frag", kAo),
        });
    if (!stages) {
        return stages;
    }

    m_depth = std::move(nextDepth);
    m_evaluate = nextEval;
    m_evaluateMips = nextEvalMips;
    m_bilateral = nextBlur;
    const auto* samplers = ctx.sharedSamplers();
    m_bindingEpoch = samplers && samplers->valid() ? samplers->bindingEpoch : 0u;
    return {};
}

void GtaoPass::release() noexcept {
    m_depth.release();
    m_evaluate.reset();
    m_evaluateMips.reset();
    m_bilateral.reset();
    m_bindingEpoch = 0u;
}

} // namespace ar::render
