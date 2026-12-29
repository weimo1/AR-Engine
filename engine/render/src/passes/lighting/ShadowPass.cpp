#include "passes/lighting/ShadowPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>

#include "passes/lighting/ShadowDraw.h"
#include "render/graph/RenderGraph.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {
namespace {

constexpr std::array<const char*, kMaxShadowCascades> kCascadePassNames{
    "ShadowCascade0", "ShadowCascade1", "ShadowCascade2", "ShadowCascade3"};

} // namespace

std::expected<void, core::Error>
ShadowPass::prepare(PassPrepareContext& context, std::optional<std::uint32_t> sharedSamplerSlot) {
    auto stagedSampler = m_sampler.stage(
        context,
        "ShadowPass",
        rhi::SamplerPreset::LinearAnisoRepeat,
        &SharedSamplerSlots::materialRepeat,
        sharedSamplerSlot);
    if (!stagedSampler) {
        return std::unexpected(std::move(stagedSampler.error()));
    }

    auto depthVertex = context.shaders().getOrLoad("render_scene_shadow.vert");
    if (!depthVertex) {
        return std::unexpected(depthVertex.error());
    }
    auto maskVertex = context.shaders().getOrLoad("render_scene_shadow_mask.vert");
    if (!maskVertex) {
        return std::unexpected(maskVertex.error());
    }
    auto maskFragment = context.shaders().getOrLoad("render_scene_shadow_mask.frag");
    if (!maskFragment) {
        return std::unexpected(maskFragment.error());
    }

    rhi::GraphicsPipelineDesc depthDesc{};
    depthDesc.vertexShader = *depthVertex;
    depthDesc.vertexInput = packedPositionVertexInput();
    depthDesc.colorFormatCount = 0u;
    depthDesc.depthFormat = rhi::Format::D32Sfloat;
    depthDesc.raster.cullMode = rhi::CullMode::None;
    depthDesc.raster.depthBiasEnable = true;
    depthDesc.raster.depthBiasConstantFactor = 1.5F;
    depthDesc.raster.depthBiasSlopeFactor = 2.0F;
    depthDesc.depthStencil = {true, true, rhi::CompareOp::LessOrEqual};
    depthDesc.debugName = "SceneShadow";
    auto depthPipeline = context.pipelines().getOrCreateGraphicsPipeline(depthDesc);
    if (!depthPipeline) {
        return std::unexpected(depthPipeline.error());
    }

    rhi::GraphicsPipelineDesc maskDesc = depthDesc;
    maskDesc.vertexShader = *maskVertex;
    maskDesc.fragmentShader = *maskFragment;
    maskDesc.vertexInput = packedPositionUvVertexInput();
    maskDesc.debugName = "SceneShadowAlphaMask";
    auto maskPipeline = context.pipelines().getOrCreateGraphicsPipeline(maskDesc);
    if (!maskPipeline) {
        return std::unexpected(maskPipeline.error());
    }

    stagedSampler->commit();
    m_pipeline = *depthPipeline;
    m_alphaMaskPipeline = *maskPipeline;
    m_maxIndirectDraws = context.caps().maxDrawIndirectCount;
    m_supportsIndirect = context.caps().supportsMultiDrawIndirect &&
                         context.caps().supportsMultiDrawIndirectCount &&
                         context.caps().supportsDrawIndirectFirstInstance;
    return {};
}

void ShadowPass::release(rhi::BindingSystem& binding) noexcept {
    m_sampler.release(binding);
    m_pipeline = {};
    m_alphaMaskPipeline = {};
    m_maxIndirectDraws = 0u;
    m_supportsIndirect = false;
}

