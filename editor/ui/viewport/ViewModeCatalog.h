#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace ar::app {

enum class EffectPageId : std::uint8_t {
    Overview = 0u,
    SunAndSky = 1u,
    Shadows = 2u,
    AmbientOcclusion = 3u,
    Visibility = 4u,
    Transparency = 5u,
    AntiAliasing = 6u,
    Bloom = 7u,
    ColorAndExposure = 8u,
    Sharpen = 9u,
    ShaderLab = 10u,
};

[[nodiscard]] const char* effectPageKey(EffectPageId page) noexcept;
[[nodiscard]] const char* effectPageTitle(EffectPageId page) noexcept;
[[nodiscard]] EffectPageId effectPageFromKey(std::string_view key) noexcept;

enum class ViewModeGroup : std::uint8_t {
    Lit = 0u,
    GBuffer = 1u,
    Shadows = 2u,
    AmbientOcclusion = 3u,
    Visibility = 4u,
    MotionVectors = 5u,
    TemporalAA = 6u,
    Sharpen = 7u,
};

[[nodiscard]] const char* viewModeGroupLabel(ViewModeGroup group) noexcept;

enum class ViewModeId : std::uint8_t {
    Lit = 0u,

    // GBuffer (Material / Geometry)
    GBufferBaseColor,
    GBufferViewNormal,
    GBufferMetallicRoughness,
    GBufferMaterialAo,
    GBufferEmissive,
    GBufferSceneDepth,

    // Shadows
    ShadowDepth,
    SdsmValidDepthRange,
    SdsmCascadeCoverage,
    SdsmSplitDistribution,
    SdsmTexelDensity,
    SdsmFixedVsAdaptive,

    // Ambient Occlusion (Screen-Space GTAO)
    GtaoRaw,
    GtaoSpatial,
    GtaoTemporal,
    GtaoHistoryWeight,
    GtaoRejectReason,

    // Visibility (HZB & GPU Occlusion)
    HzbFurthest,
    HzbClosest,
    HzbOcclusionStatus,
    HzbMipHeatmap,

    // Motion Vectors
    MotionDirection,
    MotionMagnitude,
    MotionInvalid,

    // Temporal AA
    TaaCurrentReconstructed,
    TaaReprojectedHistory,
    TaaHistoryValidity,
    TaaResolvedColor,
    TaaHistoryDifference,
    TaaPreClipHistory,
    TaaPostClipHistory,
    TaaClipMagnitude,
    TaaDisocclusionMask,
    TaaDilatedVelocity,
    TaaDepthDifference,
    TaaRejectReason,
    TaaHistoryWeight,
    TaaReactiveMask,

    // Sharpen
    SharpenDelta,
    SharpenLocalContrast,
};

struct ViewModeEntry {
    ViewModeId id = ViewModeId::Lit;
    const char* stableId = "lit";
    ViewModeGroup group = ViewModeGroup::Lit;
    const char* label = "Lit";
    const char* shortLabel = "Lit";
    const char* tooltip = "";
    const char* legend = "";
    EffectPageId relatedPage = EffectPageId::Overview;
    bool buildsDiagnosticResources = false;
};

[[nodiscard]] std::span<const ViewModeEntry> viewModeCatalog() noexcept;
[[nodiscard]] const ViewModeEntry& findViewModeEntry(ViewModeId id) noexcept;
[[nodiscard]] std::optional<ViewModeId> findViewModeByStableId(std::string_view stableId) noexcept;

// Maps a GPU pass label (from FrameProfile / FrameTimings) to the owning Render Settings page.
[[nodiscard]] std::optional<EffectPageId>
effectPageForPassLabel(std::string_view passLabel) noexcept;

// Computes the full mip count for a given render extent (matches HzbPass::computeHzbMipCount).
[[nodiscard]] std::uint32_t
computeViewportHzbMipCount(std::uint32_t width, std::uint32_t height) noexcept;

} // namespace ar::app
