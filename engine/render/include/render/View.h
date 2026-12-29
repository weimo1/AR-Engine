#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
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

// Session-only GTAO diagnostic visualization mode (TA-10 / AO-06).
// Compatible with legacy debugVisualize / debugRaw toggles when set to None.
enum class GtaoDebugView : std::uint8_t {
    None = 0u,
    RawAo = 1u,
    SpatialAo = 2u,
    TemporalAo = 3u,
    HistoryWeight = 4u,
    RejectReason = 5u,
};

inline constexpr std::uint32_t kGtaoDebugViewCount = 6u;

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
    // AO-05 / AO-06 / TA-10 Temporal GTAO controls (all default OFF to preserve T131.5 baseline).
    bool temporalSampling = false; // AO-05: 6 angular x 4 radial (24-phase) IGN sequence.
    bool temporalEnabled = false;  // AO-06 / TA-10: Temporal AO reprojection & accumulation.
    bool temporalPhasePaused = false;
    std::optional<std::uint32_t> fixedTemporalPhase{}; // Optional fixed phase in [0, 23].
    bool temporalAdaptiveWeight = true;
    float temporalHistoryWeight = 0.88F;
    float temporalMinHistoryWeight = 0.05F;
    float temporalVarianceGamma = 1.25F;
    float temporalDepthAbsTol = 0.08F;
    float temporalDepthRelTol = 0.03F;
    float temporalVelocityRejectScale = 0.06F;
    GtaoDebugView debugView = GtaoDebugView::None;
    bool operator==(const GtaoSettings&) const = default;
    [[nodiscard]] bool active() const noexcept {
        return enabled && strength > 0.F;
    }
    [[nodiscard]] bool usesTemporalSampling() const noexcept {
        return active() && (temporalSampling || temporalEnabled);
    }
    [[nodiscard]] bool usesTemporalAccumulation() const noexcept {
        return active() && temporalEnabled;
    }
    [[nodiscard]] GtaoDebugView resolvedDebugView() const noexcept {
        if (debugView != GtaoDebugView::None) {
            return debugView;
        }
        if (debugVisualize) {
            if (debugRaw) {
                return GtaoDebugView::RawAo;
            }
            return temporalEnabled ? GtaoDebugView::TemporalAo : GtaoDebugView::SpatialAo;
        }
        return GtaoDebugView::None;
    }
    [[nodiscard]] bool valid() const noexcept {
        if (fixedTemporalPhase.has_value() && *fixedTemporalPhase >= 24u) {
            return false;
        }
        if (static_cast<std::uint32_t>(debugView) >= kGtaoDebugViewCount) {
            return false;
        }
        return std::isfinite(radiusMeters) && radiusMeters > 0.F && radiusMeters <= 16.F &&
               std::isfinite(strength) && strength >= 0.F && strength <= 4.F &&
               std::isfinite(falloff) && falloff >= 0.F && falloff <= 1.F &&
               sampling <= GtaoSampling::Radial16 && depthBackend <= GtaoDepthBackend::Compute &&
               evalBackend <= GtaoEvalBackend::Compute &&
               blurBackend <= GtaoBlurBackend::ComputeShared16 &&
               thicknessMode <= GtaoThicknessMode::XeGtaoCompensation &&
               std::isfinite(thicknessHeuristic) && thicknessHeuristic >= 0.F &&
               thicknessHeuristic <= 4.F && maxScreenRadiusPx >= 8u && maxScreenRadiusPx <= 256u &&
               std::isfinite(temporalHistoryWeight) && temporalHistoryWeight >= 0.F &&
               temporalHistoryWeight <= 0.96F && std::isfinite(temporalMinHistoryWeight) &&
               temporalMinHistoryWeight >= 0.F &&
               temporalMinHistoryWeight <= temporalHistoryWeight &&
               std::isfinite(temporalVarianceGamma) && temporalVarianceGamma >= 0.25F &&
               temporalVarianceGamma <= 4.F && std::isfinite(temporalDepthAbsTol) &&
               temporalDepthAbsTol >= 0.F && temporalDepthAbsTol <= 10.F &&
               std::isfinite(temporalDepthRelTol) && temporalDepthRelTol >= 0.F &&
               temporalDepthRelTol <= 1.F && std::isfinite(temporalVelocityRejectScale) &&
               temporalVelocityRejectScale >= 0.F && temporalVelocityRejectScale <= 2.F;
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

// Device capability verdict for the 5th GBuffer motion attachment (RGBA16F).
struct MotionVectorSupport {
    bool supported = false;
    std::uint32_t maxColorAttachments = 0u;
    std::string reason;
};

// Device capability verdict for Native Resolution TAA Resolve (8x8 Compute + RGBA16F/R32F Storage).
struct TaaSupport {
    bool supported = false;
    std::string reason;
};

// Device capability verdict for TA-09 Adaptive Sharpen (8x8 Compute + RGBA16F Storage).
struct SharpenSupport {
    bool supported = false;
    std::string reason;
};

enum class SharpenMode : std::uint8_t {
    Off = 0u,
    UnsharpMask = 1u, // Basic 3x3 unsharp mask reference
    Cas = 2u,         // AMD FidelityFX Contrast Adaptive Sharpening
    Rcas = 3u,        // AMD FidelityFX Robust CAS (noise-attenuated)
};

inline constexpr std::uint32_t kSharpenModeCount = 4u;

enum class SharpenDebugView : std::uint8_t {
    None = 0u,
    SharpenDelta = 1u,
    LocalContrastAmp = 2u,
};

inline constexpr std::uint32_t kSharpenDebugViewCount = 3u;

// Display-branch sharpening controls (TA-09). Defaults OFF; never feeds back into TAA history.
struct SharpenSettings {
    SharpenMode mode = SharpenMode::Off;
    float strength = 0.5F;
    SharpenDebugView debugView = SharpenDebugView::None;

    bool operator==(const SharpenSettings&) const = default;
    [[nodiscard]] bool active() const noexcept {
        return mode != SharpenMode::Off && strength > 0.F;
    }
    [[nodiscard]] bool valid() const noexcept {
        return static_cast<std::uint32_t>(mode) < kSharpenModeCount &&
               static_cast<std::uint32_t>(debugView) < kSharpenDebugViewCount &&
               std::isfinite(strength) && strength >= 0.F && strength <= 1.F;
    }
};

enum class AntiAliasingMode : std::uint8_t {
    Off = 0u,
    Fxaa = 1u,
    Taa = 2u,
};

inline constexpr std::uint32_t kAntiAliasingModeCount = 3u;

enum class TaaClipMode : std::uint8_t {
    None = 0u,          // TA-04 baseline: no neighborhood clipping
    RgbClamp = 1u,      // TA-05: RGB 3x3 min/max clamp
    YcocgClamp = 2u,    // TA-05: YCoCg 3x3 min/max clamp
    YcocgAabbClip = 3u, // TA-05: YCoCg ray-to-AABB clip from neighborhood center
    VarianceClip = 4u,  // TA-06: YCoCg FP32 mean +/- gamma*sigma intersected with 3x3 AABB clip
};

enum class TaaVelocityDilation : std::uint8_t {
    Center = 0u, // TA-04: center pixel motion vector
    Cross5 = 1u, // TA-07: 5-tap diagonal/cross closest Reverse-Z depth foreground velocity
    Box3x3 = 2u, // TA-07: full 3x3 closest Reverse-Z depth foreground velocity
};

enum class TaaHistoryFilter : std::uint8_t {
    Bilinear = 0u,      // TA-04 baseline bilinear history reprojection
    CatmullRom5Tap = 1u // TA-04/08 5-tap Catmull-Rom bicubic with anti-ringing clamp
};

enum class TaaCurrentFilter : std::uint8_t {
    Bilinear = 0u, // TA-04 baseline bilinear current reconstruction at outputUV + jitter
    Gaussian3x3 = 1u,
    BlackmanHarris3x3 = Gaussian3x3 // Legacy name for the same Gaussian kernel.
};

enum class TaaDebugView : std::uint8_t {
    None = 0u,
    CurrentReconstructed = 1u,
    ReprojectedHistory = 2u,
    HistoryValidity = 3u,
    ResolvedColor = 4u,
    HistoryDifference = 5u,
    PreClipHistory = 6u,
    PostClipHistory = 7u,
    ClipMagnitude = 8u,
    DisocclusionMask = 9u,
    DilatedVelocity = 10u,
    DepthDifference = 11u,
    RejectReason = 12u,
    HistoryWeight = 13u,
    ReactiveMask = 14u,
};

inline constexpr std::uint32_t kTaaDebugViewCount = 15u;

struct TaaSettings {
    TaaClipMode clipMode = TaaClipMode::VarianceClip;
    TaaVelocityDilation velocityDilation = TaaVelocityDilation::Cross5;
    TaaHistoryFilter historyFilter = TaaHistoryFilter::CatmullRom5Tap;
    TaaCurrentFilter currentFilter = TaaCurrentFilter::Gaussian3x3;
    bool adaptiveWeight = true;
    bool karisWeighting = true;
    bool skyRotationReprojection = true;
    bool depthDisocclusion = true;
    float baseHistoryWeight = 0.9F;
    float minHistoryWeight = 0.05F;
    float varianceGamma = 1.25F;
    float depthAbsTolerance = 0.08F;
    float depthRelTolerance = 0.03F;
    float velocityRejectionScale = 0.04F;
    float reactiveStrength = 0.85F;
    TaaDebugView debugView = TaaDebugView::None;

    bool operator==(const TaaSettings&) const = default;
    [[nodiscard]] bool valid() const noexcept {
        if (static_cast<std::uint32_t>(clipMode) >
                static_cast<std::uint32_t>(TaaClipMode::VarianceClip) ||
            static_cast<std::uint32_t>(velocityDilation) >
                static_cast<std::uint32_t>(TaaVelocityDilation::Box3x3) ||
            static_cast<std::uint32_t>(historyFilter) >
                static_cast<std::uint32_t>(TaaHistoryFilter::CatmullRom5Tap) ||
            static_cast<std::uint32_t>(currentFilter) >
                static_cast<std::uint32_t>(TaaCurrentFilter::Gaussian3x3) ||
            static_cast<std::uint32_t>(debugView) >= kTaaDebugViewCount) {
            return false;
        }
        return std::isfinite(baseHistoryWeight) && baseHistoryWeight >= 0.0F &&
               baseHistoryWeight <= 0.98F && std::isfinite(minHistoryWeight) &&
               minHistoryWeight >= 0.0F && minHistoryWeight <= baseHistoryWeight &&
               std::isfinite(varianceGamma) && varianceGamma >= 0.25F && varianceGamma <= 4.0F &&
               std::isfinite(depthAbsTolerance) && depthAbsTolerance >= 0.0F &&
               depthAbsTolerance <= 10.0F && std::isfinite(depthRelTolerance) &&
               depthRelTolerance >= 0.0F && depthRelTolerance <= 1.0F &&
               std::isfinite(velocityRejectionScale) && velocityRejectionScale >= 0.0F &&
               velocityRejectionScale <= 2.0F && std::isfinite(reactiveStrength) &&
               reactiveStrength >= 0.0F && reactiveStrength <= 1.0F;
    }
};

// Stable logical view identity across frames. Temporary views (e.g. thumbnails) leave viewId == 0
// or incarnation == 0 and never allocate cross-frame history.
struct ViewHistoryKey {
    std::uint32_t viewId = 0u;
    std::uint64_t incarnation = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return viewId != 0u && incarnation != 0u;
    }
    constexpr bool operator==(const ViewHistoryKey&) const noexcept = default;
};

