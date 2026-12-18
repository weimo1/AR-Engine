#include "passes/lighting/GtaoPass.h"
#include "passes/lighting/SurfaceReads.h"
#include "render/View.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/PassContext.h"

#include <string>
#include <utility>

#include "FrameGpu.h"
#include "params/LightingParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/FullscreenPipeline.h"
#include "passes/common/PassInputContracts.h"

namespace ar::render {

std::expected<void, core::Error> GtaoPass::prepare(PassPrepareContext& ctx) {
    FullscreenPipelineDesc mainDesc{};
    mainDesc.fragmentShader = "render_gtao.frag";
    mainDesc.colorFormat = rhi::Format::R8Unorm;
    mainDesc.debugName = "GtaoMain";
    auto mainPso = prepareFullscreenPipeline(ctx, mainDesc);
    if (!mainPso) {
        return std::unexpected(std::move(mainPso.error()));
    }
    FullscreenPipelineDesc blurDesc{};
    blurDesc.fragmentShader = "render_gtao_blur.frag";
    blurDesc.colorFormat = rhi::Format::R8Unorm;
    blurDesc.debugName = "GtaoBlur";
    auto blurPso = prepareFullscreenPipeline(ctx, blurDesc);
    if (!blurPso) {
        return std::unexpected(std::move(blurPso.error()));
    }
    m_mainPipeline = *mainPso;
    m_blurPipeline = *blurPso;
    m_bindingEpoch = (ctx.sharedSamplers() != nullptr && ctx.sharedSamplers()->valid())
                         ? ctx.sharedSamplers()->bindingEpoch
                         : 0u;
    return {};
}

std::expected<RgTexture, core::Error> GtaoPass::addToGraph(
    RenderGraph& graph, FrameBlackboard& bb, const PostProcessSettings& settings) const {
    if (!settings.gtaoEnabled || settings.gtaoStrength <= 0.0F) {
        return RgTexture{};
    }
    if (!isPrepared()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoPass requires successful prepare before addToGraph"});
    }
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    if (m_bindingEpoch != 0u && bb.samplers.bindingEpoch != m_bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoPass rejected stale or zero SharedSamplerSlots bindingEpoch " +
                    std::to_string(bb.samplers.bindingEpoch) + " (expected " +
                    std::to_string(m_bindingEpoch) + ")"});
    }
    if (!isValidPostProcessSettings(settings)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GtaoPass received invalid PostProcessSettings"});
    }

    constexpr std::string_view kPass = "GtaoPass";
    const auto depthDesc =
        requireImage2D(graph, kPass, "depth", bb.gbuffer.depth, rhi::Format::D32Sfloat);
    if (!depthDesc) {
        return std::unexpected(depthDesc.error());
    }
    const rhi::Extent2D extent{depthDesc->width, depthDesc->height};
    if (const auto ok = requireImage2D(
            graph, kPass, "normal", bb.gbuffer.normal, rhi::Format::Rgba16Float, extent);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok =
            requireBufferElements<gpu::FrameGpu>(graph, kPass, "frameCameraUbo", bb.frameCameraUbo);
        !ok) {
        return std::unexpected(ok.error());
    }

    RgTextureDesc aoDesc{};
    aoDesc.type = rhi::ImageType::Image2D;
    aoDesc.format = rhi::Format::R8Unorm;
    aoDesc.width = depthDesc->width;
    aoDesc.height = depthDesc->height;
    aoDesc.mipLevels = 1u;
    aoDesc.arrayLayers = 1u;
    aoDesc.samples = rhi::SampleCount::Count1;

    const RgTexture rawTarget = graph.createTexture("PostProcess.GtaoRaw", aoDesc);
    const RgTexture filteredTarget = graph.createTexture("PostProcess.GtaoFiltered", aoDesc);

    struct GtaoMainData {
        detail::SurfaceReads surface{};
        float radiusMeters = 0.75F;
        float strength = 1.0F;
        float falloff = 0.65F;
    };

    RgTexture rawOut{};
    const rhi::PipelineHandle mainPso = m_mainPipeline;
    const auto mainPass = addCheckedRasterPass<GtaoMainData>(
        graph,
        "GtaoMain",
        [&](RasterPassBuilder& b, GtaoMainData& d) {
            b.setDebugColor({0.35F, 0.75F, 0.55F, 1.0F});
            d.surface = detail::SurfaceReads::declare(b, bb.gbuffer, bb.frameCameraUbo);
            d.radiusMeters = settings.gtaoRadiusMeters;
            d.strength = settings.gtaoStrength;
            d.falloff = settings.gtaoFalloff;
            rawOut = b.writeColor(0u, rawTarget, rhi::LoadOp::DontCare, rhi::StoreOp::Store);
        },
        [mainPso](RasterContext& ctx, const GtaoMainData& d) {
            const auto area = ctx.renderArea();
            gpu::RenderGtaoPushParams push{};
            d.surface.bind(ctx, push);
            push.outputWidth = area.extent.width;
            push.outputHeight = area.extent.height;
            push.radiusMeters = d.radiusMeters;
            push.strength = d.strength;
            push.falloff = d.falloff;
            ctx.bindPipeline(mainPso);
            ctx.pushConstants(push);
            ctx.draw(3u);
        });
    if (!mainPass) {
        return std::unexpected(mainPass.error());
    }

    struct GtaoBlurData {
        RgSampledTexture rawAo{};
        detail::SurfaceReads surface{};
    };

    RgTexture filteredOut{};
    const rhi::PipelineHandle blurPso = m_blurPipeline;
    const auto blurPass = addCheckedRasterPass<GtaoBlurData>(
        graph,
        "GtaoBlur",
        [&](RasterPassBuilder& b, GtaoBlurData& d) {
            b.setDebugColor({0.45F, 0.85F, 0.65F, 1.0F});
            d.rawAo = b.readTexture(rawOut);
            d.surface = detail::SurfaceReads::declare(b, bb.gbuffer, bb.frameCameraUbo);
            filteredOut =
                b.writeColor(0u, filteredTarget, rhi::LoadOp::DontCare, rhi::StoreOp::Store);
        },
        [blurPso](RasterContext& ctx, const GtaoBlurData& d) {
            const auto area = ctx.renderArea();
            gpu::RenderGtaoBlurPushParams push{};
            push.rawAoSlot = ctx.sampledSlot(d.rawAo);
            d.surface.bind(ctx, push);
            push.outputWidth = area.extent.width;
            push.outputHeight = area.extent.height;
            ctx.bindPipeline(blurPso);
            ctx.pushConstants(push);
            ctx.draw(3u);
        });
    if (!blurPass) {
        return std::unexpected(blurPass.error());
    }

    bb.post.screenSpaceAo = filteredOut;
    return filteredOut;
}

void GtaoPass::release() noexcept {
    m_mainPipeline = {};
    m_blurPipeline = {};
    m_bindingEpoch = 0u;
}

} // namespace ar::render
