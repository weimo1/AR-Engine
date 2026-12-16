#include "passes/lighting/DeferredLightingPass.h"
#include "passes/common/EffectPass.h"
#include "passes/common/FullscreenPipeline.h"
#include <algorithm>
#include <cmath>
#include "FrameGpu.h"
#include "LightGpu.h"
#include "params/LightingParams.h"
namespace ar::render {
namespace {

bool isValidGBufferTexture(
    const RenderGraph& graph, RgTexture tex, rhi::Extent2D extent, rhi::Format expectedFormat) {
    const auto desc = graph.textureDesc(tex);
    return desc && desc->width == extent.width && desc->height == extent.height &&
           desc->type == rhi::ImageType::Image2D && desc->format == expectedFormat &&
           desc->arrayLayers == 1u && desc->mipLevels == 1u &&
           desc->samples == rhi::SampleCount::Count1;
}

} // namespace
std::expected<void, core::Error> DeferredLightingPass::prepare(
    PassPrepareContext& ctx, std::optional<std::array<std::uint32_t, 2>> sharedSamplerSlots) {
    if (!sharedSamplerSlots.has_value() && ctx.sharedSamplers() != nullptr &&
        ctx.sharedSamplers()->valid()) {
        sharedSamplerSlots = std::array<std::uint32_t, 2>{
            ctx.sharedSamplers()->linearMipClamp, ctx.sharedSamplers()->shadowComparison};
    }
    if (sharedSamplerSlots.has_value() &&
        ((*sharedSamplerSlots)[0] == 0u || (*sharedSamplerSlots)[1] == 0u)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "DeferredLightingPass shared sampler slots must be non-zero"});
    }
    auto pipeline = prepareFullscreenPipeline(
        ctx,
        FullscreenPipelineDesc{
            "render_deferred.frag", rhi::Format::Rgba16Float, {}, "DeferredLighting"});
    if (!pipeline) {
        return std::unexpected(pipeline.error());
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
        // D32 linear filtering is optional; explicit 3x3 PCF also works with nearest comparison.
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
            ctx.samplers().preset(rhi::SamplerPreset::LinearMipClamp), *comparison};
        struct Registration {
            rhi::BindingSystem& binding;
            std::array<rhi::BindlessHandle, 2> handles{};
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
        std::array<std::uint32_t, 2> slots{};
        for (std::size_t i = 0; i < handles.size(); ++i) {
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
    m_pipeline = *pipeline;
    return {};
}
void DeferredLightingPass::release(rhi::BindingSystem& binding) noexcept {
    for (auto handle : m_samplers) {
        if (handle.valid()) {
            binding.unregister(handle);
        }
    }
    m_samplers = {};
    m_samplerSlots = {};
    m_pipeline = {};
}
std::expected<RgTexture, core::Error> DeferredLightingPass::addToGraph(
    RenderGraph& graph, const DeferredLightingInputs& inputs, rhi::Extent2D extent) const {
    const auto invalid = [](const char* text) {
        return std::unexpected(
            core::Error{core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, text});
    };
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "DeferredLightingPass requires successful prepare"});
    }
    auto frame = graph.bufferSize(inputs.frame), light = graph.bufferSize(inputs.light);
    if (!frame || *frame < sizeof(gpu::FrameGpu) || !light || *light < sizeof(gpu::LightGpu) ||
        inputs.localLightCount > gpu::kMaxLocalLights || extent.width == 0 || extent.height == 0 ||
        !std::isfinite(inputs.receiverDepthBias) || inputs.receiverDepthBias < 0 ||
        !std::isfinite(inputs.pcfRadiusTexels) || inputs.pcfRadiusTexels < 0) {
        return invalid("DeferredLightingPass invalid frame/light extent or PCF parameters");
    }
    if (inputs.localLightCount > 0u) {
        const auto localSize = graph.bufferSize(inputs.localLights);
        if (!localSize ||
            *localSize < std::uint64_t{inputs.localLightCount} * sizeof(gpu::LocalLightGpu)) {
            return invalid("DeferredLightingPass localLights buffer is missing or too small");
        }
    }
    if (!isValidGBufferTexture(graph, inputs.gbuffer.baseColor, extent, rhi::Format::Rgba8Unorm) ||
        !isValidGBufferTexture(graph, inputs.gbuffer.normal, extent, rhi::Format::Rgba16Float) ||
        !isValidGBufferTexture(graph, inputs.gbuffer.material, extent, rhi::Format::Rg8Unorm) ||
        !isValidGBufferTexture(
            graph, inputs.gbuffer.emissiveAo, extent, rhi::Format::Rgba16Float) ||
        !isValidGBufferTexture(graph, inputs.gbuffer.depth, extent, rhi::Format::D32Sfloat)) {
        return invalid("DeferredLightingPass GBuffer formats or extents differ");
    }
    if (inputs.shadow) {
        auto d = graph.textureDesc(*inputs.shadow);
        if (!d || d->type != rhi::ImageType::Image2D || d->format != rhi::Format::D32Sfloat ||
            d->arrayLayers != 1 || d->samples != rhi::SampleCount::Count1) {
            return invalid("DeferredLightingPass invalid shadow texture");
        }
    }
    if (inputs.environment) {
        if (!std::isfinite(inputs.environment->rotationRadians)) {
            return invalid("DeferredLightingPass invalid environment rotation");
        }
        for (auto texture : {inputs.environment->irradiance, inputs.environment->specular}) {
            auto d = graph.textureDesc(texture);
            if (!d || d->type != rhi::ImageType::ImageCube || d->arrayLayers != 6 ||
                d->samples != rhi::SampleCount::Count1 || rhi::isDepthFormat(d->format)) {
                return invalid("DeferredLightingPass requires environment cubes");
            }
        }
        auto lut = graph.textureDesc(inputs.environment->brdf);
        if (!lut || lut->type != rhi::ImageType::Image2D || lut->arrayLayers != 1 ||
            lut->samples != rhi::SampleCount::Count1 || rhi::isDepthFormat(lut->format)) {
            return invalid("DeferredLightingPass invalid BRDF LUT");
        }
    }
    RgTextureDesc desc{};
    desc.format = rhi::Format::Rgba16Float;
    desc.width = extent.width;
    desc.height = extent.height;
    auto target = graph.createTexture("LightingHDR", desc);
    RgTexture output{};
    struct PassData {
        TextureInput baseColor{};
        TextureInput viewNormal{};
        TextureInput metallicRoughness{};
        TextureInput emissiveAo{};
        TextureInput sceneDepth{};
        BufferInput frameCamera{};
        BufferInput light{};
        BufferInput localLights{};
        TextureInput shadowDepth{};
        TextureInput irradiance{};
        TextureInput specular{};
        TextureInput brdfLut{};
        TextureInput screenSpaceAo{};
    };
    const auto pipeline = m_pipeline;
    const auto samplers = m_samplerSlots;
    graph.addRasterPass<PassData>(
        "DeferredLighting",
        [&](RasterPassBuilder& b, PassData& d) {
            d.baseColor = b.readTexture(inputs.gbuffer.baseColor);
            d.viewNormal = b.readTexture(inputs.gbuffer.normal);
            d.metallicRoughness = b.readTexture(inputs.gbuffer.material);
            d.emissiveAo = b.readTexture(inputs.gbuffer.emissiveAo);
            d.sceneDepth = b.readTexture(inputs.gbuffer.depth, rhi::ImageAspect::Depth);
            d.frameCamera = b.readBuffer(inputs.frame, rhi::ShaderStage::Fragment);
            d.light = b.readBuffer(inputs.light, rhi::ShaderStage::Fragment);
            if (inputs.localLightCount > 0u) {
                d.localLights = b.readBuffer(inputs.localLights, rhi::ShaderStage::Fragment);
            }
            if (inputs.shadow) {
                d.shadowDepth = b.readTexture(*inputs.shadow, rhi::ImageAspect::Depth);
            }
            if (inputs.environment) {
                d.irradiance = b.readTexture(inputs.environment->irradiance);
                d.specular = b.readTexture(inputs.environment->specular);
                d.brdfLut = b.readTexture(inputs.environment->brdf);
            }
            if (inputs.screenSpaceAo) {
                d.screenSpaceAo = b.readTexture(*inputs.screenSpaceAo);
            }
            output = b.writeColor(
                0,
                target,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{0, 0, 0, 1}});
        },
        [pipeline, samplers, inputs](RasterContext& context, const PassData& d) {
            gpu::RenderLightingPushParams push{};
            push.baseSlot = context.sampledSlot(d.baseColor);
            push.normalSlot = context.sampledSlot(d.viewNormal);
            push.materialSlot = context.sampledSlot(d.metallicRoughness);
            push.emissiveSlot = context.sampledSlot(d.emissiveAo);
            push.depthSlot = context.sampledSlot(d.sceneDepth);
            push.frameSlot = context.bufferSlot(d.frameCamera);
            push.lightSlot = context.bufferSlot(d.light);
            push.localLightCount = inputs.localLightCount;
            push.localLightsSlot =
                inputs.localLightCount > 0u ? context.bufferSlot(d.localLights) : 0u;
            push.linearSampler = samplers[0];
            push.shadowSampler = samplers[1];
            push.depthBias = inputs.receiverDepthBias;
            push.pcfRadius = inputs.pcfRadiusTexels;
            if (inputs.shadow) {
                push.flags |= 1u;
                push.shadowSlot = context.sampledSlot(d.shadowDepth);
            }
            if (inputs.environment) {
                push.flags |= 2u;
                push.irradianceSlot = context.sampledSlot(d.irradiance);
                push.specularSlot = context.sampledSlot(d.specular);
                push.brdfSlot = context.sampledSlot(d.brdfLut);
                push.environmentRotation = inputs.environment->rotationRadians;
            }
            if (inputs.screenSpaceAo) {
                push.flags |= 4u;
                push.gtaoSlot = context.sampledSlot(d.screenSpaceAo);
                if (inputs.debugVisualizeGtao) {
                    push.flags |= 8u;
                }
            }
            context.bindPipeline(pipeline);
            context.pushConstants(push);
            context.draw(3);
        });
    return output;
}

