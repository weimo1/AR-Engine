#include "render/RenderPasses.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <utility>

#include "PushConstants.h"
#include "rhi/Pipeline.h"
#include "rhi/Sampler.h"

namespace ar::render {

std::uint32_t
BloomPass::computeMipCount(rhi::Extent2D hdrExtent, std::uint32_t requestedMips) noexcept {
    const std::uint32_t halfW = std::max(1u, hdrExtent.width / 2u);
    const std::uint32_t halfH = std::max(1u, hdrExtent.height / 2u);
    const std::uint32_t natural =
        static_cast<std::uint32_t>(std::bit_width(std::max(halfW, halfH)));
    return std::clamp(requestedMips, 1u, std::max(1u, natural));
}

std::expected<void, core::Error>
BloomPass::prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedLinearSamplerSlot) {
    if (!sharedLinearSamplerSlot.has_value() && ctx.sharedSamplers() != nullptr &&
        ctx.sharedSamplers()->valid()) {
        sharedLinearSamplerSlot = ctx.sharedSamplers()->linearClamp;
    }
    if (sharedLinearSamplerSlot.has_value() && *sharedLinearSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "BloomPass shared sampler slot must be non-zero"});
    }

    if (sharedLinearSamplerSlot.has_value()) {
        if (m_linearSamplerBinding.valid()) {
            ctx.binding().unregister(m_linearSamplerBinding);
            m_linearSamplerBinding = {};
        }
        m_linearSamplerSlot = *sharedLinearSamplerSlot;
    } else if (!m_linearSamplerBinding.valid()) {
        const rhi::SamplerHandle linearSampler =
            ctx.samplers().preset(rhi::SamplerPreset::LinearClamp);
        if (!linearSampler.valid()) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InitializationFailed,
                    core::ErrorStage::Capability,
                    "BloomPass failed to acquire LinearClamp sampler preset"});
        }
        auto reg = ctx.binding().registerSampler(linearSampler);
        if (!reg) {
            return std::unexpected(std::move(reg.error()));
        }
        m_linearSamplerBinding = reg->handle;
        m_linearSamplerSlot = reg->shaderIndex;
    }

    if (m_downPipeline.valid() && m_upPipeline.valid()) {
        return {};
    }

    auto downPso = prepareFullscreenPipeline(
        ctx,
        FullscreenPipelineDesc{"render_bloom.frag", rhi::Format::Rgba16Float, {}, "BloomDownPSO"});
    if (!downPso) {
        return std::unexpected(std::move(downPso.error()));
    }

    rhi::BlendState additive{};
    additive.enable = true;
    additive.srcColor = rhi::BlendFactor::One;
    additive.dstColor = rhi::BlendFactor::One;
    additive.colorOp = rhi::BlendOp::Add;
    additive.srcAlpha = rhi::BlendFactor::One;
    additive.dstAlpha = rhi::BlendFactor::One;
    additive.alphaOp = rhi::BlendOp::Add;

    auto upPso = prepareFullscreenPipeline(
        ctx,
        FullscreenPipelineDesc{
            "render_bloom.frag", rhi::Format::Rgba16Float, additive, "BloomUpPSO"});
    if (!upPso) {
        return std::unexpected(std::move(upPso.error()));
    }

    m_downPipeline = *downPso;
    m_upPipeline = *upPso;
    return {};
}

