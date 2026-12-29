#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "core/Error.h"
#include "passes/common/RenderContext.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Handles.h"

namespace ar::render {

struct ShadowDrawPipelines {
    rhi::PipelineHandle depthPipeline{};
    rhi::PipelineHandle alphaMaskPipeline{};
    std::uint32_t samplerSlot = 0u;
    IndirectDrawCaps indirectCaps{};
};

// Describes how a shadow raster pass obtains its lightViewProj matrix:
// either CPU-baked into push constants (Single / Fixed CSM) or read from the GPU-produced
// ShadowCascadeGpu SSBO (AdaptiveRange GPU CSM).
struct ShadowLightBinding {
    std::array<float, 16> lightViewProj{};
    RgBuffer gpuCascadeBuffer{};
    std::uint32_t cascadeIndex = 0u;

    [[nodiscard]] bool usesGpuCascade() const noexcept {
        return gpuCascadeBuffer.valid();
    }
};

struct ShadowPreparedLayer {
    const SceneGeometryInputs* casters = nullptr;
    std::optional<SceneGeometryInputs> maskCasters{};
    GeometryDrawPlan opaquePlan{};
    std::optional<GeometryDrawPlan> maskPlan{};
    bool hasOpaqueDraws = false;
    bool hasMaskCasters = false;
};

struct ShadowLayerPassData {
    RgBufferRead gpuCascadeBuf{};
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

[[nodiscard]] std::expected<ShadowPreparedLayer, core::Error> prepareShadowLayerDraws(
    RenderGraph& graph,
    std::string_view passLabel,
    std::string_view maskPlanLabel,
    const SceneGeometryInputs& casters,
    std::optional<SceneGeometryInputs> maskCasters,
    IndirectDrawCaps indirectCaps);

[[nodiscard]] std::expected<RgTexture, core::Error> addShadowLayerRasterPass(
    RenderGraph& graph,
    std::string_view passLabel,
    const ShadowPreparedLayer& layer,
    const ShadowDrawPipelines& pipelines,
    const ShadowLightBinding& lightBinding,
    const DepthWriteIntent& depthIntent);

} // namespace ar::render
