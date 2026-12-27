#include "passes/transparency/OitPasses.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <tuple>

#include "params/TransparencyParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/FullscreenPass.h"
#include "passes/common/FullscreenPipeline.h"
#include "passes/common/PassInputContracts.h"
#include "passes/common/RasterViewport.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "passes/transparency/TransparentBindings.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

OitSupport evaluateOitSupport(const rhi::DeviceCaps& caps) {
    if (!caps.supportsIndependentBlend) {
        return OitSupport{false, "Weighted Blended OIT requires Vulkan independentBlend feature"};
    }
    const auto required = rhi::FormatFeatures::ColorAttachment |
                          rhi::FormatFeatures::ColorAttachmentBlend | rhi::FormatFeatures::Sampled;
    const auto hasFeatures = [&](rhi::Format format) noexcept {
        const auto idx = static_cast<std::size_t>(format);
        if (idx >= caps.formatFeatures.size()) {
            return false;
        }
        return (caps.formatFeatures[idx] & required) == required;
    };
    if (!hasFeatures(rhi::Format::Rgba16Float)) {
        return OitSupport{
            false,
            "Weighted Blended OIT requires RGBA16F color attachment, blend, and sampled format "
            "support"};
    }
    if (!hasFeatures(rhi::Format::R16Float)) {
        return OitSupport{
            false,
            "Weighted Blended OIT requires R16F color attachment, blend, and sampled format "
            "support"};
    }
    return OitSupport{true, {}};
}