enum class HistoryResetReason : std::uint8_t {
    None = 0u,
    FirstFrame = 1u,
    CameraCut = 2u,
    SceneChanged = 3u,
    Resize = 4u,
    ProjectionDiscontinuity = 5u,
    AaModeChanged = 6u,
    ViewRecreated = 7u,
    Disabled = 8u,
    BudgetExhausted = 9u,
};

struct ViewHistoryStats {
    bool exists = false;
    bool hasValidHistory = false;
    bool hasPreviousCamera = false;
    bool hasPreviousObjectTransforms = false;
    bool hasReadableColorHistory = false;
    bool hasReadableDepthHistory = false;
    bool hasReadableAoHistory = false;
    bool destroyDeferred = false;
    std::uint64_t historyAge = 0u;
    std::uint64_t aoHistoryAge = 0u;
    std::uint32_t nextJitterPhase = 0u;
    std::uint32_t nextAoPhase = 0u;
    std::size_t liveImagePairCount = 0u;
    std::uint64_t estimatedVramBytes = 0u;
    std::uint64_t colorHistoryVramBytes = 0u;
    std::uint64_t depthHistoryVramBytes = 0u;
    std::uint64_t aoHistoryVramBytes = 0u;
    std::uint64_t lastPreparedObjectCount = 0u;
    std::uint64_t totalObjectHistoryCopies = 0u;
    HistoryResetReason lastResetReason = HistoryResetReason::None;
    HistoryResetReason aoLastResetReason = HistoryResetReason::None;
};

