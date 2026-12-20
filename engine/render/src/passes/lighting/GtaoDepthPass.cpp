#include "passes/lighting/GtaoDepthPass.h"

#include <cmath>

#include "FrameGpu.h"

namespace ar::render {

GtaoDepthChain GtaoDepthPass::render(
    RenderContext& ctx, Texture depth, Buffer camera, float radiusMeters, float falloff) const {
    auto chain = ctx.createMipChain({
        .name = "Gtao.ViewDepth",
        .format = rhi::Format::R32Float,
        .extent = depth.extent(),
        .maxLevels = 5u,
    });

    using DepthPush = gpu::RenderGtaoDepthPushParams;
    for (std::uint32_t mip = 0u; mip < chain.levels(); ++mip) {
        auto step = ctx.fullscreen(m_depth);
        DepthPush params{};
        params.radiusMeters = radiusMeters;
        params.falloff = falloff;
        params.level = mip;

        if (mip == 0u) {
            step.bindDepth(&DepthPush::sourceSlot, depth);
            step.bindBuffer(&DepthPush::frameSlot, camera);
        } else {
            step.bindTexture(&DepthPush::sourceSlot, chain.readMip(mip - 1u));
        }
        step.pushConstants(params);
        step.drawTo(chain.overwriteMip(mip));
    }

    return GtaoDepthChain{.viewDepth = chain.current(), .levels = chain.levels()};
}

std::expected<void, core::Error> GtaoDepthPass::prepare(PassPrepareContext& ctx) {
    FullscreenProgram<gpu::RenderGtaoDepthPushParams> next{};
    auto ok =
        prepareFullscreenStages(ctx, {next.stage("render_gtao_depth.frag", rhi::Format::R32Float)});
    if (!ok) {
        return ok;
    }
    m_depth = next;
    return {};
}

std::expected<GtaoDepthChain, core::Error> GtaoDepthPass::addToGraph(
    RenderGraph& graph, RgTexture depth, RgBuffer camera, float radius, float falloff) const {
    if (!m_depth.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoDepth not prepared"});
    }
    if (!std::isfinite(radius) || radius <= 0.0F || !(falloff >= 0.0F && falloff <= 1.0F)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GtaoDepth invalid radius or falloff"});
    }
    auto desc = requireImage2D(graph, "GtaoDepth", "depth", depth, rhi::Format::D32Sfloat);
    if (!desc) {
        return std::unexpected(desc.error());
    }
    if (auto ok = requireBufferElements<gpu::FrameGpu>(graph, "GtaoDepth", "camera", camera); !ok) {
        return std::unexpected(ok.error());
    }
    return buildEffect<GtaoDepthChain>(graph, "GtaoDepth", {}, [&](RenderContext& ctx) {
        return render(ctx, Texture{depth, *desc}, ctx.buffer(camera), radius, falloff);
    });
}

} // namespace ar::render