std::expected<void, core::Error> OitAccumulationPass::prepare(
    PassPrepareContext& ctx, std::optional<std::array<std::uint32_t, 3>> sharedSamplerSlots) {
    const OitSupport support = evaluateOitSupport(ctx.caps());
    if (!support.supported) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason});
    }
    if (!sharedSamplerSlots.has_value() && ctx.sharedSamplers() != nullptr &&
        ctx.sharedSamplers()->valid()) {
        sharedSamplerSlots = std::array<std::uint32_t, 3>{
            ctx.sharedSamplers()->materialRepeat,
            ctx.sharedSamplers()->linearMipClamp,
            ctx.sharedSamplers()->shadowComparison};
    }
    if (sharedSamplerSlots.has_value() &&
        ((*sharedSamplerSlots)[0] == 0u || (*sharedSamplerSlots)[1] == 0u ||
         (*sharedSamplerSlots)[2] == 0u)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "OitAccumulationPass shared sampler slots must be non-zero"});
    }

    auto vertex = ctx.shaders().getOrLoad("render_scene_transparent.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = ctx.shaders().getOrLoad("render_scene_oit_accum.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }

    rhi::GraphicsPipelineDesc baseDesc{};
    baseDesc.vertexShader = *vertex;
    baseDesc.fragmentShader = *fragment;
    baseDesc.vertexInput = packedStaticVertexInput();
    // Attachment 0 (Accum RGBA16F, 8 B/px) + Attachment 1 (Revealage R16F, 2 B/px) = 10 B/px
    // (44% lower memory/bandwidth than RGBA32F+R16F and broadly supports hardware blending).
    // Paired with the 512.0 per-fragment headroom budget in transparent.glsl, RGBA16F
    // accumulates up to 127 overlapping peak-HDR layers safely below 65504.
    baseDesc.colorFormatCount = 2u;
    baseDesc.colorFormats[0] = rhi::Format::Rgba16Float;
    baseDesc.colorFormats[1] = rhi::Format::R16Float;
    // Attachment 0 (Accum RGBA16F): additive accumulation ONE / ONE.
    baseDesc.colorBlends[0] = kAdditiveBlend;
    // Attachment 1 (Revealage R16F): multiplicative product ZERO / ONE_MINUS_SRC_COLOR.
    baseDesc.colorBlends[1] = rhi::BlendState{
        true,
        rhi::BlendFactor::Zero,
        rhi::BlendFactor::OneMinusSrcColor,
        rhi::BlendOp::Add,
        rhi::BlendFactor::Zero,
        rhi::BlendFactor::OneMinusSrcColor,
        rhi::BlendOp::Add,
        0x1u};
    baseDesc.depthFormat = rhi::Format::D32Sfloat;
    baseDesc.depthStencil = {true, false, rhi::CompareOp::GreaterOrEqual};

    std::array<rhi::PipelineHandle, 3> createdPipelines{};
    const std::array<std::tuple<rhi::CullMode, rhi::FrontFace, const char*>, 3> variants{{
        {rhi::CullMode::Back, rhi::FrontFace::CounterClockwise, "OitAccumCcw"},
        {rhi::CullMode::Back, rhi::FrontFace::Clockwise, "OitAccumCw"},
        {rhi::CullMode::None, rhi::FrontFace::CounterClockwise, "OitAccumDoubleSided"},
    }};
    for (std::size_t i = 0u; i < variants.size(); ++i) {
        rhi::GraphicsPipelineDesc desc = baseDesc;
        desc.raster.cullMode = std::get<0>(variants[i]);
        desc.raster.frontFace = std::get<1>(variants[i]);
        desc.debugName = std::get<2>(variants[i]);
        auto pso = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
        if (!pso) {
            return std::unexpected(pso.error());
        }
        createdPipelines[i] = *pso;
    }

    if (sharedSamplerSlots.has_value()) {
        for (auto& handle : m_samplers) {
            if (handle.valid()) {
                ctx.binding().unregister(handle);
                handle = {};
            }
        }
        m_samplerSlots = *sharedSamplerSlots;
    } else if (!m_samplers[0].valid()) {
        rhi::SamplerDesc shadow{};
        const auto filtering =
            ctx.formatFeatures(rhi::Format::D32Sfloat) & rhi::FormatFeatures::SampledLinearFilter;
        shadow.magFilter = shadow.minFilter =
            filtering != rhi::FormatFeatures::None ? rhi::Filter::Linear : rhi::Filter::Nearest;
        shadow.mipmapMode = rhi::SamplerMipmapMode::Nearest;
        shadow.addressU = shadow.addressV = shadow.addressW =
            rhi::SamplerAddressMode::ClampToBorder;
        shadow.borderColor = rhi::BorderColor::FloatOpaqueWhite;
        shadow.compareEnable = true;
        shadow.compareOp = rhi::CompareOp::LessOrEqual;
        shadow.maxLod = 0.F;
        auto comparison = ctx.samplers().getOrCreate(shadow);
        if (!comparison) {
            return std::unexpected(comparison.error());
        }
        const std::array handles{
            ctx.samplers().preset(rhi::SamplerPreset::LinearAnisoRepeat),
            ctx.samplers().preset(rhi::SamplerPreset::LinearMipClamp),
            *comparison};
        struct Registration {
            rhi::BindingSystem& binding;
            std::array<rhi::BindlessHandle, 3> handles{};
            bool committed = false;
            ~Registration() {
                if (!committed) {
                    for (auto handle : handles) {
                        if (handle.valid()) {
                            binding.unregister(handle);
                        }
                    }
                }
            }
        } guard{ctx.binding()};
        std::array<std::uint32_t, 3> slots{};
        for (std::size_t i = 0u; i < handles.size(); ++i) {
            auto registered = ctx.binding().registerSampler(handles[i]);
            if (!registered) {
                return std::unexpected(registered.error());
            }
            guard.handles[i] = registered->handle;
            slots[i] = registered->shaderIndex;
        }
        m_samplers = guard.handles;
        m_samplerSlots = slots;
        guard.committed = true;
    }

    m_pipelines = createdPipelines;
    return {};
}

void OitAccumulationPass::release(rhi::BindingSystem& binding) noexcept {
    for (auto handle : m_samplers) {
        if (handle.valid()) {
            binding.unregister(handle);
        }
    }
    m_samplers = {};
    m_samplerSlots = {};
    m_pipelines = {};
}