Texture ShadowPass::render(
    RenderContext& ctx,
    const SceneGeometryInputs& casters,
    const DirectionalShadowView& light,
    std::optional<SceneGeometryInputs> maskCasters) const {
    if (ctx.failed()) {
        return {};
    }
    if (light.resolution < kMinShadowResolution || light.resolution > kMaxShadowResolution ||
        !std::ranges::all_of(
            light.lightViewProj, [](float value) { return std::isfinite(value); })) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShadowPass light or geometry extent is invalid"});
        return {};
    }

    const ShadowDrawPipelines pipelines{
        .depthPipeline = m_pipeline,
        .alphaMaskPipeline = m_alphaMaskPipeline,
        .samplerSlot = m_sampler.slot(),
        .indirectCaps = IndirectDrawCaps{m_supportsIndirect, m_maxIndirectDraws},
    };
    auto layer = prepareShadowLayerDraws(
        ctx.graph(), "ShadowPass", "ShadowPass.mask", casters, maskCasters, pipelines.indirectCaps);
    if (!layer) {
        ctx.fail(std::move(layer.error()));
        return {};
    }

    auto shadowTarget = ctx.createTexture(
        {"ShadowDepth", rhi::Format::D32Sfloat, {light.resolution, light.resolution}});
    if (ctx.failed()) {
        return {};
    }
    // Standard-Z shadow depth clears to 1.0F (distinct from main-view Reverse-Z clear 0.0F).
    const auto depthIntent = shadowTarget.clearStandardDepth();
    const ShadowLightBinding lightBinding{.lightViewProj = light.lightViewProj};
    auto output = addShadowLayerRasterPass(
        ctx.graph(), "Shadow", *layer, pipelines, lightBinding, depthIntent);
    if (!output) {
        ctx.fail(std::move(output.error()));
        return {};
    }
    depthIntent.commitVersion(*output);
    return shadowTarget.current();
}

Texture ShadowPass::renderCascades(
    RenderContext& ctx,
    const CascadeShadowSet& cascades,
    std::span<const SceneGeometryInputs> cascadeCasters,
    std::span<const std::optional<SceneGeometryInputs>> cascadeMaskCasters) const {
    if (ctx.failed()) {
        return {};
    }
    if (cascades.cascadeCount < 1u || cascades.cascadeCount > kMaxShadowCascades ||
        cascades.resolution < kMinShadowResolution || cascades.resolution > kMaxShadowResolution ||
        cascadeCasters.size() < cascades.cascadeCount ||
        (!cascadeMaskCasters.empty() && cascadeMaskCasters.size() < cascades.cascadeCount)) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShadowPass::renderCascades invalid cascade count, resolution, or caster spans"});
        return {};
    }

    auto shadowArray = ctx.createTexture({
        .name = "ShadowCascadeArray",
        .format = rhi::Format::D32Sfloat,
        .extent = {cascades.resolution, cascades.resolution},
        .mipLevels = 1u,
        .arrayLayers = cascades.cascadeCount,
    });
    if (ctx.failed()) {
        return {};
    }

    const ShadowDrawPipelines pipelines{
        .depthPipeline = m_pipeline,
        .alphaMaskPipeline = m_alphaMaskPipeline,
        .samplerSlot = m_sampler.slot(),
        .indirectCaps = IndirectDrawCaps{m_supportsIndirect, m_maxIndirectDraws},
    };

    for (std::uint32_t c = 0u; c < cascades.cascadeCount; ++c) {
        const auto& cascade = cascades.cascades[c];
        if (!std::ranges::all_of(
                cascade.lightViewProj, [](float value) { return std::isfinite(value); })) {
            ctx.fail(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "ShadowPass::renderCascades non-finite cascade lightViewProj"});
            return {};
        }

        const std::optional<SceneGeometryInputs> maskCasters =
            !cascadeMaskCasters.empty() ? cascadeMaskCasters[c] : std::nullopt;
        auto layer = prepareShadowLayerDraws(
            ctx.graph(),
            kCascadePassNames[c],
            "ShadowPass.cascadeMask",
            cascadeCasters[c],
            maskCasters,
            pipelines.indirectCaps);
        if (!layer) {
            ctx.fail(std::move(layer.error()));
            return {};
        }

        const auto depthIntent = shadowArray.clearStandardDepthLayer(c);
        const ShadowLightBinding lightBinding{.lightViewProj = cascade.lightViewProj};
        auto output = addShadowLayerRasterPass(
            ctx.graph(), kCascadePassNames[c], *layer, pipelines, lightBinding, depthIntent);
        if (!output) {
            ctx.fail(std::move(output.error()));
            return {};
        }
        depthIntent.commitVersion(*output);
    }

    return shadowArray.current();
}

