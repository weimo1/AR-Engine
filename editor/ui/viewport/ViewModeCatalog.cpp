#include "editor/ui/viewport/ViewModeCatalog.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace ar::app {
namespace {

constexpr std::array<ViewModeEntry, 41> kCatalog = {{
    // Lit
    {ViewModeId::Lit,
     "lit",
     ViewModeGroup::Lit,
     "Lit (Final Output)",
     "Lit",
     "Final lit scene output with active lighting, shadows, post-processing, and tone mapping.",
     "",
     EffectPageId::ColorAndExposure,
     false},

    // GBuffer
    {ViewModeId::GBufferBaseColor,
     "gbuffer.base_color",
     ViewModeGroup::GBuffer,
     "Base Color (Albedo)",
     "GBuffer / Base Color",
     "Unlit surface albedo stored in GBuffer.",
     "",
     EffectPageId::Overview,
     false},
    {ViewModeId::GBufferViewNormal,
     "gbuffer.view_normal",
     ViewModeGroup::GBuffer,
     "View Normal",
     "GBuffer / Normal",
     "View-space surface normal mapped from [-1, 1] to [0, 1].",
     "",
     EffectPageId::Overview,
     false},
    {ViewModeId::GBufferMetallicRoughness,
     "gbuffer.metallic_roughness",
     ViewModeGroup::GBuffer,
     "Metallic / Roughness",
     "GBuffer / Metal-Rough",
     "Material metallic (R) and roughness (G) channels from GBuffer.",
     "R: Metallic  G: Roughness",
     EffectPageId::Overview,
     false},
    {ViewModeId::GBufferMaterialAo,
     "gbuffer.material_ao",
     ViewModeGroup::GBuffer,
     "Material AO (Baked)",
     "GBuffer / Material AO",
     "Per-material baked ambient occlusion stored in GBuffer emissiveAo.a (distinct from "
     "screen-space GTAO).",
     "Source: Material texture / factor (not GTAO)",
     EffectPageId::Overview,
     false},
    {ViewModeId::GBufferEmissive,
     "gbuffer.emissive",
     ViewModeGroup::GBuffer,
     "Emissive (HDR)",
     "GBuffer / Emissive",
     "Material self-illumination radiance after active exposure and tone mapping.",
     "",
     EffectPageId::Bloom,
     false},
    {ViewModeId::GBufferSceneDepth,
     "gbuffer.scene_depth",
     ViewModeGroup::GBuffer,
     "Scene Depth (Reverse-Z)",
     "GBuffer / Depth",
     "Primary scene D32Sfloat depth buffer (Reverse-Z: near=1, far=0).",
     "White: Near  Black: Far / Sky",
     EffectPageId::Visibility,
     false},

    // Shadows
    {ViewModeId::ShadowDepth,
     "shadow.depth",
     ViewModeGroup::Shadows,
     "Shadow Depth",
     "Shadows / Depth",
     "Directional shadow map depth buffer (Standard-Z). Select cascade layer in the toolbar when "
     "CSM is active.",
     "Dark: Closer to sun  Bright: Farther",
     EffectPageId::Shadows,
     false},
    {ViewModeId::SdsmValidDepthRange,
     "shadow.sdsm.depth_range",
     ViewModeGroup::Shadows,
     "SDSM Valid Depth Range",
     "Shadows / Depth Range",
     "Valid main-view receiver depth normalized within the adaptive [effNear, effFar] range "
     "(excludes sky).",
     "Blue: Sky  Warm->Cool: Near->Far  Magenta: Outside range",
     EffectPageId::Shadows,
     true},
    {ViewModeId::SdsmCascadeCoverage,
     "shadow.sdsm.cascade_coverage",
     ViewModeGroup::Shadows,
     "SDSM Cascade Coverage",
     "Shadows / Cascades",
     "Active adaptive cascade assignment with inter-cascade transition blend.",
     "Green: C0  Yellow: C1  Orange: C2  Red: C3  Gray: Out",
     EffectPageId::Shadows,
     true},
    {ViewModeId::SdsmSplitDistribution,
     "shadow.sdsm.split_distribution",
     ViewModeGroup::Shadows,
     "SDSM Split Distribution",
     "Shadows / Split Bar",
     "Adaptive cascade coverage with a bottom depth ruler comparing Fixed (top) vs Adaptive "
     "(bottom) split bands.",
     "Bottom bar: Top = Fixed CSM  Bottom = AdaptiveRange",
     EffectPageId::Shadows,
     true},
    {ViewModeId::SdsmTexelDensity,
     "shadow.sdsm.texel_density",
     ViewModeGroup::Shadows,
     "SDSM Shadow Texel Density",
     "Shadows / Texel Density",
     "Log2 world-space shadow texels per meter heatmap across visible receivers.",
     "Blue: Coarse  Cyan/Green: Medium  Yellow/Red: High density",
     EffectPageId::Shadows,
     true},
    {ViewModeId::SdsmFixedVsAdaptive,
     "shadow.sdsm.fixed_vs_adaptive",
     ViewModeGroup::Shadows,
     "SDSM Fixed vs Adaptive",
     "Shadows / Fixed vs Adapt",
     "Split-screen comparison: left half uses Fixed Practical Split CSM, right half uses "
     "AdaptiveRange.",
     "Left: Fixed CSM  Right: AdaptiveRange CSM",
     EffectPageId::Shadows,
     true},

    // Ambient Occlusion (GTAO)
    {ViewModeId::GtaoRaw,
     "gtao.raw",
     ViewModeGroup::AmbientOcclusion,
     "Raw GTAO",
     "GTAO / Raw",
     "Unfiltered horizon-based ambient occlusion directly from GTAO Evaluate.",
     "Before 5x5 bilateral spatial filter",
     EffectPageId::AmbientOcclusion,
     false},
    {ViewModeId::GtaoSpatial,
     "gtao.spatial",
     ViewModeGroup::AmbientOcclusion,
     "Spatial GTAO",
     "GTAO / Spatial",
     "Ambient occlusion after depth-aware 5x5 bilateral spatial filtering.",
     "After spatial denoise",
     EffectPageId::AmbientOcclusion,
     false},
    {ViewModeId::GtaoTemporal,
     "gtao.temporal",
     ViewModeGroup::AmbientOcclusion,
     "Temporal GTAO",
     "GTAO / Temporal",
     "Temporally accumulated GTAO output after neighborhood clamp and history blend.",
     "Accumulated AO",
     EffectPageId::AmbientOcclusion,
     false},
    {ViewModeId::GtaoHistoryWeight,
     "gtao.history_weight",
     ViewModeGroup::AmbientOcclusion,
     "AO History Weight",
     "GTAO / Weight",
     "Effective temporal history blend factor per pixel (brighter = more history reused).",
     "Black: 0% history  White: Max weight",
     EffectPageId::AmbientOcclusion,
     false},
    {ViewModeId::GtaoRejectReason,
     "gtao.reject_reason",
     ViewModeGroup::AmbientOcclusion,
     "AO Reject Reason",
     "GTAO / Reject",
     "Per-pixel reason why temporal AO history was rejected or attenuated.",
     "Green: Valid  Red: Disoccluded  Blue: Offscreen  Yellow: Velocity",
     EffectPageId::AmbientOcclusion,
     false},

    // Visibility (HZB)
    {ViewModeId::HzbFurthest,
     "hzb.furthest",
     ViewModeGroup::Visibility,
     "HZB Furthest Mip",
     "HZB / Furthest",
     "Conservative furthest depth pyramid (min Reverse-Z). Builds read-only diagnostic HZB when "
     "Frustum Only is active (~10.5 MiB @ 1080p).",
     "White: Near occluder  Black: Background/hole (0.0)",
     EffectPageId::Visibility,
     true},
    {ViewModeId::HzbClosest,
     "hzb.closest",
     ViewModeGroup::Visibility,
     "HZB Closest Mip",
     "HZB / Closest",
     "Closest depth pyramid (max Reverse-Z). Builds additional Closest mip chain for inspection "
     "(~10.5 MiB extra @ 1080p).",
     "White: Closest surface in cell",
     EffectPageId::Visibility,
     true},
    {ViewModeId::HzbOcclusionStatus,
     "hzb.status",
     ViewModeGroup::Visibility,
     "Occlusion Status Overlay",
     "HZB / Status",
     "Screen-space projected bounds colored by GPU occlusion decision.",
     "Green: Visible  Red: Occluded  Yellow: Conservative  Cyan: Recovered",
     EffectPageId::Visibility,
     true},
    {ViewModeId::HzbMipHeatmap,
     "hzb.mip_heatmap",
     ViewModeGroup::Visibility,
     "Selected Mip Heatmap",
     "HZB / Heatmap",
     "Heatmap of the HZB mip level selected per projected instance bounding rect.",
     "Blue: Fine mip (0) -> Green -> Red: Coarse mip",
     EffectPageId::Visibility,
     true},

    // Motion Vectors
    {ViewModeId::MotionDirection,
     "motion.direction",
     ViewModeGroup::MotionVectors,
     "Motion Direction",
     "Motion / Direction",
     "Screen-space motion vector direction color wheel (previous UV - current UV).",
     "Hue: Direction  Brightness: Speed",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::MotionMagnitude,
     "motion.magnitude",
     ViewModeGroup::MotionVectors,
     "Motion Magnitude (0..16 px)",
     "Motion / Magnitude",
     "Per-pixel motion speed normalized to 0..16 pixels per frame.",
     "Black: Static  White: >= 16 px/frame",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::MotionInvalid,
     "motion.invalid",
     ViewModeGroup::MotionVectors,
     "Motion Validity",
     "Motion / Validity",
     "Per-pixel motion & history validity code written by GBuffer motion pass.",
     "Green: Motion+History  Amber: Motion only  Magenta: Invalid",
     EffectPageId::AntiAliasing,
     false},

    // Temporal AA
    {ViewModeId::TaaCurrentReconstructed,
     "taa.current",
     ViewModeGroup::TemporalAA,
     "Current Reconstructed",
     "TAA / Current",
     "Current jittered frame reconstructed onto the unjittered output pixel grid.",
     "",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaReprojectedHistory,
     "taa.reprojected",
     ViewModeGroup::TemporalAA,
     "Reprojected History",
     "TAA / Reprojected",
     "Previous frame HDR color sampled via dilated screen-space motion vectors.",
     "",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaHistoryValidity,
     "taa.validity",
     ViewModeGroup::TemporalAA,
     "History Validity",
     "TAA / Validity",
     "Binary/continuous validity mask of reprojected TAA history.",
     "White: Valid  Black: Rejected",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaResolvedColor,
     "taa.resolved",
     ViewModeGroup::TemporalAA,
     "Resolved Color (Pre-Post)",
     "TAA / Resolved",
     "Linear HDR TAA resolved color before bloom and sharpen.",
     "",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaHistoryDifference,
     "taa.diff",
     ViewModeGroup::TemporalAA,
     "History Difference x4",
     "TAA / Diff x4",
     "Amplified absolute difference between current frame and reprojected history.",
     "Bright: High frame-to-frame delta",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaPreClipHistory,
     "taa.pre_clip",
     ViewModeGroup::TemporalAA,
     "Pre-Clip History",
     "TAA / Pre-Clip",
     "Reprojected history color prior to neighborhood clamping/clipping.",
     "",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaPostClipHistory,
     "taa.post_clip",
     ViewModeGroup::TemporalAA,
     "Post-Clip History",
     "TAA / Post-Clip",
     "Reprojected history color after neighborhood AABB/variance clipping.",
     "",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaClipMagnitude,
     "taa.clip_mag",
     ViewModeGroup::TemporalAA,
     "Clip Magnitude",
     "TAA / Clip Mag",
     "Magnitude of history color displacement caused by neighborhood clipping.",
     "Bright: Strong ghosting suppression",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaDisocclusionMask,
     "taa.disocclusion",
     ViewModeGroup::TemporalAA,
     "Disocclusion Mask",
     "TAA / Disocclusion",
     "Pixels flagged as newly revealed background via depth consistency check.",
     "White: Disoccluded",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaDilatedVelocity,
     "taa.dilated_vel",
     ViewModeGroup::TemporalAA,
     "Dilated Velocity",
     "TAA / Velocity",
     "Foreground-dilated motion vectors used to reproject thin silhouette edges.",
     "",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaDepthDifference,
     "taa.depth_diff",
     ViewModeGroup::TemporalAA,
     "Depth Difference",
     "TAA / Depth Diff",
     "Relative difference between expected previous view depth and sampled history depth.",
     "Bright: Depth mismatch",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaRejectReason,
     "taa.reject_reason",
     ViewModeGroup::TemporalAA,
     "TAA Reject Reason",
     "TAA / Reject",
     "Color-coded diagnostic of why history confidence was reduced.",
     "Green: Valid  Red: Disoccluded  Blue: Offscreen  Cyan: Reactive",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaHistoryWeight,
     "taa.history_weight",
     ViewModeGroup::TemporalAA,
     "TAA History Weight",
     "TAA / Weight",
     "Adaptive per-pixel history blend factor used during final TAA resolve.",
     "Black: 0%  White: Base history weight",
     EffectPageId::AntiAliasing,
     false},
    {ViewModeId::TaaReactiveMask,
     "taa.reactive_mask",
     ViewModeGroup::TemporalAA,
     "Reactive Mask",
     "TAA / Reactive",
     "Transparency/reactive mask attenuating history weight over translucent surfaces.",
     "White: High reactivity (prefers current frame)",
     EffectPageId::AntiAliasing,
     false},

    // Sharpen
    {ViewModeId::SharpenDelta,
     "sharpen.delta",
     ViewModeGroup::Sharpen,
     "Sharpen Delta x8",
     "Sharpen / Delta",
     "Amplified high-frequency delta added by adaptive sharpening (neutral gray = 0).",
     "Mid-gray: 0  Bright/Dark: +/- detail boost",
     EffectPageId::Sharpen,
     false},
    {ViewModeId::SharpenLocalContrast,
     "sharpen.contrast",
     ViewModeGroup::Sharpen,
     "Local Contrast Amp",
     "Sharpen / Contrast",
     "Per-pixel adaptive sharpening gain computed from local contrast.",
     "Bright: High local gain  Dark: Attenuated to avoid ringing",
     EffectPageId::Sharpen,
     false},
}};

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    for (std::size_t i = 0u; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0u; j < needle.size(); ++j) {
            const auto a = static_cast<unsigned char>(haystack[i + j]);
            const auto b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

} // namespace

const char* effectPageKey(EffectPageId page) noexcept {
    switch (page) {
    case EffectPageId::Overview:
        return "overview";
    case EffectPageId::SunAndSky:
        return "sun_sky";
    case EffectPageId::Shadows:
        return "shadows";
    case EffectPageId::AmbientOcclusion:
        return "ambient_occlusion";
    case EffectPageId::Visibility:
        return "visibility";
    case EffectPageId::Transparency:
        return "transparency";
    case EffectPageId::AntiAliasing:
        return "anti_aliasing";
    case EffectPageId::Bloom:
        return "bloom";
    case EffectPageId::ColorAndExposure:
        return "color_exposure";
    case EffectPageId::Sharpen:
        return "sharpen";
    case EffectPageId::ShaderLab:
        return "shader_lab";
    }
    return "overview";
}

const char* effectPageTitle(EffectPageId page) noexcept {
    switch (page) {
    case EffectPageId::Overview:
        return "Effects";
    case EffectPageId::SunAndSky:
        return "Sun & Sky";
    case EffectPageId::Shadows:
        return "Shadows";
    case EffectPageId::AmbientOcclusion:
        return "Ambient Occlusion";
    case EffectPageId::Visibility:
        return "Visibility & HZB";
    case EffectPageId::Transparency:
        return "Transparency";
    case EffectPageId::AntiAliasing:
        return "Anti-Aliasing";
    case EffectPageId::Bloom:
        return "Bloom";
    case EffectPageId::ColorAndExposure:
        return "Color & Exposure";
    case EffectPageId::Sharpen:
        return "Sharpen";
    case EffectPageId::ShaderLab:
        return "Shader Lab";
    }
    return "Effects";
}

EffectPageId effectPageFromKey(std::string_view key) noexcept {
    constexpr std::array<EffectPageId, 11> kAllPages{
        EffectPageId::Overview,
        EffectPageId::SunAndSky,
        EffectPageId::Shadows,
        EffectPageId::AmbientOcclusion,
        EffectPageId::Visibility,
        EffectPageId::Transparency,
        EffectPageId::AntiAliasing,
        EffectPageId::Bloom,
        EffectPageId::ColorAndExposure,
        EffectPageId::Sharpen,
        EffectPageId::ShaderLab,
    };
    for (const auto p : kAllPages) {
        if (key == effectPageKey(p)) {
            return p;
        }
    }
    return EffectPageId::Overview;
}

const char* viewModeGroupLabel(ViewModeGroup group) noexcept {
    switch (group) {
    case ViewModeGroup::Lit:
        return "Lit";
    case ViewModeGroup::GBuffer:
        return "GBuffer";
    case ViewModeGroup::Shadows:
        return "Shadows";
    case ViewModeGroup::AmbientOcclusion:
        return "Ambient Occlusion (GTAO)";
    case ViewModeGroup::Visibility:
        return "Visibility (HZB)";
    case ViewModeGroup::MotionVectors:
        return "Motion Vectors";
    case ViewModeGroup::TemporalAA:
        return "Temporal AA";
    case ViewModeGroup::Sharpen:
        return "Sharpen";
    }
    return "Other";
}

std::span<const ViewModeEntry> viewModeCatalog() noexcept {
    return kCatalog;
}

const ViewModeEntry& findViewModeEntry(ViewModeId id) noexcept {
    const auto idx = static_cast<std::size_t>(id);
    if (idx < kCatalog.size() && kCatalog[idx].id == id) {
        return kCatalog[idx];
    }
    for (const auto& entry : kCatalog) {
        if (entry.id == id) {
            return entry;
        }
    }
    return kCatalog.front();
}

std::optional<ViewModeId> findViewModeByStableId(std::string_view stableId) noexcept {
    for (const auto& entry : kCatalog) {
        if (stableId == entry.stableId) {
            return entry.id;
        }
    }
    return std::nullopt;
}

std::optional<EffectPageId> effectPageForPassLabel(std::string_view passLabel) noexcept {
    if (passLabel.empty()) {
        return std::nullopt;
    }
    if (containsCaseInsensitive(passLabel, "shadow") ||
        containsCaseInsensitive(passLabel, "cascade") ||
        containsCaseInsensitive(passLabel, "depthrange") ||
        containsCaseInsensitive(passLabel, "sdsm")) {
        return EffectPageId::Shadows;
    }
    if (containsCaseInsensitive(passLabel, "gtao") || containsCaseInsensitive(passLabel, "ao")) {
        return EffectPageId::AmbientOcclusion;
    }
    if (containsCaseInsensitive(passLabel, "hzb") ||
        containsCaseInsensitive(passLabel, "prepass") ||
        containsCaseInsensitive(passLabel, "cull") ||
        containsCaseInsensitive(passLabel, "twopass") ||
        containsCaseInsensitive(passLabel, "classify") ||
        containsCaseInsensitive(passLabel, "retest")) {
        return EffectPageId::Visibility;
    }
    if (containsCaseInsensitive(passLabel, "transparent") ||
        containsCaseInsensitive(passLabel, "oit")) {
        return EffectPageId::Transparency;
    }
    if (containsCaseInsensitive(passLabel, "taa") || containsCaseInsensitive(passLabel, "fxaa") ||
        containsCaseInsensitive(passLabel, "temporal")) {
        return EffectPageId::AntiAliasing;
    }
    if (containsCaseInsensitive(passLabel, "bloom")) {
        return EffectPageId::Bloom;
    }
    if (containsCaseInsensitive(passLabel, "sharpen")) {
        return EffectPageId::Sharpen;
    }
    if (containsCaseInsensitive(passLabel, "sky") ||
        containsCaseInsensitive(passLabel, "deferredlighting") ||
        containsCaseInsensitive(passLabel, "lighting")) {
        return EffectPageId::SunAndSky;
    }
    if (containsCaseInsensitive(passLabel, "display") ||
        containsCaseInsensitive(passLabel, "tonemap")) {
        return EffectPageId::ColorAndExposure;
    }
    if (containsCaseInsensitive(passLabel, "shaderlab")) {
        return EffectPageId::ShaderLab;
    }
    return std::nullopt;
}

std::uint32_t computeViewportHzbMipCount(std::uint32_t width, std::uint32_t height) noexcept {
    std::uint32_t dim = std::max(width, height);
    if (dim == 0u) {
        return 1u;
    }
    std::uint32_t levels = 1u;
    while (dim > 1u) {
        dim >>= 1u;
        ++levels;
    }
    return levels;
}

} // namespace ar::app