std::expected<OitAccumOutputs, core::Error>
OitAccumulationPass::addToGraph(RenderGraph& graph, const OitAccumInputs& inputs) const {
    if (!m_pipelines[0].valid() || !m_pipelines[1].valid() || !m_pipelines[2].valid() ||
        m_samplerSlots[0] == 0u || m_samplerSlots[1] == 0u || m_samplerSlots[2] == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "OitAccumulationPass requires successful prepare"});
    }

    const auto depth =
        requireImage2D(graph, "OitAccumulationPass", "depth", inputs.depth, rhi::Format::D32Sfloat);
    if (!depth) {
        return std::unexpected(depth.error());
    }

    // Zero visible transparent draws: skip creating transient OIT textures and skip the pass.
    if (inputs.draws.empty()) {
        return OitAccumOutputs{};
    }

    const TransparentSource source{
        inputs.geometry,
        inputs.draws,
        inputs.light,
        inputs.localLights,
        inputs.localLightCount,
        inputs.shadow,
        inputs.shadowCascades,
        inputs.shadowCascadeCount,
        inputs.visualizeCascades,
        inputs.environment,
        inputs.receiverDepthBias,
        inputs.pcfRadiusTexels};
    if (auto valid = validateTransparent(graph, source, m_pipelines.size(), "OitAccumulationPass");
        !valid) {
        return std::unexpected(std::move(valid.error()));
    }

    auto frozenDraws = graph.copyToFrame(inputs.draws, "OitAccumulation");
    if (!frozenDraws) {
        return std::unexpected(std::move(frozenDraws.error()));
    }

    RgTextureDesc accumDesc{};
    accumDesc.width = depth->width;
    accumDesc.height = depth->height;
    accumDesc.format = rhi::Format::Rgba16Float;
    const RgTexture accumTarget = graph.createTexture("OitAccum", accumDesc);

    RgTextureDesc revealDesc{};
    revealDesc.width = depth->width;
    revealDesc.height = depth->height;
    revealDesc.format = rhi::Format::R16Float;
    const RgTexture revealTarget = graph.createTexture("OitRevealage", revealDesc);

    struct PassData {
        TransparentBindings bindings;
        FrameArray<TransparentDraw> draws;
    };

    OitAccumOutputs outputs{};
    const auto pipelines = m_pipelines;
    const TransparentSamplers samplers{m_samplerSlots[0], m_samplerSlots[1], m_samplerSlots[2]};
    const auto passResult = addCheckedRasterPass<PassData>(
        graph,
        "OitAccumulation",
        [&](RasterPassBuilder& b, PassData& d) {
            d.bindings = declareTransparent(b, source);
            d.draws = *frozenDraws;
            // Read-only Reverse-Z depth test via StoreOp::None + DepthStencilReadOnly layout.
            static_cast<void>(b.readDepthAttachment(inputs.depth));
            outputs.accum = b.writeColor(
                0u,
                accumTarget,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{0.F, 0.F, 0.F, 0.F}});
            outputs.revealage = b.writeColor(
                1u,
                revealTarget,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{1.F, 1.F, 1.F, 1.F}});
        },
        [pipelines, samplers](RasterContext& ctx, const PassData& d) {
            const auto push = resolveTransparent(ctx, d.bindings, samplers);
            if (ctx.isBindingTraceActive()) [[unlikely]] {
                emitTransparentBindingTrace(
                    ctx, d.bindings, samplers, push, "render_scene_oit_accum.frag", "OIT_ACCUM");
            }

            setFlippedYViewport(ctx);
            ctx.bindVertexBuffer(0u, d.bindings.vertices);
            ctx.bindIndexBuffer(d.bindings.indices);

            std::optional<TransparentPipelineKind> activeKind;
            for (const auto& draw : ctx.readArray(d.draws)) {
                if (!activeKind || *activeKind != draw.pipeline) {
                    activeKind = draw.pipeline;
                    ctx.bindPipeline(pipelines[static_cast<std::size_t>(draw.pipeline)]);
                    ctx.pushConstants(push);
                }
                ctx.drawIndexed(
                    draw.command.indexCount,
                    draw.command.instanceCount,
                    draw.command.firstIndex,
                    draw.command.vertexOffset,
                    draw.command.firstInstance);
            }
        });
    if (!passResult) {
        return std::unexpected(passResult.error());
    }
    return outputs;
}

