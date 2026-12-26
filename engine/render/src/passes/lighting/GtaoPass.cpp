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
    const auto quality = samplingPattern(settings.sampling);
    Eval params{};
    params.outputWidth = depth.extent().width;
    params.outputHeight = depth.extent().height;
    params.radiusMeters = settings.radiusMeters;
    params.strength = settings.strength;
    params.falloff = settings.falloff;
    params.sliceCount = quality.sliceCount;
    params.stepsPerSide = quality.stepsPerSide;
    params.maxScreenRadiusPx = settings.maxScreenRadiusPx;
    params.thicknessMode = static_cast<std::uint32_t>(settings.thicknessMode);
    params.thicknessHeuristic = settings.thicknessHeuristic;
    if (viewDepth) {
        params.maxDepthMip = viewDepth.levels - 1u;
        params.smoothDepthLod = settings.smoothDepthLod ? 1u : 0u;
    }

    Texture rawAo{};
    if (settings.evalBackend == GtaoEvalBackend::Compute) {
        if (!m_aoComputeSupport.supported || !m_computeEvaluate.valid() ||
            !m_computeEvaluateMips.valid()) {
            ctx.fail(
                core::Error{
                    core::ErrorCategory::RequestedApiUnsupported,
                    core::ErrorStage::Capability,
                    m_aoComputeSupport.reason.empty()
                        ? std::string("GTAO Compute evaluation is unsupported on this device")
                        : m_aoComputeSupport.reason});
            return {};
        }
        auto rawTarget = ctx.createTexture({
            .name = "PostProcess.GtaoRaw",
            .format = rhi::Format::R8Unorm,
            .extent = depth.extent(),
        });
        if (ctx.failed() || !rawTarget.valid()) {
            return {};
        }
        auto dispatch = ctx.compute(viewDepth ? m_computeEvaluateMips : m_computeEvaluate);
        dispatch.bindDepth(&Eval::depthSlot, depth);
        dispatch.bindTexture(&Eval::normalSlot, normal);
        dispatch.bindBuffer(&Eval::frameSlot, camera);
        if (viewDepth) {
            dispatch.bindTexture(&Eval::mipDepthSlot, viewDepth.viewDepth);
        }
        dispatch.writeStorageTexture(&Eval::outAoSlot, rawTarget.overwrite());
        dispatch.pushConstants(params);
        dispatch.dispatchGroups(
            (depth.extent().width + 7u) / 8u, (depth.extent().height + 7u) / 8u, 1u);
        rawAo = rawTarget.current();
    } else {
        auto evaluate = ctx.fullscreen(viewDepth ? m_evaluateMips : m_evaluate);
        evaluate.bindDepth(&Eval::depthSlot, depth);
        evaluate.bindTexture(&Eval::normalSlot, normal);
        evaluate.bindBuffer(&Eval::frameSlot, camera);
        if (viewDepth) {
            evaluate.bindTexture(&Eval::mipDepthSlot, viewDepth.viewDepth);
        }
        evaluate.pushConstants(params);
        rawAo = evaluate.drawToNew("PostProcess.GtaoRaw", rhi::Format::R8Unorm, depth.extent());
    }
    if (settings.debugVisualize && settings.debugRaw) {
        return rawAo;
    }

    // 2. Depth/normal-aware 5x5 bilateral filter reading rawAo into a distinct R8 target.
    using Blur = gpu::RenderGtaoBlurPushParams;
    if (settings.blurBackend != GtaoBlurBackend::Fragment) {
        const auto* blurProgram = &m_computeBlurDirect;
        std::uint32_t groupSize = 8u;
        if (settings.blurBackend == GtaoBlurBackend::ComputeShared8) {
            blurProgram = &m_computeBlurShared8;
            groupSize = 8u;
        } else if (settings.blurBackend == GtaoBlurBackend::ComputeShared16) {
            blurProgram = &m_computeBlurShared16;
            groupSize = 16u;
        }
        if (!m_aoComputeSupport.supported || !blurProgram->valid()) {
            ctx.fail(
                core::Error{
                    core::ErrorCategory::RequestedApiUnsupported,
                    core::ErrorStage::Capability,
                    m_aoComputeSupport.reason.empty()
                        ? std::string("GTAO Compute blur is unsupported on this device")
                        : m_aoComputeSupport.reason});
            return {};
        }
        auto filteredTarget = ctx.createTexture({
            .name = "PostProcess.GtaoFiltered",
            .format = rhi::Format::R8Unorm,
            .extent = depth.extent(),
        });
        if (ctx.failed() || !filteredTarget.valid()) {
            return {};
        }
        Blur blurParams{};
        blurParams.outputWidth = depth.extent().width;
        blurParams.outputHeight = depth.extent().height;
        auto dispatch = ctx.compute(*blurProgram);
        dispatch.bindTexture(&Blur::rawAoSlot, rawAo);
        dispatch.bindDepth(&Blur::depthSlot, depth);
        dispatch.bindTexture(&Blur::normalSlot, normal);
        dispatch.bindBuffer(&Blur::frameSlot, camera);
        dispatch.writeStorageTexture(&Blur::outAoSlot, filteredTarget.overwrite());
        dispatch.pushConstants(blurParams);
        dispatch.dispatchGroups(
            (depth.extent().width + groupSize - 1u) / groupSize,
            (depth.extent().height + groupSize - 1u) / groupSize,
            1u);
        return filteredTarget.current();
    }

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
    if ((input.settings.evalBackend == GtaoEvalBackend::Compute ||
         input.settings.blurBackend != GtaoBlurBackend::Fragment) &&
        !m_aoComputeSupport.supported) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_aoComputeSupport.reason.empty()
                    ? std::string("GTAO Compute passes are unsupported on this device")
                    : m_aoComputeSupport.reason});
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

    ComputeProgram<Eval> nextComputeEval{};
    ComputeProgram<Eval> nextComputeEvalMips{};
    ComputeProgram<Blur> nextComputeBlurDirect{};
    ComputeProgram<Blur> nextComputeBlurShared8{};
    ComputeProgram<Blur> nextComputeBlurShared16{};
    GtaoComputeSupport nextAoComputeSupport{};
    const rhi::FormatFeatures r8Features = ctx.formatFeatures(kAo);
    if ((r8Features & rhi::FormatFeatures::StorageImage) == rhi::FormatFeatures::None) {
        nextAoComputeSupport = GtaoComputeSupport{
            false, "GTAO Compute passes require Vulkan StorageImage support for R8Unorm"};
    } else {
        auto computeStages = prepareComputeStages(
            ctx,
            {
                nextComputeEval.stage(
                    "render_gtao_eval.comp",
                    {
                        .label = "GtaoMainCompute",
                        .extraRequired = {&Eval::outAoSlot},
                    }),
                nextComputeEvalMips.stage(
                    "render_gtao_eval_mips.comp",
                    {
                        .label = "GtaoMainCompute",
                        .variantLabel = "AR_GTAO_DEPTH_MIPS",
                        .extraRequired = {&Eval::mipDepthSlot, &Eval::outAoSlot},
                    }),
                nextComputeBlurDirect.stage(
                    "render_gtao_blur_direct.comp",
                    {
                        .label = "GtaoBlurCompute",
                        .variantLabel = "DIRECT_8x8",
                        .workgroupSize = std::array<std::uint32_t, 3>{8u, 8u, 1u},
                        .extraRequired = {&Blur::outAoSlot},
                    }),
                nextComputeBlurShared8.stage(
                    "render_gtao_blur_lds8.comp",
                    {
                        .label = "GtaoBlurCompute",
                        .variantLabel = "LDS_8x8",
                        .workgroupSize = std::array<std::uint32_t, 3>{8u, 8u, 1u},
                        .extraRequired = {&Blur::outAoSlot},
                    }),
                nextComputeBlurShared16.stage(
                    "render_gtao_blur_lds16.comp",
                    {
                        .label = "GtaoBlurCompute",
                        .variantLabel = "LDS_16x16",
                        .workgroupSize = std::array<std::uint32_t, 3>{16u, 16u, 1u},
                        .extraRequired = {&Blur::outAoSlot},
                    }),
            });
        if (!computeStages) {
            nextComputeEval.reset();
            nextComputeEvalMips.reset();
            nextComputeBlurDirect.reset();
            nextComputeBlurShared8.reset();
            nextComputeBlurShared16.reset();
            nextAoComputeSupport = GtaoComputeSupport{
                false, "GTAO Compute pipelines unavailable: " + computeStages.error().message};
        } else {
            nextAoComputeSupport = GtaoComputeSupport{true, {}};
        }
    }

    m_depth = std::move(nextDepth);
    m_evaluate = nextEval;
    m_evaluateMips = nextEvalMips;
    m_computeEvaluate = std::move(nextComputeEval);
    m_computeEvaluateMips = std::move(nextComputeEvalMips);
    m_bilateral = nextBlur;
    m_computeBlurDirect = std::move(nextComputeBlurDirect);
    m_computeBlurShared8 = std::move(nextComputeBlurShared8);
    m_computeBlurShared16 = std::move(nextComputeBlurShared16);
    m_aoComputeSupport = std::move(nextAoComputeSupport);
    const auto* samplers = ctx.sharedSamplers();
    m_bindingEpoch = samplers && samplers->valid() ? samplers->bindingEpoch : 0u;
    return {};
}

void GtaoPass::release() noexcept {
    m_depth.release();
    m_evaluate.reset();
    m_evaluateMips.reset();
    m_computeEvaluate.reset();
    m_computeEvaluateMips.reset();
    m_bilateral.reset();
    m_computeBlurDirect.reset();
    m_computeBlurShared8.reset();
    m_computeBlurShared16.reset();
    m_aoComputeSupport = {};
    m_bindingEpoch = 0u;
}

} // namespace ar::render
