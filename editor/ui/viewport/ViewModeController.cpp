#include "editor/ui/viewport/ViewModeController.h"

#include "render/frame/DebugViewResolver.h"

namespace ar::app {

render::PostProcessSettings&
ensurePostProcessEdit(const EditorFrameInput& input, EditorFrameActions& actions) noexcept {
    if (!actions.requestedPostProcess.has_value()) {
        actions.requestedPostProcess = input.activePostProcess;
    }
    return *actions.requestedPostProcess;
}

render::DirectionalShadowSettings&
ensureShadowEdit(const EditorFrameInput& input, EditorFrameActions& actions) noexcept {
    if (!actions.requestedShadowSettings.has_value()) {
        actions.requestedShadowSettings = input.activeShadowSettings;
    }
    return *actions.requestedShadowSettings;
}

render::HzbSettings&
ensureHzbEdit(const EditorFrameInput& input, EditorFrameActions& actions) noexcept {
    if (!actions.requestedHzbSettings.has_value()) {
        actions.requestedHzbSettings = input.activeHzbSettings;
    }
    return *actions.requestedHzbSettings;
}

runtime::SkySettings&
ensureSkyEdit(const EditorFrameInput& input, EditorFrameActions& actions) noexcept {
    if (!actions.requestedSkySettings.has_value()) {
        actions.requestedSkySettings = input.activeSkySettings;
    }
    return *actions.requestedSkySettings;
}

ViewModeAvailability evaluateViewModeAvailability(ViewModeId id, const EditorFrameInput& input) {
    switch (id) {
    case ViewModeId::Lit:
    case ViewModeId::GBufferBaseColor:
    case ViewModeId::GBufferViewNormal:
    case ViewModeId::GBufferMetallicRoughness:
    case ViewModeId::GBufferMaterialAo:
    case ViewModeId::GBufferEmissive:
    case ViewModeId::GBufferSceneDepth:
    case ViewModeId::MotionDirection:
    case ViewModeId::MotionMagnitude:
    case ViewModeId::MotionInvalid:
        return {true, {}};

    case ViewModeId::ShadowDepth:
        if (!input.shadowsSupported) {
            return {false, "Directional shadows were disabled at startup"};
        }
        if (!input.activeLight.castShadows) {
            return {false, "Directional light shadow casting is disabled (Sun & Sky)"};
        }
        if (input.activeShadowSettings.mode == render::DirectionalShadowMode::Off) {
            return {false, "Shadow mode is Off (enable Single or CSM in Shadows)"};
        }
        return {true, {}};

    case ViewModeId::SdsmValidDepthRange:
    case ViewModeId::SdsmCascadeCoverage:
    case ViewModeId::SdsmSplitDistribution:
    case ViewModeId::SdsmTexelDensity:
    case ViewModeId::SdsmFixedVsAdaptive:
        if (!input.shadowsSupported) {
            return {false, "Directional shadows were disabled at startup"};
        }
        if (!input.activeLight.castShadows) {
            return {false, "Directional light shadow casting is disabled (Sun & Sky)"};
        }
        if (!input.activeShadowSettings.usesAdaptiveRange()) {
            return {false, "Requires 4-Cascade CSM with Adaptive Range split mode (Shadows)"};
        }
        return {true, {}};

    case ViewModeId::GtaoRaw:
    case ViewModeId::GtaoSpatial:
        if (!input.activePostProcess.gtao.active()) {
            return {false, "GTAO is inactive (enable GTAO with strength > 0 in Ambient Occlusion)"};
        }
        return {true, {}};

    case ViewModeId::GtaoTemporal:
    case ViewModeId::GtaoHistoryWeight:
    case ViewModeId::GtaoRejectReason:
        if (!input.activePostProcess.gtao.active()) {
            return {false, "GTAO is inactive (enable GTAO with strength > 0 in Ambient Occlusion)"};
        }
        if (!input.gtaoTemporalSupport.supported) {
            return {
                false,
                input.gtaoTemporalSupport.reason.empty()
                    ? "Device lacks Temporal GTAO compute support"
                    : input.gtaoTemporalSupport.reason};
        }
        if (!input.activePostProcess.gtao.temporalEnabled) {
            return {false, "Temporal GTAO accumulation is disabled (enable in Ambient Occlusion)"};
        }
        return {true, {}};

    case ViewModeId::HzbFurthest:
    case ViewModeId::HzbClosest:
    case ViewModeId::HzbOcclusionStatus:
    case ViewModeId::HzbMipHeatmap:
        if (!input.hzbSupport.supported) {
            return {
                false,
                input.hzbSupport.reason.empty() ? "Device lacks HZB R32Float storage image support"
                                                : input.hzbSupport.reason};
        }
        return {true, {}};

    case ViewModeId::TaaCurrentReconstructed:
    case ViewModeId::TaaReprojectedHistory:
    case ViewModeId::TaaHistoryValidity:
    case ViewModeId::TaaResolvedColor:
    case ViewModeId::TaaHistoryDifference:
    case ViewModeId::TaaPreClipHistory:
    case ViewModeId::TaaPostClipHistory:
    case ViewModeId::TaaClipMagnitude:
    case ViewModeId::TaaDisocclusionMask:
    case ViewModeId::TaaDilatedVelocity:
    case ViewModeId::TaaDepthDifference:
    case ViewModeId::TaaRejectReason:
    case ViewModeId::TaaHistoryWeight:
    case ViewModeId::TaaReactiveMask:
        if (!input.activePostProcess.usesTaa()) {
            return {false, "Anti-Aliasing mode is not set to Native TAA"};
        }
        return {true, {}};

    case ViewModeId::SharpenDelta:
    case ViewModeId::SharpenLocalContrast:
        if (!input.sharpenSupport.supported) {
            return {
                false,
                input.sharpenSupport.reason.empty() ? "Device lacks Adaptive Sharpen support"
                                                    : input.sharpenSupport.reason};
        }
        if (!input.activePostProcess.sharpen.active()) {
            return {false, "Adaptive Sharpen is Off (select Unsharp, CAS, or RCAS in Sharpen)"};
        }
        return {true, {}};
    }
    return {false, "Unknown view mode"};
}

ViewModeId resolveActiveViewMode(const EditorFrameInput& input) noexcept {
    render::RenderPipelineConfig cfg{};
    cfg.debugView = input.activeViewMode;
    cfg.postProcess = input.activePostProcess;
    cfg.shadow = input.activeShadowSettings;
    cfg.hzb = input.activeHzbSettings;

    render::DebugViewCapabilities caps{};
    caps.shadowsEnabled = input.shadowsSupported;
    caps.lightCastsShadows = input.activeLight.castShadows;
    caps.hzbSupported = input.hzbSupport.supported;
    caps.gtaoTemporalSupported = input.gtaoTemporalSupport.supported;
    caps.sharpenSupported = input.sharpenSupport.supported;

    const render::ResolvedDebugView resolved = render::resolveDebugView(cfg, caps);
    switch (resolved.output) {
    case render::ResolvedDebugOutput::Lit:
        return ViewModeId::Lit;
    case render::ResolvedDebugOutput::GBufferBaseColor:
        return ViewModeId::GBufferBaseColor;
    case render::ResolvedDebugOutput::GBufferViewNormal:
        return ViewModeId::GBufferViewNormal;
    case render::ResolvedDebugOutput::GBufferMetallicRoughness:
        return ViewModeId::GBufferMetallicRoughness;
    case render::ResolvedDebugOutput::GBufferSceneDepth:
        return ViewModeId::GBufferSceneDepth;
    case render::ResolvedDebugOutput::ShadowDepth:
        return ViewModeId::ShadowDepth;
    case render::ResolvedDebugOutput::GBufferEmissive:
        return ViewModeId::GBufferEmissive;
    case render::ResolvedDebugOutput::GBufferMaterialAo:
        return ViewModeId::GBufferMaterialAo;
    case render::ResolvedDebugOutput::MotionDirection:
        return ViewModeId::MotionDirection;
    case render::ResolvedDebugOutput::MotionMagnitude:
        return ViewModeId::MotionMagnitude;
    case render::ResolvedDebugOutput::MotionInvalid:
        return ViewModeId::MotionInvalid;
    case render::ResolvedDebugOutput::TaaCurrentReconstructed:
        return ViewModeId::TaaCurrentReconstructed;
    case render::ResolvedDebugOutput::TaaReprojectedHistory:
        return ViewModeId::TaaReprojectedHistory;
    case render::ResolvedDebugOutput::TaaHistoryValidity:
        return ViewModeId::TaaHistoryValidity;
    case render::ResolvedDebugOutput::TaaResolvedColor:
        return ViewModeId::TaaResolvedColor;
    case render::ResolvedDebugOutput::TaaHistoryDifference:
        return ViewModeId::TaaHistoryDifference;
    case render::ResolvedDebugOutput::TaaPreClipHistory:
        return ViewModeId::TaaPreClipHistory;
    case render::ResolvedDebugOutput::TaaPostClipHistory:
        return ViewModeId::TaaPostClipHistory;
    case render::ResolvedDebugOutput::TaaClipMagnitude:
        return ViewModeId::TaaClipMagnitude;
    case render::ResolvedDebugOutput::TaaDisocclusionMask:
        return ViewModeId::TaaDisocclusionMask;
    case render::ResolvedDebugOutput::TaaDilatedVelocity:
        return ViewModeId::TaaDilatedVelocity;
    case render::ResolvedDebugOutput::TaaDepthDifference:
        return ViewModeId::TaaDepthDifference;
    case render::ResolvedDebugOutput::TaaRejectReason:
        return ViewModeId::TaaRejectReason;
    case render::ResolvedDebugOutput::TaaHistoryWeight:
        return ViewModeId::TaaHistoryWeight;
    case render::ResolvedDebugOutput::TaaReactiveMask:
        return ViewModeId::TaaReactiveMask;
    case render::ResolvedDebugOutput::SharpenDelta:
        return ViewModeId::SharpenDelta;
    case render::ResolvedDebugOutput::SharpenLocalContrast:
        return ViewModeId::SharpenLocalContrast;
    case render::ResolvedDebugOutput::GtaoRaw:
        return ViewModeId::GtaoRaw;
    case render::ResolvedDebugOutput::GtaoSpatial:
        return ViewModeId::GtaoSpatial;
    case render::ResolvedDebugOutput::GtaoTemporal:
        return ViewModeId::GtaoTemporal;
    case render::ResolvedDebugOutput::GtaoHistoryWeight:
        return ViewModeId::GtaoHistoryWeight;
    case render::ResolvedDebugOutput::GtaoRejectReason:
        return ViewModeId::GtaoRejectReason;
    case render::ResolvedDebugOutput::HzbFurthest:
        return ViewModeId::HzbFurthest;
    case render::ResolvedDebugOutput::HzbClosest:
        return ViewModeId::HzbClosest;
    case render::ResolvedDebugOutput::HzbOcclusionStatus:
        return ViewModeId::HzbOcclusionStatus;
    case render::ResolvedDebugOutput::HzbMipHeatmap:
        return ViewModeId::HzbMipHeatmap;
    case render::ResolvedDebugOutput::SdsmValidDepthRange:
        return ViewModeId::SdsmValidDepthRange;
    case render::ResolvedDebugOutput::SdsmCascadeCoverage:
        return ViewModeId::SdsmCascadeCoverage;
    case render::ResolvedDebugOutput::SdsmSplitDistribution:
        return ViewModeId::SdsmSplitDistribution;
    case render::ResolvedDebugOutput::SdsmTexelDensity:
        return ViewModeId::SdsmTexelDensity;
    case render::ResolvedDebugOutput::SdsmFixedVsAdaptive:
        return ViewModeId::SdsmFixedVsAdaptive;
    }
    return ViewModeId::Lit;
}

bool applyViewModeSelection(
    ViewModeId target,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    std::string* failureReason) {
    // Evaluate availability against merged same-frame state so enabling an effect and picking its
    // debug view in the same frame succeeds cleanly.
    EditorFrameInput effectiveInput = input;
    if (actions.requestedPostProcess.has_value()) {
        effectiveInput.activePostProcess = *actions.requestedPostProcess;
    }
    if (actions.requestedShadowSettings.has_value()) {
        effectiveInput.activeShadowSettings = *actions.requestedShadowSettings;
    }
    if (actions.requestedHzbSettings.has_value()) {
        effectiveInput.activeHzbSettings = *actions.requestedHzbSettings;
    }
    if (actions.requestedLight.has_value()) {
        effectiveInput.activeLight = *actions.requestedLight;
    }

    const auto avail = evaluateViewModeAvailability(target, effectiveInput);
    if (!avail.available) {
        if (failureReason != nullptr) {
            *failureReason = avail.reason;
        }
        return false;
    }

    // Target values across the 3 debug-bearing domains (viewMode, postProcess, hzb, plus optional
    // cascade tint cleared when explicitly returning to Lit).
    runtime::DebugViewMode desiredViewMode = runtime::DebugViewMode::Final;
    render::GtaoDebugView desiredGtaoDbg = render::GtaoDebugView::None;
    render::TemporalDebugView desiredTemporalDbg = render::TemporalDebugView::None;
    render::TaaDebugView desiredTaaDbg = render::TaaDebugView::None;
    render::SharpenDebugView desiredSharpenDbg = render::SharpenDebugView::None;
    render::HzbDebugView desiredHzbDbg = render::HzbDebugView::None;
    render::ShadowDebugView desiredShadowDbg = render::ShadowDebugView::None;
    const bool clearCascadeTint = (target == ViewModeId::Lit);

    switch (target) {
    case ViewModeId::Lit:
        break;
    case ViewModeId::GBufferBaseColor:
        desiredViewMode = runtime::DebugViewMode::BaseColor;
        break;
    case ViewModeId::GBufferViewNormal:
        desiredViewMode = runtime::DebugViewMode::ViewNormal;
        break;
    case ViewModeId::GBufferMetallicRoughness:
        desiredViewMode = runtime::DebugViewMode::MetallicRoughness;
        break;
    case ViewModeId::GBufferMaterialAo:
        desiredViewMode = runtime::DebugViewMode::AmbientOcclusion;
        break;
    case ViewModeId::GBufferEmissive:
        desiredViewMode = runtime::DebugViewMode::Emissive;
        break;
    case ViewModeId::GBufferSceneDepth:
        desiredViewMode = runtime::DebugViewMode::MainDepth;
        break;
    case ViewModeId::ShadowDepth:
        desiredViewMode = runtime::DebugViewMode::ShadowDepth;
        break;
    case ViewModeId::SdsmValidDepthRange:
        desiredShadowDbg = render::ShadowDebugView::ValidDepthRange;
        break;
    case ViewModeId::SdsmCascadeCoverage:
        desiredShadowDbg = render::ShadowDebugView::CascadeCoverage;
        break;
    case ViewModeId::SdsmSplitDistribution:
        desiredShadowDbg = render::ShadowDebugView::SplitDistribution;
        break;
    case ViewModeId::SdsmTexelDensity:
        desiredShadowDbg = render::ShadowDebugView::TexelDensity;
        break;
    case ViewModeId::SdsmFixedVsAdaptive:
        desiredShadowDbg = render::ShadowDebugView::FixedVsAdaptive;
        break;
    case ViewModeId::GtaoRaw:
        desiredGtaoDbg = render::GtaoDebugView::RawAo;
        break;
    case ViewModeId::GtaoSpatial:
        desiredGtaoDbg = render::GtaoDebugView::SpatialAo;
        break;
    case ViewModeId::GtaoTemporal:
        desiredGtaoDbg = render::GtaoDebugView::TemporalAo;
        break;
    case ViewModeId::GtaoHistoryWeight:
        desiredGtaoDbg = render::GtaoDebugView::HistoryWeight;
        break;
    case ViewModeId::GtaoRejectReason:
        desiredGtaoDbg = render::GtaoDebugView::RejectReason;
        break;
    case ViewModeId::HzbFurthest:
        desiredHzbDbg = render::HzbDebugView::FurthestMip;
        break;
    case ViewModeId::HzbClosest:
        desiredHzbDbg = render::HzbDebugView::ClosestMip;
        break;
    case ViewModeId::HzbOcclusionStatus:
        desiredHzbDbg = render::HzbDebugView::QueryStatus;
        break;
    case ViewModeId::HzbMipHeatmap:
        desiredHzbDbg = render::HzbDebugView::SelectedMipHeatmap;
        break;
    case ViewModeId::MotionDirection:
        desiredTemporalDbg = render::TemporalDebugView::MotionDirection;
        break;
    case ViewModeId::MotionMagnitude:
        desiredTemporalDbg = render::TemporalDebugView::MotionMagnitude;
        break;
    case ViewModeId::MotionInvalid:
        desiredTemporalDbg = render::TemporalDebugView::InvalidMotion;
        break;
    case ViewModeId::TaaCurrentReconstructed:
        desiredTaaDbg = render::TaaDebugView::CurrentReconstructed;
        break;
    case ViewModeId::TaaReprojectedHistory:
        desiredTaaDbg = render::TaaDebugView::ReprojectedHistory;
        break;
    case ViewModeId::TaaHistoryValidity:
        desiredTaaDbg = render::TaaDebugView::HistoryValidity;
        break;
    case ViewModeId::TaaResolvedColor:
        desiredTaaDbg = render::TaaDebugView::ResolvedColor;
        break;
    case ViewModeId::TaaHistoryDifference:
        desiredTaaDbg = render::TaaDebugView::HistoryDifference;
        break;
    case ViewModeId::TaaPreClipHistory:
        desiredTaaDbg = render::TaaDebugView::PreClipHistory;
        break;
    case ViewModeId::TaaPostClipHistory:
        desiredTaaDbg = render::TaaDebugView::PostClipHistory;
        break;
    case ViewModeId::TaaClipMagnitude:
        desiredTaaDbg = render::TaaDebugView::ClipMagnitude;
        break;
    case ViewModeId::TaaDisocclusionMask:
        desiredTaaDbg = render::TaaDebugView::DisocclusionMask;
        break;
    case ViewModeId::TaaDilatedVelocity:
        desiredTaaDbg = render::TaaDebugView::DilatedVelocity;
        break;
    case ViewModeId::TaaDepthDifference:
        desiredTaaDbg = render::TaaDebugView::DepthDifference;
        break;
    case ViewModeId::TaaRejectReason:
        desiredTaaDbg = render::TaaDebugView::RejectReason;
        break;
    case ViewModeId::TaaHistoryWeight:
        desiredTaaDbg = render::TaaDebugView::HistoryWeight;
        break;
    case ViewModeId::TaaReactiveMask:
        desiredTaaDbg = render::TaaDebugView::ReactiveMask;
        break;
    case ViewModeId::SharpenDelta:
        desiredSharpenDbg = render::SharpenDebugView::SharpenDelta;
        break;
    case ViewModeId::SharpenLocalContrast:
        desiredSharpenDbg = render::SharpenDebugView::LocalContrastAmp;
        break;
    }

    const runtime::DebugViewMode curViewMode =
        actions.requestedViewMode.value_or(input.activeViewMode);
    if (curViewMode != desiredViewMode) {
        actions.requestedViewMode = desiredViewMode;
    }

    const render::PostProcessSettings& curPp = effectiveInput.activePostProcess;
    const bool desiredGtaoVis =
        (desiredGtaoDbg == render::GtaoDebugView::RawAo ||
         desiredGtaoDbg == render::GtaoDebugView::SpatialAo);
    const bool desiredGtaoRaw = (desiredGtaoDbg == render::GtaoDebugView::RawAo);
    const bool ppDebugChanged =
        (curPp.gtao.debugView != desiredGtaoDbg) || (curPp.gtao.debugVisualize != desiredGtaoVis) ||
        (curPp.gtao.debugRaw != desiredGtaoRaw) ||
        (curPp.temporal.debugView != desiredTemporalDbg) ||
        (curPp.taa.debugView != desiredTaaDbg) || (curPp.sharpen.debugView != desiredSharpenDbg);
    if (ppDebugChanged) {
        auto& pp = ensurePostProcessEdit(input, actions);
        pp.gtao.debugView = desiredGtaoDbg;
        pp.gtao.debugVisualize = desiredGtaoVis;
        pp.gtao.debugRaw = desiredGtaoRaw;
        pp.temporal.debugView = desiredTemporalDbg;
        pp.taa.debugView = desiredTaaDbg;
        pp.sharpen.debugView = desiredSharpenDbg;
    }

    const render::HzbSettings& curHzb = effectiveInput.activeHzbSettings;
    if (curHzb.debugView != desiredHzbDbg) {
        auto& hzb = ensureHzbEdit(input, actions);
        hzb.debugView = desiredHzbDbg;
    }

    const bool shadowDebugChanged =
        (effectiveInput.activeShadowSettings.debugView != desiredShadowDbg) ||
        (clearCascadeTint && effectiveInput.activeShadowSettings.visualizeCascades);
    if (shadowDebugChanged) {
        auto& sh = ensureShadowEdit(input, actions);
        sh.debugView = desiredShadowDbg;
        if (clearCascadeTint) {
            sh.visualizeCascades = false;
        }
    }

    return true;
}

ActiveFreezeFlags inspectActiveFreezes(const EditorFrameInput& input) noexcept {
    ActiveFreezeFlags flags{};
    flags.cullingCamera = input.activeHzbSettings.freezeCullingCamera;
    flags.hzbHistory =
        input.activeHzbSettings.usesTwoPass() && input.activeHzbSettings.freezeHistory;
    flags.shadowFrustum = input.activeShadowSettings.mode == render::DirectionalShadowMode::Csm &&
                          input.activeShadowSettings.freezeFrustum;
    flags.shadowAdaptiveRange = input.activeShadowSettings.usesAdaptiveRange() &&
                                input.activeShadowSettings.freezeAdaptiveRange;
    flags.cameraJitter =
        (input.activePostProcess.usesTaa() || input.activePostProcess.temporal.jitterEnabled) &&
        (input.activePostProcess.temporal.jitterPaused ||
         input.activePostProcess.temporal.fixedJitterPhase.has_value());
    flags.aoPhase = input.activePostProcess.gtao.active() &&
                    input.activePostProcess.gtao.usesTemporalSampling() &&
                    (input.activePostProcess.gtao.temporalPhasePaused ||
                     input.activePostProcess.gtao.fixedTemporalPhase.has_value());
    return flags;
}

void clearAllFreezes(const EditorFrameInput& input, EditorFrameActions& actions) noexcept {
    const auto flags = inspectActiveFreezes(input);
    if (flags.cullingCamera || flags.hzbHistory) {
        auto& hzb = ensureHzbEdit(input, actions);
        hzb.freezeCullingCamera = false;
        hzb.freezeHistory = false;
    }
    if (flags.shadowFrustum || flags.shadowAdaptiveRange) {
        auto& sh = ensureShadowEdit(input, actions);
        sh.freezeFrustum = false;
        sh.freezeAdaptiveRange = false;
    }
    if (flags.cameraJitter || flags.aoPhase) {
        auto& pp = ensurePostProcessEdit(input, actions);
        pp.temporal.jitterPaused = false;
        pp.temporal.fixedJitterPhase.reset();
        pp.gtao.temporalPhasePaused = false;
        pp.gtao.fixedTemporalPhase.reset();
    }
}

} // namespace ar::app
