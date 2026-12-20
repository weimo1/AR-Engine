#include "passes/atmosphere/SkyboxPass.h"

#include <utility>

#include "FrameGpu.h"

namespace ar::render {

Texture SkyboxPass::render(
    RenderContext& ctx,
    TextureTarget& hdrTarget,
    Texture depth,
    Texture environment,
    Buffer camera,
    float intensity,
    float rotationRadians) const {
    if (auto ok = requireNonNegativeFinite("SkyboxPass", "intensity", intensity); !ok) {
        ctx.fail(std::move(ok.error()));
        return {};
    }
    if (auto ok = requireFinite("SkyboxPass", "rotationRadians", rotationRadians); !ok) {
        ctx.fail(std::move(ok.error()));
        return {};
    }

    using SkyPush = gpu::RenderSkyboxPushParams;
    auto draw = ctx.fullscreen(m_skybox);
    SkyPush params{};
    params.intensity = intensity;
    params.rotationRadians = rotationRadians;

    draw.bindDepth(&SkyPush::depthSlot, depth, hdrTarget.extent());
    draw.bindCube(&SkyPush::environmentSlot, environment);
    draw.bindBuffer(&SkyPush::frameSlot, camera);
    draw.bindSampler(&SkyPush::samplerSlot, m_sampler.slot());
    draw.pushConstants(params);
    draw.drawTo(hdrTarget.blendInto());
    return hdrTarget.current();
}

std::expected<void, core::Error>
SkyboxPass::prepare(PassPrepareContext& context, std::optional<std::uint32_t> sharedSamplerSlot) {
    auto stagedSampler = m_sampler.stage(
        context,
        "SkyboxPass",
        rhi::SamplerPreset::LinearMipClamp,
        &SharedSamplerSlots::linearMipClamp,
        sharedSamplerSlot);
    if (!stagedSampler) {
        return std::unexpected(std::move(stagedSampler.error()));
    }

    FullscreenProgram<gpu::RenderSkyboxPushParams> next{};
    auto ok = prepareFullscreenStages(
        context, {next.stage("render_skybox.frag", rhi::Format::Rgba16Float)});
    if (!ok) {
        return ok;
    }

    stagedSampler->commit();
    m_skybox = next;
    return {};
}

void SkyboxPass::release(rhi::BindingSystem& binding) noexcept {
    m_sampler.release(binding);
    m_skybox.reset();
}

std::expected<RgTexture, core::Error>
SkyboxPass::addToGraph(RenderGraph& graph, const SkyboxInputs& inputs) const {
    if (!m_skybox.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "SkyboxPass requires successful prepare"});
    }
    auto hdrDesc = requireImage2D(graph, "SkyboxPass", "hdr", inputs.hdr, rhi::Format::Rgba16Float);
    if (!hdrDesc) {
        return std::unexpected(std::move(hdrDesc.error()));
    }
    auto out = buildEffect<Texture>(graph, "SkyboxPass", {}, [&](RenderContext& ctx) {
        auto hdrTarget = ctx.borrowTarget(inputs.hdr);
        return render(
            ctx,
            hdrTarget,
            ctx.texture(inputs.depth),
            ctx.texture(inputs.environment),
            ctx.buffer(inputs.frame),
            inputs.intensity,
            inputs.rotationRadians);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

std::expected<RgTexture, core::Error> SkyboxPass::addToGraph(
    RenderGraph& graph,
    FrameBlackboard& bb,
    RgTexture environment,
    float intensity,
    float rotationRadians) const {
    auto sky = addToGraph(
        graph,
        SkyboxInputs{
            bb.post.hdrSceneColor,
            bb.gbuffer.depth,
            environment,
            bb.cameraFrameBuffer,
            intensity,
            rotationRadians});
    if (sky) {
        bb.post.hdrSceneColor = *sky;
    }
    return sky;
}

} // namespace ar::render