enum class TemporalDebugView : std::uint8_t {
    None = 0u,
    MotionDirection = 1u,
    MotionMagnitude = 2u,
    InvalidMotion = 3u,
};

inline constexpr std::uint32_t kTemporalDebugViewCount = 4u;

// Temporal foundation controls (TA-01..TA-03). All features default OFF so existing Off/FXAA
// product behavior and non-temporal GBuffer bandwidth stay unchanged until TAA Resolve lands.
struct TemporalSettings {
    bool enabled = false;
    bool jitterEnabled = false;
    bool jitterPaused = false;
    std::uint32_t jitterPeriod = 8u;
    std::optional<std::uint32_t> fixedJitterPhase{};
    bool captureHistory = false;
    TemporalDebugView debugView = TemporalDebugView::None;

    bool operator==(const TemporalSettings&) const = default;
    [[nodiscard]] bool needsMotionVectors() const noexcept {
        return enabled || debugView != TemporalDebugView::None;
    }
    [[nodiscard]] bool valid() const noexcept {
        if (jitterPeriod < 1u || jitterPeriod > 16u) {
            return false;
        }
        if (fixedJitterPhase.has_value() && *fixedJitterPhase >= jitterPeriod) {
            return false;
        }
        return static_cast<std::uint32_t>(debugView) < kTemporalDebugViewCount;
    }
};

