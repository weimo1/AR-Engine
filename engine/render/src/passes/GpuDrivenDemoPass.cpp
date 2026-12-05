#include "render/RenderPasses.h"

#include <algorithm>

namespace ar::render {
namespace {

struct GpuDrivenCullPushParams {
    std::uint32_t planesSlot = 0u;
    std::uint32_t objectsSlot = 0u;
    std::uint32_t commandsSlot = 0u;
    std::uint32_t countersSlot = 0u;
    std::uint32_t objectCount = 0u;
    std::uint32_t capacity = 0u;
};
static_assert(sizeof(GpuDrivenCullPushParams) == 24u);

} // namespace

std::expected<void, core::Error>
GpuDrivenDemoPass::prepare(PassPrepareContext& ctx, rhi::Format format) {
    auto cullShader = ctx.shaders().getOrLoad("render_gpu_driven_cull.comp");
    if (!cullShader) {
        return std::unexpected(cullShader.error());
    }
    auto vertex = ctx.shaders().getOrLoad("render_gpu_driven_draw.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = ctx.shaders().getOrLoad("render_gpu_driven_draw.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }

    rhi::ComputePipelineDesc cullDesc{};
    cullDesc.computeShader = *cullShader;
    cullDesc.debugName = "GpuDrivenDemoCull";
    auto cullPipeline = ctx.pipelines().getOrCreateComputePipeline(cullDesc);
    if (!cullPipeline) {
        return std::unexpected(cullPipeline.error());
    }

    rhi::GraphicsPipelineDesc drawDesc{};
    drawDesc.vertexShader = *vertex;
    drawDesc.fragmentShader = *fragment;
    drawDesc.vertexInput.bindings = {{0u, 12u, rhi::VertexInputRate::PerVertex}};
    drawDesc.vertexInput.attributes = {{0u, 0u, rhi::Format::Rgb32Float, 0u}};
    drawDesc.colorFormatCount = 1u;
    drawDesc.colorFormats[0] = format;
    drawDesc.raster.cullMode = rhi::CullMode::None;
    drawDesc.debugName = "GpuDrivenDemoDraw";
    auto drawPipeline = ctx.pipelines().getOrCreateGraphicsPipeline(drawDesc);
    if (!drawPipeline) {
        return std::unexpected(drawPipeline.error());
    }

    m_cullPipeline = *cullPipeline;
    m_drawPipeline = *drawPipeline;
    m_format = format;
    m_maxDrawsPerCall = maxDrawsPerIndirectCall(
        ctx.caps().supportsMultiDrawIndirect, ctx.caps().maxDrawIndirectCount);
    return {};
}

std::expected<RgTexture, core::Error> GpuDrivenDemoPass::addToGraph(
    RenderGraph& graph,
    const GpuDrivenDemoInputs& inputs,
    RgTexture output,
    rhi::ClearColorValue clear) const {
    if (!m_cullPipeline.valid() || !m_drawPipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GpuDrivenDemoPass requires prepare"});
    }
    const auto hasBytes = [&](RgBuffer b, std::uint64_t bytes) {
        auto n = graph.bufferSize(b);
        return n && *n >= bytes;
    };
    const auto target = graph.textureDesc(output);
    if (!target || target->format != m_format || target->width == 0u || target->height == 0u ||
        target->type != rhi::ImageType::Image2D || target->mipLevels != 1u ||
        target->arrayLayers != 1u || target->samples != rhi::SampleCount::Count1 ||
        inputs.capacity == 0u || !hasBytes(inputs.planes, 96u) ||
        !hasBytes(inputs.objects, std::uint64_t{inputs.objectCount} * 32u) ||
        !hasBytes(inputs.vertices, 12u)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GpuDrivenDemoPass invalid output or input buffers"});
    }

    const std::uint64_t commandBytes = (std::max)(16ull, 16ull * inputs.capacity);
    const RgBuffer commands =
        graph.createBuffer("GpuDrivenDemoCommands", RgBufferDesc{commandBytes});
    const RgBuffer counts = graph.createBuffer("GpuDrivenDemoCounts", RgBufferDesc{8u});

    struct ClearData {
        RgTransferBuffer commands;
        RgTransferBuffer counts;
    };
    RgBuffer clearedCommands{};
    RgBuffer clearedCounts{};
    static_cast<void>(graph.addTransferPass<ClearData>(
        "GpuDrivenDemoClear",
        [&](TransferPassBuilder& b, ClearData& d) {
            auto cw = b.writeBuffer(commands);
            clearedCommands = cw.buffer;
            d.commands = cw.token;
            auto nw = b.writeBuffer(counts);
            clearedCounts = nw.buffer;
            d.counts = nw.token;
        },
        [commandBytes](TransferContext& ctx, const ClearData& d) {
            ctx.fillBuffer(d.commands, 0u, commandBytes, 0u);
            ctx.fillBuffer(d.counts, 0u, 8u, 0u);
        }));

    struct CullData {
        RgBufferRead planes;
        RgBufferRead objects;
        RgBufferWrite commands;
        RgBufferWrite counts;
    };
    RgBuffer culledCommands{};
    const rhi::PipelineHandle cullPipeline = m_cullPipeline;
    static_cast<void>(graph.addComputePass<CullData>(
        "GpuDrivenDemoCull",
        [&](ComputePassBuilder& b, CullData& d) {
            d.planes = b.readBuffer(inputs.planes);
            d.objects = b.readBuffer(inputs.objects);
            auto cw = b.readWriteBuffer(clearedCommands);
            d.commands = cw.token;
            culledCommands = cw.buffer;
            auto nw = b.readWriteBuffer(clearedCounts);
            d.counts = nw.token;
        },
        [cullPipeline, inputs](ComputeContext& ctx, const CullData& d) {
            GpuDrivenCullPushParams push{};
            push.planesSlot = ctx.bufferSlot(d.planes);
            push.objectsSlot = ctx.bufferSlot(d.objects);
            push.commandsSlot = ctx.bufferSlot(d.commands);
            push.countersSlot = ctx.bufferSlot(d.counts);
            push.objectCount = inputs.objectCount;
            push.capacity = inputs.capacity;
            ctx.bindPipeline(cullPipeline);
            ctx.pushConstants(push);
            if (inputs.objectCount != 0u) {
                ctx.dispatchThreads(inputs.objectCount, 1u, 1u, 64u);
            }
        }));

    struct DrawData {
        RgVertexBuffer vertices;
        RgIndirectBuffer commands;
    };
    const rhi::PipelineHandle drawPipeline = m_drawPipeline;
    const rhi::Extent2D extent{target->width, target->height};
    const std::uint32_t capacity = inputs.capacity;
    const std::uint32_t maxDrawsPerCall = (std::max)(1u, m_maxDrawsPerCall);
    static_cast<void>(graph.addRasterPass<DrawData>(
        "GpuDrivenDemoDraw",
        [&](RasterPassBuilder& b, DrawData& d) {
            d.vertices = b.useVertexBuffer(inputs.vertices);
            d.commands = b.useIndirectBuffer(culledCommands);
            output = b.writeColor(0u, output, rhi::LoadOp::Clear, rhi::StoreOp::Store, clear);
        },
        [drawPipeline, extent, capacity, maxDrawsPerCall](RasterContext& ctx, const DrawData& d) {
            ctx.setViewport({0.F, 0.F, float(extent.width), float(extent.height), 0.F, 1.F});
            ctx.bindPipeline(drawPipeline);
            ctx.bindVertexBuffer(0u, d.vertices);
            for (std::uint32_t first = 0u; first < capacity;) {
                const std::uint32_t batch = (std::min)(maxDrawsPerCall, capacity - first);
                ctx.drawIndirect(d.commands, std::uint64_t{first} * 16u, batch, 16u);
                first += batch;
            }
        }));
    return output;
}

} // namespace ar::render
