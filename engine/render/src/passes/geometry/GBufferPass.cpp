#include "passes/geometry/GBufferPass.h"

#include <array>
#include <span>
#include <string>
#include <utility>

#include "FrameGpu.h"
#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "params/GeometryParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/PassInputContracts.h"
#include "passes/common/RasterViewport.h"
#include "passes/geometry/GeometryDrawPlan.h"

namespace ar::render {

namespace {

struct GBufferTargets {
    TextureTarget baseColor{};
    TextureTarget normal{};
    TextureTarget material{};
    TextureTarget emissiveAo{};
    TextureTarget depth{};

    [[nodiscard]] GBufferOutputs current() const noexcept {
        return GBufferOutputs{
            baseColor.current().rg(),
            normal.current().rg(),
            material.current().rg(),
            emissiveAo.current().rg(),
            depth.current().rg()};
    }
};

[[nodiscard]] GBufferTargets createGBuffer(RenderContext& ctx, rhi::Extent2D extent) {
    return GBufferTargets{
        .baseColor = ctx.createTexture({"GBuffer.BaseColor", rhi::Format::Rgba8Unorm, extent}),
        .normal = ctx.createTexture({"GBuffer.Normal", rhi::Format::Rgba16Float, extent}),
        .material = ctx.createTexture({"GBuffer.Material", rhi::Format::Rg8Unorm, extent}),
        .emissiveAo = ctx.createTexture({"GBuffer.EmissiveAo", rhi::Format::Rgba16Float, extent}),
        .depth = ctx.createTexture({"GBuffer.Depth", rhi::Format::D32Sfloat, extent}),
    };
}

} // namespace

std::expected<void, core::Error>
GBufferPass::prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedSamplerSlot) {
    auto stagedSampler = m_sampler.stage(
        ctx,
        "GBufferPass",
        rhi::SamplerPreset::LinearAnisoRepeat,
        &SharedSamplerSlots::materialRepeat,
        sharedSamplerSlot);
    if (!stagedSampler) {
        return std::unexpected(std::move(stagedSampler.error()));
    }

    auto vertex = ctx.shaders().getOrLoad("render_scene_gbuffer.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = ctx.shaders().getOrLoad("render_scene_gbuffer.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }

    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vertex;
    desc.fragmentShader = *fragment;
    desc.vertexInput = packedStaticVertexInput();
    desc.colorFormatCount = 4u;
    desc.colorFormats[0] = rhi::Format::Rgba8Unorm;
    desc.colorFormats[1] = rhi::Format::Rgba16Float;
    desc.colorFormats[2] = rhi::Format::Rg8Unorm;
    desc.colorFormats[3] = rhi::Format::Rgba16Float;
    desc.depthFormat = rhi::Format::D32Sfloat;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.depthStencil = {true, true, rhi::CompareOp::GreaterOrEqual};
    desc.debugName = "SceneGBuffer";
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

GBufferOutputs GBufferPass::render(
    RenderContext& ctx, const SceneGeometryInputs& inputs, rhi::Extent2D extent) const {
    if (ctx.failed()) {
        return {};
    }
    constexpr std::string_view kPass = "GBufferPass";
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

    auto targets = createGBuffer(ctx, extent);
    if (ctx.failed()) {
        return {};
    }

    const auto baseIntent = targets.baseColor.clear({{0.F, 0.F, 0.F, 0.F}});
    const auto normalIntent = targets.normal.clear({{0.F, 0.F, 0.F, 0.F}});
    const auto materialIntent = targets.material.clear({{0.F, 0.F, 0.F, 0.F}});
    const auto emissiveIntent = targets.emissiveAo.clear({{0.F, 0.F, 0.F, 1.F}});
    const auto depthIntent = targets.depth.clearReverseZ();

    struct Data {
        RgVertexBuffer vertices;
        RgIndexBuffer indices;
        RgBufferRead instances, materials, frame;
        GeometryDrawBindings draws;
    };
    GBufferOutputs written{};
    const auto pipeline = m_pipeline;
    const auto samplerSlot = m_sampler.slot();
    const auto passResult = addCheckedRasterPass<Data>(
        ctx.graph(),
        "GBuffer",
        [&](RasterPassBuilder& builder, Data& data) {
            data.vertices = builder.useVertexBuffer(inputs.vertices);
            data.indices = builder.useIndexBuffer(inputs.indices);
            data.instances = builder.readBuffer(inputs.instances, rhi::ShaderStage::Vertex);
            data.materials = builder.readBuffer(inputs.materials, rhi::ShaderStage::Fragment);
            data.frame = builder.readBuffer(inputs.frame, rhi::ShaderStage::Vertex);
            builder.readBindlessGroup(inputs.materialTextures);
            data.draws = declareGeometryDrawPlan(builder, *drawPlan);
            written.baseColor = builder.writeColor(
                0u,
                baseIntent.currentRg(),
                baseIntent.loadOp(),
                rhi::StoreOp::Store,
                baseIntent.clearColor());
            written.normal = builder.writeColor(
                1u,
                normalIntent.currentRg(),
                normalIntent.loadOp(),
                rhi::StoreOp::Store,
                normalIntent.clearColor());
            written.material = builder.writeColor(
                2u,
                materialIntent.currentRg(),
                materialIntent.loadOp(),
                rhi::StoreOp::Store,
                materialIntent.clearColor());
            written.emissiveAo = builder.writeColor(
                3u,
                emissiveIntent.currentRg(),
                emissiveIntent.loadOp(),
                rhi::StoreOp::Store,
                emissiveIntent.clearColor());
            written.depth = builder.writeDepth(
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
                snap.shaderId = "render_scene_gbuffer.frag";
                snap.variantLabel = "GBUFFER";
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
            // FrameGpu uses the existing unflipped GBuffer projection. Preserve the project's
            // negative-height viewport convention at this raster boundary.
            setFlippedYViewport(rc);
            rc.bindPipeline(pipeline);
            rc.bindVertexBuffer(0u, data.vertices);
            rc.bindIndexBuffer(data.indices);
            rc.pushConstants(push);
            recordGeometryDrawPlan(rc, data.draws);
        });
    if (!passResult) {
        ctx.fail(passResult.error());
        return {};
    }
    baseIntent.commitVersion(written.baseColor);
    normalIntent.commitVersion(written.normal);
    materialIntent.commitVersion(written.material);
    emissiveIntent.commitVersion(written.emissiveAo);
    depthIntent.commitVersion(written.depth);
    return targets.current();
}

std::expected<GBufferOutputs, core::Error> GBufferPass::addToGraph(
    RenderGraph& graph, const SceneGeometryInputs& inputs, rhi::Extent2D extent) const {
    if (!m_pipeline.valid() || !m_sampler.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GBufferPass requires successful prepare"});
    }
    return buildEffect<GBufferOutputs>(
        graph, "GBufferPass", {}, [&](RenderContext& ctx) { return render(ctx, inputs, extent); });
}

void GBufferPass::release(rhi::BindingSystem& binding) noexcept {
    m_sampler.release(binding);
    m_pipeline = {};
}

} // namespace ar::render
