#include "passes/postprocess/BloomPass.h"

namespace ar::render {

BloomOutput BloomPass::render(RenderContext& ctx, const BloomInput& input) const {
    const auto& settings = input.settings;
    auto bloom = ctx.createMipChain({
        .name = "PostProcess.BloomChain",
        .format = rhi::Format::Rgba16Float,
        .extent = halfResolution(input.sceneHdr.extent()),
        .maxLevels = settings.mipCount,
    });

    using BloomPush = gpu::RenderBloomPushParams;

    // 1. Extract highlights once from full-res HDR into half-resolution mip 0.
    {
        auto prefilter = ctx.fullscreen(m_prefilter);
        BloomPush params{};
        params.threshold = settings.threshold;
        params.knee = settings.knee;
        prefilter.bindTexture(&BloomPush::sourceSlot, input.sceneHdr);
        prefilter.bindSampler(&BloomPush::samplerSlot, m_linearSampler);
        prefilter.pushConstants(params);
        prefilter.drawTo(bloom.overwriteMip(0u));
    }

    // 2. Downsample each mip strictly from level - 1 into level (overwrite).
    for (std::uint32_t level = 1u; level < bloom.levels(); ++level) {
        auto down = ctx.fullscreen(m_downsample);
        down.bindTexture(&BloomPush::sourceSlot, bloom.readMip(level - 1u));
        down.bindSampler(&BloomPush::samplerSlot, m_linearSampler);
        down.drawTo(bloom.overwriteMip(level));
    }

    // 3. Add coarse energy back into finer mips (Load + additive ONE/ONE). Display applies
    // intensity.
    for (std::uint32_t level = bloom.levels(); level > 1u; --level) {
        const auto coarse = level - 1u;
        auto up = ctx.fullscreen(m_upsample);
        BloomPush params{};
        params.filterRadius = 1.0F;
        up.bindTexture(&BloomPush::sourceSlot, bloom.readMip(coarse));
        up.bindSampler(&BloomPush::samplerSlot, m_linearSampler);
        up.pushConstants(params);
        up.drawTo(bloom.addToMip(coarse - 1u));
    }

    return {.pyramid = bloom.current(), .levels = bloom.levels()};
}

std::expected<BloomPassOutputs, core::Error>
BloomPass::addToGraph(RenderGraph& graph, BloomInputs inputs, const BloomSettings& settings) const {
    if (m_bindingEpoch != 0u && m_bindingEpoch != inputs.bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "BloomPass received stale shared samplers"});
    }
    if (!settings.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "BloomPass received invalid settings"});
    }
    if (!settings.active()) {
        return BloomPassOutputs{};
    }
    if (m_bindingEpoch == 0u || !m_prefilter.valid() || !m_downsample.valid() ||
        !m_upsample.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "BloomPass requires prepare before addToGraph"});
    }
    auto srcDesc =
        requireImage2D(graph, "BloomPass", "sceneHdr", inputs.hdr, rhi::Format::Rgba16Float);
    if (!srcDesc) {
        return std::unexpected(std::move(srcDesc.error()));
    }
    auto result = buildEffect<BloomOutput>(graph, "BloomPass", {}, [&](RenderContext& ctx) {
        return render(
            ctx, BloomInput{.sceneHdr = Texture{inputs.hdr, *srcDesc}, .settings = settings});
    });
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return BloomPassOutputs{result->pyramid.rg(), result->levels};
}

std::expected<void, core::Error> BloomPass::prepare(PassPrepareContext& ctx) {
    const auto* slots = ctx.sharedSamplers();
    if (!slots || !slots->valid() || slots->bindingEpoch == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "BloomPass requires live shared samplers"});
    }
    using BloomPush = gpu::RenderBloomPushParams;
    constexpr auto kHdr = rhi::Format::Rgba16Float;
    FullscreenProgram<BloomPush> nextPrefilter{};
    FullscreenProgram<BloomPush> nextDownsample{};
    FullscreenProgram<BloomPush> nextUpsample{};
    auto ok = prepareFullscreenStages(
        ctx,
        {
            nextPrefilter.stage("render_bloom_prefilter.frag", kHdr, {.variantLabel = "PREFILTER"}),
            nextDownsample.stage(
                "render_bloom_downsample.frag", kHdr, {.variantLabel = "DOWNSAMPLE"}),
            nextUpsample.stage(
                "render_bloom_upsample.frag",
                kHdr,
                {
                    .writeMode = FullscreenWriteMode::PreserveAdd,
                    .label = "BloomUp",
                    .variantLabel = "UPSAMPLE",
                }),
        });
    if (!ok) {
        return ok;
    }
    m_prefilter = nextPrefilter;
    m_downsample = nextDownsample;
    m_upsample = nextUpsample;
    m_linearSampler = slots->linearClamp;
    m_bindingEpoch = slots->bindingEpoch;
    return {};
}

std::uint32_t
BloomPass::computeMipCount(rhi::Extent2D hdrExtent, std::uint32_t requestedMips) noexcept {
    return mipChainLevels(halfResolution(hdrExtent), requestedMips);
}

void BloomPass::release() noexcept {
    m_prefilter.reset();
    m_downsample.reset();
    m_upsample.reset();
    m_bindingEpoch = 0u;
    m_linearSampler = 0u;
}

} // namespace ar::render
