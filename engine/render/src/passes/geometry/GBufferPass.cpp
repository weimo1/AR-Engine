#include "passes/geometry/GBufferPass.h"

#include <array>
#include <span>
#include <string>
#include <utility>

#include "FrameGpu.h"
#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "TemporalGpu.h"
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
    std::optional<TextureTarget> motion{};

    [[nodiscard]] GBufferOutputs current() const noexcept {
        return GBufferOutputs{
            baseColor.current().rg(),
            normal.current().rg(),
            material.current().rg(),
            emissiveAo.current().rg(),
            depth.current().rg(),
            motion ? motion->current().rg() : RgTexture{}};
    }
};

[[nodiscard]] GBufferTargets createGBuffer(
    RenderContext& ctx,
    rhi::Extent2D extent,
    bool withMotion,
    std::optional<RgTexture> prepassDepth) {
    GBufferTargets targets{
        .baseColor = ctx.createTexture({"GBuffer.BaseColor", rhi::Format::Rgba8Unorm, extent}),
        .normal = ctx.createTexture({"GBuffer.Normal", rhi::Format::Rgba16Float, extent}),
        .material = ctx.createTexture({"GBuffer.Material", rhi::Format::Rg8Unorm, extent}),
        .emissiveAo = ctx.createTexture({"GBuffer.EmissiveAo", rhi::Format::Rgba16Float, extent}),
        .depth = prepassDepth.has_value()
                     ? ctx.borrowTarget(*prepassDepth)
                     : ctx.createTexture({"GBuffer.Depth", rhi::Format::D32Sfloat, extent}),
        .motion = std::nullopt,
    };
    if (withMotion) {
        targets.motion.emplace(
            ctx.createTexture({"GBuffer.Motion", rhi::Format::Rgba16Float, extent}));
    }
    return targets;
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

    // Prepare optional 5th MRT motion-vector pipeline when device color-attachment & RGBA16F
    // capabilities allow it; unsupported devices keep the 4-MRT path healthy and report explicit
    // capability diagnostics when motion vectors are requested.
    MotionVectorSupport motionSupport{};
    motionSupport.maxColorAttachments = ctx.caps().maxColorAttachments;
    rhi::PipelineHandle motionPipeline{};
    const auto rgba16Features = ctx.formatFeatures(rhi::Format::Rgba16Float);
    const bool rgba16Ok =
        (rgba16Features & rhi::FormatFeatures::ColorAttachment) != rhi::FormatFeatures::None &&
        (rgba16Features & rhi::FormatFeatures::Sampled) != rhi::FormatFeatures::None;
    if (ctx.caps().maxColorAttachments < 5u) {
        motionSupport.reason = "Device maxColorAttachments (" +
                               std::to_string(ctx.caps().maxColorAttachments) +
                               ") is below 5 required for GBuffer motion MRT";
    } else if (!rgba16Ok) {
        motionSupport.reason =
            "Device lacks RGBA16F ColorAttachment + SampledImage support for GBuffer motion MRT";
    } else {
        auto mVert = ctx.shaders().getOrLoad("render_scene_gbuffer_motion.vert");
        auto mFrag = ctx.shaders().getOrLoad("render_scene_gbuffer_motion.frag");
        if (!mVert) {
            motionSupport.reason =
                "Motion GBuffer vertex shader unavailable: " + mVert.error().message;
        } else if (!mFrag) {
            motionSupport.reason =
                "Motion GBuffer fragment shader unavailable: " + mFrag.error().message;
        } else {
            rhi::GraphicsPipelineDesc mDesc = desc;
            mDesc.vertexShader = *mVert;
            mDesc.fragmentShader = *mFrag;
            mDesc.colorFormatCount = 5u;
            mDesc.colorFormats[4] = rhi::Format::Rgba16Float;
            mDesc.debugName = "SceneGBufferMotion";
            auto mp = ctx.pipelines().getOrCreateGraphicsPipeline(mDesc);
            if (!mp) {
                motionSupport.reason =
                    "Motion GBuffer pipeline creation failed: " + mp.error().message;
            } else {
                motionPipeline = *mp;
                motionSupport.supported = true;
            }
        }
    }

    stagedSampler->commit();
    m_pipeline = *pipeline;
    m_motionPipeline = motionPipeline;
    m_motionSupport = std::move(motionSupport);
    m_maxIndirectDraws = ctx.caps().maxDrawIndirectCount;
    m_supportsIndirect = ctx.caps().supportsMultiDrawIndirect &&
                         ctx.caps().supportsMultiDrawIndirectCount &&
                         ctx.caps().supportsDrawIndirectFirstInstance;
    return {};
}