struct PostProcessSettings {
    BloomSettings bloom{};
    FxaaSettings fxaa{};
    ToneMappingSettings toneMapping{};
    ShaderLabParams shaderLab{};
    GtaoSettings gtao{};
    TemporalSettings temporal{};
    // Explicit product AA selector (TA-08). When unset (nullopt), legacy `fxaa.enabled` governs
    // Off vs Fxaa so existing callers, presets, and old INI files remain 100% compatible.
    std::optional<AntiAliasingMode> aaMode{};
    TaaSettings taa{};
    SharpenSettings sharpen{};
    bool operator==(const PostProcessSettings&) const = default;

    [[nodiscard]] AntiAliasingMode resolvedAntiAliasingMode() const noexcept {
        if (aaMode.has_value()) {
            return *aaMode;
        }
        return fxaa.enabled ? AntiAliasingMode::Fxaa : AntiAliasingMode::Off;
    }
    [[nodiscard]] bool usesTaa() const noexcept {
        return resolvedAntiAliasingMode() == AntiAliasingMode::Taa;
    }
    [[nodiscard]] bool usesFxaa() const noexcept {
        return resolvedAntiAliasingMode() == AntiAliasingMode::Fxaa;
    }
};

[[nodiscard]] inline bool isValidPostProcessSettings(const PostProcessSettings& s) noexcept {
    for (float v : s.shaderLab.values) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    if (s.aaMode.has_value() && static_cast<std::uint32_t>(*s.aaMode) >= kAntiAliasingModeCount) {
        return false;
    }
    return s.bloom.valid() && s.gtao.valid() && s.fxaa.valid() && s.temporal.valid() &&
           s.taa.valid() && s.sharpen.valid() &&
           static_cast<std::uint32_t>(s.toneMapping.mode) < kToneMapModeCount;
}