std::expected<OitAccumOutputs, core::Error> OitAccumulationPass::addToGraph(
    RenderGraph& graph,
    FrameBlackboard& bb,
    const SceneGeometryInputs& geometry,
    std::span<const TransparentDraw> draws,
    std::optional<LightingEnvironmentInputs> environment,
    float receiverDepthBias,
    float pcfRadiusTexels) const {
    if (draws.empty()) {
        bb.transparent.oitAccum = {};
        bb.transparent.oitRevealage = {};
        return OitAccumOutputs{};
    }
    OitAccumInputs inputs{};
    inputs.depth = bb.gbuffer.depth;
    inputs.geometry = geometry;
    inputs.draws = draws;
    inputs.light = bb.directionalLightBuffer;
    inputs.localLights = bb.localLightsBuffer;
    inputs.localLightCount = bb.localLightCount;
    if (bb.shadow.directionalDepth.valid()) {
        inputs.shadow = bb.shadow.directionalDepth;
        if (bb.shadow.isCsm && bb.shadow.cascadeBuffer.valid()) {
            inputs.shadowCascades = bb.shadow.cascadeBuffer;
            inputs.shadowCascadeCount = bb.shadow.cascadeCount;
            inputs.visualizeCascades = bb.shadow.visualizeCascades;
        }
    }
    inputs.environment = environment;
    inputs.receiverDepthBias = receiverDepthBias;
    inputs.pcfRadiusTexels = pcfRadiusTexels;
    auto out = addToGraph(graph, inputs);
    if (out) {
        bb.transparent.oitAccum = out->accum;
        bb.transparent.oitRevealage = out->revealage;
    }
    return out;
}

Texture OitCompositePass::render(
    RenderContext& ctx, TextureTarget& hdrTarget, Texture accum, Texture revealage) const {
    using CompPush = gpu::RenderOitCompositePushParams;
    const rhi::Extent2D extent = hdrTarget.extent();
    auto draw = ctx.fullscreen(m_composite);
    draw.bindTexture(&CompPush::accumSlot, accum, extent);
    draw.bindTexture(&CompPush::revealageSlot, revealage, extent);
    draw.drawTo(hdrTarget.blendInto());
    return hdrTarget.current();
}

std::expected<void, core::Error> OitCompositePass::prepare(PassPrepareContext& ctx) {
    if (!m_composite.valid()) {
        FullscreenProgram<gpu::RenderOitCompositePushParams> next{};
        auto ok = prepareFullscreenStages(
            ctx, {next.stage("render_oit_composite.frag", rhi::Format::Rgba16Float)});
        if (!ok) {
            return ok;
        }
        m_composite = next;
    }
    const auto* shared = ctx.sharedSamplers();
    m_bindingEpoch = (shared != nullptr && shared->valid()) ? shared->bindingEpoch : 0u;
    return {};
}

std::expected<RgTexture, core::Error> OitCompositePass::addToGraph(
    RenderGraph& graph,
    RgTexture hdr,
    RgTexture accum,
    RgTexture revealage,
    const SharedSamplerSlots& frameSamplers) const {
    if (!m_composite.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "OitCompositePass requires prepare before addToGraph"});
    }
    if (m_bindingEpoch != 0u && frameSamplers.bindingEpoch != 0u &&
        frameSamplers.bindingEpoch != m_bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "OitCompositePass rejected stale SharedSamplerSlots bindingEpoch"});
    }
    auto hdrDesc = requireImage2D(graph, "OitCompositePass", "hdr", hdr, rhi::Format::Rgba16Float);
    if (!hdrDesc) {
        return std::unexpected(std::move(hdrDesc.error()));
    }
    auto out =
        buildEffect<Texture>(graph, "OitCompositePass", frameSamplers, [&](RenderContext& ctx) {
            auto hdrTarget = ctx.borrowTarget(hdr);
            return render(ctx, hdrTarget, ctx.texture(accum), ctx.texture(revealage));
        });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

std::expected<RgTexture, core::Error>
OitCompositePass::addToGraph(RenderGraph& graph, FrameBlackboard& bb) const {
    auto out = addToGraph(
        graph,
        bb.post.hdrSceneColor,
        bb.transparent.oitAccum,
        bb.transparent.oitRevealage,
        bb.samplers);
    if (out) {
        bb.post.hdrSceneColor = *out;
    }
    return out;
}

} // namespace ar::render
