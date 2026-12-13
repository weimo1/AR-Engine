#include "render/ScenePasses.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

#include "FrameGpu.h"
#include "LightGpu.h"
#include "MaterialGpu.h"
#include "PushConstants.h"
#include "render/StaticSceneDrawData.h"

namespace ar::render {

std::expected<void, core::Error> TransparentForwardPass::prepare(
    PassPrepareContext& ctx, std::optional<std::array<std::uint32_t, 3>> sharedSamplerSlots) {
    if (!sharedSamplerSlots.has_value() && ctx.sharedSamplers() != nullptr &&
        ctx.sharedSamplers()->valid()) {
        sharedSamplerSlots = std::array<std::uint32_t, 3>{
            ctx.sharedSamplers()->pointRepeat,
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
            ctx.samplers().preset(rhi::SamplerPreset::PointRepeat),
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

    const auto hasBytes = [&](RgBuffer buffer, std::uint64_t bytes) {
        const auto size = graph.bufferSize(buffer);
        return size && *size >= bytes;
    };
    const auto& geom = inputs.geometry;
    if (geom.instanceCount == 0u || geom.vertexCount == 0u || geom.indexCount == 0u ||
        geom.materialCount == 0u ||
        !hasBytes(geom.vertices, std::uint64_t{geom.vertexCount} * sizeof(PackedStaticVertex)) ||
        !hasBytes(geom.indices, std::uint64_t{geom.indexCount} * sizeof(std::uint32_t)) ||
        !hasBytes(geom.instances, std::uint64_t{geom.instanceCount} * sizeof(gpu::InstanceGpu)) ||
        !hasBytes(geom.materials, std::uint64_t{geom.materialCount} * sizeof(gpu::MaterialGpu)) ||
        !hasBytes(geom.frame, sizeof(gpu::FrameGpu)) || !geom.materialTextures.valid() ||
        !hasBytes(inputs.light, sizeof(gpu::LightGpu)) ||
        inputs.localLightCount > gpu::kMaxLocalLights || !std::isfinite(inputs.receiverDepthBias) ||
        inputs.receiverDepthBias < 0.F || !std::isfinite(inputs.pcfRadiusTexels) ||
        inputs.pcfRadiusTexels < 0.F) {
        return invalid("TransparentForwardPass geometry, frame, or light parameters are invalid");
    }
    if (inputs.localLightCount > 0u &&
        !hasBytes(
            inputs.localLights,
            std::uint64_t{inputs.localLightCount} * sizeof(gpu::LocalLightGpu))) {
        return invalid("TransparentForwardPass localLights buffer is missing or too small");
    }
    for (const auto& draw : inputs.sortedDraws) {
        const auto kindIdx = static_cast<std::size_t>(draw.pipeline);
        if (kindIdx >= m_pipelines.size() || draw.command.firstIndex > geom.indexCount ||
            draw.command.indexCount > geom.indexCount - draw.command.firstIndex ||
            draw.command.firstInstance > geom.instanceCount ||
            draw.command.instanceCount > geom.instanceCount - draw.command.firstInstance) {
            return invalid("TransparentForwardPass sorted draw range or pipeline kind is invalid");
        }
    }
    if (inputs.shadow) {
        const auto d = graph.textureDesc(*inputs.shadow);
        if (!d || d->type != rhi::ImageType::Image2D || d->format != rhi::Format::D32Sfloat ||
            d->arrayLayers != 1u || d->samples != rhi::SampleCount::Count1) {
            return invalid("TransparentForwardPass invalid shadow texture");
        }
    }
    if (inputs.environment) {
        if (!std::isfinite(inputs.environment->rotationRadians)) {
            return invalid("TransparentForwardPass invalid environment rotation");
        }
        for (auto texture : {inputs.environment->irradiance, inputs.environment->specular}) {
            const auto d = graph.textureDesc(texture);
            if (!d || d->type != rhi::ImageType::ImageCube || d->arrayLayers != 6u ||
                d->samples != rhi::SampleCount::Count1 || rhi::isDepthFormat(d->format)) {
                return invalid("TransparentForwardPass requires environment cubes");
            }
        }
        const auto lut = graph.textureDesc(inputs.environment->brdf);
        if (!lut || lut->type != rhi::ImageType::Image2D || lut->arrayLayers != 1u ||
            lut->samples != rhi::SampleCount::Count1 || rhi::isDepthFormat(lut->format)) {
            return invalid("TransparentForwardPass invalid BRDF LUT");
        }
    }

    auto frozenDraws = graph.copyToFrame(inputs.sortedDraws, "TransparentForward");
    if (!frozenDraws) {
        return std::unexpected(std::move(frozenDraws.error()));
    }

    struct PassData {
        RgVertexBuffer vertices;
        RgIndexBuffer indices;
        RgBufferRead instances;
        RgBufferRead materials;
        RgBufferRead frame;
        RgBufferRead light;
        RgBufferRead localLights;
        RgSampledTexture shadowDepth;
        RgSampledTexture irradiance;
        RgSampledTexture specular;
        RgSampledTexture brdfLut;
        FrameArray<TransparentDraw> draws;
    };

    RgTexture output{};
    const auto pipelines = m_pipelines;
    const auto samplers = m_samplerSlots;
    const std::uint32_t localLightCount = inputs.localLightCount;
    const bool hasShadow = inputs.shadow.has_value();
    const bool hasEnvironment = inputs.environment.has_value();
    const float depthBias = inputs.receiverDepthBias;
    const float pcfRadius = inputs.pcfRadiusTexels;
    const float envRotation = hasEnvironment ? inputs.environment->rotationRadians : 0.F;
    const std::uint16_t passId = graph.addRasterPass<PassData>(
        "TransparentForward",
        [&](RasterPassBuilder& b, PassData& d) {
            d.vertices = b.useVertexBuffer(geom.vertices);
            d.indices = b.useIndexBuffer(geom.indices);
            d.instances = b.readBuffer(geom.instances, rhi::ShaderStage::Vertex);
            d.materials = b.readBuffer(geom.materials, rhi::ShaderStage::Fragment);
            d.frame =
                b.readBuffer(geom.frame, rhi::ShaderStage::Vertex | rhi::ShaderStage::Fragment);
            b.readBindlessGroup(geom.materialTextures);
            d.light = b.readBuffer(inputs.light, rhi::ShaderStage::Fragment);
            if (localLightCount > 0u) {
                d.localLights = b.readBuffer(inputs.localLights, rhi::ShaderStage::Fragment);
            }
            if (hasShadow) {
                d.shadowDepth = b.readTexture(*inputs.shadow, rhi::ImageAspect::Depth);
            }
            if (hasEnvironment) {
                d.irradiance = b.readTexture(inputs.environment->irradiance);
                d.specular = b.readTexture(inputs.environment->specular);
                d.brdfLut = b.readTexture(inputs.environment->brdf);
            }
            d.draws = *frozenDraws;
            // Read-only Reverse-Z depth test via StoreOp::None + DepthStencilReadOnly layout.
            static_cast<void>(b.readDepthAttachment(inputs.depth));
            output = b.writeColor(0u, inputs.hdr, rhi::LoadOp::Load, rhi::StoreOp::Store);
        },
        [pipelines,
         samplers,
         localLightCount,
         hasShadow,
         hasEnvironment,
         depthBias,
         pcfRadius,
         envRotation](RasterContext& ctx, const PassData& d) {
            gpu::RenderTransparentPushParams push{};
            push.instancesSlot = ctx.bufferSlot(d.instances);
            push.materialsSlot = ctx.bufferSlot(d.materials);
            push.frameSlot = ctx.bufferSlot(d.frame);
            push.lightSlot = ctx.bufferSlot(d.light);
            push.localLightCount = localLightCount;
            push.localLightsSlot = localLightCount > 0u ? ctx.bufferSlot(d.localLights) : 0u;
            push.materialSampler = samplers[0];
            push.linearSampler = samplers[1];
            push.shadowSampler = samplers[2];
            push.depthBias = depthBias;
            push.pcfRadius = pcfRadius;
            if (hasShadow) {
                push.flags |= 1u;
                push.shadowSlot = ctx.sampledSlot(d.shadowDepth);
            }
            if (hasEnvironment) {
                push.flags |= 2u;
                push.irradianceSlot = ctx.sampledSlot(d.irradiance);
                push.specularSlot = ctx.sampledSlot(d.specular);
                push.brdfSlot = ctx.sampledSlot(d.brdfLut);
                push.environmentRotation = envRotation;
            }

            const auto area = ctx.renderArea();
            ctx.setViewport(
                rhi::Viewport{
                    static_cast<float>(area.offset.x),
                    static_cast<float>(area.offset.y) + static_cast<float>(area.extent.height),
                    static_cast<float>(area.extent.width),
                    -static_cast<float>(area.extent.height),
                    0.F,
                    1.F});
            ctx.bindVertexBuffer(0u, d.vertices);
            ctx.bindIndexBuffer(d.indices);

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
