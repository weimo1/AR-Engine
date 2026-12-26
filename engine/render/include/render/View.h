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

// Stable INI values. These select sampling budgets, not different AO algorithms.
enum class GtaoSampling : std::uint8_t { Baseline32 = 0, Balanced18 = 1, Radial16 = 2 };

// Session-only GTAO depth pyramid producer backend (applies only when depthMips is enabled).
enum class GtaoDepthBackend : std::uint8_t { Raster = 0, Compute = 1 };

// Session-only GTAO main horizon evaluation backend (AO-02).
enum class GtaoEvalBackend : std::uint8_t { Fragment = 0, Compute = 1 };

// Session-only GTAO 5x5 bilateral spatial denoise backend (AO-03).
enum class GtaoBlurBackend : std::uint8_t {
    Fragment = 0,
    ComputeDirect = 1,
    ComputeShared8 = 2,
    ComputeShared16 = 3,
};

// Session-only GTAO thin-occluder handling experiment (AO-01).
//   None               : T131.5 baseline extremum horizon search.
//   FlowerDecay        : Flower-style weak-sample horizon decay for in-radius samples.
//   XeGtaoCompensation : Intel XeGTAO view-Z falloff distance elongation.
enum class GtaoThicknessMode : std::uint8_t {
    None = 0,
    FlowerDecay = 1,
    XeGtaoCompensation = 2,
};

struct GtaoDepthComputeSupport {
    bool supported = false;
    std::string reason;
};

// Device capability verdict for Compute GTAO Evaluate / Blur (R8Unorm StorageImage + pipelines).
struct GtaoComputeSupport {
    bool supported = false;
    std::string reason;
};

struct GtaoSettings {
    bool enabled = false;
    float radiusMeters = 0.75F;
    float strength = 1.0F;
    float falloff = 0.65F;
    bool debugVisualize = false;
    GtaoSampling sampling = GtaoSampling::Baseline32;
    bool depthMips = false;
    GtaoDepthBackend depthBackend = GtaoDepthBackend::Raster; // Session-only, depthMips only.
    GtaoEvalBackend evalBackend = GtaoEvalBackend::Fragment;  // Session experiment (AO-02).
    GtaoBlurBackend blurBackend = GtaoBlurBackend::Fragment;  // Session experiment (AO-03).
    bool smoothDepthLod = false; // Session experiment, applies only to depthMips.
    bool debugRaw = false;       // Session-only, ignored outside the grayscale debug view.
    GtaoThicknessMode thicknessMode = GtaoThicknessMode::None; // Session experiment (AO-01).
    float thicknessHeuristic = 0.0F;       // Flower decay [0, 1] or XeGTAO Z-scale [0, 4].
    std::uint32_t maxScreenRadiusPx = 64u; // Screen-space radius clamp cap [8, 256] (64/128/256).
    bool operator==(const GtaoSettings&) const = default;
    [[nodiscard]] bool active() const noexcept {
        return enabled && strength > 0.F;
    }
    [[nodiscard]] bool valid() const noexcept {
        return std::isfinite(radiusMeters) && radiusMeters > 0.F && radiusMeters <= 16.F &&
               std::isfinite(strength) && strength >= 0.F && strength <= 4.F &&
               std::isfinite(falloff) && falloff >= 0.F && falloff <= 1.F &&
               sampling <= GtaoSampling::Radial16 && depthBackend <= GtaoDepthBackend::Compute &&
               evalBackend <= GtaoEvalBackend::Compute &&
               blurBackend <= GtaoBlurBackend::ComputeShared16 &&
               thicknessMode <= GtaoThicknessMode::XeGtaoCompensation &&
               std::isfinite(thicknessHeuristic) && thicknessHeuristic >= 0.F &&
               thicknessHeuristic <= 4.F && maxScreenRadiusPx >= 8u && maxScreenRadiusPx <= 256u;
    }
};

struct BloomSettings {
    bool enabled = false;
    float threshold = 1.0F;
    float intensity = 0.25F;
    float knee = 0.5F;
    std::uint32_t mipCount = 5u;
    bool operator==(const BloomSettings&) const = default;
    [[nodiscard]] bool active() const noexcept {
        return enabled && intensity > 0.F;
    }
    [[nodiscard]] bool valid() const noexcept {
        return std::isfinite(threshold) && threshold >= 0.F && std::isfinite(intensity) &&
               intensity >= 0.F && std::isfinite(knee) && knee >= 0.F && knee <= 1.F &&
               mipCount >= 1u && mipCount <= 8u;
    }
};

struct FxaaSettings {
    float contrastThreshold = 0.0312F;
    float relativeThreshold = 0.125F;
    float subpixelQuality = 0.75F;
    bool enabled = false;
    [[nodiscard]] bool valid() const noexcept {
        return std::isfinite(contrastThreshold) && contrastThreshold >= 0.F &&
               std::isfinite(relativeThreshold) && relativeThreshold >= 0.F &&
               std::isfinite(subpixelQuality) && subpixelQuality >= 0.F && subpixelQuality <= 1.F;
    }
    bool operator==(const FxaaSettings&) const = default;
};

struct ToneMappingSettings {
    ToneMapMode mode = ToneMapMode::ACES;
    bool operator==(const ToneMappingSettings&) const = default;
};

struct PostProcessSettings {
    BloomSettings bloom{};
    FxaaSettings fxaa{};
    ToneMappingSettings toneMapping{};
    ShaderLabParams shaderLab{};
    GtaoSettings gtao{};
    bool operator==(const PostProcessSettings&) const = default;
};

[[nodiscard]] inline bool isValidPostProcessSettings(const PostProcessSettings& s) noexcept {
    for (float v : s.shaderLab.values) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    return s.bloom.valid() && s.gtao.valid() && s.fxaa.valid() &&
           static_cast<std::uint32_t>(s.toneMapping.mode) < kToneMapModeCount;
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
