#include "passes/lighting/ShadowPass.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/PassContext.h"
#include "InstanceGpu.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include "MaterialGpu.h"
#include "params/LightingParams.h"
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
    const auto invalid = [](const char* message) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message});
    };
    if (!m_pipeline.valid() || !m_alphaMaskPipeline.valid() || m_samplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShadowPass requires successful prepare"});
    }
    const auto hasBytes = [&](RgBuffer buffer, std::uint64_t size) {
        auto extent = graph.bufferSize(buffer);
        return extent && *extent >= size;
    };
    if (light.resolution < kMinShadowResolution || light.resolution > kMaxShadowResolution ||
        !std::ranges::all_of(
            light.lightViewProj, [](float value) { return std::isfinite(value); })) {
        return invalid("ShadowPass light or geometry extent is invalid");
    }

    const auto validateCasters =
        [&](const SceneGeometryInputs& group,
            bool requireMaterials,
            bool& outBatchedKnownIndirect) -> std::expected<void, core::Error> {
        if ((group.instanceCount != 0u && (group.vertexCount == 0u || group.indexCount == 0u)) ||
            !hasBytes(
                group.vertices, std::uint64_t{group.vertexCount} * sizeof(PackedStaticVertex)) ||
            !hasBytes(group.indices, std::uint64_t{group.indexCount} * sizeof(std::uint32_t)) ||
            !hasBytes(
                group.instances, std::uint64_t{group.instanceCount} * sizeof(gpu::InstanceGpu))) {
            return invalid("ShadowPass light or geometry extent is invalid");
        }
        if (requireMaterials && group.instanceCount != 0u) {
            if (group.materialCount == 0u ||
                !hasBytes(
                    group.materials,
                    std::uint64_t{group.materialCount} * sizeof(gpu::MaterialGpu)) ||
                !group.materialTextures.valid()) {
                return invalid("ShadowPass alpha-mask material buffer or texture group is invalid");
            }
        }
        outBatchedKnownIndirect =
            group.indirect && group.indirectDrawCount.has_value() &&
            (*group.indirectDrawCount > m_maxIndirectDraws || !group.indirect->counts.valid());
        if (group.indirect) {
            if (!m_supportsIndirect || m_maxIndirectDraws == 0u) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidState,
                        core::ErrorStage::Capability,
                        "ShadowPass indexed indirect count is unavailable"});
            }
            if (group.indirectDrawCount.has_value() && *group.indirectDrawCount > group.capacity) {
                return invalid("ShadowPass indirect draw count exceeds capacity");
            }
            if ((!outBatchedKnownIndirect && group.capacity > m_maxIndirectDraws) ||
                !hasBytes(
                    group.indirect->commands,
                    std::uint64_t{group.capacity} * sizeof(SceneDrawCommand)) ||
                (!outBatchedKnownIndirect && !hasBytes(group.indirect->counts, 8u))) {
                return invalid("ShadowPass indirect capacity exceeds its buffer or device limit");
            }
        } else {
            for (const auto& draw : group.directDraws) {
                if (draw.firstIndex > group.indexCount ||
                    draw.indexCount > group.indexCount - draw.firstIndex ||
                    draw.firstInstance > group.instanceCount ||
                    draw.instanceCount > group.instanceCount - draw.firstInstance) {
                    return invalid("ShadowPass direct draw is outside geometry");
                }
            }
        }
        return {};
    };

    bool opaqueBatchedKnownIndirect = false;
    if (auto ok = validateCasters(casters, false, opaqueBatchedKnownIndirect); !ok) {
        return std::unexpected(ok.error());
    }

    const bool hasMaskCasters = maskCasters.has_value() && maskCasters->instanceCount != 0u;
    bool maskBatchedKnownIndirect = false;
    if (maskCasters.has_value()) {
        if (auto ok = validateCasters(*maskCasters, hasMaskCasters, maskBatchedKnownIndirect);
            !ok) {
            return std::unexpected(ok.error());
        }
    }

    const bool hasOpaqueDraws = casters.instanceCount != 0u;
    const bool opaqueIsIndirect = casters.indirect.has_value();
    const bool maskIsIndirect = hasMaskCasters && maskCasters->indirect.has_value();
    FrameArray<SceneDrawCommand> frozenOpaqueDraws{};
    if (hasOpaqueDraws && !opaqueIsIndirect) {
        auto copied = graph.copyToFrame(casters.directDraws, "Shadow");
        if (!copied) {
            return std::unexpected(std::move(copied.error()));
        }
        frozenOpaqueDraws = *copied;
    }
    FrameArray<SceneDrawCommand> frozenMaskDraws{};
    if (hasMaskCasters && !maskIsIndirect) {
        auto copied = graph.copyToFrame(maskCasters->directDraws, "ShadowMask");
        if (!copied) {
            return std::unexpected(std::move(copied.error()));
        }
        frozenMaskDraws = *copied;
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
        RgIndirectBuffer commands{}, counts{};
        FrameArray<SceneDrawCommand> directDraws{};

        RgVertexBuffer maskVertices{};
        RgIndexBuffer maskIndices{};
        RgBufferRead maskInstances{};
        RgBufferRead maskMaterials{};
        RgIndirectBuffer maskCommands{}, maskCounts{};
        FrameArray<SceneDrawCommand> maskDirectDraws{};
    };
    struct GroupDrawConfig {
        bool isIndirect = false;
        bool batchedKnownIndirect = false;
        std::uint32_t capacity = 0u;
        std::uint32_t indirectDrawCount = 0u;
    };
    const GroupDrawConfig opaqueConfig{
        opaqueIsIndirect,
        opaqueBatchedKnownIndirect,
        casters.capacity,
        casters.indirectDrawCount.value_or(0u)};
    const GroupDrawConfig maskConfig{
        maskIsIndirect,
        maskBatchedKnownIndirect,
        hasMaskCasters ? maskCasters->capacity : 0u,
        hasMaskCasters ? maskCasters->indirectDrawCount.value_or(0u) : 0u};
    RgTexture output{};
    const auto depthPipeline = m_pipeline;
    const auto maskPipeline = m_alphaMaskPipeline;
    const auto samplerSlot = m_samplerSlot;
    const auto maxIndirectDraws = m_maxIndirectDraws;
    const auto lightViewProj = light.lightViewProj;
    const std::uint16_t passId = graph.addRasterPass<Data>(
        "Shadow",
        [&](RasterPassBuilder& builder, Data& data) {
            if (hasOpaqueDraws) {
                data.vertices = builder.useVertexBuffer(casters.vertices);
                data.indices = builder.useIndexBuffer(casters.indices);
                data.instances = builder.readBuffer(casters.instances, rhi::ShaderStage::Vertex);
                if (opaqueIsIndirect) {
                    data.commands = builder.useIndirectBuffer(casters.indirect->commands);
                    if (!opaqueBatchedKnownIndirect) {
                        data.counts = builder.useIndirectBuffer(casters.indirect->counts);
                    }
                } else {
                    data.directDraws = frozenOpaqueDraws;
                }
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
                if (maskIsIndirect) {
                    data.maskCommands = builder.useIndirectBuffer(mask.indirect->commands);
                    if (!maskBatchedKnownIndirect) {
                        data.maskCounts = builder.useIndirectBuffer(mask.indirect->counts);
                    }
                } else {
                    data.maskDirectDraws = frozenMaskDraws;
                }
            }
            output = builder.writeDepth(
                target,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearDepthStencilValue{1.F, 0});
        },
        [depthPipeline,
         maskPipeline,
         samplerSlot,
         lightViewProj,
         maxIndirectDraws,
         hasOpaqueDraws,
         hasMaskCasters,
         opaqueConfig,
         maskConfig](RasterContext& context, const Data& data) {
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

            const auto recordDraws = [&](const GroupDrawConfig& config,
                                         RgIndirectBuffer commands,
                                         RgIndirectBuffer counts,
                                         const FrameArray<SceneDrawCommand>& directDraws) {
                if (config.isIndirect) {
                    if (config.batchedKnownIndirect) {
                        const std::uint32_t total = config.indirectDrawCount;
                        std::uint32_t offset = 0u;
                        while (offset < total) {
                            const std::uint32_t chunk =
                                (std::min)(maxIndirectDraws, total - offset);
                            context.drawIndexedIndirect(
                                commands,
                                static_cast<std::uint64_t>(offset) * sizeof(SceneDrawCommand),
                                chunk,
                                sizeof(SceneDrawCommand));
                            offset += chunk;
                        }
                    } else if (config.capacity != 0u) {
                        context.drawIndexedIndirectCount(
                            commands, 0u, counts, 4u, config.capacity, sizeof(SceneDrawCommand));
                    }
                } else {
                    for (const auto& draw : context.readArray(directDraws)) {
                        context.drawIndexed(
                            draw.indexCount,
                            draw.instanceCount,
                            draw.firstIndex,
                            draw.vertexOffset,
                            draw.firstInstance);
                    }
                }
            };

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
                recordDraws(opaqueConfig, data.commands, data.counts, data.directDraws);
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
                recordDraws(maskConfig, data.maskCommands, data.maskCounts, data.maskDirectDraws);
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
                "ShadowPass failed to register raster pass in RenderGraph"});
    }
    return output;
}

} // namespace ar::render