struct CameraData {
    glm::mat4 view{1.0F};
    glm::mat4 proj{1.0F};
    glm::mat4 viewProj{1.0F};
    glm::mat4 invViewProj{1.0F};
    // Unjittered projection/viewProj and conservative unjittered culling matrix (populated by
    // buildCameraData / applyCameraJitter; zero-initialized default falls back to proj/viewProj).
    glm::mat4 unjitteredProj{0.0F};
    glm::mat4 unjitteredViewProj{0.0F};
    glm::mat4 cullViewProj{0.0F};
    glm::vec2 jitterPixels{0.0F, 0.0F};
    glm::vec3 position{0.0F, 0.0F, 0.0F};
    float nearPlane = 0.1F;
    float farPlane = 100.0F;
    bool reverseZ = true;
    core::Frustum frustum{};

    [[nodiscard]] bool hasUnjitteredMatrices() const noexcept {
        return unjitteredProj[0][0] != 0.0F || unjitteredProj[1][1] != 0.0F;
    }
    [[nodiscard]] glm::mat4 effectiveUnjitteredProj() const noexcept {
        return hasUnjitteredMatrices() ? unjitteredProj : proj;
    }
    [[nodiscard]] glm::mat4 effectiveUnjitteredViewProj() const noexcept {
        return hasUnjitteredMatrices() ? unjitteredViewProj : viewProj;
    }
    [[nodiscard]] glm::mat4 effectiveCullViewProj() const noexcept {
        return (cullViewProj[0][0] != 0.0F || cullViewProj[1][1] != 0.0F) ? cullViewProj : viewProj;
    }
};

inline constexpr std::uint32_t kMaxShadowCascades = 4u;

enum class DirectionalShadowMode : std::uint8_t {
    Off = 0u,
    Single = 1u,
    Csm = 2u,
};

inline constexpr std::uint32_t kDirectionalShadowModeCount = 3u;

// T145: Explicitly distinguishes Fixed Practical Split CSM (product default) from
// Min/Max valid scene depth range adaptive CSM (AdaptiveRange). Full Histogram SDSM is
// intentionally not exposed until implemented.
enum class ShadowSplitMode : std::uint8_t {
    Fixed = 0u,
    AdaptiveRange = 1u,
};

inline constexpr std::uint32_t kShadowSplitModeCount = 2u;

// Non-persistent diagnostic visualizations for T145 adaptive cascade inspection.
enum class ShadowDebugView : std::uint8_t {
    None = 0u,
    ValidDepthRange = 1u,
    CascadeCoverage = 2u,
    SplitDistribution = 3u,
    TexelDensity = 4u,
    FixedVsAdaptive = 5u,
};

inline constexpr std::uint32_t kShadowDebugViewCount = 6u;