std::expected<RgTexture, core::Error> ShadowPass::addCascadesToGraph(
    RenderGraph& graph,
    const CascadeShadowSet& cascades,
    std::span<const SceneGeometryInputs> cascadeCasters,
    std::span<const std::optional<SceneGeometryInputs>> cascadeMaskCasters) const {
    if (!m_pipeline.valid() || !m_alphaMaskPipeline.valid() || !m_sampler.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShadowPass requires successful prepare"});
    }
    auto out = buildEffect<Texture>(graph, "ShadowPass", {}, [&](RenderContext& ctx) {
        return renderCascades(ctx, cascades, cascadeCasters, cascadeMaskCasters);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

Texture ShadowPass::renderGpuCascades(
    RenderContext& ctx,
    RgBuffer shadowCascadeBuffer,
    std::uint32_t cascadeCount,
    std::uint32_t resolution,
    std::span<const SceneGeometryInputs> cascadeCasters,
    std::span<const std::optional<SceneGeometryInputs>> cascadeMaskCasters) const {
    if (ctx.failed()) {
        return {};
    }
    if (!shadowCascadeBuffer.valid() || cascadeCount < 1u || cascadeCount > kMaxShadowCascades ||
        resolution < kMinShadowResolution || resolution > kMaxShadowResolution ||
        cascadeCasters.size() < cascadeCount ||
        (!cascadeMaskCasters.empty() && cascadeMaskCasters.size() < cascadeCount)) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShadowPass::renderGpuCascades invalid cascade buffer, count, resolution, or "
                "caster spans"});
        return {};
    }

    auto shadowArray = ctx.createTexture({
        .name = "ShadowCascadeArray",
        .format = rhi::Format::D32Sfloat,
        .extent = {resolution, resolution},
        .mipLevels = 1u,
        .arrayLayers = cascadeCount,
    });
    if (ctx.failed()) {
        return {};
    }

    const ShadowDrawPipelines pipelines{
        .depthPipeline = m_pipeline,
        .alphaMaskPipeline = m_alphaMaskPipeline,
        .samplerSlot = m_sampler.slot(),
        .indirectCaps = IndirectDrawCaps{m_supportsIndirect, m_maxIndirectDraws},
    };

    for (std::uint32_t c = 0u; c < cascadeCount; ++c) {
        const std::optional<SceneGeometryInputs> maskCasters =
            !cascadeMaskCasters.empty() ? cascadeMaskCasters[c] : std::nullopt;
        auto layer = prepareShadowLayerDraws(
            ctx.graph(),
            kCascadePassNames[c],
            "ShadowPass.cascadeMask",
            cascadeCasters[c],
            maskCasters,
            pipelines.indirectCaps);
        if (!layer) {
            ctx.fail(std::move(layer.error()));
            return {};
        }

        const auto depthIntent = shadowArray.clearStandardDepthLayer(c);
        const ShadowLightBinding lightBinding{
            .gpuCascadeBuffer = shadowCascadeBuffer, .cascadeIndex = c};
        auto output = addShadowLayerRasterPass(
            ctx.graph(), kCascadePassNames[c], *layer, pipelines, lightBinding, depthIntent);
        if (!output) {
            ctx.fail(std::move(output.error()));
            return {};
        }
        depthIntent.commitVersion(*output);
    }

    return shadowArray.current();
}

std::expected<RgTexture, core::Error> ShadowPass::addGpuCascadesToGraph(
    RenderGraph& graph,
    RgBuffer shadowCascadeBuffer,
    std::uint32_t cascadeCount,
    std::uint32_t resolution,
    std::span<const SceneGeometryInputs> cascadeCasters,
    std::span<const std::optional<SceneGeometryInputs>> cascadeMaskCasters) const {
    if (!m_pipeline.valid() || !m_alphaMaskPipeline.valid() || !m_sampler.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShadowPass requires successful prepare"});
    }
    auto out = buildEffect<Texture>(graph, "ShadowPass", {}, [&](RenderContext& ctx) {
        return renderGpuCascades(
            ctx, shadowCascadeBuffer, cascadeCount, resolution, cascadeCasters, cascadeMaskCasters);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

std::expected<RgTexture, core::Error> ShadowPass::addToGraph(
    RenderGraph& graph,
    const SceneGeometryInputs& casters,
    const DirectionalShadowView& light,
    std::optional<SceneGeometryInputs> maskCasters) const {
    if (!m_pipeline.valid() || !m_alphaMaskPipeline.valid() || !m_sampler.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShadowPass requires successful prepare"});
    }
    auto out = buildEffect<Texture>(graph, "ShadowPass", {}, [&](RenderContext& ctx) {
        return render(ctx, casters, light, maskCasters);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

} // namespace ar::render
