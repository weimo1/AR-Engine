#include "passes/common/MipChainPass.h"

namespace ar::render {

MipChainOutputs
MipChainPass::render(RenderContext& ctx, Texture source, MipChainConfig config) const {
    if (!config.enabled) {
        return {source.rg(), 1u};
    }
    auto chain = ctx.createMipChain({
        .name = "PostprocessMipChain",
        .format = rhi::Format::Rgba16Float,
        .extent = source.extent(),
        .maxLevels = config.levels,
    });

    using MipPush = gpu::RenderMipPushParams;
    for (std::uint32_t mip = 0u; mip < chain.levels(); ++mip) {
        auto step = ctx.fullscreen(m_reduce);
        const TextureMip src = mip == 0u ? TextureMip{source, 0u, true} : chain.readMip(mip - 1u);
        step.bindTexture(&MipPush::sourceSlot, src);
        step.drawTo(chain.overwriteMip(mip));
    }
    return {chain.current().rg(), chain.levels()};
}

std::expected<void, core::Error> MipChainPass::prepare(PassPrepareContext& context) {
    FullscreenProgram<gpu::RenderMipPushParams> next{};
    auto ok =
        prepareFullscreenStages(context, {next.stage("render_mip.frag", rhi::Format::Rgba16Float)});
    if (!ok) {
        return ok;
    }
    m_reduce = next;
    return {};
}

std::expected<MipChainOutputs, core::Error>
MipChainPass::addToGraph(RenderGraph& graph, RgTexture source, MipChainConfig config) const {
    if (!m_reduce.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "MipChainPass requires successful prepare"});
    }
    auto srcDesc =
        requireImage2D(graph, "MipChainPass", "source", source, rhi::Format::Rgba16Float);
    if (!srcDesc) {
        return std::unexpected(std::move(srcDesc.error()));
    }
    const auto natural = mipChainLevels({srcDesc->width, srcDesc->height}, 0u);
    if (config.levels > natural) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "MipChainPass levels exceed the natural chain"});
    }
    return buildEffect<MipChainOutputs>(graph, "MipChainPass", {}, [&](RenderContext& ctx) {
        return render(ctx, Texture{source, *srcDesc}, config);
    });
}

} // namespace ar::render