struct DirectionalShadowSettings {
    DirectionalShadowMode mode = DirectionalShadowMode::Single;
    ShadowSplitMode splitMode = ShadowSplitMode::Fixed;
    std::uint32_t resolution = 2048u;
    std::uint32_t cascadeCount = kMaxShadowCascades;
    float maxDistance = 80.0F;
    float splitLambda = 0.75F;
    float cascadeBlendFraction = 0.12F;
    float farFadeFraction = 0.10F;
    float normalBias = 0.02F;         // Single shadow normal bias (world meters)
    float csmNormalBiasTexels = 1.5F; // CSM per-cascade normal bias (shadow texels)
    float depthBias = 0.0005F;
    float pcfRadiusTexels = 1.0F;
    float adaptiveRangePadding = 0.05F; // Relative padding around measured receiver depth
    float adaptiveShrinkRate = 0.08F;   // Max per-frame shrink ratio once hysteresis expires
    std::uint32_t adaptiveHysteresisFrames = 8u; // Frames to hold before shrinking depth range
    bool visualizeCascades = false;
    std::uint32_t debugLayer = 0u;
    bool freezeFrustum = false;
    bool freezeAdaptiveRange = false;
    ShadowDebugView debugView = ShadowDebugView::None;

    bool operator==(const DirectionalShadowSettings&) const = default;

    [[nodiscard]] bool usesAdaptiveRange() const noexcept {
        return mode == DirectionalShadowMode::Csm && splitMode == ShadowSplitMode::AdaptiveRange;
    }

    [[nodiscard]] bool valid() const noexcept {
        return static_cast<std::uint32_t>(mode) < kDirectionalShadowModeCount &&
               static_cast<std::uint32_t>(splitMode) < kShadowSplitModeCount &&
               static_cast<std::uint32_t>(debugView) < kShadowDebugViewCount && resolution >= 64u &&
               resolution <= 4096u && cascadeCount >= 1u && cascadeCount <= kMaxShadowCascades &&
               std::isfinite(maxDistance) && maxDistance > 0.0F && maxDistance <= 10000.0F &&
               std::isfinite(splitLambda) && splitLambda >= 0.0F && splitLambda <= 1.0F &&
               std::isfinite(cascadeBlendFraction) && cascadeBlendFraction >= 0.0F &&
               cascadeBlendFraction <= 0.5F && std::isfinite(farFadeFraction) &&
               farFadeFraction >= 0.0F && farFadeFraction <= 0.5F && std::isfinite(normalBias) &&
               normalBias >= 0.0F && normalBias <= 1.0F && std::isfinite(csmNormalBiasTexels) &&
               csmNormalBiasTexels >= 0.0F && csmNormalBiasTexels <= 16.0F &&
               std::isfinite(depthBias) && depthBias >= 0.0F && depthBias <= 0.05F &&
               std::isfinite(pcfRadiusTexels) && pcfRadiusTexels >= 0.0F &&
               pcfRadiusTexels <= 8.0F && std::isfinite(adaptiveRangePadding) &&
               adaptiveRangePadding >= 0.0F && adaptiveRangePadding <= 0.5F &&
               std::isfinite(adaptiveShrinkRate) && adaptiveShrinkRate >= 0.001F &&
               adaptiveShrinkRate <= 1.0F && adaptiveHysteresisFrames <= 60u &&
               debugLayer < kMaxShadowCascades;
    }
};

struct HzbSupport {
    bool supported = false;
    std::string reason;
};

enum class OcclusionCullingMode : std::uint8_t {
    FrustumOnly = 0u,     // Mode A (default): existing GPU/CPU frustum cull -> GBuffer Clear Depth
    DepthPrepass = 1u,    // Mode B: Frustum -> DepthPrepass -> GBuffer Load Depth
    HzbCurrentFrame = 2u, // Mode C: Frustum -> DepthPrepass -> HZB -> GPU Occlusion Cull -> GBuffer
    HzbTwoPass = 3u,      // Mode D: PrevVisible -> Main Prepass -> HZB -> Retest -> Final GBuffer
};

