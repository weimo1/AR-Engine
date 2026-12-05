#include "render/RenderPasses.h"

#include <utility>

#include "PushConstants.h"
#include "rhi/Pipeline.h"
#include "rhi/Sampler.h"

namespace ar::render {

std::expected<void, core::Error> FxaaPass::prepare(
    PassPrepareContext& ctx,
    rhi::Format outputFormat,
    std::optional<std::uint32_t> sharedLinearSamplerSlot) {
    if (outputFormat == rhi::Format::Undefined) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "FxaaPass::prepare requires a valid output color format"});
    }
    if (!sharedLinearSamplerSlot.has_value() && ctx.sharedSamplers() != nullptr &&
        ctx.sharedSamplers()->valid()) {
        sharedLinearSamplerSlot = ctx.sharedSamplers()->linearClamp;
    }
    if (sharedLinearSamplerSlot.has_value() && *sharedLinearSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "FxaaPass shared sampler slot must be non-zero"});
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
                    "FxaaPass failed to acquire LinearClamp sampler preset"});
        }
        auto reg = ctx.binding().registerSampler(linearSampler);
        if (!reg) {
            return std::unexpected(std::move(reg.error()));
        }
        m_linearSamplerBinding = reg->handle;
        m_linearSamplerSlot = reg->shaderIndex;
    }

    if (m_pipeline.valid() && m_preparedFormat == outputFormat) {
        return {};
    }

    auto pso = prepareFullscreenPipeline(
        ctx, FullscreenPipelineDesc{"render_fxaa.frag", outputFormat, {}, "FxaaPassPSO"});
    if (!pso) {
        return std::unexpected(std::move(pso.error()));
    }

    m_pipeline = *pso;
    m_preparedFormat = outputFormat;
    return {};
}

RgTexture
FxaaPass::addToGraph(RenderGraph& graph, RgTexture ldrSource, RgTexture outputTarget) const {
    struct PassData {
        RgSampledTexture source{};
    };

    const rhi::PipelineHandle pso = m_pipeline;
    const std::uint32_t samplerSlot = m_linearSamplerSlot;
    RgTexture outTex{};
    static_cast<void>(graph.addRasterPass<PassData>(
        RgName{"FxaaPass"},
        [&](RasterPassBuilder& b, PassData& d) {
            b.setDebugColor({0.35F, 0.78F, 0.65F, 1.0F});
            d.source = b.readTexture(ldrSource);
            outTex = b.writeColor(0u, outputTarget, rhi::LoadOp::DontCare, rhi::StoreOp::Store);
        },
        [pso, samplerSlot](RasterContext& ctx, const PassData& d) {
            const rhi::Extent2D ext = ctx.renderExtent();
            gpu::RenderFxaaPushParams push{};
            push.sourceSlot = ctx.sampledSlot(d.source);
            push.samplerSlot = samplerSlot;
            push.outputWidth = ext.width;
            push.outputHeight = ext.height;
            push.contrastThreshold = 0.0312F;
            push.relativeThreshold = 0.125F;
            push.subpixelQuality = 0.75F;
            ctx.bindPipeline(pso);
            ctx.pushConstants(push);
            ctx.draw(3u);
        }));
    return outTex;
}

void FxaaPass::release(rhi::BindingSystem& binding) noexcept {
    if (m_linearSamplerBinding.valid()) {
        if (binding.resolve(m_linearSamplerBinding).has_value()) {
            binding.unregister(m_linearSamplerBinding);
        }
        m_linearSamplerBinding = {};
    }
    m_linearSamplerSlot = 0u;
    m_pipeline = {};
    m_preparedFormat = rhi::Format::Undefined;
}

} // namespace ar::render
