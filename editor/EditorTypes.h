#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/Diagnostics.h"
#include "platform/WindowInput.h"
#include "runtime/SceneOutline.h"

namespace ar::app {

// Stable cross-frame selection key; never stores raw SceneNode pointers or ECS handles.
struct EditorSelection {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return sceneGeneration != 0u && objectId != 0u;
    }

    constexpr bool operator==(const EditorSelection&) const noexcept = default;
};

// Clears selection if the scene generation changed or the selected node no longer exists.
// Returns true if the selection was modified.
bool reconcileSelection(EditorSelection& selection, const runtime::SceneOutline& outline) noexcept;

struct EditorPanelVisibility {
    bool sceneView = true;
    bool hierarchy = true;
    bool inspector = true;
    bool renderSettings = true;
    bool rendererInfo = false;
    bool contentBrowser = true;
    bool console = true;
    bool profilerOverlay = true;
    bool profilerExpanded = false;
    bool showGizmo = true;

    constexpr bool operator==(const EditorPanelVisibility&) const noexcept = default;
};

inline constexpr int kCurrentEditorLayoutVersion = 2;

struct EditorPreferences {
    int version = 1;
    int layoutVersion = kCurrentEditorLayoutVersion;
    bool pureViewport = false;
    EditorPanelVisibility panels{};
    std::string presetFilename = "observation_preset.json";
    std::string activeRenderSettingsPage = "overview";

    bool operator==(const EditorPreferences&) const = default;
};

// Validates UTF-8 sequences, replaces control bytes/invalid sequences, and truncates cleanly on
// codepoint boundaries so corrupted names or long paths never break UI rendering.
[[nodiscard]] std::string sanitizeDisplayUtf8(std::string_view input, std::size_t maxBytes = 256u);

// Fixed Windows system font fallback chain (Chinese-capable fonts first, then Segoe UI).
[[nodiscard]] std::vector<std::filesystem::path> defaultWindowsFontCandidates();

struct ConsoleFilter {
    bool showDebug = true;
    bool showInfo = true;
    bool showWarning = true;
    bool showError = true;
    std::string searchText;
};

// Lock-free UI-side console buffer merged incrementally by LogEntry::sequence from snapshots.
class ConsoleBuffer {
public:
    static constexpr std::size_t kDefaultCapacity = 2048u;

    explicit ConsoleBuffer(std::size_t capacity = kDefaultCapacity) noexcept;

    void merge(const core::LogRingSnapshot& snapshot);
    void clearView() noexcept;

    [[nodiscard]] std::vector<const core::LogEntry*> filtered(const ConsoleFilter& filter) const;
    [[nodiscard]] const std::vector<core::LogEntry>& entries() const noexcept {
        return m_entries;
    }
    [[nodiscard]] std::uint64_t lastSequence() const noexcept {
        return m_lastSequence;
    }
    [[nodiscard]] std::uint64_t droppedCount() const noexcept {
        return m_droppedCount;
    }
    [[nodiscard]] std::uint64_t totalRecorded() const noexcept {
        return m_totalRecorded;
    }

private:
    std::size_t m_capacity = kDefaultCapacity;
    std::vector<core::LogEntry> m_entries;
    std::uint64_t m_lastSequence = 0u;
    std::uint64_t m_droppedCount = 0u;
    std::uint64_t m_totalRecorded = 0u;
};

struct EditorInputFrame {
    bool windowFocused = true;
    bool windowVisible = true;
    bool windowMinimized = false;
    bool rmbDown = false;
    bool f11Pressed = false;
    bool sceneViewHovered = false;
    bool sceneViewAvailable = false;
    bool uiWantCaptureMouse = false;
    bool uiWantCaptureKeyboard = false;
    bool uiWantTextInput = false;
    bool menuOpen = false;
    bool gizmoActive = false;
    double rawCursorDeltaX = 0.0;
    double rawCursorDeltaY = 0.0;
    double rawScrollDeltaY = 0.0;
};

struct EditorInputDecision {
    bool pureViewportMode = false;
    bool modeToggledThisFrame = false;
    bool cameraRoamActive = false;
    bool captureKeyboardForUi = false;
    bool captureMouseForUi = false;
    bool allowCameraMovement = false;
    bool allowShortcuts = false;
    bool discardFirstCursorDelta = false;
    platform::CursorMode desiredCursorMode = platform::CursorMode::Normal;
    double cameraCursorDeltaX = 0.0;
    double cameraCursorDeltaY = 0.0;
    double cameraScrollDeltaY = 0.0;
};

// Pure CPU state machine arbitrating editor panel input, Scene View RMB roaming, cursor mode
// restoration, first-frame post-restore delta suppression, and F11 pure-viewport switching.
class EditorInputRouter {
public:
    explicit EditorInputRouter(bool initialPureViewport = false) noexcept;

    [[nodiscard]] EditorInputDecision step(const EditorInputFrame& frame) noexcept;
    void setPureViewportMode(bool pure) noexcept;

    [[nodiscard]] bool pureViewportMode() const noexcept {
        return m_pureViewportMode;
    }
    [[nodiscard]] bool cameraRoamActive() const noexcept {
        return m_cameraRoamActive;
    }

private:
    bool m_pureViewportMode = false;
    bool m_cameraRoamActive = false;
    bool m_pendingCursorBaselineReset = false;
    bool m_prevRmbDown = false;
};

} // namespace ar::app
