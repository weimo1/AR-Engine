#include "passes/postprocess/TemporalHistoryExportPass.h"

#include <span>

#include "FrameGpu.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderTemporalHistoryDepthPushParams> {
    using Push = gpu::RenderTemporalHistoryDepthPushParams;
    static constexpr std::string_view kDefaultLabel = "ExportHistoryDepth";
    static constexpr std::array<float, 4> kDefaultDebugColor{0.34F, 0.72F, 0.86F, 1.0F};
    static constexpr std::array<ShaderSlotSpec<Push>, 2> kSlots = {
        depthSlot(&Push::depthSlot, "depthSlot"),
        bufferSlot<gpu::FrameGpu>(&Push::frameSlot, "frameSlot"),
    };
};

std::expected<void, core::Error> TemporalHistoryExportPass::prepare(PassPrepareContext& context) {
    FullscreenProgram<gpu::RenderTemporalHistoryDepthPushParams> nextDepth{};
    if (auto ok = prepareFullscreenStages(
            context,
            {nextDepth.stage("render_temporal_history_depth.frag", rhi::Format::R32Float)});
        !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    m_depthLinearize = std::move(nextDepth);
    return {};
}

void TemporalHistoryExportPass::release() noexcept {
    m_depthLinearize.reset();
}

std::expected<TemporalHistoryExportOutputs, core::Error> TemporalHistoryExportPass::addToGraph(
    RenderGraph& graph, const TemporalHistoryExportInputs& inputs) const {
    TemporalHistoryExportOutputs out{};

    if (inputs.writeHdrHistory.has_value() && inputs.writeHdrHistory->valid() &&
        inputs.hdrSceneColor.valid()) {
        struct CopyHdrData {
            RgTransferTexture src;
            RgTransferTexture dst;
        };
        RgTexture exportedHdr{};
        const rhi::Extent2D ext = inputs.extent;
        auto added = addCheckedTransferPass<CopyHdrData>(
            graph,
            "ExportHistoryHdr",
            [&](TransferPassBuilder& b, CopyHdrData& d) {
                d.src = b.readTexture(inputs.hdrSceneColor);
                const auto wr = b.writeTexture(*inputs.writeHdrHistory);
                d.dst = wr.token;
                exportedHdr = wr.texture;
            },
            [ext](TransferContext& ctx, const CopyHdrData& d) {
                const rhi::ImageCopyRegion reg{
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {ext.width, ext.height, 1u}};
                ctx.copyImage(d.src, d.dst, std::span{&reg, 1u});
            });
        if (!added) {
            return std::unexpected(std::move(added.error()));
        }
        out.historyHdr = exportedHdr;
        out.wroteHistoryImages = true;
    }

    if (inputs.writeDepthHistory.has_value() && inputs.writeDepthHistory->valid() &&
        inputs.mainDepth.valid() && m_depthLinearize.valid()) {
        auto depthExport = buildEffect<Texture>(
            graph, "ExportHistoryDepth", inputs.samplers, [&](RenderContext& ctx) {
                auto dst = ctx.borrowTarget(*inputs.writeDepthHistory);
                auto step = ctx.fullscreen(m_depthLinearize);
                gpu::RenderTemporalHistoryDepthPushParams params{};
                step.bindDepth(
                    &gpu::RenderTemporalHistoryDepthPushParams::depthSlot,
                    ctx.texture(inputs.mainDepth));
                step.bindBuffer(
                    &gpu::RenderTemporalHistoryDepthPushParams::frameSlot,
                    ctx.buffer(inputs.cameraFrameBuffer));
                step.pushConstants(params);
                step.drawTo(dst.overwrite());
                return dst.current();
            });
        if (!depthExport) {
            return std::unexpected(std::move(depthExport.error()));
        }
        out.historyDepth = depthExport->rg();
        out.wroteHistoryImages = true;
    }

    return out;
}

} // namespace ar::render
