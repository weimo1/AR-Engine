#include "render/ScenePasses.h"
#include <algorithm>
#include <cmath>
#include "FrameGpu.h"
#include "LightGpu.h"
#include "PushConstants.h"
namespace ar::render {
namespace {
// Effect-private mapping: validation, graph reads and shader slots share one definition.
struct LightingGBufferBinding {
    RgTexture GBufferOutputs::* texture;
    rhi::Format format;
    rhi::ImageAspect aspect;
    std::uint32_t gpu::RenderLightingPushParams::* slot;
};
constexpr std::array kLightingGBufferBindings{
    LightingGBufferBinding{
        &GBufferOutputs::baseColor,
        rhi::Format::Rgba8Unorm,
        rhi::ImageAspect::Color,
        &gpu::RenderLightingPushParams::baseSlot},
    LightingGBufferBinding{
        &GBufferOutputs::normal,
        rhi::Format::Rgba16Float,
        rhi::ImageAspect::Color,
        &gpu::RenderLightingPushParams::normalSlot},
    LightingGBufferBinding{
        &GBufferOutputs::material,
        rhi::Format::Rg8Unorm,
        rhi::ImageAspect::Color,
        &gpu::RenderLightingPushParams::materialSlot},
    LightingGBufferBinding{
        &GBufferOutputs::emissiveAo,
        rhi::Format::Rgba16Float,
        rhi::ImageAspect::Color,
        &gpu::RenderLightingPushParams::emissiveSlot},
    LightingGBufferBinding{
        &GBufferOutputs::depth,
        rhi::Format::D32Sfloat,
        rhi::ImageAspect::Depth,
        &gpu::RenderLightingPushParams::depthSlot}};

struct LightingGBufferReads {
    std::array<RgSampledTexture, kLightingGBufferBindings.size()> textures;

    static LightingGBufferReads declare(RasterPassBuilder& builder, const GBufferOutputs& inputs) {
        LightingGBufferReads reads{};
        for (std::size_t i = 0; i < kLightingGBufferBindings.size(); ++i) {
            const auto& binding = kLightingGBufferBindings[i];
            reads.textures[i] = builder.readTexture(inputs.*binding.texture, binding.aspect);
        }
        return reads;
    }
    void resolveInto(RasterContext& context, gpu::RenderLightingPushParams& push) const {
        for (std::size_t i = 0; i < kLightingGBufferBindings.size(); ++i) {
            push.*kLightingGBufferBindings[i].slot = context.sampledSlot(textures[i]);
        }
    }
};
} // namespace
std::expected<void, core::Error> DeferredLightingPass::prepare(
    PassPrepareContext& ctx, std::optional<std::array<std::uint32_t, 2>> sharedSamplerSlots) {
    if (sharedSamplerSlots.has_value() &&
        ((*sharedSamplerSlots)[0] == 0u || (*sharedSamplerSlots)[1] == 0u)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "DeferredLightingPass shared sampler slots must be non-zero"});
    }
    auto vs = ctx.shaders().getOrLoad("fullscreen.vert");
    if (!vs) {
        return std::unexpected(vs.error());
    }
    auto fs = ctx.shaders().getOrLoad("render_deferred.frag");
    if (!fs) {
        return std::unexpected(fs.error());
    }
    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vs;
    desc.fragmentShader = *fs;
    desc.colorFormatCount = 1;
    desc.colorFormats[0] = rhi::Format::Rgba16Float;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.debugName = "DeferredLighting";
    auto pipeline = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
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
        extent.width == 0 || extent.height == 0 || !std::isfinite(inputs.receiverDepthBias) ||
        inputs.receiverDepthBias < 0 || !std::isfinite(inputs.pcfRadiusTexels) ||
        inputs.pcfRadiusTexels < 0) {
        return invalid("DeferredLightingPass invalid frame/light extent or PCF parameters");
    }
    for (const auto& binding : kLightingGBufferBindings) {
        auto d = graph.textureDesc(inputs.gbuffer.*binding.texture);
        if (!d || d->width != extent.width || d->height != extent.height ||
            d->type != rhi::ImageType::Image2D || d->format != binding.format ||
            d->arrayLayers != 1 || d->mipLevels != 1 || d->samples != rhi::SampleCount::Count1) {
            return invalid("DeferredLightingPass GBuffer formats or extents differ");
        }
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
    struct Data {
        LightingGBufferReads gbuffer;
        RgBufferRead frame, light;
        RgSampledTexture shadow, irradiance, specular, brdf;
    };
    const auto pipeline = m_pipeline;
    const auto samplers = m_samplerSlots;
    graph.addRasterPass<Data>(
        "DeferredLighting",
        [&](RasterPassBuilder& b, Data& d) {
            d.gbuffer = LightingGBufferReads::declare(b, inputs.gbuffer);
            d.frame = b.readBuffer(inputs.frame, rhi::ShaderStage::Fragment);
            d.light = b.readBuffer(inputs.light, rhi::ShaderStage::Fragment);
            if (inputs.shadow) {
                d.shadow = b.readTexture(*inputs.shadow, rhi::ImageAspect::Depth);
            }
            if (inputs.environment) {
                d.irradiance = b.readTexture(inputs.environment->irradiance);
                d.specular = b.readTexture(inputs.environment->specular);
                d.brdf = b.readTexture(inputs.environment->brdf);
            }
            output = b.writeColor(
                0,
                target,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{0, 0, 0, 1}});
        },
        [pipeline, samplers, inputs](RasterContext& context, const Data& d) {
            gpu::RenderLightingPushParams push{};
            d.gbuffer.resolveInto(context, push);
            push.frameSlot = context.bufferSlot(d.frame);
            push.lightSlot = context.bufferSlot(d.light);
            push.linearSampler = samplers[0];
            push.shadowSampler = samplers[1];
            push.depthBias = inputs.receiverDepthBias;
            push.pcfRadius = inputs.pcfRadiusTexels;
            if (inputs.shadow) {
                push.flags |= 1;
                push.shadowSlot = context.sampledSlot(d.shadow);
            }
            if (inputs.environment) {
                push.flags |= 2;
                push.irradianceSlot = context.sampledSlot(d.irradiance);
                push.specularSlot = context.sampledSlot(d.specular);
                push.brdfSlot = context.sampledSlot(d.brdf);
                push.environmentRotation = inputs.environment->rotationRadians;
            }
            context.bindPipeline(pipeline);
            context.pushConstants(push);
            context.draw(3);
        });
    return output;
}
} // namespace ar::render
