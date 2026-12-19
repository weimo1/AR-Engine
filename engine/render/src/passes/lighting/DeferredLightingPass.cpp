#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/SurfaceReads.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/PassContext.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/EffectPass.h"
#include "passes/common/FullscreenPipeline.h"
#include "passes/common/PassInputContracts.h"
#include <algorithm>
#include <string>
#include "FrameGpu.h"
#include "LightGpu.h"
#include "params/LightingParams.h"
namespace ar::render {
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
namespace {

[[nodiscard]] std::expected<void, core::Error> validateDeferredLightingInputs(
    const RenderGraph& graph, const DeferredLightingInputs& inputs, rhi::Extent2D extent) {
    PassInputValidator check(graph, "DeferredLightingPass");
    check.nonEmptyExtent("extent", extent)
        .bufferElements<gpu::FrameGpu>("frame", inputs.frame)
        .bufferElements<gpu::LightGpu>("light", inputs.light)
        .nonNegativeFinite("receiverDepthBias", inputs.receiverDepthBias)
        .nonNegativeFinite("pcfRadiusTexels", inputs.pcfRadiusTexels)
        .image2D("gbuffer.baseColor", inputs.gbuffer.baseColor, rhi::Format::Rgba8Unorm, extent)
        .image2D("gbuffer.normal", inputs.gbuffer.normal, rhi::Format::Rgba16Float, extent)
        .image2D("gbuffer.material", inputs.gbuffer.material, rhi::Format::Rg8Unorm, extent)
        .image2D("gbuffer.emissiveAo", inputs.gbuffer.emissiveAo, rhi::Format::Rgba16Float, extent)
        .image2D("gbuffer.depth", inputs.gbuffer.depth, rhi::Format::D32Sfloat, extent);
    if (check.ok() && inputs.localLightCount > gpu::kMaxLocalLights) {
        return std::unexpected(makeContractError(
            "DeferredLightingPass",
            "localLightCount",
            "<= " + std::to_string(gpu::kMaxLocalLights),
            std::to_string(inputs.localLightCount)));
    }
    if (inputs.localLightCount > 0u) {
        check.bufferElements<gpu::LocalLightGpu>(
            "localLights", inputs.localLights, inputs.localLightCount);
    }
    if (inputs.shadow) {
        check.image2D("shadow", *inputs.shadow, rhi::Format::D32Sfloat, std::nullopt, false);
    }
    if (inputs.environment) {
        check.finite("environment.rotationRadians", inputs.environment->rotationRadians)
            .colorCube("environment.irradiance", inputs.environment->irradiance)
            .colorCube("environment.specular", inputs.environment->specular)
            .color2D("environment.brdf", inputs.environment->brdf, std::nullopt, false);
    }
    if (inputs.screenSpaceAo) {
        check.color2D("screenSpaceAo", *inputs.screenSpaceAo, extent, false);
    }
    return std::move(check).finish();
}

} // namespace

std::expected<RgTexture, core::Error> DeferredLightingPass::addToGraph(
    RenderGraph& graph, const DeferredLightingInputs& inputs, rhi::Extent2D extent) const {
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "DeferredLightingPass requires successful prepare"});
    }
    if (auto valid = validateDeferredLightingInputs(graph, inputs, extent); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    RgTextureDesc desc{};
    desc.format = rhi::Format::Rgba16Float;
    desc.width = extent.width;
    desc.height = extent.height;
    auto target = graph.createTexture("LightingHDR", desc);
    RgTexture output{};
    struct PassData {
        detail::SurfaceReads surface{};
        TextureInput baseColor{};
        TextureInput metallicRoughness{};
        TextureInput emissiveAo{};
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
    const auto passResult = addCheckedRasterPass<PassData>(
        graph,
        "DeferredLighting",
        [&](RasterPassBuilder& b, PassData& d) {
            d.surface = detail::SurfaceReads::declare(
                b, inputs.gbuffer.depth, inputs.gbuffer.normal, inputs.frame);
            d.baseColor = b.readTexture(inputs.gbuffer.baseColor);
            d.metallicRoughness = b.readTexture(inputs.gbuffer.material);
            d.emissiveAo = b.readTexture(inputs.gbuffer.emissiveAo);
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
            d.surface.bind(context, push);
            push.baseSlot = context.sampledSlot(d.baseColor);
            push.materialSlot = context.sampledSlot(d.metallicRoughness);
            push.emissiveSlot = context.sampledSlot(d.emissiveAo);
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
    if (!passResult) {
        return std::unexpected(passResult.error());
    }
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
    inputs.frame = bb.cameraFrameBuffer;
    inputs.light = bb.directionalLightBuffer;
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
