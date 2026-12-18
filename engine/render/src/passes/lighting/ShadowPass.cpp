#include "passes/lighting/ShadowPass.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/PassContext.h"
#include "InstanceGpu.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include "MaterialGpu.h"
#include "params/LightingParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

std::expected<void, core::Error>
ShadowPass::prepare(PassPrepareContext& context, std::optional<std::uint32_t> sharedSamplerSlot) {
    if (!sharedSamplerSlot.has_value() && context.sharedSamplers() != nullptr &&
        context.sharedSamplers()->valid()) {
        sharedSamplerSlot = context.sharedSamplers()->materialRepeat;
    }
    if (sharedSamplerSlot.has_value() && *sharedSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShadowPass shared sampler slot must be non-zero"});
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
    depthDesc.vertexInput.bindings = {
        {0u, sizeof(PackedStaticVertex), rhi::VertexInputRate::PerVertex}};
    depthDesc.vertexInput.attributes = {
        {0u, 0u, rhi::Format::Rgb32Float, offsetof(PackedStaticVertex, position)}};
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
    maskDesc.vertexInput.attributes = {
        {0u, 0u, rhi::Format::Rgb32Float, offsetof(PackedStaticVertex, position)},
        {1u, 0u, rhi::Format::Rg32Float, offsetof(PackedStaticVertex, uv)}};
    maskDesc.debugName = "SceneShadowAlphaMask";
    auto maskPipeline = context.pipelines().getOrCreateGraphicsPipeline(maskDesc);
    if (!maskPipeline) {
        return std::unexpected(maskPipeline.error());
    }

    if (sharedSamplerSlot.has_value()) {
        if (m_sampler.valid()) {
            context.binding().unregister(m_sampler);
            m_sampler = {};
        }
        m_samplerSlot = *sharedSamplerSlot;
    } else if (!m_sampler.valid()) {
        const auto sampler = context.samplers().preset(rhi::SamplerPreset::LinearAnisoRepeat);
        auto registered = context.binding().registerSampler(sampler);
        if (!registered) {
            return std::unexpected(registered.error());
        }
        m_sampler = registered->handle;
        m_samplerSlot = registered->shaderIndex;
    }

    m_pipeline = *depthPipeline;
    m_alphaMaskPipeline = *maskPipeline;
    m_maxIndirectDraws = context.caps().maxDrawIndirectCount;
    m_supportsIndirect = context.caps().supportsMultiDrawIndirect &&
                         context.caps().supportsMultiDrawIndirectCount &&
                         context.caps().supportsDrawIndirectFirstInstance;
    return {};
}

void ShadowPass::release(rhi::BindingSystem& binding) noexcept {
    if (m_sampler.valid()) {
        binding.unregister(m_sampler);
        m_sampler = {};
    }
    m_samplerSlot = 0u;
    m_pipeline = {};
    m_alphaMaskPipeline = {};
    m_maxIndirectDraws = 0u;
    m_supportsIndirect = false;
}

std::expected<RgTexture, core::Error> ShadowPass::addToGraph(
    RenderGraph& graph,
    const SceneGeometryInputs& casters,
    const DirectionalShadowView& light,
    std::optional<SceneGeometryInputs> maskCasters) const {
    if (!m_pipeline.valid() || !m_alphaMaskPipeline.valid() || m_samplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShadowPass requires successful prepare"});
    }
    if (light.resolution < kMinShadowResolution || light.resolution > kMaxShadowResolution ||
        !std::ranges::all_of(
            light.lightViewProj, [](float value) { return std::isfinite(value); })) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShadowPass light or geometry extent is invalid"});
    }

    const IndirectDrawCaps indirectCaps{m_supportsIndirect, m_maxIndirectDraws};
    const bool hasOpaqueDraws = casters.instanceCount != 0u;
    auto opaquePlan =
        buildGeometryDrawPlan(graph, "ShadowPass", casters, indirectCaps, false, hasOpaqueDraws);
    if (!opaquePlan) {
        return std::unexpected(std::move(opaquePlan.error()));
    }

    const bool hasMaskCasters = maskCasters.has_value() && maskCasters->instanceCount != 0u;
    std::optional<GeometryDrawPlan> maskPlan;
    if (maskCasters.has_value()) {
        auto builtMaskPlan = buildGeometryDrawPlan(
            graph, "ShadowPass.mask", *maskCasters, indirectCaps, hasMaskCasters, hasMaskCasters);
        if (!builtMaskPlan) {
            return std::unexpected(std::move(builtMaskPlan.error()));
        }
        maskPlan = *builtMaskPlan;
    }

    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    RgTextureDesc desc{};
    desc.width = light.resolution;
    desc.height = light.resolution;
    desc.format = rhi::Format::D32Sfloat;
    const auto target = graph.createTexture("ShadowDepth", desc);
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
    const auto samplerSlot = m_samplerSlot;
    const auto lightViewProj = light.lightViewProj;
    const auto passResult = addCheckedRasterPass<Data>(
        graph,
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
                target,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearDepthStencilValue{1.F, 0});
        },
        [depthPipeline, maskPipeline, samplerSlot, lightViewProj, hasOpaqueDraws, hasMaskCasters](
            RasterContext& context, const Data& data) {
            // Standard-Z light projection uses a positive viewport, matching the consumer's
            // lightNdc.xy * 0.5 + 0.5. Main-view negative-height viewport is independent.
            const auto area = context.renderArea();
            context.setViewport(
                {static_cast<float>(area.offset.x),
                 static_cast<float>(area.offset.y),
                 static_cast<float>(area.extent.width),
                 static_cast<float>(area.extent.height),
                 0.F,
                 1.F});

            // 1. Pure depth-only pipeline for opaque shadow casters (no FS, zero alpha sampling).
            if (hasOpaqueDraws) {
                gpu::RenderShadowPushParams push{};
                std::copy_n(lightViewProj.begin(), 16, &push.lightViewProj[0][0]);
                push.instancesSlot = context.bufferSlot(data.instances);
                push.materialsSlot = 0u;
                push.samplerSlot = 0u;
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
                context.bindPipeline(maskPipeline);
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
