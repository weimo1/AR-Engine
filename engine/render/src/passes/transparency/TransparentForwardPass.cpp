#include "passes/transparency/TransparentForwardPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

#include "passes/transparency/TransparentBindings.h"
#include "render/scene/StaticSceneDrawData.h"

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

    rhi::GraphicsPipelineDesc baseDesc{};
    baseDesc.vertexShader = *vertex;
    baseDesc.fragmentShader = *fragment;
    baseDesc.vertexInput.bindings = {
        {0u, sizeof(PackedStaticVertex), rhi::VertexInputRate::PerVertex}};
    baseDesc.vertexInput.attributes = {
        {0u, 0u, rhi::Format::Rgb32Float, 0u},
        {1u, 0u, rhi::Format::Rg32Float, 12u},
        {2u, 0u, rhi::Format::Rgb32Float, 20u},
        {3u, 0u, rhi::Format::Rgba32Float, 32u}};
    baseDesc.colorFormatCount = 1u;
    baseDesc.colorFormats[0] = rhi::Format::Rgba16Float;
    baseDesc.colorBlends[0] = rhi::BlendState{
        true,
        rhi::BlendFactor::One,
        rhi::BlendFactor::OneMinusSrcAlpha,
        rhi::BlendOp::Add,
        rhi::BlendFactor::One,
        rhi::BlendFactor::OneMinusSrcAlpha,
        rhi::BlendOp::Add,
        0xFu};
    baseDesc.depthFormat = rhi::Format::D32Sfloat;
    baseDesc.depthStencil = {true, false, rhi::CompareOp::GreaterOrEqual};

    std::array<rhi::PipelineHandle, 3> createdPipelines{};
    const std::array<std::tuple<rhi::CullMode, rhi::FrontFace, const char*>, 3> variants{{
        {rhi::CullMode::Back, rhi::FrontFace::CounterClockwise, "TransparentForwardCcw"},
        {rhi::CullMode::Back, rhi::FrontFace::Clockwise, "TransparentForwardCw"},
        {rhi::CullMode::None, rhi::FrontFace::CounterClockwise, "TransparentForwardDoubleSided"},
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

void TransparentForwardPass::release(rhi::BindingSystem& binding) noexcept {
    for (auto handle : m_samplers) {
        if (handle.valid()) {
            binding.unregister(handle);
        }
    }
    m_samplers = {};
    m_samplerSlots = {};
    m_pipelines = {};
}

std::expected<RgTexture, core::Error> TransparentForwardPass::addToGraph(
    RenderGraph& graph, const TransparentForwardInputs& inputs) const {
    const auto invalid = [](const char* text) {
        return std::unexpected(
            core::Error{core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, text});
    };
    if (!m_pipelines[0].valid() || !m_pipelines[1].valid() || !m_pipelines[2].valid() ||
        m_samplerSlots[0] == 0u || m_samplerSlots[1] == 0u || m_samplerSlots[2] == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "TransparentForwardPass requires successful prepare"});
    }

    const auto hdr = graph.textureDesc(inputs.hdr);
    const auto depth = graph.textureDesc(inputs.depth);
    if (!hdr || !depth || hdr->type != rhi::ImageType::Image2D ||
        depth->type != rhi::ImageType::Image2D || hdr->format != rhi::Format::Rgba16Float ||
        depth->format != rhi::Format::D32Sfloat || hdr->width == 0u || hdr->height == 0u ||
        hdr->width != depth->width || hdr->height != depth->height || hdr->arrayLayers != 1u ||
        depth->arrayLayers != 1u || hdr->mipLevels != 1u || depth->mipLevels != 1u ||
        hdr->samples != rhi::SampleCount::Count1 || depth->samples != rhi::SampleCount::Count1) {
        return invalid("TransparentForwardPass invalid HDR or depth attachment");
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

    RgTexture output{};
    const auto pipelines = m_pipelines;
    const TransparentSamplers samplers{m_samplerSlots[0], m_samplerSlots[1], m_samplerSlots[2]};
    const std::uint16_t passId = graph.addRasterPass<PassData>(
        "TransparentForward",
        [&](RasterPassBuilder& b, PassData& d) {
            d.bindings = declareTransparent(b, source);
            d.draws = *frozenDraws;
            // Read-only Reverse-Z depth test via StoreOp::None + DepthStencilReadOnly layout.
            static_cast<void>(b.readDepthAttachment(inputs.depth));
            output = b.writeColor(0u, inputs.hdr, rhi::LoadOp::Load, rhi::StoreOp::Store);
        },
        [pipelines, samplers](RasterContext& ctx, const PassData& d) {
            const auto push = resolveTransparent(ctx, d.bindings, samplers);

            const auto area = ctx.renderArea();
            ctx.setViewport(
                rhi::Viewport{
                    static_cast<float>(area.offset.x),
                    static_cast<float>(area.offset.y) + static_cast<float>(area.extent.height),
                    static_cast<float>(area.extent.width),
                    -static_cast<float>(area.extent.height),
                    0.F,
                    1.F});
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
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    if (passId == kInvalidRgResourceId) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "TransparentForwardPass failed to register raster pass in RenderGraph"});
    }
    return output;
}

std::expected<RgTexture, core::Error> TransparentForwardPass::addToGraph(
    RenderGraph& graph,
    FrameBlackboard& bb,
    const SceneGeometryInputs& geometry,
    std::span<const TransparentDraw> sortedDraws,
    std::optional<LightingEnvironmentInputs> environment,
    float receiverDepthBias,
    float pcfRadiusTexels) const {
    if (sortedDraws.empty()) {
        return bb.post.hdrSceneColor;
    }
    TransparentForwardInputs inputs{};
    inputs.hdr = bb.post.hdrSceneColor;
    inputs.depth = bb.gbuffer.depth;
    inputs.geometry = geometry;
    inputs.sortedDraws = sortedDraws;
    inputs.light = bb.lightUbo;
    inputs.localLights = bb.localLightsBuffer;
    inputs.localLightCount = bb.localLightCount;
    if (bb.shadow.directionalDepth.valid()) {
        inputs.shadow = bb.shadow.directionalDepth;
    }
    inputs.environment = environment;
    inputs.receiverDepthBias = receiverDepthBias;
    inputs.pcfRadiusTexels = pcfRadiusTexels;
    auto hdr = addToGraph(graph, inputs);
    if (hdr) {
        bb.post.hdrSceneColor = *hdr;
    }
    return hdr;
}

} // namespace ar::render
