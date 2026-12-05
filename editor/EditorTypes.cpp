#include "editor/EditorTypes.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>

namespace ar::app {
namespace {

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (needle.size() > haystack.size()) {
        return false;
    }
    const auto toLowerAscii = [](unsigned char c) noexcept -> unsigned char {
        if (c >= 'A' && c <= 'Z') {
            return static_cast<unsigned char>(c - 'A' + 'a');
        }
        return c;
    };
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (toLowerAscii(static_cast<unsigned char>(haystack[i + j])) !=
                toLowerAscii(static_cast<unsigned char>(needle[j]))) {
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

bool levelVisible(core::LogLevel level, const ConsoleFilter& filter) noexcept {
    switch (level) {
    case core::LogLevel::Trace:
    case core::LogLevel::Debug:
        return filter.showDebug;
    case core::LogLevel::Info:
        return filter.showInfo;
    case core::LogLevel::Warning:
        return filter.showWarning;
    case core::LogLevel::Error:
    case core::LogLevel::Critical:
        return filter.showError;
    }
    return true;
}

// Decodes one UTF-8 sequence starting at input[offset]. Returns sequence length (1..4) if valid,
// or 0 if invalid.
std::size_t validUtf8SeqLen(std::string_view input, std::size_t offset) noexcept {
    const auto b0 = static_cast<unsigned char>(input[offset]);
    if (b0 < 0x80u) {
        return 1u;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (offset + 1u < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[offset + 1u]);
            if ((b1 & 0xC0u) == 0x80u) {
                return 2u;
            }
        }
        return 0u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (offset + 2u < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[offset + 1u]);
            const auto b2 = static_cast<unsigned char>(input[offset + 2u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                if (b0 == 0xE0u && b1 < 0xA0u) {
                    return 0u; // overlong
                }
                if (b0 == 0xEDu && b1 >= 0xA0u) {
                    return 0u; // UTF-16 surrogate
                }
                return 3u;
            }
        }
        return 0u;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (offset + 3u < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[offset + 1u]);
            const auto b2 = static_cast<unsigned char>(input[offset + 2u]);
            const auto b3 = static_cast<unsigned char>(input[offset + 3u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                if (b0 == 0xF0u && b1 < 0x90u) {
                    return 0u; // overlong
                }
                if (b0 == 0xF4u && b1 > 0x8Fu) {
                    return 0u; // > U+10FFFF
                }
                return 4u;
            }
        }
        return 0u;
    }
    return 0u;
}

} // namespace

bool reconcileSelection(EditorSelection& selection, const runtime::SceneOutline& outline) noexcept {
    if (!selection.valid()) {
        return false;
    }
    if (outline.sceneGeneration == 0u || outline.sceneGeneration != selection.sceneGeneration) {
        selection = EditorSelection{};
        return true;
    }
    const bool found = std::ranges::any_of(
        outline.nodes, [&](const auto& node) noexcept { return node.id == selection.objectId; });
    if (!found) {
        selection = EditorSelection{};
        return true;
    }
    return false;
}

std::string sanitizeDisplayUtf8(std::string_view input, std::size_t maxBytes) {
    if (maxBytes == 0u || input.empty()) {
        return {};
    }
    std::string cleaned;
    cleaned.reserve(std::min(input.size(), maxBytes));
    std::size_t i = 0u;
    bool truncated = false;
    const std::size_t ellipsisReserve = maxBytes >= 3u ? 3u : 0u;
    std::vector<std::size_t> boundaries;
    boundaries.push_back(0u);

    while (i < input.size()) {
        const std::size_t seqLen = validUtf8SeqLen(input, i);
        char singleReplacement = '?';
        std::size_t appendLen = 1u;
        bool useSlice = false;
        if (seqLen == 1u) {
            const auto ch = static_cast<unsigned char>(input[i]);
            if (ch < 0x20u || ch == 0x7Fu) {
                singleReplacement = ' ';
            } else {
                useSlice = true;
            }
        } else if (seqLen > 1u) {
            useSlice = true;
            appendLen = seqLen;
        }

        if (cleaned.size() + appendLen > maxBytes) {
            truncated = true;
            break;
        }
        if (useSlice) {
            cleaned.append(input.data() + i, appendLen);
        } else {
            cleaned.push_back(singleReplacement);
        }
        boundaries.push_back(cleaned.size());
        i += (seqLen == 0u ? 1u : seqLen);
    }

    if (truncated && ellipsisReserve > 0u) {
        const std::size_t target = maxBytes - ellipsisReserve;
        std::size_t cut = 0u;
        for (const std::size_t b : boundaries) {
            if (b <= target) {
                cut = b;
            } else {
                break;
            }
        }
        cleaned.resize(cut);
        cleaned.append("...");
    }
    return cleaned;
}

std::vector<std::filesystem::path> defaultWindowsFontCandidates() {
    return {
        std::filesystem::path(L"C:/Windows/Fonts/msyh.ttc"),
        std::filesystem::path(L"C:/Windows/Fonts/msyh.ttf"),
        std::filesystem::path(L"C:/Windows/Fonts/simhei.ttf"),
        std::filesystem::path(L"C:/Windows/Fonts/segoeui.ttf"),
    };
}

ConsoleBuffer::ConsoleBuffer(std::size_t capacity) noexcept
    : m_capacity(std::max<std::size_t>(1u, capacity)) {}

void ConsoleBuffer::merge(const core::LogRingSnapshot& snapshot) {
    m_droppedCount = snapshot.droppedCount;
    m_totalRecorded = snapshot.totalRecorded;
    for (const auto& entry : snapshot.entries) {
        if (entry.sequence <= m_lastSequence) {
            continue;
        }
        m_entries.push_back(entry);
        m_lastSequence = entry.sequence;
    }
    if (m_entries.size() > m_capacity) {
        const std::size_t excess = m_entries.size() - m_capacity;
        m_entries.erase(m_entries.begin(), m_entries.begin() + static_cast<std::ptrdiff_t>(excess));
    }
}

void ConsoleBuffer::clearView() noexcept {
    m_entries.clear();
}

std::vector<const core::LogEntry*> ConsoleBuffer::filtered(const ConsoleFilter& filter) const {
    std::vector<const core::LogEntry*> out;
    out.reserve(m_entries.size());
    for (const auto& entry : m_entries) {
        if (!levelVisible(entry.level, filter)) {
            continue;
        }
        if (!filter.searchText.empty() &&
            !containsCaseInsensitive(entry.message, filter.searchText) &&
            !containsCaseInsensitive(entry.module, filter.searchText) &&
            !containsCaseInsensitive(entry.eventId, filter.searchText)) {
            continue;
        }
        out.push_back(&entry);
    }
    return out;
}

EditorInputRouter::EditorInputRouter(bool initialPureViewport) noexcept
    : m_pureViewportMode(initialPureViewport) {}

void EditorInputRouter::setPureViewportMode(bool pure) noexcept {
    if (m_pureViewportMode == pure) {
        return;
    }
    m_pureViewportMode = pure;
    if (m_cameraRoamActive) {
        m_cameraRoamActive = false;
        m_pendingCursorBaselineReset = true;
    }
}

EditorInputDecision EditorInputRouter::step(const EditorInputFrame& frame) noexcept {
    EditorInputDecision decision{};
    const bool windowActive = frame.windowFocused && frame.windowVisible && !frame.windowMinimized;
    const bool uiBlockingRoam = frame.uiWantTextInput || frame.menuOpen || frame.gizmoActive;
    const bool allowShortcuts = windowActive && !frame.uiWantTextInput && !frame.menuOpen;

    bool exitedRoamThisFrame = false;
    bool enteredRoamThisFrame = false;

    if (frame.f11Pressed && allowShortcuts) {
        m_pureViewportMode = !m_pureViewportMode;
        decision.modeToggledThisFrame = true;
        if (m_cameraRoamActive) {
            m_cameraRoamActive = false;
            m_pendingCursorBaselineReset = true;
            exitedRoamThisFrame = true;
        }
    }

    const bool rmbRising = frame.rmbDown && !m_prevRmbDown;
    if (m_cameraRoamActive) {
        if (!windowActive || uiBlockingRoam || !frame.rmbDown) {
            m_cameraRoamActive = false;
            m_pendingCursorBaselineReset = true;
            exitedRoamThisFrame = true;
        }
    } else if (rmbRising && windowActive && !uiBlockingRoam) {
        const bool canStartRoam = m_pureViewportMode
                                      ? !frame.uiWantCaptureMouse
                                      : (frame.sceneViewHovered && frame.sceneViewAvailable);
        if (canStartRoam) {
            m_cameraRoamActive = true;
            enteredRoamThisFrame = true;
        }
    }
    m_prevRmbDown = frame.rmbDown;

    decision.pureViewportMode = m_pureViewportMode;
    decision.cameraRoamActive = m_cameraRoamActive;
    decision.desiredCursorMode =
        m_cameraRoamActive ? platform::CursorMode::Disabled : platform::CursorMode::Normal;
    decision.allowShortcuts = allowShortcuts;

    const bool keyboardAllowedByViewport =
        m_cameraRoamActive ||
        (m_pureViewportMode ? !frame.uiWantCaptureKeyboard
                            : (frame.sceneViewHovered && !frame.uiWantCaptureKeyboard));
    decision.allowCameraMovement =
        windowActive && !frame.uiWantTextInput && !frame.menuOpen && keyboardAllowedByViewport;
    decision.captureKeyboardForUi = !decision.allowCameraMovement;

    decision.captureMouseForUi =
        !m_cameraRoamActive && (m_pureViewportMode ? frame.uiWantCaptureMouse
                                                   : (!frame.sceneViewHovered || frame.menuOpen ||
                                                      frame.uiWantTextInput || frame.gizmoActive));

    if (exitedRoamThisFrame) {
        decision.discardFirstCursorDelta = true;
    } else if (m_pendingCursorBaselineReset) {
        decision.discardFirstCursorDelta = true;
        if (windowActive) {
            m_pendingCursorBaselineReset = false;
        }
    } else if (enteredRoamThisFrame) {
        decision.discardFirstCursorDelta = true;
    } else if (m_cameraRoamActive) {
        if (std::isfinite(frame.rawCursorDeltaX)) {
            decision.cameraCursorDeltaX = frame.rawCursorDeltaX;
        }
        if (std::isfinite(frame.rawCursorDeltaY)) {
            decision.cameraCursorDeltaY = frame.rawCursorDeltaY;
        }
    }

    if (windowActive && !decision.captureMouseForUi && std::isfinite(frame.rawScrollDeltaY)) {
        decision.cameraScrollDeltaY = frame.rawScrollDeltaY;
    }
    return decision;
}

} // namespace ar::app
