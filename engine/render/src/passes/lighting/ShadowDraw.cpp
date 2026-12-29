#include "passes/lighting/ShadowDraw.h"

#include <algorithm>
#include <span>
#include <string>

#include "params/LightingParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/RasterViewport.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"

namespace ar::render {
namespace {

void fillShadowPushMatrix(
    gpu::RenderShadowPushParams& push,
    const ShadowLightBinding& lightBinding,
    std::uint32_t gpuCascadeSlot) noexcept {
    if (lightBinding.usesGpuCascade()) {
        push.flags = gpu::kShadowPushUseGpuCascade;
        push.cascadeBufferSlot = gpuCascadeSlot;
        push.cascadeIndex = lightBinding.cascadeIndex;
    } else {
        std::copy_n(lightBinding.lightViewProj.begin(), 16, &push.lightViewProj[0][0]);
    }
}

void emitOpaqueShadowTrace(
    RasterContext& context,
    const ShadowLayerPassData& data,
    const gpu::RenderShadowPushParams& push,
    bool usesGpuCascade) {
    BindingTracePassSnapshot snap{};
    snap.passName = std::string(context.passLabel());
    snap.shaderId = "render_scene_shadow.vert";
    snap.variantLabel = usesGpuCascade ? "SHADOW_OPAQUE_GPU_CSM" : "SHADOW_OPAQUE";
    snap.backend = context.bindingBackend();
    const auto bytes = std::as_bytes(std::span{&push, 1u});
    snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
    snap.bindings.reserve(usesGpuCascade ? 2u : 1u);
    snap.bindings.push_back(
        context.inspectBufferBinding(data.instances, "instancesSlot", "ReadBuffer"));
    if (usesGpuCascade) {
        snap.bindings.push_back(
            context.inspectBufferBinding(data.gpuCascadeBuf, "cascadeBufferSlot", "ReadBuffer"));
    }
    context.emitBindingTracePass(std::move(snap));
}

void emitMaskShadowTrace(
    RasterContext& context,
    const ShadowLayerPassData& data,
    std::uint32_t samplerSlot,
    const gpu::RenderShadowPushParams& push,
    bool usesGpuCascade) {
    BindingTracePassSnapshot snap{};
    snap.passName = std::string(context.passLabel());
    snap.shaderId = "render_scene_shadow_mask.frag";
    snap.variantLabel = usesGpuCascade ? "SHADOW_MASK_GPU_CSM" : "SHADOW_MASK";
    snap.backend = context.bindingBackend();
    const auto bytes = std::as_bytes(std::span{&push, 1u});
    snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
    snap.bindings.reserve(usesGpuCascade ? 4u : 3u);
    snap.bindings.push_back(
        context.inspectBufferBinding(data.maskInstances, "instancesSlot", "ReadBuffer"));
    snap.bindings.push_back(
        context.inspectBufferBinding(data.maskMaterials, "materialsSlot", "ReadBuffer"));
    snap.bindings.push_back(context.inspectSamplerBinding(samplerSlot, "samplerSlot", "Sampler"));
    if (usesGpuCascade) {
        snap.bindings.push_back(
            context.inspectBufferBinding(data.gpuCascadeBuf, "cascadeBufferSlot", "ReadBuffer"));
    }
    context.emitBindingTracePass(std::move(snap));
}

} // namespace

std::expected<ShadowPreparedLayer, core::Error> prepareShadowLayerDraws(
    RenderGraph& graph,
    std::string_view passLabel,
    std::string_view maskPlanLabel,
    const SceneGeometryInputs& casters,
    std::optional<SceneGeometryInputs> maskCasters,
    IndirectDrawCaps indirectCaps) {
    ShadowPreparedLayer layer{};
    layer.casters = &casters;
    layer.hasOpaqueDraws = casters.instanceCount != 0u;

    auto opaquePlan = buildGeometryDrawPlan(
        graph, passLabel, casters, indirectCaps, GeometryDrawOptions{.requireMaterials = false});
    if (!opaquePlan) {
        return std::unexpected(std::move(opaquePlan.error()));
    }
    layer.opaquePlan = *opaquePlan;

    layer.maskCasters = maskCasters;
    layer.hasMaskCasters = maskCasters.has_value() && maskCasters->instanceCount != 0u;
    if (maskCasters.has_value()) {
        auto builtMaskPlan = buildGeometryDrawPlan(
            graph,
            maskPlanLabel,
            *maskCasters,
            indirectCaps,
            GeometryDrawOptions{.requireMaterials = layer.hasMaskCasters});
        if (!builtMaskPlan) {
            return std::unexpected(std::move(builtMaskPlan.error()));
        }
        layer.maskPlan = *builtMaskPlan;
    }
    return layer;
}

std::expected<RgTexture, core::Error> addShadowLayerRasterPass(
    RenderGraph& graph,
    std::string_view passLabel,
    const ShadowPreparedLayer& layer,
    const ShadowDrawPipelines& pipelines,
    const ShadowLightBinding& lightBinding,
    const DepthWriteIntent& depthIntent) {
    RgTexture output{};
    const bool hasOpaqueDraws = layer.hasOpaqueDraws;
    const bool hasMaskCasters = layer.hasMaskCasters;
    const bool usesGpuCascade = lightBinding.usesGpuCascade();

    const auto passResult = addCheckedRasterPass<ShadowLayerPassData>(
        graph,
        passLabel,
        [&](RasterPassBuilder& builder, ShadowLayerPassData& data) {
            if (usesGpuCascade) {
                data.gpuCascadeBuf =
                    builder.readBuffer(lightBinding.gpuCascadeBuffer, rhi::ShaderStage::Vertex);
            }
            if (hasOpaqueDraws) {
                const auto& casters = *layer.casters;
                data.vertices = builder.useVertexBuffer(casters.vertices);
                data.indices = builder.useIndexBuffer(casters.indices);
                data.instances = builder.readBuffer(casters.instances, rhi::ShaderStage::Vertex);
                data.draws = declareGeometryDrawPlan(builder, layer.opaquePlan);
            }
            if (hasMaskCasters) {
                const auto& mask = *layer.maskCasters;
                data.maskVertices = (hasOpaqueDraws && mask.vertices == layer.casters->vertices)
                                        ? data.vertices
                                        : builder.useVertexBuffer(mask.vertices);
                data.maskIndices = (hasOpaqueDraws && mask.indices == layer.casters->indices)
                                       ? data.indices
                                       : builder.useIndexBuffer(mask.indices);
                data.maskInstances = builder.readBuffer(mask.instances, rhi::ShaderStage::Vertex);
                data.maskMaterials = builder.readBuffer(mask.materials, rhi::ShaderStage::Fragment);
                builder.readBindlessGroup(mask.materialTextures);
                data.maskDraws = declareGeometryDrawPlan(builder, *layer.maskPlan);
            }
            output = builder.writeDepth(
                depthIntent.currentRg(),
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearDepthStencilValue{depthIntent.clearDepthValue(), 0u},
                depthIntent.range());
        },
        [pipelines, lightBinding, hasOpaqueDraws, hasMaskCasters, usesGpuCascade](
            RasterContext& context, const ShadowLayerPassData& data) {
            // Standard-Z light projection uses a positive viewport, matching the consumer's
            // lightNdc.xy * 0.5 + 0.5. Main-view negative-height viewport is independent.
            setPositiveYViewport(context);
            const std::uint32_t gpuCascadeSlot =
                usesGpuCascade ? context.bufferSlot(data.gpuCascadeBuf) : 0u;

            // 1. Pure depth-only pipeline for opaque shadow casters (no FS, zero alpha sampling).
            if (hasOpaqueDraws) {
                gpu::RenderShadowPushParams push{};
                fillShadowPushMatrix(push, lightBinding, gpuCascadeSlot);
                push.instancesSlot = context.bufferSlot(data.instances);
                push.materialsSlot = 0u;
                push.samplerSlot = 0u;
                if (context.isBindingTraceActive()) [[unlikely]] {
                    emitOpaqueShadowTrace(context, data, push, usesGpuCascade);
                }
                context.bindPipeline(pipelines.depthPipeline);
                context.bindVertexBuffer(0u, data.vertices);
                context.bindIndexBuffer(data.indices);
                context.pushConstants(push);
                recordGeometryDrawPlan(context, data.draws);
            }

            // 2. Cutout depth pipeline for Alpha-Mask shadow casters (position + UV + alpha
            // discard).
            if (hasMaskCasters) {
                gpu::RenderShadowPushParams push{};
                fillShadowPushMatrix(push, lightBinding, gpuCascadeSlot);
                push.instancesSlot = context.bufferSlot(data.maskInstances);
                push.materialsSlot = context.bufferSlot(data.maskMaterials);
                push.samplerSlot = pipelines.samplerSlot;
                if (context.isBindingTraceActive()) [[unlikely]] {
                    emitMaskShadowTrace(context, data, pipelines.samplerSlot, push, usesGpuCascade);
                }
                context.bindPipeline(pipelines.alphaMaskPipeline);
                context.bindVertexBuffer(0u, data.maskVertices);
                context.bindIndexBuffer(data.maskIndices);
                context.pushConstants(push);
                recordGeometryDrawPlan(context, data.maskDraws);
            }
        });
    if (!passResult) {
        return std::unexpected(passResult.error());
    }
    return output;
}

} // namespace ar::render
