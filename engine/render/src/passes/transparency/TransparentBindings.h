#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "params/TransparencyParams.h"
#include "core/Error.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"

namespace ar::render {

struct TransparentConstants {
    std::uint32_t localLightCount = 0u;
    float receiverDepthBias = 0.0005F;
    float pcfRadiusTexels = 1.F;
    float environmentRotation = 0.F;
    bool hasShadow = false;
    bool hasShadowCascades = false;
    bool visualizeCascades = false;
    bool hasEnvironment = false;
};

struct TransparentSamplers {
    std::uint32_t material = 0u;
    std::uint32_t linear = 0u;
    std::uint32_t shadow = 0u;
};

struct TransparentSource {
    SceneGeometryInputs geometry{};
    std::span<const TransparentDraw> draws{};
    RgBuffer light{};
    RgBuffer localLights{};
    std::uint32_t localLightCount = 0u;
    std::optional<RgTexture> shadow{};
    std::optional<RgBuffer> shadowCascades{};
    std::uint32_t shadowCascadeCount = 1u;
    bool visualizeCascades = false;
    std::optional<LightingEnvironmentInputs> environment{};
    float receiverDepthBias = 0.0005F;
    float pcfRadiusTexels = 1.F;
};

struct TransparentEnvironmentTokens {
    RgSampledTexture irradiance{};
    RgSampledTexture specular{};
    RgSampledTexture brdf{};
};

struct TransparentBindings {
    RgVertexBuffer vertices{};
    RgIndexBuffer indices{};
    RgBufferRead instances{};
    RgBufferRead materials{};
    RgBufferRead frame{};
    RgBufferRead light{};
    std::optional<RgBufferRead> localLights{};
    std::optional<RgSampledTexture> shadow{};
    std::optional<RgBufferRead> shadowCascades{};
    std::optional<TransparentEnvironmentTokens> ibl{};
    TransparentConstants constants{};
};

[[nodiscard]] std::expected<void, core::Error> validateTransparent(
    const RenderGraph& graph,
    const TransparentSource& source,
    std::size_t pipelineVariantCount,
    std::string_view passName);

[[nodiscard]] TransparentBindings
declareTransparent(RasterPassBuilder& builder, const TransparentSource& source);

[[nodiscard]] gpu::RenderTransparentPushParams resolveTransparent(
    RasterContext& ctx, const TransparentBindings& bindings, const TransparentSamplers& samplers);

void emitTransparentBindingTrace(
    RasterContext& ctx,
    const TransparentBindings& bindings,
    const TransparentSamplers& samplers,
    const gpu::RenderTransparentPushParams& push,
    std::string_view shaderId,
    std::string_view variantLabel);

} // namespace ar::render
