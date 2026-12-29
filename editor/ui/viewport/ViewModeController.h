#pragma once

#include "editor/core/EditorFrameTypes.h"
#include "editor/ui/viewport/ViewModeCatalog.h"

#include <string>

namespace ar::app {

struct ViewModeAvailability {
    bool available = true;
    std::string reason;
};

struct ActiveFreezeFlags {
    bool cullingCamera = false;
    bool hzbHistory = false;
    bool shadowFrustum = false;
    bool shadowAdaptiveRange = false;
    bool cameraJitter = false;
    bool aoPhase = false;

    [[nodiscard]] constexpr bool any() const noexcept {
        return cullingCamera || hzbHistory || shadowFrustum || shadowAdaptiveRange ||
               cameraJitter || aoPhase;
    }
};

// Same-frame per-domain edit accessors: preserve earlier edits made by another UI surface
// (e.g. Render Settings + Toolbar + Visualization strip) in the same frame instead of overwriting
// from frame-start input.
[[nodiscard]] render::PostProcessSettings&
ensurePostProcessEdit(const EditorFrameInput& input, EditorFrameActions& actions) noexcept;
[[nodiscard]] render::DirectionalShadowSettings&
ensureShadowEdit(const EditorFrameInput& input, EditorFrameActions& actions) noexcept;
[[nodiscard]] render::HzbSettings&
ensureHzbEdit(const EditorFrameInput& input, EditorFrameActions& actions) noexcept;
[[nodiscard]] runtime::SkySettings&
ensureSkyEdit(const EditorFrameInput& input, EditorFrameActions& actions) noexcept;

[[nodiscard]] inline const render::PostProcessSettings&
currentPostProcess(const EditorFrameInput& input, const EditorFrameActions& actions) noexcept {
    return actions.requestedPostProcess.has_value() ? *actions.requestedPostProcess
                                                    : input.activePostProcess;
}

[[nodiscard]] inline const render::DirectionalShadowSettings&
currentShadowSettings(const EditorFrameInput& input, const EditorFrameActions& actions) noexcept {
    return actions.requestedShadowSettings.has_value() ? *actions.requestedShadowSettings
                                                       : input.activeShadowSettings;
}

[[nodiscard]] inline const render::HzbSettings&
currentHzbSettings(const EditorFrameInput& input, const EditorFrameActions& actions) noexcept {
    return actions.requestedHzbSettings.has_value() ? *actions.requestedHzbSettings
                                                    : input.activeHzbSettings;
}

[[nodiscard]] inline const runtime::SkySettings&
currentSkySettings(const EditorFrameInput& input, const EditorFrameActions& actions) noexcept {
    return actions.requestedSkySettings.has_value() ? *actions.requestedSkySettings
                                                    : input.activeSkySettings;
}

// Evaluates availability strictly against the current effective frame snapshot (or pending
// same-frame edits when checking post-edit validity).
[[nodiscard]] ViewModeAvailability
evaluateViewModeAvailability(ViewModeId id, const EditorFrameInput& input);

// Derives the single active primary view mode directly from render::resolveDebugView (zero
// duplicate precedence logic between Render and Editor).
[[nodiscard]] ViewModeId resolveActiveViewMode(const EditorFrameInput& input) noexcept;

// Applies a mutually exclusive view mode selection into same-frame actions without clobbering
// unrelated parameter edits, modifying production algorithms, or dirtying INI/scene state.
// Returning to Lit clears all screen-replacing debug modes and cascade tint overlay while leaving
// diagnostic freeze flags untouched (handled separately).
bool applyViewModeSelection(
    ViewModeId target,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    std::string* failureReason = nullptr);

[[nodiscard]] ActiveFreezeFlags inspectActiveFreezes(const EditorFrameInput& input) noexcept;
void clearAllFreezes(const EditorFrameInput& input, EditorFrameActions& actions) noexcept;

} // namespace ar::app
