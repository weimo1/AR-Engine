#include "passes/geometry/DepthPrepassPass.h"

#include <span>
#include <string>
#include <utility>

#include "FrameGpu.h"
#include "params/GeometryParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/PassInputContracts.h"
#include "passes/common/RasterViewport.h"
#include "passes/geometry/GeometryDrawPlan.h"

namespace ar::render {

std::expected<void, core::Error>
DepthPrepassPass::prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedSamplerSlot) {
    auto stagedSampler = m_sampler.stage(
        ctx,
        "DepthPrepassPass",
        rhi::SamplerPreset::LinearAnisoRepeat,
        &SharedSamplerSlots::materialRepeat,
        sharedSamplerSlot);
    if (!stagedSampler) {
        return std::unexpected(std::move(stagedSampler.error()));
    }

    auto vertex = ctx.shaders().getOrLoad("render_scene_depth_prepass.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = ctx.shaders().getOrLoad("render_scene_depth_prepass.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }

    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vertex;
    desc.fragmentShader = *fragment;
    desc.vertexInput = packedPositionUvVertexInput();
    desc.colorFormatCount = 0u;
    desc.depthFormat = rhi::Format::D32Sfloat;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.depthStencil = {true, true, rhi::CompareOp::GreaterOrEqual};
    desc.debugName = "SceneDepthPrepass";
    auto pipeline = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }

    stagedSampler->commit();
    m_pipeline = *pipeline;
    m_maxIndirectDraws = ctx.caps().maxDrawIndirectCount;
    m_supportsIndirect = ctx.caps().supportsMultiDrawIndirect &&
                         ctx.caps().supportsMultiDrawIndirectCount &&
                         ctx.caps().supportsDrawIndirectFirstInstance;
    return {};
}

RgTexture DepthPrepassPass::render(
    RenderContext& ctx,
    const SceneGeometryInputs& inputs,
    rhi::Extent2D extent,
    std::string_view passLabel) const {
    if (ctx.failed()) {
        return {};
    }
    constexpr std::string_view kPass = "DepthPrepassPass";
    if (!m_pipeline.valid()) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "DepthPrepassPass requires successful prepare"});
        return {};
    }
    if (const auto ok = requireNonEmptyExtent(kPass, "extent", extent); !ok) {
        ctx.fail(ok.error());
        return {};
    }
    if (const auto ok =
            requireBufferElements<gpu::FrameGpu>(ctx.graph(), kPass, "frame", inputs.frame);
        !ok) {
        ctx.fail(ok.error());
        return {};
    }
    auto drawPlan = buildGeometryDrawPlan(
        ctx.graph(),
        kPass,
        inputs,
        IndirectDrawCaps{m_supportsIndirect, m_maxIndirectDraws},
        GeometryDrawOptions{.requireMaterials = true});
    if (!drawPlan) {
        ctx.fail(std::move(drawPlan.error()));
        return {};
    }

    auto depthTarget = ctx.createTexture({"GBuffer.Depth", rhi::Format::D32Sfloat, extent});
    if (ctx.failed()) {
        return {};
    }
    const auto depthIntent = depthTarget.clearReverseZ();

    struct Data {
        RgVertexBuffer vertices;
        RgIndexBuffer indices;
        RgBufferRead instances, materials, frame;
        GeometryDrawBindings draws;
    };

    RgTexture writtenDepth{};
    const auto pipeline = m_pipeline;
    const auto samplerSlot = m_sampler.slot();
    const auto passResult = addCheckedRasterPass<Data>(
        ctx.graph(),
        passLabel.empty() ? std::string_view{"DepthPrepass"} : passLabel,
        [&](RasterPassBuilder& builder, Data& data) {
            data.vertices = builder.useVertexBuffer(inputs.vertices);
            data.indices = builder.useIndexBuffer(inputs.indices);
            data.instances = builder.readBuffer(inputs.instances, rhi::ShaderStage::Vertex);
            data.materials = builder.readBuffer(inputs.materials, rhi::ShaderStage::Fragment);
            data.frame = builder.readBuffer(inputs.frame, rhi::ShaderStage::Vertex);
            builder.readBindlessGroup(inputs.materialTextures);
            data.draws = declareGeometryDrawPlan(builder, *drawPlan);
            writtenDepth = builder.writeDepth(
                depthIntent.currentRg(),
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearDepthStencilValue{depthIntent.clearDepthValue(), 0u});
        },
        [pipeline, samplerSlot](RasterContext& rc, const Data& data) {
            gpu::RenderGeometryPushParams push{};
            push.instancesSlot = rc.bufferSlot(data.instances);
            push.materialsSlot = rc.bufferSlot(data.materials);
            push.frameSlot = rc.bufferSlot(data.frame);
            push.samplerSlot = samplerSlot;
            if (rc.isBindingTraceActive()) [[unlikely]] {
                BindingTracePassSnapshot snap{};
                snap.passName = std::string(rc.passLabel());
                snap.shaderId = "render_scene_depth_prepass.frag";
                snap.variantLabel = "DEPTH_PREPASS";
                snap.backend = rc.bindingBackend();
                const auto bytes = std::as_bytes(std::span{&push, 1u});
                snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
                snap.bindings.reserve(4u);
                snap.bindings.push_back(
                    rc.inspectBufferBinding(data.instances, "instancesSlot", "ReadBuffer"));
                snap.bindings.push_back(
                    rc.inspectBufferBinding(data.materials, "materialsSlot", "ReadBuffer"));
                snap.bindings.push_back(
                    rc.inspectBufferBinding(data.frame, "frameSlot", "ReadBuffer"));
                snap.bindings.push_back(
                    rc.inspectSamplerBinding(samplerSlot, "samplerSlot", "Sampler"));
                rc.emitBindingTracePass(std::move(snap));
            }
            rc.bindPipeline(pipeline);
            rc.pushConstants(push);
            setFlippedYViewport(rc);
            rc.bindVertexBuffer(0u, data.vertices);
            rc.bindIndexBuffer(data.indices);
            recordGeometryDrawPlan(rc, data.draws);
        });
    if (!passResult) {
        ctx.fail(passResult.error());
        return {};
    }
    depthIntent.commitVersion(writtenDepth);
    return writtenDepth;
}

std::expected<RgTexture, core::Error> DepthPrepassPass::addToGraph(
    RenderGraph& graph,
    const SceneGeometryInputs& inputs,
    rhi::Extent2D extent,
    std::string_view passLabel) const {
    return buildEffect<RgTexture>(graph, "DepthPrepassPass", {}, [&](RenderContext& ctx) {
        return render(ctx, inputs, extent, passLabel);
    });
}

void DepthPrepassPass::release(rhi::BindingSystem& binding) noexcept {
    m_sampler.release(binding);
    m_pipeline = {};
    m_maxIndirectDraws = 0u;
    m_supportsIndirect = false;
}

} // namespace ar::render