std::expected<BloomPassOutputs, core::Error> BloomPass::addToGraph(
    RenderGraph& graph, RgTexture hdrSource, const PostProcessSettings& settings) const {
    if (!settings.bloomEnabled || settings.bloomIntensity <= 0.0F) {
        return BloomPassOutputs{};
    }
    if (!m_downPipeline.valid() || !m_upPipeline.valid() || m_linearSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "BloomPass requires successful prepare before addToGraph"});
    }
    auto srcDesc = graph.textureDesc(hdrSource);
    if (!srcDesc || srcDesc->width == 0u || srcDesc->height == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "BloomPass requires a valid 2D HDR input texture"});
    }

    const std::uint32_t mipCount =
        computeMipCount({srcDesc->width, srcDesc->height}, settings.bloomMipCount);
    RgTextureDesc chainDesc{};
    chainDesc.type = rhi::ImageType::Image2D;
    chainDesc.format = rhi::Format::Rgba16Float;
    chainDesc.width = std::max(1u, srcDesc->width / 2u);
    chainDesc.height = std::max(1u, srcDesc->height / 2u);
    chainDesc.mipLevels = mipCount;
    chainDesc.arrayLayers = 1u;
    chainDesc.samples = rhi::SampleCount::Count1;

    RgTexture bloomTex = graph.createTexture("PostProcess.BloomChain", chainDesc);
    const rhi::PipelineHandle downPso = m_downPipeline;
    const rhi::PipelineHandle upPso = m_upPipeline;
    const std::uint32_t samplerSlot = m_linearSamplerSlot;
    const float threshold = settings.bloomThreshold;
    const float knee = settings.bloomKnee;

    // 1. Prefilter + progressive 13-tap downsample chain.
    for (std::uint32_t mip = 0u; mip < mipCount; ++mip) {
        struct DownData {
            RgSampledTexture source{};
        };
        const RgTexture prevTex = (mip == 0u) ? hdrSource : bloomTex;
        const std::uint32_t prevMip = (mip == 0u) ? 0u : (mip - 1u);
        const std::uint32_t dstW = std::max(1u, chainDesc.width >> mip);
        const std::uint32_t dstH = std::max(1u, chainDesc.height >> mip);
        const std::uint32_t mode = (mip == 0u) ? 0u : 1u;

        std::array<char, 32> label{'B', 'l', 'o', 'o', 'm', 'D', 'o', 'w', 'n', '.'};
        const auto res = std::to_chars(label.data() + 10, label.data() + label.size(), mip);
        const std::string_view passName(
            label.data(), static_cast<std::size_t>(res.ptr - label.data()));

        static_cast<void>(graph.addRasterPass<DownData>(
            RgName{passName},
            [&](RasterPassBuilder& b, DownData& d) {
                b.setDebugColor({0.95F, 0.72F, 0.25F, 1.0F});
                d.source = b.readTexture(
                    prevTex, rhi::ImageAspect::Color, RgSubresourceRange::mip(prevMip));
                bloomTex = b.writeColor(
                    0u,
                    bloomTex,
                    rhi::LoadOp::DontCare,
                    rhi::StoreOp::Store,
                    {},
                    RgSubresourceRange::mip(mip));
            },
            [downPso, samplerSlot, dstW, dstH, mode, threshold, knee](
                RasterContext& ctx, const DownData& d) {
                gpu::RenderBloomPushParams push{};
                push.sourceSlot = ctx.sampledSlot(d.source);
                push.samplerSlot = samplerSlot;
                push.dstWidth = dstW;
                push.dstHeight = dstH;
                push.mode = mode;
                push.threshold = threshold;
                push.knee = knee;
                push.filterRadius = 1.0F;
                ctx.bindPipeline(downPso);
                ctx.pushConstants(push);
                ctx.draw(3u);
            }));
    }

    // 2. Progressive 3x3 tent upsample with additive blending back down to mip 0.
    for (std::uint32_t i = mipCount - 1u; i > 0u; --i) {
        const std::uint32_t srcMip = i;
        const std::uint32_t dstMip = i - 1u;
        const std::uint32_t dstW = std::max(1u, chainDesc.width >> dstMip);
        const std::uint32_t dstH = std::max(1u, chainDesc.height >> dstMip);

        struct UpData {
            RgSampledTexture source{};
        };

        std::array<char, 32> label{'B', 'l', 'o', 'o', 'm', 'U', 'p', '.'};
        const auto res = std::to_chars(label.data() + 8, label.data() + label.size(), dstMip);
        const std::string_view passName(
            label.data(), static_cast<std::size_t>(res.ptr - label.data()));

        static_cast<void>(graph.addRasterPass<UpData>(
            RgName{passName},
            [&](RasterPassBuilder& b, UpData& d) {
                b.setDebugColor({0.95F, 0.85F, 0.38F, 1.0F});
                d.source = b.readTexture(
                    bloomTex, rhi::ImageAspect::Color, RgSubresourceRange::mip(srcMip));
                bloomTex = b.writeColor(
                    0u,
                    bloomTex,
                    rhi::LoadOp::Load,
                    rhi::StoreOp::Store,
                    {},
                    RgSubresourceRange::mip(dstMip));
            },
            [upPso, samplerSlot, dstW, dstH](RasterContext& ctx, const UpData& d) {
                gpu::RenderBloomPushParams push{};
                push.sourceSlot = ctx.sampledSlot(d.source);
                push.samplerSlot = samplerSlot;
                push.dstWidth = dstW;
                push.dstHeight = dstH;
                push.mode = 2u;
                push.threshold = 0.0F;
                push.knee = 0.0F;
                push.filterRadius = 1.0F;
                ctx.bindPipeline(upPso);
                ctx.pushConstants(push);
                ctx.draw(3u);
            }));
    }

    return BloomPassOutputs{bloomTex, mipCount};
}

std::expected<BloomPassOutputs, core::Error> BloomPass::addToGraph(
    RenderGraph& graph, FrameBlackboard& bb, const PostProcessSettings& settings) const {
    auto out = addToGraph(graph, bb.post.hdrSceneColor, settings);
    if (out) {
        bb.post.bloom = out->bloom;
    }
    return out;
}

void BloomPass::release(rhi::BindingSystem& binding) noexcept {
    if (m_linearSamplerBinding.valid()) {
        if (binding.resolve(m_linearSamplerBinding).has_value()) {
            binding.unregister(m_linearSamplerBinding);
        }
        m_linearSamplerBinding = {};
    }
    m_linearSamplerSlot = 0u;
    m_downPipeline = {};
    m_upPipeline = {};
}

} // namespace ar::render
