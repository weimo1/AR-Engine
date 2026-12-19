#include "passes/lighting/GtaoPass.h"
#include "passes/lighting/SurfaceReads.h"
#include "render/View.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/PassContext.h"

#include <utility>

#include "FrameGpu.h"
#include "params/LightingParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/FullscreenPipeline.h"
#include "passes/common/FullscreenInputs.h"

namespace ar::render {

std::expected<RgTexture, core::Error> GtaoPass::addToGraph(
    RenderGraph& graph, const GtaoInputs& inputs, const GtaoSettings& settings) const {
    if (!settings.enabled || settings.strength <= 0.0F) {
        return RgTexture{};
    }
    auto status = checkFullscreenEffect(
        graph, "GtaoPass", isPrepared(), m_bindingEpoch, inputs.bindingEpoch, settings);
    if (!status) {
        return std::unexpected(status.error());
    }
    RgTextureDesc depth{};
    PassInputValidator inputsCheck(graph, "GtaoPass");
    inputsCheck.image2D("depth", inputs.depth, rhi::Format::D32Sfloat, std::nullopt, true, &depth)
        .image2D(
            "normal",
            inputs.normal,
            rhi::Format::Rgba16Float,
            rhi::Extent2D{depth.width, depth.height})
        .bufferElements<gpu::FrameGpu>("cameraFrameBuffer", inputs.camera);
    if (auto ok = std::move(inputsCheck).finish(); !ok) {
        return std::unexpected(ok.error());
    }

    RgTextureDesc aoDesc{};
    aoDesc.format = rhi::Format::R8Unorm;
    aoDesc.width = depth.width;
    aoDesc.height = depth.height;
    const RgTexture rawTarget = graph.createTexture("PostProcess.GtaoRaw", aoDesc);
    const RgTexture filteredTarget = graph.createTexture("PostProcess.GtaoFiltered", aoDesc);

    GtaoDepthChain chain{};
    if (settings.depthMips) {
        auto result = m_depth.addToGraph(
            graph, inputs.depth, inputs.camera, settings.radiusMeters, settings.falloff);
        if (!result) {
            return std::unexpected(result.error());
        }
        chain = *result;
    }

    struct GtaoMainData {
        RgSampledTexture mipDepth{};
        detail::SurfaceReads surface{};
        float radiusMeters = 0.75F;
        float strength = 1.0F;
        float falloff = 0.65F;
        GtaoSampling sampling{};
    };

    RgTexture rawOut{};
    const rhi::PipelineHandle mainPso = settings.depthMips ? m_mipPipeline : m_mainPipeline;
    const auto mainPass = addCheckedRasterPass<GtaoMainData>(
        graph,
        "GtaoMain",
        [&](RasterPassBuilder& b, GtaoMainData& d) {
            b.setDebugColor({0.35F, 0.75F, 0.55F, 1.0F});
            d.surface =
                detail::SurfaceReads::declare(b, inputs.depth, inputs.normal, inputs.camera);
            if (chain.levels) {
                d.mipDepth = b.readTexture(chain.texture);
            }
            d.radiusMeters = settings.radiusMeters;
            d.strength = settings.strength;
            d.falloff = settings.falloff;
            d.sampling = settings.sampling;
            rawOut = b.writeColor(0u, rawTarget, rhi::LoadOp::DontCare, rhi::StoreOp::Store);
        },
        [mainPso, levels = chain.levels](RasterContext& ctx, const GtaoMainData& d) {
            const auto area = ctx.renderArea();
            gpu::RenderGtaoPushParams push{};
            d.surface.bind(ctx, push);
            if (levels) {
                push.mipDepthSlot = ctx.sampledSlot(d.mipDepth);
                push.maxDepthMip = levels - 1u;
            }
            push.outputWidth = area.extent.width;
            push.outputHeight = area.extent.height;
            push.radiusMeters = d.radiusMeters;
            push.strength = d.strength;
            push.falloff = d.falloff;
            switch (d.sampling) {
            case GtaoSampling::Baseline32:
                push.sliceCount = 4u;
                push.stepsPerSide = 4u;
                break;
            case GtaoSampling::Balanced18:
                push.sliceCount = 3u;
                push.stepsPerSide = 3u;
                break;
            case GtaoSampling::Radial16:
                push.sliceCount = 2u;
                push.stepsPerSide = 4u;
                break;
            }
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
            d.surface =
                detail::SurfaceReads::declare(b, inputs.depth, inputs.normal, inputs.camera);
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

    return filteredOut;
}

std::expected<void, core::Error> GtaoPass::prepare(PassPrepareContext& ctx) {
    GtaoDepthPass depth;
    if (auto ok = depth.prepare(ctx); !ok) {
        return ok;
    }
    constexpr auto ao = rhi::Format::R8Unorm;
    auto stages = prepareFullscreenStages(
        ctx,
        {
            {m_mainPipeline, {"render_gtao.frag", ao, {}, "GtaoMain"}},
            {m_mipPipeline, {"render_gtao_mips.frag", ao, {}, "GtaoMainMips"}},
            {m_blurPipeline, {"render_gtao_blur.frag", ao, {}, "GtaoBlur"}},
        });
    if (!stages) {
        return stages;
    }
    m_depth = std::move(depth);
    const auto* samplers = ctx.sharedSamplers();
    m_bindingEpoch = samplers && samplers->valid() ? samplers->bindingEpoch : 0u;
    return {};
}

void GtaoPass::release() noexcept {
    m_depth.release();
    m_mipPipeline = {};
    m_mainPipeline = {};
    m_blurPipeline = {};
    m_bindingEpoch = 0u;
}

} // namespace ar::render