inline constexpr std::uint32_t kOcclusionCullingModeCount = 4u;

enum class HzbDebugView : std::uint8_t {
    None = 0u,
    FurthestMip = 1u,
    ClosestMip = 2u,
    QueryStatus = 3u,
    SelectedMipHeatmap = 4u,
};

inline constexpr std::uint32_t kHzbDebugViewCount = 5u;

enum class HzbDiagnosticMode : std::uint8_t {
    Off = 0u,
    PyramidOnly = 1u,
    PyramidAndQuery = 2u,
};

inline constexpr std::uint32_t kHzbDiagnosticModeCount = 3u;

// HZB & GPU Occlusion Culling settings (T139–T143).
// Defaults to FrustumOnly + Diagnostic Off + DebugView None: zero extra passes, textures, or
// history.
struct HzbSettings {
    OcclusionCullingMode cullingMode = OcclusionCullingMode::FrustumOnly;
    HzbDiagnosticMode mode = HzbDiagnosticMode::Off;
    HzbDebugView debugView = HzbDebugView::None;
    std::uint32_t debugMipLevel = 0u;
    bool buildClosest = false;
    std::uint32_t rectGuardPixels = 1u;
    float depthBias = 0.0F;
    bool freezeCullingCamera = false;
    bool freezeHistory = false;
    std::optional<std::uint32_t> inspectedInstanceIndex{};

    bool operator==(const HzbSettings&) const = default;

    [[nodiscard]] bool usesDepthPrepass() const noexcept {
        return cullingMode != OcclusionCullingMode::FrustumOnly;
    }

    [[nodiscard]] bool usesHzbCulling() const noexcept {
        return cullingMode == OcclusionCullingMode::HzbCurrentFrame ||
               cullingMode == OcclusionCullingMode::HzbTwoPass;
    }

    [[nodiscard]] bool usesTwoPass() const noexcept {
        return cullingMode == OcclusionCullingMode::HzbTwoPass;
    }

    [[nodiscard]] bool needsHzbPyramid() const noexcept {
        return usesHzbCulling() || mode != HzbDiagnosticMode::Off ||
               debugView != HzbDebugView::None;
    }

    [[nodiscard]] bool needsClosestPyramid() const noexcept {
        return buildClosest || debugView == HzbDebugView::ClosestMip;
    }

    [[nodiscard]] bool needsPerInstanceDiag() const noexcept {
        return mode == HzbDiagnosticMode::PyramidAndQuery ||
               debugView == HzbDebugView::QueryStatus ||
               debugView == HzbDebugView::SelectedMipHeatmap || inspectedInstanceIndex.has_value();
    }

    [[nodiscard]] bool active() const noexcept {
        return usesDepthPrepass() || needsHzbPyramid();
    }

    [[nodiscard]] bool valid() const noexcept {
        return static_cast<std::uint32_t>(cullingMode) < kOcclusionCullingModeCount &&
               static_cast<std::uint32_t>(mode) < kHzbDiagnosticModeCount &&
               static_cast<std::uint32_t>(debugView) < kHzbDebugViewCount && debugMipLevel <= 15u &&
               rectGuardPixels <= 8u && std::isfinite(depthBias) && depthBias >= 0.0F &&
               depthBias <= 0.1F;
    }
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
    DirectionalShadowSettings shadow{};
    HzbSettings hzb{};
    PostProcessSettings postProcess{};

    [[nodiscard]] DirectionalShadowMode effectiveShadowMode() const noexcept {
        if (!enableShadows) {
            return DirectionalShadowMode::Off;
        }
        return shadow.mode;
    }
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
    ViewHistoryKey historyKey{};
    std::uint64_t sceneGeneration = 0u;
    bool cameraCut = false;
    CameraData camera{};
    rhi::Extent2D renderExtent{};
    RenderOutputTarget output{};
    RenderPipelineConfig config{};
};

} // namespace ar::render
