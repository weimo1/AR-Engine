#pragma once

#include "runtime/PresentationTypes.h"
#include "editor/core/EditorFrameTypes.h"
#include "runtime/RuntimeSession.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

struct ImGuiContext;

namespace ar::app {

struct ImGuiInputSummary {
    bool f11Pressed = false;
    bool reloadShadersShortcutPressed = false;
    bool escapePressed = false;
    bool undoShortcutPressed = false;
    bool redoShortcutPressed = false;
    bool saveShortcutPressed = false;
    bool duplicateShortcutPressed = false;
    bool deleteShortcutPressed = false;
    bool focusShortcutPressed = false;
    std::optional<GizmoMode> gizmoShortcutMode;
};

// Encapsulates Dear ImGui context lifecycle, dark theme, CJK font atlas construction,
// platform input forwarding, and OverlayDrawList export so other editor layers stay
// decoupled from ImGui backend details.
class ImGuiBridge {
public:
    ImGuiBridge();
    ~ImGuiBridge();

    ImGuiBridge(const ImGuiBridge&) = delete;
    ImGuiBridge& operator=(const ImGuiBridge&) = delete;
    ImGuiBridge(ImGuiBridge&&) = delete;
    ImGuiBridge& operator=(ImGuiBridge&&) = delete;

    void makeCurrent() const noexcept;
    [[nodiscard]] ImGuiContext* context() const noexcept {
        return m_context;
    }

    void loadIniSettings(std::string_view iniText) const;
    [[nodiscard]] std::string saveIniSettings() const;
    [[nodiscard]] bool consumeWantSaveIni() const noexcept;

    [[nodiscard]] EditorFontBuildResult buildFontAtlas(
        const std::vector<std::filesystem::path>& candidates, std::uint32_t maxAtlasExtent);

    [[nodiscard]] ImGuiInputSummary
    feedWindowEvents(const runtime::FrameInputSnapshot& windowInput, bool currentlyRoaming);

    void beginFrame(
        std::uint32_t windowWidth,
        std::uint32_t windowHeight,
        std::uint32_t framebufferWidth,
        std::uint32_t framebufferHeight,
        float deltaSeconds) const;

    [[nodiscard]] runtime::OverlayDrawList endFrame() const;

    [[nodiscard]] bool rmbDown() const noexcept {
        return m_rmbDown;
    }
    [[nodiscard]] bool wantCaptureMouse() const noexcept;
    [[nodiscard]] bool wantCaptureKeyboard() const noexcept;
    [[nodiscard]] bool wantTextInput() const noexcept;
    [[nodiscard]] bool isAnyPopupOpen() const noexcept;
    [[nodiscard]] bool isLeftMouseDown() const noexcept;

private:
    // Must outlive m_context because FontDataOwnedByAtlas is false.
    std::vector<std::uint8_t> m_loadedFontBytes;
    ImGuiContext* m_context = nullptr;

    bool m_modCtrlLeft = false;
    bool m_modCtrlRight = false;
    bool m_modShiftLeft = false;
    bool m_modShiftRight = false;
    bool m_modAltLeft = false;
    bool m_modAltRight = false;
    bool m_rmbDown = false;
};

} // namespace ar::app