std::expected<RgTexture, core::Error> DeferredLightingPass::addToGraph(
    RenderGraph& graph,
    FrameBlackboard& bb,
    rhi::Extent2D extent,
    std::optional<LightingEnvironmentInputs> environment,
    float receiverDepthBias,
    float pcfRadiusTexels,
    bool debugVisualizeGtao) const {
    DeferredLightingInputs inputs{};
    inputs.gbuffer = bb.gbuffer;
    inputs.frame = bb.frameCameraUbo;
    inputs.light = bb.lightUbo;
    inputs.localLights = bb.localLightsBuffer;
    inputs.localLightCount = bb.localLightCount;
    if (bb.shadow.directionalDepth.valid()) {
        inputs.shadow = bb.shadow.directionalDepth;
    }
    if (bb.post.screenSpaceAo.valid()) {
        inputs.screenSpaceAo = bb.post.screenSpaceAo;
        inputs.debugVisualizeGtao = debugVisualizeGtao;
    }
    inputs.environment = environment;
    inputs.receiverDepthBias = receiverDepthBias;
    inputs.pcfRadiusTexels = pcfRadiusTexels;
    auto hdr = addToGraph(graph, inputs, extent);
    if (hdr) {
        bb.post.hdrSceneColor = *hdr;
    }
    return hdr;
}
} // namespace ar::render
