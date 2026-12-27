#include "passes/lighting/ShadowPass.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/PassContext.h"
#include "InstanceGpu.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>
#include <string>
#include "MaterialGpu.h"
#include "params/LightingParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/RasterViewport.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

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

    const IndirectDrawCaps indirectCaps{m_supportsIndirect, m_maxIndirectDraws};
    const bool hasOpaqueDraws = casters.instanceCount != 0u;
    auto opaquePlan = buildGeometryDrawPlan(
        ctx.graph(),
        "ShadowPass",
        casters,
        indirectCaps,
        GeometryDrawOptions{.requireMaterials = false});
    if (!opaquePlan) {
        ctx.fail(std::move(opaquePlan.error()));
        return {};
    }

    const bool hasMaskCasters = maskCasters.has_value() && maskCasters->instanceCount != 0u;
    std::optional<GeometryDrawPlan> maskPlan;
    if (maskCasters.has_value()) {
        auto builtMaskPlan = buildGeometryDrawPlan(
            ctx.graph(),
            "ShadowPass.mask",
            *maskCasters,
            indirectCaps,
            GeometryDrawOptions{.requireMaterials = hasMaskCasters});
        if (!builtMaskPlan) {
            ctx.fail(std::move(builtMaskPlan.error()));
            return {};
        }
        maskPlan = *builtMaskPlan;
    }

    auto shadowTarget = ctx.createTexture(
        {"ShadowDepth", rhi::Format::D32Sfloat, {light.resolution, light.resolution}});
    if (ctx.failed()) {
        return {};
    }
    // Standard-Z shadow depth clears to 1.0F (distinct from main-view Reverse-Z clear 0.0F).
    const auto depthIntent = shadowTarget.clearStandardDepth();

    struct Data {
        RgVertexBuffer vertices{};
        RgIndexBuffer indices{};
        RgBufferRead instances{};
        GeometryDrawBindings draws{};

        RgVertexBuffer maskVertices{};
        RgIndexBuffer maskIndices{};
        RgBufferRead maskInstances{};
        RgBufferRead maskMaterials{};
        GeometryDrawBindings maskDraws{};
    };
    RgTexture output{};
    const auto depthPipeline = m_pipeline;
    const auto maskPipeline = m_alphaMaskPipeline;
    const auto samplerSlot = m_sampler.slot();
    const auto lightViewProj = light.lightViewProj;
    const auto passResult = addCheckedRasterPass<Data>(
        ctx.graph(),
        "Shadow",
        [&](RasterPassBuilder& builder, Data& data) {
            if (hasOpaqueDraws) {
                data.vertices = builder.useVertexBuffer(casters.vertices);
                data.indices = builder.useIndexBuffer(casters.indices);
                data.instances = builder.readBuffer(casters.instances, rhi::ShaderStage::Vertex);
                data.draws = declareGeometryDrawPlan(builder, *opaquePlan);
            }
            if (hasMaskCasters) {
                const auto& mask = *maskCasters;
                data.maskVertices = (hasOpaqueDraws && mask.vertices == casters.vertices)
                                        ? data.vertices
                                        : builder.useVertexBuffer(mask.vertices);
                data.maskIndices = (hasOpaqueDraws && mask.indices == casters.indices)
                                       ? data.indices
                                       : builder.useIndexBuffer(mask.indices);
                data.maskInstances = builder.readBuffer(mask.instances, rhi::ShaderStage::Vertex);
                data.maskMaterials = builder.readBuffer(mask.materials, rhi::ShaderStage::Fragment);
                builder.readBindlessGroup(mask.materialTextures);
                data.maskDraws = declareGeometryDrawPlan(builder, *maskPlan);
            }
            output = builder.writeDepth(
                depthIntent.currentRg(),
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearDepthStencilValue{depthIntent.clearDepthValue(), 0u});
        },
        [depthPipeline, maskPipeline, samplerSlot, lightViewProj, hasOpaqueDraws, hasMaskCasters](
            RasterContext& context, const Data& data) {
            // Standard-Z light projection uses a positive viewport, matching the consumer's
            // lightNdc.xy * 0.5 + 0.5. Main-view negative-height viewport is independent.
            setPositiveYViewport(context);

            // 1. Pure depth-only pipeline for opaque shadow casters (no FS, zero alpha sampling).
            if (hasOpaqueDraws) {
                gpu::RenderShadowPushParams push{};
                std::copy_n(lightViewProj.begin(), 16, &push.lightViewProj[0][0]);
                push.instancesSlot = context.bufferSlot(data.instances);
                push.materialsSlot = 0u;
                push.samplerSlot = 0u;
                if (context.isBindingTraceActive()) [[unlikely]] {
                    BindingTracePassSnapshot snap{};
                    snap.passName = std::string(context.passLabel());
                    snap.shaderId = "render_scene_shadow.vert";
                    snap.variantLabel = "SHADOW_OPAQUE";
                    snap.backend = context.bindingBackend();
                    const auto bytes = std::as_bytes(std::span{&push, 1u});
                    snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
                    snap.bindings.push_back(context.inspectBufferBinding(
                        data.instances, "instancesSlot", "ReadBuffer"));
                    context.emitBindingTracePass(std::move(snap));
                }
                context.bindPipeline(depthPipeline);
                context.bindVertexBuffer(0u, data.vertices);
                context.bindIndexBuffer(data.indices);
                context.pushConstants(push);
                recordGeometryDrawPlan(context, data.draws);
            }

            // 2. Cutout depth pipeline for Alpha-Mask shadow casters (position + UV + alpha
            // discard).
            if (hasMaskCasters) {
                gpu::RenderShadowPushParams push{};
                std::copy_n(lightViewProj.begin(), 16, &push.lightViewProj[0][0]);
                push.instancesSlot = context.bufferSlot(data.maskInstances);
                push.materialsSlot = context.bufferSlot(data.maskMaterials);
                push.samplerSlot = samplerSlot;
                if (context.isBindingTraceActive()) [[unlikely]] {
                    BindingTracePassSnapshot snap{};
                    snap.passName = std::string(context.passLabel());
                    snap.shaderId = "render_scene_shadow_mask.frag";
                    snap.variantLabel = "SHADOW_MASK";
                    snap.backend = context.bindingBackend();
                    const auto bytes = std::as_bytes(std::span{&push, 1u});
                    snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
                    snap.bindings.reserve(3u);
                    snap.bindings.push_back(context.inspectBufferBinding(
                        data.maskInstances, "instancesSlot", "ReadBuffer"));
                    snap.bindings.push_back(context.inspectBufferBinding(
                        data.maskMaterials, "materialsSlot", "ReadBuffer"));
                    snap.bindings.push_back(
                        context.inspectSamplerBinding(samplerSlot, "samplerSlot", "Sampler"));
                    context.emitBindingTracePass(std::move(snap));
                }
                context.bindPipeline(maskPipeline);
                context.bindVertexBuffer(0u, data.maskVertices);
                context.bindIndexBuffer(data.maskIndices);
                context.pushConstants(push);
                recordGeometryDrawPlan(context, data.maskDraws);
            }
        });
    if (!passResult) {
        ctx.fail(passResult.error());
        return {};
    }
    depthIntent.commitVersion(output);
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

    const IndirectDrawCaps indirectCaps{m_supportsIndirect, m_maxIndirectDraws};
    const auto depthPipeline = m_pipeline;
    const auto maskPipeline = m_alphaMaskPipeline;
    const auto samplerSlot = m_sampler.slot();

    constexpr std::array<const char*, kMaxShadowCascades> kCascadePassNames{
        "ShadowCascade0", "ShadowCascade1", "ShadowCascade2", "ShadowCascade3"};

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

        const auto& casters = cascadeCasters[c];
        const bool hasOpaqueDraws = casters.instanceCount != 0u;
        auto opaquePlan = buildGeometryDrawPlan(
            ctx.graph(),
            kCascadePassNames[c],
            casters,
            indirectCaps,
            GeometryDrawOptions{.requireMaterials = false});
        if (!opaquePlan) {
            ctx.fail(std::move(opaquePlan.error()));
            return {};
        }

        const std::optional<SceneGeometryInputs> maskCasters =
            !cascadeMaskCasters.empty() ? cascadeMaskCasters[c] : std::nullopt;
        const bool hasMaskCasters = maskCasters.has_value() && maskCasters->instanceCount != 0u;
        std::optional<GeometryDrawPlan> maskPlan;
        if (maskCasters.has_value()) {
            auto builtMaskPlan = buildGeometryDrawPlan(
                ctx.graph(),
                "ShadowPass.cascadeMask",
                *maskCasters,
                indirectCaps,
                GeometryDrawOptions{.requireMaterials = hasMaskCasters});
            if (!builtMaskPlan) {
                ctx.fail(std::move(builtMaskPlan.error()));
                return {};
            }
            maskPlan = *builtMaskPlan;
        }

        const auto depthIntent = shadowArray.clearStandardDepthLayer(c);

        struct Data {
            RgVertexBuffer vertices{};
            RgIndexBuffer indices{};
            RgBufferRead instances{};
            GeometryDrawBindings draws{};

            RgVertexBuffer maskVertices{};
            RgIndexBuffer maskIndices{};
            RgBufferRead maskInstances{};
            RgBufferRead maskMaterials{};
            GeometryDrawBindings maskDraws{};
        };
        RgTexture output{};
        const auto lightViewProj = cascade.lightViewProj;
        const auto passResult = addCheckedRasterPass<Data>(
            ctx.graph(),
            kCascadePassNames[c],
            [&](RasterPassBuilder& builder, Data& data) {
                if (hasOpaqueDraws) {
                    data.vertices = builder.useVertexBuffer(casters.vertices);
                    data.indices = builder.useIndexBuffer(casters.indices);
                    data.instances =
                        builder.readBuffer(casters.instances, rhi::ShaderStage::Vertex);
                    data.draws = declareGeometryDrawPlan(builder, *opaquePlan);
                }
                if (hasMaskCasters) {
                    const auto& mask = *maskCasters;
                    data.maskVertices = (hasOpaqueDraws && mask.vertices == casters.vertices)
                                            ? data.vertices
                                            : builder.useVertexBuffer(mask.vertices);
                    data.maskIndices = (hasOpaqueDraws && mask.indices == casters.indices)
                                           ? data.indices
                                           : builder.useIndexBuffer(mask.indices);
                    data.maskInstances =
                        builder.readBuffer(mask.instances, rhi::ShaderStage::Vertex);
                    data.maskMaterials =
                        builder.readBuffer(mask.materials, rhi::ShaderStage::Fragment);
                    builder.readBindlessGroup(mask.materialTextures);
                    data.maskDraws = declareGeometryDrawPlan(builder, *maskPlan);
                }
                output = builder.writeDepth(
                    depthIntent.currentRg(),
                    rhi::LoadOp::Clear,
                    rhi::StoreOp::Store,
                    rhi::ClearDepthStencilValue{depthIntent.clearDepthValue(), 0u},
                    depthIntent.range());
            },
            [depthPipeline,
             maskPipeline,
             samplerSlot,
             lightViewProj,
             hasOpaqueDraws,
             hasMaskCasters](RasterContext& context, const Data& data) {
                setPositiveYViewport(context);

                if (hasOpaqueDraws) {
                    gpu::RenderShadowPushParams push{};
                    std::copy_n(lightViewProj.begin(), 16, &push.lightViewProj[0][0]);
                    push.instancesSlot = context.bufferSlot(data.instances);
                    push.materialsSlot = 0u;
                    push.samplerSlot = 0u;
                    if (context.isBindingTraceActive()) [[unlikely]] {
                        BindingTracePassSnapshot snap{};
                        snap.passName = std::string(context.passLabel());
                        snap.shaderId = "render_scene_shadow.vert";
                        snap.variantLabel = "SHADOW_OPAQUE";
                        snap.backend = context.bindingBackend();
                        const auto bytes = std::as_bytes(std::span{&push, 1u});
                        snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
                        snap.bindings.push_back(context.inspectBufferBinding(
                            data.instances, "instancesSlot", "ReadBuffer"));
                        context.emitBindingTracePass(std::move(snap));
                    }
                    context.bindPipeline(depthPipeline);
                    context.bindVertexBuffer(0u, data.vertices);
                    context.bindIndexBuffer(data.indices);
                    context.pushConstants(push);
                    recordGeometryDrawPlan(context, data.draws);
                }

                if (hasMaskCasters) {
                    gpu::RenderShadowPushParams push{};
                    std::copy_n(lightViewProj.begin(), 16, &push.lightViewProj[0][0]);
                    push.instancesSlot = context.bufferSlot(data.maskInstances);
                    push.materialsSlot = context.bufferSlot(data.maskMaterials);
                    push.samplerSlot = samplerSlot;
                    if (context.isBindingTraceActive()) [[unlikely]] {
                        BindingTracePassSnapshot snap{};
                        snap.passName = std::string(context.passLabel());
                        snap.shaderId = "render_scene_shadow_mask.frag";
                        snap.variantLabel = "SHADOW_MASK";
                        snap.backend = context.bindingBackend();
                        const auto bytes = std::as_bytes(std::span{&push, 1u});
                        snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
                        snap.bindings.reserve(3u);
                        snap.bindings.push_back(context.inspectBufferBinding(
                            data.maskInstances, "instancesSlot", "ReadBuffer"));
                        snap.bindings.push_back(context.inspectBufferBinding(
                            data.maskMaterials, "materialsSlot", "ReadBuffer"));
                        snap.bindings.push_back(
                            context.inspectSamplerBinding(samplerSlot, "samplerSlot", "Sampler"));
                        context.emitBindingTracePass(std::move(snap));
                    }
                    context.bindPipeline(maskPipeline);
                    context.bindVertexBuffer(0u, data.maskVertices);
                    context.bindIndexBuffer(data.maskIndices);
                    context.pushConstants(push);
                    recordGeometryDrawPlan(context, data.maskDraws);
                }
            });
        if (!passResult) {
            ctx.fail(passResult.error());
            return {};
        }
        depthIntent.commitVersion(output);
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
