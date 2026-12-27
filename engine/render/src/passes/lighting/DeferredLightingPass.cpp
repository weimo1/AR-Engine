#include "passes/lighting/DeferredLightingPass.h"

#include <string>
#include <utility>

#include "FrameGpu.h"
#include "LightGpu.h"
#include "passes/common/FrameBlackboard.h"

namespace ar::render {

Texture DeferredLightingPass::render(
    RenderContext& ctx, const DeferredLightingInputs& inputs, rhi::Extent2D extent) const {
    if (auto ok = requireNonEmptyExtent("DeferredLightingPass", "extent", extent); !ok) {
        ctx.fail(std::move(ok.error()));
        return {};
    }
    if (auto ok = requireNonNegativeFinite(
            "DeferredLightingPass", "receiverDepthBias", inputs.receiverDepthBias);
        !ok) {
        ctx.fail(std::move(ok.error()));
        return {};
    }
    if (auto ok = requireNonNegativeFinite(
            "DeferredLightingPass", "pcfRadiusTexels", inputs.pcfRadiusTexels);
        !ok) {
        ctx.fail(std::move(ok.error()));
        return {};
    }
    if (inputs.localLightCount > gpu::kMaxLocalLights) {
        ctx.fail(makeContractError(
            "DeferredLightingPass",
            "localLightCount",
            "<= " + std::to_string(gpu::kMaxLocalLights),
            std::to_string(inputs.localLightCount)));
        return {};
    }
    if (inputs.environment) {
        if (auto ok = requireFinite(
                "DeferredLightingPass",
                "environment.rotationRadians",
                inputs.environment->rotationRadians);
            !ok) {
            ctx.fail(std::move(ok.error()));
            return {};
        }
    }

    using LightPush = gpu::RenderLightingPushParams;
    auto hdr = ctx.createTexture({"LightingHDR", rhi::Format::Rgba16Float, extent});
    auto draw = ctx.fullscreen(m_lighting);
    LightPush params{};
    params.localLightCount = inputs.localLightCount;
    params.depthBias = inputs.receiverDepthBias;
    params.pcfRadius = inputs.pcfRadiusTexels;

    // Required GBuffer surface + frame/directional light buffers.
    draw.bindDepth(
        &LightPush::depthSlot, ctx.texture(inputs.gbuffer.depth), extent, "gbuffer.depth");
    draw.bindTexture(
        &LightPush::normalSlot, ctx.texture(inputs.gbuffer.normal), extent, "gbuffer.normal");
    draw.bindTexture(
        &LightPush::baseSlot, ctx.texture(inputs.gbuffer.baseColor), extent, "gbuffer.baseColor");
    draw.bindTexture(
        &LightPush::materialSlot, ctx.texture(inputs.gbuffer.material), extent, "gbuffer.material");
    draw.bindTexture(
        &LightPush::emissiveSlot,
        ctx.texture(inputs.gbuffer.emissiveAo),
        extent,
        "gbuffer.emissiveAo");
    draw.bindBuffer(&LightPush::frameSlot, ctx.buffer(inputs.frame), 1u, "frame");
    draw.bindBuffer(&LightPush::lightSlot, ctx.buffer(inputs.light), 1u, "light");
    draw.bindSampler(&LightPush::linearSampler, m_samplerSlots[0]);
    draw.bindSampler(&LightPush::shadowSampler, m_samplerSlots[1]);

    // Optional features: declare graph dependencies only when enabled so dead-pass culling prunes
    // unused producers.
    if (inputs.localLightCount > 0u) {
        draw.bindBuffer(
            &LightPush::localLightsSlot,
            ctx.buffer(inputs.localLights),
            inputs.localLightCount,
            "localLights");
    }
    if (inputs.shadow) {
        if (inputs.shadowCascades.has_value()) {
            draw.bindDepthArray(
                &LightPush::shadowSlot,
                ctx.texture(*inputs.shadow),
                inputs.shadowCascadeCount,
                std::nullopt,
                "shadowCascadesArray");
            draw.bindBuffer(
                &LightPush::shadowCascadeSlot,
                ctx.buffer(*inputs.shadowCascades),
                1u,
                "shadowCascades");
            params.flags |= gpu::kShadowFlagEnabled | gpu::kShadowFlagCsm;
            if (inputs.visualizeCascades) {
                params.flags |= gpu::kShadowFlagVisualizeCascades;
            }
        } else {
            draw.bindDepth(
                &LightPush::shadowSlot, ctx.texture(*inputs.shadow), std::nullopt, "shadow");
            params.flags |= gpu::kShadowFlagEnabled;
        }
    }
    if (inputs.environment) {
        draw.bindCube(
            &LightPush::irradianceSlot,
            ctx.texture(inputs.environment->irradiance),
            "environment.irradiance");
        draw.bindCube(
            &LightPush::specularSlot,
            ctx.texture(inputs.environment->specular),
            "environment.specular");
        draw.bindTexture(
            &LightPush::brdfSlot,
            ctx.texture(inputs.environment->brdf),
            std::nullopt,
            "environment.brdf");
        params.flags |= 2u;
        params.environmentRotation = inputs.environment->rotationRadians;
    }
    if (inputs.screenSpaceAo) {
        draw.bindTexture(
            &LightPush::gtaoSlot, ctx.texture(*inputs.screenSpaceAo), extent, "screenSpaceAo");
        params.flags |= 4u;
        if (inputs.debugVisualizeGtao) {
            params.flags |= 8u;
        }
    }

    draw.pushConstants(params);
    draw.drawTo(hdr.clear(rhi::ClearColorValue{{0.0F, 0.0F, 0.0F, 1.0F}}));
    return hdr.current();
}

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
    FullscreenProgram<gpu::RenderLightingPushParams> nextLighting{};
    auto ok = prepareFullscreenStages(
        ctx, {nextLighting.stage("render_deferred.frag", rhi::Format::Rgba16Float)});
    if (!ok) {
        return ok;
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
    m_lighting = nextLighting;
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
    m_lighting.reset();
}

std::expected<RgTexture, core::Error> DeferredLightingPass::addToGraph(
    RenderGraph& graph, const DeferredLightingInputs& inputs, rhi::Extent2D extent) const {
    if (!m_lighting.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "DeferredLightingPass requires successful prepare"});
    }
    auto out = buildEffect<Texture>(graph, "DeferredLightingPass", {}, [&](RenderContext& ctx) {
        return render(ctx, inputs, extent);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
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
        if (bb.shadow.isCsm && bb.shadow.cascadeBuffer.valid()) {
            inputs.shadowCascades = bb.shadow.cascadeBuffer;
            inputs.shadowCascadeCount = bb.shadow.cascadeCount;
            inputs.visualizeCascades = bb.shadow.visualizeCascades;
        }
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
