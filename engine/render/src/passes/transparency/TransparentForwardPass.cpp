#include "passes/transparency/TransparentForwardPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

#include "passes/common/CheckedGraphPass.h"
#include "passes/common/FullscreenPipeline.h"
#include "passes/common/PassInputContracts.h"
#include "passes/common/RasterViewport.h"
#include "passes/common/RenderContext.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "passes/transparency/TransparentBindings.h"

namespace ar::render {

std::expected<void, core::Error> TransparentForwardPass::prepare(
    PassPrepareContext& ctx, std::optional<std::array<std::uint32_t, 3>> sharedSamplerSlots) {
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
                "TransparentForwardPass shared sampler slots must be non-zero"});
    }

    auto vertex = ctx.shaders().getOrLoad("render_scene_transparent.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = ctx.shaders().getOrLoad("render_scene_transparent.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }
    auto reactiveFragment = ctx.shaders().getOrLoad("render_scene_transparent_reactive.frag");
    if (!reactiveFragment) {
        return std::unexpected(reactiveFragment.error());
    }

    rhi::GraphicsPipelineDesc baseDesc{};
    baseDesc.vertexShader = *vertex;
    baseDesc.fragmentShader = *fragment;
    baseDesc.vertexInput = packedStaticVertexInput();
    baseDesc.colorFormatCount = 1u;
    baseDesc.colorFormats[0] = rhi::Format::Rgba16Float;
    baseDesc.colorBlends[0] = kPremultipliedAlphaBlend;
    baseDesc.depthFormat = rhi::Format::D32Sfloat;
    baseDesc.depthStencil = {true, false, rhi::CompareOp::GreaterOrEqual};

    std::array<rhi::PipelineHandle, 3> createdPipelines{};
    std::array<rhi::PipelineHandle, 3> createdReactivePipelines{};
    const std::array<std::tuple<rhi::CullMode, rhi::FrontFace, const char*, const char*>, 3>
        variants{{
            {rhi::CullMode::Back,
             rhi::FrontFace::CounterClockwise,
             "TransparentForwardCcw",
             "TransparentForwardReactiveCcw"},
            {rhi::CullMode::Back,
             rhi::FrontFace::Clockwise,
             "TransparentForwardCw",
             "TransparentForwardReactiveCw"},
            {rhi::CullMode::None,
             rhi::FrontFace::CounterClockwise,
             "TransparentForwardDoubleSided",
             "TransparentForwardReactiveDoubleSided"},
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

        rhi::GraphicsPipelineDesc reactiveDesc = desc;
        reactiveDesc.fragmentShader = *reactiveFragment;
        reactiveDesc.colorFormatCount = 2u;
        reactiveDesc.colorFormats[1] = rhi::Format::R8Unorm;
        // Blend: src * 1 + dst * (1 - srcColor) => a + (1 - a) * old (exact coverage union).
        reactiveDesc.colorBlends[1] = rhi::BlendState{
            true,
            rhi::BlendFactor::One,
            rhi::BlendFactor::OneMinusSrcColor,
            rhi::BlendOp::Add,
            rhi::BlendFactor::One,
            rhi::BlendFactor::OneMinusSrcAlpha,
            rhi::BlendOp::Add,
            0x1u};
        reactiveDesc.debugName = std::get<3>(variants[i]);
        auto reactivePso = ctx.pipelines().getOrCreateGraphicsPipeline(reactiveDesc);
        if (!reactivePso) {
            return std::unexpected(reactivePso.error());
        }
        createdReactivePipelines[i] = *reactivePso;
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
    m_reactivePipelines = createdReactivePipelines;
    return {};
}

void TransparentForwardPass::release(rhi::BindingSystem& binding) noexcept {
    for (auto handle : m_samplers) {
        if (handle.valid()) {
            binding.unregister(handle);
        }
    }
    m_samplers = {};
    m_samplerSlots = {};
    m_pipelines = {};
    m_reactivePipelines = {};
}

std::expected<RgTexture, core::Error> TransparentForwardPass::addToGraph(
    RenderGraph& graph, const TransparentForwardInputs& inputs) const {
    if (!m_pipelines[0].valid() || !m_pipelines[1].valid() || !m_pipelines[2].valid() ||
        m_samplerSlots[0] == 0u || m_samplerSlots[1] == 0u || m_samplerSlots[2] == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "TransparentForwardPass requires successful prepare"});
    }

    constexpr std::string_view kPass = "TransparentForwardPass";
    const auto hdr = requireImage2D(graph, kPass, "hdr", inputs.hdr, rhi::Format::Rgba16Float);
    if (!hdr) {
        return std::unexpected(hdr.error());
    }
    const rhi::Extent2D extent{hdr->width, hdr->height};
    if (const auto depth =
            requireImage2D(graph, kPass, "depth", inputs.depth, rhi::Format::D32Sfloat, extent);
        !depth) {
        return std::unexpected(depth.error());
    }

    // Zero visible transparent draws: skip adding the pass completely.
    if (inputs.sortedDraws.empty()) {
        return inputs.hdr;
    }

    const TransparentSource source{
        inputs.geometry,
        inputs.sortedDraws,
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
    if (auto valid =
            validateTransparent(graph, source, m_pipelines.size(), "TransparentForwardPass");
        !valid) {
        return std::unexpected(std::move(valid.error()));
    }

    auto frozenDraws = graph.copyToFrame(inputs.sortedDraws, "TransparentForward");
    if (!frozenDraws) {
        return std::unexpected(std::move(frozenDraws.error()));
    }

    struct PassData {
        TransparentBindings bindings;
        FrameArray<TransparentDraw> draws;
    };

    const bool emitReactive = inputs.outputReactiveMask && m_reactivePipelines[0].valid();
    RgTexture reactiveOut{};

    auto hdrOut = buildEffect<Texture>(graph, kPass, {}, [&](RenderContext& ctx) -> Texture {
        auto hdrTarget = ctx.borrowTarget(inputs.hdr);
        if (ctx.failed()) {
            return {};
        }
        const auto hdrIntent = hdrTarget.blendInto();
        std::optional<TextureTarget> reactiveTarget;
        if (emitReactive) {
            reactiveTarget.emplace(ctx.createTexture({
                .name = "Transparent.ReactiveMask",
                .format = rhi::Format::R8Unorm,
                .extent = extent,
            }));
            if (ctx.failed()) {
                return {};
            }
        }
        RgTexture output{};
        RgTexture reactiveVersion{};
        const auto pipelines = emitReactive ? m_reactivePipelines : m_pipelines;
        const char* shaderName = emitReactive ? "render_scene_transparent_reactive.frag"
                                              : "render_scene_transparent.frag";
        const char* variantName =
            emitReactive ? "TRANSPARENT_FORWARD_REACTIVE" : "TRANSPARENT_FORWARD";
        const TransparentSamplers samplers{m_samplerSlots[0], m_samplerSlots[1], m_samplerSlots[2]};
        const auto passResult = addCheckedRasterPass<PassData>(
            ctx.graph(),
            "TransparentForward",
            [&](RasterPassBuilder& b, PassData& d) {
                d.bindings = declareTransparent(b, source);
                d.draws = *frozenDraws;
                // Read-only Reverse-Z depth test via StoreOp::None + DepthStencilReadOnly layout.
                static_cast<void>(b.readDepthAttachment(inputs.depth));
                output = b.writeColor(
                    0u, hdrIntent.currentRg(), hdrIntent.loadOp(), rhi::StoreOp::Store);
                if (reactiveTarget.has_value()) {
                    reactiveVersion = b.writeColor(
                        1u,
                        reactiveTarget->current().rg(),
                        rhi::LoadOp::Clear,
                        rhi::StoreOp::Store,
                        rhi::ClearColorValue{{0.F, 0.F, 0.F, 0.F}});
                }
            },
            [pipelines, samplers, shaderName, variantName](RasterContext& rc, const PassData& d) {
                const auto push = resolveTransparent(rc, d.bindings, samplers);
                if (rc.isBindingTraceActive()) [[unlikely]] {
                    emitTransparentBindingTrace(
                        rc, d.bindings, samplers, push, shaderName, variantName);
                }

                setFlippedYViewport(rc);
                rc.bindVertexBuffer(0u, d.bindings.vertices);
                rc.bindIndexBuffer(d.bindings.indices);

                std::optional<TransparentPipelineKind> activeKind;
                for (const auto& draw : rc.readArray(d.draws)) {
                    if (!activeKind || *activeKind != draw.pipeline) {
                        activeKind = draw.pipeline;
                        rc.bindPipeline(pipelines[static_cast<std::size_t>(draw.pipeline)]);
                        rc.pushConstants(push);
                    }
                    rc.drawIndexed(
                        draw.command.indexCount,
                        draw.command.instanceCount,
                        draw.command.firstIndex,
                        draw.command.vertexOffset,
                        draw.command.firstInstance);
                }
            });
        if (!passResult) {
            ctx.fail(passResult.error());
            return {};
        }
        hdrIntent.commitVersion(output);
        if (reactiveTarget.has_value()) {
            reactiveOut = reactiveVersion;
        }
        return hdrTarget.current();
    });
    if (!hdrOut) {
        return std::unexpected(std::move(hdrOut.error()));
    }
    if (inputs.outReactiveMask != nullptr) {
        *inputs.outReactiveMask = reactiveOut;
    }
    return hdrOut->rg();
}

std::expected<RgTexture, core::Error> TransparentForwardPass::addToGraph(
    RenderGraph& graph,
    FrameBlackboard& bb,
    const SceneGeometryInputs& geometry,
    std::span<const TransparentDraw> sortedDraws,
    std::optional<LightingEnvironmentInputs> environment,
    float receiverDepthBias,
    float pcfRadiusTexels,
    bool outputReactiveMask) const {
    if (sortedDraws.empty()) {
        return bb.post.hdrSceneColor;
    }
    TransparentForwardInputs inputs{};
    inputs.hdr = bb.post.hdrSceneColor;
    inputs.depth = bb.gbuffer.depth;
    inputs.geometry = geometry;
    inputs.sortedDraws = sortedDraws;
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
    inputs.outputReactiveMask = outputReactiveMask;
    inputs.outReactiveMask = outputReactiveMask ? &bb.transparent.reactiveMask : nullptr;
    auto hdr = addToGraph(graph, inputs);
    if (hdr) {
        bb.post.hdrSceneColor = *hdr;
    }
    return hdr;
}

} // namespace ar::render
