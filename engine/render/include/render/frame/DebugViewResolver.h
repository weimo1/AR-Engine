#pragma once

#include "render/View.h"

#include <cstdint>

namespace ar::render {

enum class ResolvedDebugOutput : std::uint8_t {
    Lit = 0u,

    // GBuffer & Shadow Depth (ViewConfig::debugView)
    GBufferBaseColor,
    GBufferViewNormal,
    GBufferMetallicRoughness,
    GBufferSceneDepth,
    ShadowDepth,
    GBufferEmissive,
    GBufferMaterialAo,

    // Motion Vectors
    MotionDirection,
    MotionMagnitude,
    MotionInvalid,

    // TAA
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

    // Screen-space GTAO
    GtaoRaw,
    GtaoSpatial,
    GtaoTemporal,
    GtaoHistoryWeight,
    GtaoRejectReason,

    // Visibility (HZB)
    HzbFurthest,
    HzbClosest,
    HzbOcclusionStatus,
    HzbMipHeatmap,

    // SDSM Adaptive CSM
    SdsmValidDepthRange,
    SdsmCascadeCoverage,
    SdsmSplitDistribution,
    SdsmTexelDensity,
    SdsmFixedVsAdaptive,
};

struct DebugViewCapabilities {
    bool shadowsEnabled = true;
    bool lightCastsShadows = true;
    bool hzbSupported = true;
    bool gtaoTemporalSupported = true;
    bool sharpenSupported = true;