GBufferOutputs GBufferPass::render(
    RenderContext& ctx,
    const SceneGeometryInputs& inputs,
    rhi::Extent2D extent,
    std::optional<RgTexture> prepassDepth) const {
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

    const bool withMotion = inputs.temporalView.valid();
    if (withMotion) {
        if (!m_motionSupport.supported || !m_motionPipeline.valid()) {
            ctx.fail(
                core::Error{
                    core::ErrorCategory::RequestedApiUnsupported,
                    core::ErrorStage::Capability,
                    m_motionSupport.reason.empty() ? "GBuffer motion attachment is unavailable"
                                                   : m_motionSupport.reason});
            return {};
        }
        if (const auto ok = requireBufferElements<gpu::TemporalViewGpu>(
                ctx.graph(), kPass, "temporalView", inputs.temporalView);
            !ok) {
            ctx.fail(ok.error());
            return {};
        }
        const std::uint32_t requiredPrev = (std::max)(1u, inputs.prevTransformCount);
        if (const auto ok = requireBufferElements<gpu::InstancePrevTransformGpu>(
                ctx.graph(), kPass, "prevTransforms", inputs.prevTransforms, requiredPrev);
            !ok) {
            ctx.fail(ok.error());
            return {};
        }
    }

    const bool loadPrepassDepth = prepassDepth.has_value() && prepassDepth->valid();
    if (loadPrepassDepth) {
        const auto dDesc = ctx.graph().textureDesc(*prepassDepth);
        if (!dDesc || dDesc->format != rhi::Format::D32Sfloat || dDesc->width != extent.width ||
            dDesc->height != extent.height) {
            ctx.fail(makeContractError(
                kPass,
                "prepassDepth",
                "valid D32Sfloat texture matching GBuffer extent",
                "format or extent mismatch"));
            return {};
        }
    }

    auto targets =
        createGBuffer(ctx, extent, withMotion, loadPrepassDepth ? prepassDepth : std::nullopt);
    if (ctx.failed()) {
        return {};
    }

    const auto baseIntent = targets.baseColor.clear({{0.F, 0.F, 0.F, 0.F}});
    const auto normalIntent = targets.normal.clear({{0.F, 0.F, 0.F, 0.F}});
    const auto materialIntent = targets.material.clear({{0.F, 0.F, 0.F, 0.F}});
    const auto emissiveIntent = targets.emissiveAo.clear({{0.F, 0.F, 0.F, 1.F}});
    const auto depthIntent = targets.depth.clearReverseZ();
    std::optional<TextureWriteIntent> motionIntent;
    if (targets.motion.has_value()) {
        motionIntent.emplace(targets.motion->clear({{0.F, 0.F, 0.F, 0.F}}));
    }

    struct Data {
        RgVertexBuffer vertices;
        RgIndexBuffer indices;
        RgBufferRead instances, materials, frame;
        RgBufferRead temporalView, prevTransforms;
        GeometryDrawBindings draws;
        bool withMotion = false;
    };
    GBufferOutputs written{};
    const auto pipeline = withMotion ? m_motionPipeline : m_pipeline;
    const auto samplerSlot = m_sampler.slot();
    const auto passResult = addCheckedRasterPass<Data>(
        ctx.graph(),
        withMotion ? "GBufferMotion" : "GBuffer",
        [&](RasterPassBuilder& builder, Data& data) {
            data.withMotion = withMotion;
            data.vertices = builder.useVertexBuffer(inputs.vertices);
            data.indices = builder.useIndexBuffer(inputs.indices);
            data.instances = builder.readBuffer(inputs.instances, rhi::ShaderStage::Vertex);
            data.materials = builder.readBuffer(inputs.materials, rhi::ShaderStage::Fragment);
            data.frame = builder.readBuffer(inputs.frame, rhi::ShaderStage::Vertex);
            if (withMotion) {
                data.temporalView =
                    builder.readBuffer(inputs.temporalView, rhi::ShaderStage::Vertex);
                data.prevTransforms =
                    builder.readBuffer(inputs.prevTransforms, rhi::ShaderStage::Vertex);
            }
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
            if (motionIntent.has_value()) {
                written.motion = builder.writeColor(
                    4u,
                    motionIntent->currentRg(),
                    motionIntent->loadOp(),
                    rhi::StoreOp::Store,
                    motionIntent->clearColor());
            }
            written.depth = builder.writeDepth(
                depthIntent.currentRg(),
                loadPrepassDepth ? rhi::LoadOp::Load : rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearDepthStencilValue{depthIntent.clearDepthValue(), 0u});
        },
        [pipeline, samplerSlot](RasterContext& rc, const Data& data) {
            if (data.withMotion) {
                gpu::RenderGeometryMotionPushParams push{};
                push.instancesSlot = rc.bufferSlot(data.instances);
                push.materialsSlot = rc.bufferSlot(data.materials);
                push.frameSlot = rc.bufferSlot(data.frame);
                push.samplerSlot = samplerSlot;
                push.temporalViewSlot = rc.bufferSlot(data.temporalView);
                push.prevTransformsSlot = rc.bufferSlot(data.prevTransforms);
                if (rc.isBindingTraceActive()) [[unlikely]] {
                    BindingTracePassSnapshot snap{};
                    snap.passName = std::string(rc.passLabel());
                    snap.shaderId = "render_scene_gbuffer_motion.frag";
                    snap.variantLabel = "GBUFFER_MOTION";
                    snap.backend = rc.bindingBackend();
                    const auto bytes = std::as_bytes(std::span{&push, 1u});
                    snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
                    snap.bindings.reserve(6u);
                    snap.bindings.push_back(
                        rc.inspectBufferBinding(data.instances, "instancesSlot", "ReadBuffer"));
                    snap.bindings.push_back(
                        rc.inspectBufferBinding(data.materials, "materialsSlot", "ReadBuffer"));
                    snap.bindings.push_back(
                        rc.inspectBufferBinding(data.frame, "frameSlot", "ReadBuffer"));
                    snap.bindings.push_back(
                        rc.inspectSamplerBinding(samplerSlot, "samplerSlot", "Sampler"));
                    snap.bindings.push_back(rc.inspectBufferBinding(
                        data.temporalView, "temporalViewSlot", "ReadBuffer"));
                    snap.bindings.push_back(rc.inspectBufferBinding(
                        data.prevTransforms, "prevTransformsSlot", "ReadBuffer"));
                    rc.emitBindingTracePass(std::move(snap));
                }
                setFlippedYViewport(rc);
                rc.bindPipeline(pipeline);
                rc.bindVertexBuffer(0u, data.vertices);
                rc.bindIndexBuffer(data.indices);
                rc.pushConstants(push);
                recordGeometryDrawPlan(rc, data.draws);
                return;
            }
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
    if (motionIntent.has_value()) {
        motionIntent->commitVersion(written.motion);
    }
    return targets.current();
}

std::expected<GBufferOutputs, core::Error> GBufferPass::addToGraph(
    RenderGraph& graph,
    const SceneGeometryInputs& inputs,
    rhi::Extent2D extent,
    std::optional<RgTexture> prepassDepth) const {
    if (!m_pipeline.valid() || !m_sampler.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GBufferPass requires successful prepare"});
    }
    return buildEffect<GBufferOutputs>(graph, "GBufferPass", {}, [&](RenderContext& ctx) {
        return render(ctx, inputs, extent, prepassDepth);
    });
}

void GBufferPass::release(rhi::BindingSystem& binding) noexcept {
    m_sampler.release(binding);
    m_pipeline = {};
    m_motionPipeline = {};
    m_motionSupport = {};
}

} // namespace ar::render
