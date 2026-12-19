#include "passes/lighting/GtaoDepthPass.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/FullscreenPipeline.h"
#include "passes/common/PassInputContracts.h"
#include "render/graph/RenderGraph.h"
#include "params/LightingParams.h"
#include "FrameGpu.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

namespace ar::render {
std::expected<void, core::Error> GtaoDepthPass::prepare(PassPrepareContext& ctx) {
    auto pipeline = prepareFullscreenPipeline(
        ctx,
        {.fragmentShader = "render_gtao_depth.frag",
         .colorFormat = rhi::Format::R32Float,
         .debugName = "GtaoDepth"});
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    m_pipeline = *pipeline;
    return {};
}

std::expected<GtaoDepthChain, core::Error> GtaoDepthPass::addToGraph(
    RenderGraph& graph, RgTexture depth, RgBuffer camera, float radius, float falloff) const {
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoDepth not prepared"});
    }
    if (!std::isfinite(radius) || radius <= 0 || !(falloff >= 0 && falloff <= 1)) {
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
    constexpr std::array names{
        "GtaoDepth.0", "GtaoDepth.1", "GtaoDepth.2", "GtaoDepth.3", "GtaoDepth.4"};
    const auto levels =
        std::min<std::uint32_t>(5u, std::bit_width(std::max(desc->width, desc->height)));
    RgTextureDesc chain{};
    chain.format = rhi::Format::R32Float;
    chain.width = desc->width;
    chain.height = desc->height;
    chain.mipLevels = levels;
    RgTexture texture = graph.createTexture("Gtao.ViewDepth", chain);
    struct Data {
        RgSampledTexture source;
        RgBufferRead camera;
    };
    for (std::uint32_t mip = 0; mip < levels; ++mip) {
        const auto pass = addCheckedRasterPass<Data>(
            graph,
            names[mip],
            [&](RasterPassBuilder& b, Data& d) {
                if (mip == 0) {
                    d.source = b.readTexture(depth, rhi::ImageAspect::Depth);
                    d.camera = b.readBuffer(camera, rhi::ShaderStage::Fragment);
                } else {
                    d.source = b.readTexture(
                        texture, rhi::ImageAspect::Color, RgSubresourceRange::mip(mip - 1));
                }
                texture = b.writeColor(
                    0,
                    texture,
                    rhi::LoadOp::DontCare,
                    rhi::StoreOp::Store,
                    {},
                    RgSubresourceRange::mip(mip));
            },
            [pipeline = m_pipeline, mip, radius, falloff](RasterContext& ctx, const Data& d) {
                const auto size = ctx.renderArea().extent;
                gpu::RenderGtaoDepthPushParams push{};
                push.sourceSlot = ctx.sampledSlot(d.source);
                if (mip == 0) {
                    push.frameSlot = ctx.bufferSlot(d.camera);
                }
                push.outputWidth = size.width;
                push.outputHeight = size.height;
                push.radiusMeters = radius;
                push.falloff = falloff;
                push.level = mip;
                ctx.bindPipeline(pipeline);
                ctx.pushConstants(push);
                ctx.draw(3u);
            });
        if (!pass) {
            return std::unexpected(pass.error());
        }
    }
    return GtaoDepthChain{texture, levels};
}
} // namespace ar::render