    // Runtime texture availability flags (checked by DisplayPass; default true for pre-pass
    // planning in RenderPipeline and Editor UI resolution).
    bool motionValid = true;
    bool taaDebugVisValid = true;
    bool sharpenDebugVisValid = true;
    bool gtaoEncodedDebugVisValid = true;
    bool hzbDebugVisValid = true;
    bool sdsmDebugVisValid = true;
    bool shadowDepthValid = true;
};

struct ResolvedDebugView {
    ResolvedDebugOutput output = ResolvedDebugOutput::Lit;
    bool isLit = true;
    bool usesGBufferOrShadowView = false;
    bool usesMotionVectors = false;
    bool usesTaaDebugVis = false;
    bool taaDebugIsHdr = false;
    bool usesSharpenDebugVis = false;
    bool usesGtaoEncodedDebugVis = false;
    bool usesGtaoGrayscaleDebugVis = false;
    bool usesHzbDebugVis = false;
    bool usesSdsmDebugVis = false;
    bool allowsBloom = false;
    std::uint32_t displayShaderViewMode = 0u;
};

// Single authoritative debug output resolver shared across RenderPipeline, DisplayPass, and
// Editor ViewModeController.
// Precedence:
//   1. Non-Final ViewConfig::debugView (GBuffer / ShadowDepth when shadow map is active)
//   2. Motion Vectors (temporal.debugView)
//   3. TAA (when TAA active)
//   4. Adaptive Sharpen (when Sharpen active & supported)
//   5. Screen-Space GTAO (encoded temporal views or raw/spatial grayscale)
//   6. HZB Visibility (when HZB supported)
//   7. SDSM Adaptive CSM (when AdaptiveRange CSM active & shadows enabled)
//   8. Lit (Final HDR + optional Bloom + ToneMap)
[[nodiscard]] constexpr ResolvedDebugView resolveDebugView(
    const RenderPipelineConfig& config, const DebugViewCapabilities& caps = {}) noexcept {
    ResolvedDebugView out{};

    // 1. Explicit non-Final GBuffer / ShadowDepth view.
    if (config.debugView != DebugViewMode::Final) {
        switch (config.debugView) {
        case DebugViewMode::Final:
            break;
        case DebugViewMode::BaseColor:
            out.output = ResolvedDebugOutput::GBufferBaseColor;
            out.isLit = false;
            out.usesGBufferOrShadowView = true;
            out.displayShaderViewMode = static_cast<std::uint32_t>(DebugViewMode::BaseColor);
            return out;
        case DebugViewMode::ViewNormal:
            out.output = ResolvedDebugOutput::GBufferViewNormal;
            out.isLit = false;
            out.usesGBufferOrShadowView = true;
            out.displayShaderViewMode = static_cast<std::uint32_t>(DebugViewMode::ViewNormal);
            return out;
        case DebugViewMode::MetallicRoughness:
            out.output = ResolvedDebugOutput::GBufferMetallicRoughness;
            out.isLit = false;
            out.usesGBufferOrShadowView = true;
            out.displayShaderViewMode =
                static_cast<std::uint32_t>(DebugViewMode::MetallicRoughness);
            return out;
        case DebugViewMode::MainDepth:
            out.output = ResolvedDebugOutput::GBufferSceneDepth;
            out.isLit = false;
            out.usesGBufferOrShadowView = true;
            out.displayShaderViewMode = static_cast<std::uint32_t>(DebugViewMode::MainDepth);
            return out;
        case DebugViewMode::ShadowDepth:
            if (caps.shadowsEnabled && caps.lightCastsShadows &&
                config.shadow.mode != DirectionalShadowMode::Off && caps.shadowDepthValid) {
                out.output = ResolvedDebugOutput::ShadowDepth;
                out.isLit = false;
                out.usesGBufferOrShadowView = true;
                out.displayShaderViewMode = static_cast<std::uint32_t>(DebugViewMode::ShadowDepth);
                return out;
            }
            break;
        case DebugViewMode::Emissive:
            out.output = ResolvedDebugOutput::GBufferEmissive;
            out.isLit = false;
            out.usesGBufferOrShadowView = true;
            out.displayShaderViewMode = static_cast<std::uint32_t>(DebugViewMode::Emissive);
            return out;
        case DebugViewMode::AmbientOcclusion:
            out.output = ResolvedDebugOutput::GBufferMaterialAo;
            out.isLit = false;
            out.usesGBufferOrShadowView = true;
            out.displayShaderViewMode = static_cast<std::uint32_t>(DebugViewMode::AmbientOcclusion);
            return out;
        }
    }

    // 2. Motion Vectors.
    if (config.postProcess.temporal.debugView != TemporalDebugView::None && caps.motionValid) {
        switch (config.postProcess.temporal.debugView) {
        case TemporalDebugView::None:
            break;
        case TemporalDebugView::MotionDirection:
            out.output = ResolvedDebugOutput::MotionDirection;
            break;
        case TemporalDebugView::MotionMagnitude:
            out.output = ResolvedDebugOutput::MotionMagnitude;
            break;
        case TemporalDebugView::InvalidMotion:
            out.output = ResolvedDebugOutput::MotionInvalid;
            break;
        }
        out.isLit = false;
        out.usesMotionVectors = true;
        out.displayShaderViewMode =
            7u + static_cast<std::uint32_t>(config.postProcess.temporal.debugView);
        return out;
    }

    // 3. Native TAA debug views.
    if (config.postProcess.usesTaa() && config.postProcess.taa.debugView != TaaDebugView::None &&
        caps.taaDebugVisValid) {
        const TaaDebugView taa = config.postProcess.taa.debugView;
        switch (taa) {
        case TaaDebugView::None:
            break;
        case TaaDebugView::CurrentReconstructed:
            out.output = ResolvedDebugOutput::TaaCurrentReconstructed;
            break;
        case TaaDebugView::ReprojectedHistory:
            out.output = ResolvedDebugOutput::TaaReprojectedHistory;
            break;
        case TaaDebugView::HistoryValidity:
            out.output = ResolvedDebugOutput::TaaHistoryValidity;
            break;
        case TaaDebugView::ResolvedColor:
            out.output = ResolvedDebugOutput::TaaResolvedColor;
            break;
        case TaaDebugView::HistoryDifference:
            out.output = ResolvedDebugOutput::TaaHistoryDifference;
            break;
        case TaaDebugView::PreClipHistory:
            out.output = ResolvedDebugOutput::TaaPreClipHistory;
            break;
        case TaaDebugView::PostClipHistory:
            out.output = ResolvedDebugOutput::TaaPostClipHistory;
            break;
        case TaaDebugView::ClipMagnitude:
            out.output = ResolvedDebugOutput::TaaClipMagnitude;
            break;
        case TaaDebugView::DisocclusionMask:
            out.output = ResolvedDebugOutput::TaaDisocclusionMask;
            break;
        case TaaDebugView::DilatedVelocity:
            out.output = ResolvedDebugOutput::TaaDilatedVelocity;
            break;
        case TaaDebugView::DepthDifference:
            out.output = ResolvedDebugOutput::TaaDepthDifference;
            break;
        case TaaDebugView::RejectReason:
            out.output = ResolvedDebugOutput::TaaRejectReason;
            break;
        case TaaDebugView::HistoryWeight:
            out.output = ResolvedDebugOutput::TaaHistoryWeight;
            break;
        case TaaDebugView::ReactiveMask:
            out.output = ResolvedDebugOutput::TaaReactiveMask;
            break;
        }
        out.isLit = false;
        out.usesTaaDebugVis = true;
        out.taaDebugIsHdr =
            (taa == TaaDebugView::CurrentReconstructed || taa == TaaDebugView::ReprojectedHistory ||
             taa == TaaDebugView::ResolvedColor || taa == TaaDebugView::HistoryDifference ||
             taa == TaaDebugView::PreClipHistory || taa == TaaDebugView::PostClipHistory);
        out.displayShaderViewMode = out.taaDebugIsHdr ? 0u : 11u;
        return out;
    }

    // 4. Adaptive Sharpen debug views.
    if (caps.sharpenSupported && config.postProcess.sharpen.active() &&
        config.postProcess.sharpen.debugView != SharpenDebugView::None &&
        caps.sharpenDebugVisValid) {
        out.output = (config.postProcess.sharpen.debugView == SharpenDebugView::SharpenDelta)
                         ? ResolvedDebugOutput::SharpenDelta
                         : ResolvedDebugOutput::SharpenLocalContrast;
        out.isLit = false;
        out.usesSharpenDebugVis = true;
        out.displayShaderViewMode = 11u;
        return out;
    }

    // 5. Screen-Space GTAO debug views (temporal encoded + raw/spatial grayscale unified).
    if (config.postProcess.gtao.active()) {
        const GtaoDebugView gtaoDbg = config.postProcess.gtao.resolvedDebugView();
        if (gtaoDbg != GtaoDebugView::None) {
            const bool temporalReady =
                caps.gtaoTemporalSupported && config.postProcess.gtao.temporalEnabled;
            if ((gtaoDbg == GtaoDebugView::TemporalAo || gtaoDbg == GtaoDebugView::HistoryWeight ||
                 gtaoDbg == GtaoDebugView::RejectReason) &&
                temporalReady && caps.gtaoEncodedDebugVisValid) {
                if (gtaoDbg == GtaoDebugView::TemporalAo) {
                    out.output = ResolvedDebugOutput::GtaoTemporal;
                } else if (gtaoDbg == GtaoDebugView::HistoryWeight) {
                    out.output = ResolvedDebugOutput::GtaoHistoryWeight;
                } else {
                    out.output = ResolvedDebugOutput::GtaoRejectReason;
                }
                out.isLit = false;
                out.usesGtaoEncodedDebugVis = true;
                out.displayShaderViewMode = 11u;
                return out;
            }
            if (gtaoDbg == GtaoDebugView::RawAo || gtaoDbg == GtaoDebugView::SpatialAo) {
                out.output = (gtaoDbg == GtaoDebugView::RawAo) ? ResolvedDebugOutput::GtaoRaw
                                                               : ResolvedDebugOutput::GtaoSpatial;
                out.isLit = false;
                out.usesGtaoGrayscaleDebugVis = true;
                out.displayShaderViewMode = static_cast<std::uint32_t>(DebugViewMode::BaseColor);
                return out;
            }
        }
    }

    // 6. HZB Visibility debug views.
    if (caps.hzbSupported && config.hzb.debugView != HzbDebugView::None && caps.hzbDebugVisValid) {
        switch (config.hzb.debugView) {
        case HzbDebugView::None:
            break;
        case HzbDebugView::FurthestMip:
            out.output = ResolvedDebugOutput::HzbFurthest;
            break;
        case HzbDebugView::ClosestMip:
            out.output = ResolvedDebugOutput::HzbClosest;
            break;
        case HzbDebugView::QueryStatus:
            out.output = ResolvedDebugOutput::HzbOcclusionStatus;
            break;
        case HzbDebugView::SelectedMipHeatmap:
            out.output = ResolvedDebugOutput::HzbMipHeatmap;
            break;
        }
        out.isLit = false;
        out.usesHzbDebugVis = true;
        out.displayShaderViewMode = 11u;
        return out;
    }

    // 7. SDSM Adaptive CSM debug views.
    if (caps.shadowsEnabled && caps.lightCastsShadows && config.shadow.usesAdaptiveRange() &&
        config.shadow.debugView != ShadowDebugView::None && caps.sdsmDebugVisValid) {
        switch (config.shadow.debugView) {
        case ShadowDebugView::None:
            break;
        case ShadowDebugView::ValidDepthRange:
            out.output = ResolvedDebugOutput::SdsmValidDepthRange;
            break;
        case ShadowDebugView::CascadeCoverage:
            out.output = ResolvedDebugOutput::SdsmCascadeCoverage;
            break;
        case ShadowDebugView::SplitDistribution:
            out.output = ResolvedDebugOutput::SdsmSplitDistribution;
            break;
        case ShadowDebugView::TexelDensity:
            out.output = ResolvedDebugOutput::SdsmTexelDensity;
            break;
        case ShadowDebugView::FixedVsAdaptive:
            out.output = ResolvedDebugOutput::SdsmFixedVsAdaptive;
            break;
        }
        out.isLit = false;
        out.usesSdsmDebugVis = true;
        out.displayShaderViewMode = 11u;
        return out;
    }

    // 8. Final Lit output.
    out.output = ResolvedDebugOutput::Lit;
    out.isLit = true;
    out.allowsBloom = config.postProcess.bloom.enabled;
    out.displayShaderViewMode = 0u;
    return out;
}

} // namespace ar::render
