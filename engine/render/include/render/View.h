#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <string>

#include "core/Bounds.h"
#include "core/Math.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

enum class DebugViewMode : std::uint32_t {
    Final = 0u,
    BaseColor = 1u,
    ViewNormal = 2u,
    MetallicRoughness = 3u,
    MainDepth = 4u,
    ShadowDepth = 5u,
    Emissive = 6u,
    AmbientOcclusion = 7u,
};

inline constexpr std::uint32_t kDebugViewModeCount = 8u;

enum class ToneMapMode : std::uint32_t {
    ACES = 0u,
    AgX = 1u,
    Reinhard = 2u,
    Neutral = 3u,
};

inline constexpr std::uint32_t kToneMapModeCount = 4u;

enum class TransparencyMode : std::uint32_t {
    SortedAlpha = 0u,
    WeightedBlendedOIT = 1u,
};

inline constexpr std::uint32_t kTransparencyModeCount = 2u;

[[nodiscard]] constexpr bool isValidTransparencyMode(TransparencyMode mode) noexcept {
    return static_cast<std::uint32_t>(mode) < kTransparencyModeCount;
}

// Device capability verdict for Weighted Blended OIT (independentBlend + RGBA16F/R16F blendable
// sampled color attachments). When supported == false, reason carries the user-facing explanation.
struct OitSupport {
    bool supported = false;
    std::string reason;
};

// Generic 8-float experiment block for rapid shader prototyping (GTAO/HZB/custom effects)
// without plumbing new fields through Runtime/Editor layers for every experiment.
struct ShaderLabParams {
    bool enabled = false;
    // Defaults for HDR Luminance Threshold Visualizer:
    // P0=threshold (0.5), P1=brightGain (1.5), P2=dimScale (0.15), P3=tintMix (0.65), P4..P7 free.
    std::array<float, 8> values{0.5F, 1.5F, 0.15F, 0.65F, 0.0F, 0.0F, 0.0F, 0.0F};

    bool operator==(const ShaderLabParams&) const = default;
};

struct PostProcessSettings {
    bool bloomEnabled = false;
    float bloomThreshold = 1.0F;
    float bloomIntensity = 0.25F;
    float bloomKnee = 0.5F;
    std::uint32_t bloomMipCount = 5u;
    bool fxaaEnabled = false;
    ToneMapMode toneMapMode = ToneMapMode::ACES;
    ShaderLabParams shaderLab{};
    bool gtaoEnabled = false;
    float gtaoRadiusMeters = 0.75F;
    float gtaoStrength = 1.0F;
    float gtaoFalloff = 0.65F;
    bool gtaoDebugVisualize = false;

    bool operator==(const PostProcessSettings&) const = default;
};

[[nodiscard]] inline bool isValidPostProcessSettings(const PostProcessSettings& s) noexcept {
    for (float v : s.shaderLab.values) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    return std::isfinite(s.bloomThreshold) && s.bloomThreshold >= 0.0F &&
           std::isfinite(s.bloomIntensity) && s.bloomIntensity >= 0.0F &&
           std::isfinite(s.bloomKnee) && s.bloomKnee >= 0.0F && s.bloomKnee <= 1.0F &&
           s.bloomMipCount >= 1u && s.bloomMipCount <= 8u &&
           static_cast<std::uint32_t>(s.toneMapMode) < kToneMapModeCount &&
           std::isfinite(s.gtaoRadiusMeters) && s.gtaoRadiusMeters > 0.0F &&
           s.gtaoRadiusMeters <= 16.0F && std::isfinite(s.gtaoStrength) &&
           s.gtaoStrength >= 0.0F && s.gtaoStrength <= 4.0F && std::isfinite(s.gtaoFalloff) &&
           s.gtaoFalloff >= 0.0F && s.gtaoFalloff <= 1.0F;
}

struct CameraData {
    glm::mat4 view{1.0F};
    glm::mat4 proj{1.0F};
    glm::mat4 viewProj{1.0F};
    glm::mat4 invViewProj{1.0F};
    glm::vec3 position{0.0F, 0.0F, 0.0F};
    float nearPlane = 0.1F;
    float farPlane = 100.0F;
    bool reverseZ = true;
    core::Frustum frustum{};
};

struct RenderPipelineConfig {
    bool enableShadows = true;
    bool enableIbl = true;
    bool enableSkybox = true;
    bool enableOverlay = false;
    bool enableGpuCull = true;
    float exposureEV = 0.0F;
    DebugViewMode debugView = DebugViewMode::Final;
    TransparencyMode transparencyMode = TransparencyMode::SortedAlpha;
    PostProcessSettings postProcess{};
};

struct RenderOutputTarget {
    rhi::ImageHandle image{};
    rhi::Format format = rhi::Format::Bgra8Srgb;
    rhi::Extent2D extent{};
    rhi::ImageLayout finalLayout = rhi::ImageLayout::PresentSrc;
    bool isSrgbFormat = true;
    bool clearBeforeOverlay = false;
};

// Multi-view rendering contract consumed by RenderGraph passes (main viewport, offscreen editor
// viewport, thumbnail RT, or offline screenshot capture).
struct ViewDesc {
    std::uint32_t viewId = 0u;
    CameraData camera{};
    rhi::Extent2D renderExtent{};
    RenderOutputTarget output{};
    RenderPipelineConfig config{};
};

} // namespace ar::render
