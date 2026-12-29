#include "runtime/PresentationTypes.h"
#include "editor/ui/ImGuiBridge.h"

#include "editor/EditorPreferences.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <utility>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#include <ImGuizmo.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {
namespace {

constexpr float kDefaultFontSizePx = 16.0F;
constexpr std::uintmax_t kMaxFontFileBytes = 64u * 1024u * 1024u;

std::string pathToUtf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

ImGuiKey mapKeyCode(platform::KeyCode key) noexcept {
    using platform::KeyCode;
    switch (key) {
    case KeyCode::Tab:
        return ImGuiKey_Tab;
    case KeyCode::Left:
        return ImGuiKey_LeftArrow;
    case KeyCode::Right:
        return ImGuiKey_RightArrow;
    case KeyCode::Up:
        return ImGuiKey_UpArrow;
    case KeyCode::Down:
        return ImGuiKey_DownArrow;
    case KeyCode::PageUp:
        return ImGuiKey_PageUp;
    case KeyCode::PageDown:
        return ImGuiKey_PageDown;
    case KeyCode::Home:
        return ImGuiKey_Home;
    case KeyCode::End:
        return ImGuiKey_End;
    case KeyCode::Insert:
        return ImGuiKey_Insert;
    case KeyCode::Delete:
        return ImGuiKey_Delete;
    case KeyCode::Backspace:
        return ImGuiKey_Backspace;
    case KeyCode::Space:
        return ImGuiKey_Space;
    case KeyCode::Enter:
        return ImGuiKey_Enter;
    case KeyCode::Escape:
        return ImGuiKey_Escape;
    case KeyCode::LeftCtrl:
        return ImGuiKey_LeftCtrl;
    case KeyCode::RightCtrl:
        return ImGuiKey_RightCtrl;
    case KeyCode::LeftShift:
        return ImGuiKey_LeftShift;
    case KeyCode::RightShift:
        return ImGuiKey_RightShift;
    case KeyCode::LeftAlt:
        return ImGuiKey_LeftAlt;
    case KeyCode::RightAlt:
        return ImGuiKey_RightAlt;
    case KeyCode::A:
        return ImGuiKey_A;
    case KeyCode::C:
        return ImGuiKey_C;
    case KeyCode::D:
        return ImGuiKey_D;
    case KeyCode::E:
        return ImGuiKey_E;
    case KeyCode::F:
        return ImGuiKey_F;
    case KeyCode::Q:
        return ImGuiKey_Q;
    case KeyCode::R:
        return ImGuiKey_R;
    case KeyCode::S:
        return ImGuiKey_S;
    case KeyCode::V:
        return ImGuiKey_V;
    case KeyCode::W:
        return ImGuiKey_W;
    case KeyCode::X:
        return ImGuiKey_X;
    case KeyCode::Y:
        return ImGuiKey_Y;
    case KeyCode::Z:
        return ImGuiKey_Z;
    case KeyCode::F1:
        return ImGuiKey_F1;
    case KeyCode::F2:
        return ImGuiKey_F2;
    case KeyCode::F3:
        return ImGuiKey_F3;
    case KeyCode::F4:
        return ImGuiKey_F4;
    case KeyCode::F5:
        return ImGuiKey_F5;
    case KeyCode::F6:
        return ImGuiKey_F6;
    case KeyCode::F7:
        return ImGuiKey_F7;
    case KeyCode::F8:
        return ImGuiKey_F8;
    case KeyCode::F9:
        return ImGuiKey_F9;
    case KeyCode::F10:
        return ImGuiKey_F10;
    case KeyCode::F11:
        return ImGuiKey_F11;
    case KeyCode::F12:
        return ImGuiKey_F12;
    case KeyCode::Digit0:
        return ImGuiKey_0;
    case KeyCode::Digit1:
        return ImGuiKey_1;
    case KeyCode::Digit2:
        return ImGuiKey_2;
    case KeyCode::Digit3:
        return ImGuiKey_3;
    case KeyCode::Digit4:
        return ImGuiKey_4;
    case KeyCode::Digit5:
        return ImGuiKey_5;
    case KeyCode::Digit6:
        return ImGuiKey_6;
    case KeyCode::Unknown:
        return ImGuiKey_None;
    }
    return ImGuiKey_None;
}

runtime::OverlayDrawList convertDrawData(const ImDrawData* drawData) {
    runtime::OverlayDrawList out{};
    if (!drawData || drawData->CmdListsCount <= 0 || drawData->TotalVtxCount <= 0 ||
        drawData->TotalIdxCount <= 0) {
        return out;
    }
    const float fbWidth = drawData->DisplaySize.x * drawData->FramebufferScale.x;
    const float fbHeight = drawData->DisplaySize.y * drawData->FramebufferScale.y;
    if (fbWidth <= 0.F || fbHeight <= 0.F) {
        return out;
    }
    out.displayWidth = drawData->DisplaySize.x;
    out.displayHeight = drawData->DisplaySize.y;
    out.vertices.reserve(static_cast<std::size_t>(drawData->TotalVtxCount));
    out.indices.reserve(static_cast<std::size_t>(drawData->TotalIdxCount));

    const ImVec2 clipOff = drawData->DisplayPos;
    const ImVec2 clipScale = drawData->FramebufferScale;
    static_assert(sizeof(ImDrawVert) == sizeof(runtime::OverlayVertex));
    static_assert(sizeof(ImDrawIdx) == sizeof(std::uint16_t));

    for (int listIndex = 0; listIndex < drawData->CmdListsCount; ++listIndex) {
        const ImDrawList* cmdList = drawData->CmdLists[listIndex];
        const auto baseVertex = static_cast<std::int32_t>(out.vertices.size());
        const auto baseIndex = static_cast<std::uint32_t>(out.indices.size());

        const std::size_t prevVerts = out.vertices.size();
        out.vertices.resize(prevVerts + static_cast<std::size_t>(cmdList->VtxBuffer.Size));
        std::memcpy(
            out.vertices.data() + prevVerts,
            cmdList->VtxBuffer.Data,
            static_cast<std::size_t>(cmdList->VtxBuffer.Size) * sizeof(runtime::OverlayVertex));

        const std::size_t prevIndices = out.indices.size();
        out.indices.resize(prevIndices + static_cast<std::size_t>(cmdList->IdxBuffer.Size));
        std::memcpy(
            out.indices.data() + prevIndices,
            cmdList->IdxBuffer.Data,
            static_cast<std::size_t>(cmdList->IdxBuffer.Size) * sizeof(std::uint16_t));

        for (int cmdIndex = 0; cmdIndex < cmdList->CmdBuffer.Size; ++cmdIndex) {
            const ImDrawCmd& pcmd = cmdList->CmdBuffer[cmdIndex];
            if (pcmd.UserCallback != nullptr || pcmd.ElemCount == 0u) {
                continue;
            }
            const float x0 = std::max(0.F, (pcmd.ClipRect.x - clipOff.x) * clipScale.x);
            const float y0 = std::max(0.F, (pcmd.ClipRect.y - clipOff.y) * clipScale.y);
            const float x1 = std::min(fbWidth, (pcmd.ClipRect.z - clipOff.x) * clipScale.x);
            const float y1 = std::min(fbHeight, (pcmd.ClipRect.w - clipOff.y) * clipScale.y);
            if (x1 <= x0 || y1 <= y0) {
                continue;
            }
            runtime::OverlayDrawCommand cmd{};
            cmd.indexOffset = baseIndex + pcmd.IdxOffset;
            cmd.indexCount = pcmd.ElemCount;
            cmd.vertexOffset = baseVertex + static_cast<std::int32_t>(pcmd.VtxOffset);
            cmd.clipX = static_cast<std::int32_t>(x0);
            cmd.clipY = static_cast<std::int32_t>(y0);
            cmd.clipWidth = static_cast<std::uint32_t>(x1 - x0);
            cmd.clipHeight = static_cast<std::uint32_t>(y1 - y0);
            const auto packedTex = static_cast<std::uint64_t>(pcmd.GetTexID());
            const runtime::OverlayTextureId decoded = runtime::unpackOverlayTextureId(packedTex);
            cmd.texture = decoded.valid() ? decoded : runtime::kFontOverlayTextureId;
            out.commands.push_back(cmd);
        }
    }
    return out;
}

void applyEditorDarkTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 2.F;
    style.ChildRounding = 2.F;
    style.FrameRounding = 3.F;
    style.GrabRounding = 3.F;
    style.TabRounding = 3.F;
    style.WindowBorderSize = 1.F;
    style.FrameBorderSize = 0.F;
    style.DockingSeparatorSize = 2.F;

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_WindowBg] = ImVec4(0.11F, 0.12F, 0.14F, 1.00F);
    colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.08F, 0.09F, 0.11F, 1.00F);
    colors[ImGuiCol_TitleBg] = ImVec4(0.09F, 0.10F, 0.12F, 1.00F);
    colors[ImGuiCol_TitleBgActive] = ImVec4(0.14F, 0.16F, 0.20F, 1.00F);
    colors[ImGuiCol_Tab] = ImVec4(0.12F, 0.14F, 0.17F, 1.00F);
    colors[ImGuiCol_TabHovered] = ImVec4(0.24F, 0.36F, 0.54F, 1.00F);
    colors[ImGuiCol_TabSelected] = ImVec4(0.18F, 0.28F, 0.44F, 1.00F);
    colors[ImGuiCol_Header] = ImVec4(0.18F, 0.24F, 0.34F, 0.85F);
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.24F, 0.35F, 0.52F, 0.90F);
    colors[ImGuiCol_HeaderActive] = ImVec4(0.22F, 0.38F, 0.62F, 1.00F);
    colors[ImGuiCol_FrameBg] = ImVec4(0.16F, 0.18F, 0.22F, 1.00F);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.22F, 0.26F, 0.32F, 1.00F);
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.26F, 0.32F, 0.42F, 1.00F);
    colors[ImGuiCol_Button] = ImVec4(0.20F, 0.28F, 0.40F, 1.00F);
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.26F, 0.38F, 0.56F, 1.00F);
    colors[ImGuiCol_ButtonActive] = ImVec4(0.18F, 0.32F, 0.52F, 1.00F);
}

std::optional<std::vector<std::uint8_t>> readFontFileBytes(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size == 0u || size > kMaxFontFileBytes) {
        return std::nullopt;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))) {
        return std::nullopt;
    }
    return bytes;
}

} // namespace

ImGuiBridge::ImGuiBridge() {
    IMGUI_CHECKVERSION();
    m_context = ImGui::CreateContext();
    ImGui::SetCurrentContext(m_context);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    // Single-window Docking only; multi-viewport OS windows are intentionally out of scope.
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    applyEditorDarkTheme();
}

ImGuiBridge::~ImGuiBridge() {
    if (m_context != nullptr) {
        ImGui::SetCurrentContext(m_context);
        ImGui::DestroyContext(m_context);
        m_context = nullptr;
    }
}

void ImGuiBridge::makeCurrent() const noexcept {
    if (m_context != nullptr) {
        ImGui::SetCurrentContext(m_context);
    }
}

void ImGuiBridge::loadIniSettings(std::string_view iniText) const {
    if (m_context == nullptr || iniText.empty()) {
        return;
    }
    ImGui::SetCurrentContext(m_context);
    ImGui::LoadIniSettingsFromMemory(iniText.data(), iniText.size());
}

std::string ImGuiBridge::saveIniSettings() const {
    if (m_context == nullptr) {
        return {};
    }
    ImGui::SetCurrentContext(m_context);
    std::size_t iniSize = 0u;
    const char* iniData = ImGui::SaveIniSettingsToMemory(&iniSize);
    if (iniData == nullptr || iniSize == 0u) {
        return {};
    }
    return std::string(iniData, iniSize);
}

bool ImGuiBridge::consumeWantSaveIni() const noexcept {
    if (m_context == nullptr) {
        return false;
    }
    ImGui::SetCurrentContext(m_context);
    ImGuiIO& io = ImGui::GetIO();
    if (!io.WantSaveIniSettings) {
        return false;
    }
    io.WantSaveIniSettings = false;
    return true;
}

EditorFontBuildResult ImGuiBridge::buildFontAtlas(
    const std::vector<std::filesystem::path>& candidates, std::uint32_t maxAtlasExtent) {
    ImGui::SetCurrentContext(m_context);
    ImGuiIO& io = ImGui::GetIO();

    const std::uint32_t maxExtent = std::max<std::uint32_t>(1u, maxAtlasExtent);
    const std::vector<std::filesystem::path> resolved =
        candidates.empty() ? defaultWindowsFontCandidates() : candidates;

    EditorFontBuildResult result{};
    std::string lastFailureReason = "no candidate system font found";

    for (const auto& candidate : resolved) {
        auto bytes = readFontFileBytes(candidate);
        if (!bytes) {
            continue;
        }
        io.Fonts->Clear();
        m_loadedFontBytes = std::move(*bytes);
        const int packExtent =
            maxExtent >= 512u ? static_cast<int>((std::min)(maxExtent, 8192u)) : 8192;
        io.Fonts->TexMaxWidth = packExtent;
        io.Fonts->TexMaxHeight = packExtent;

        ImFontConfig fontCfg{};
        fontCfg.FontDataOwnedByAtlas = false;
        fontCfg.OversampleH = 2;
        fontCfg.OversampleV = 1;
        const ImWchar* glyphRanges = io.Fonts->GetGlyphRangesChineseSimplifiedCommon();
        ImFont* added = io.Fonts->AddFontFromMemoryTTF(
            m_loadedFontBytes.data(),
            static_cast<int>(m_loadedFontBytes.size()),
            kDefaultFontSizePx,
            &fontCfg,
            glyphRanges);
        if (added == nullptr) {
            lastFailureReason = "failed to parse font: " + pathToUtf8(candidate);
            m_loadedFontBytes.clear();
            continue;
        }
        unsigned char* pixels = nullptr;
        int width = 0;
        int height = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
        if (pixels == nullptr || width <= 0 || height <= 0) {
            lastFailureReason = "font atlas build produced empty bitmap: " + pathToUtf8(candidate);
            m_loadedFontBytes.clear();
            continue;
        }
        if (static_cast<std::uint32_t>(width) > maxExtent ||
            static_cast<std::uint32_t>(height) > maxExtent) {
            lastFailureReason = "font atlas " + std::to_string(width) + "x" +
                                std::to_string(height) + " exceeded limit " +
                                std::to_string(maxExtent) + "x" + std::to_string(maxExtent);
            m_loadedFontBytes.clear();
            continue;
        }

        io.Fonts->SetTexID(
            static_cast<ImTextureID>(
                runtime::packOverlayTextureId(runtime::kFontOverlayTextureId)));
        result.atlas.width = static_cast<std::uint32_t>(width);
        result.atlas.height = static_cast<std::uint32_t>(height);
        const std::size_t byteCount =
            static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
        result.atlas.rgba.assign(pixels, pixels + byteCount);

        result.info.fontName = pathToUtf8(candidate.filename());
        result.info.fontPath = candidate;
        result.info.fontSizePx = kDefaultFontSizePx;
        result.info.atlasWidth = result.atlas.width;
        result.info.atlasHeight = result.atlas.height;
        result.info.fallbackToBuiltin = false;
        return result;
    }

    io.Fonts->Clear();
    m_loadedFontBytes.clear();
    io.Fonts->TexMaxWidth = 4096;
    io.Fonts->TexMaxHeight = 4096;
    io.Fonts->AddFontDefault();
    unsigned char* pixels = nullptr;
    int width = 0;
    int height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    io.Fonts->SetTexID(
        static_cast<ImTextureID>(runtime::packOverlayTextureId(runtime::kFontOverlayTextureId)));
    if (pixels != nullptr && width > 0 && height > 0) {
        result.atlas.width = static_cast<std::uint32_t>(width);
        result.atlas.height = static_cast<std::uint32_t>(height);
        const std::size_t byteCount =
            static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
        result.atlas.rgba.assign(pixels, pixels + byteCount);
    }
    result.info.fontName = "ImGui Default (ProggyClean)";
    result.info.fontSizePx = 13.0F;
    result.info.atlasWidth = result.atlas.width;
    result.info.atlasHeight = result.atlas.height;
    result.info.fallbackToBuiltin = true;
    result.info.reason = std::move(lastFailureReason);
    return result;
}

ImGuiInputSummary ImGuiBridge::feedWindowEvents(
    const runtime::FrameInputSnapshot& windowInput, bool currentlyRoaming) {
    ImGui::SetCurrentContext(m_context);
    ImGuiIO& io = ImGui::GetIO();

    ImGuiInputSummary summary{};
    for (const auto& event : windowInput.uiEvents) {
        switch (event.kind) {
        case platform::UiInputEvent::Kind::Key: {
            if (event.key == platform::KeyCode::F11 && event.pressed && !event.repeat) {
                summary.f11Pressed = true;
            }
            if (event.key == platform::KeyCode::F5 && event.pressed && !event.repeat) {
                summary.reloadShadersShortcutPressed = true;
            }
            if (event.key == platform::KeyCode::Escape && event.pressed && !event.repeat) {
                summary.escapePressed = true;
            }
            if (event.key == platform::KeyCode::LeftCtrl) {
                m_modCtrlLeft = event.pressed;
            } else if (event.key == platform::KeyCode::RightCtrl) {
                m_modCtrlRight = event.pressed;
            } else if (event.key == platform::KeyCode::LeftShift) {
                m_modShiftLeft = event.pressed;
            } else if (event.key == platform::KeyCode::RightShift) {
                m_modShiftRight = event.pressed;
            } else if (event.key == platform::KeyCode::LeftAlt) {
                m_modAltLeft = event.pressed;
            } else if (event.key == platform::KeyCode::RightAlt) {
                m_modAltRight = event.pressed;
            }
            const bool ctrlDown = m_modCtrlLeft || m_modCtrlRight ||
                                  ((event.modifiers & platform::kKeyModCtrl) != 0u);
            const bool shiftDown = m_modShiftLeft || m_modShiftRight ||
                                   ((event.modifiers & platform::kKeyModShift) != 0u);
            const bool altDown =
                m_modAltLeft || m_modAltRight || ((event.modifiers & platform::kKeyModAlt) != 0u);
            if (event.pressed && ctrlDown) {
                if (event.key == platform::KeyCode::Z) {
                    if (shiftDown) {
                        summary.redoShortcutPressed = true;
                    } else {
                        summary.undoShortcutPressed = true;
                    }
                } else if (event.key == platform::KeyCode::Y) {
                    summary.redoShortcutPressed = true;
                } else if (event.key == platform::KeyCode::S && !event.repeat) {
                    summary.saveShortcutPressed = true;
                } else if (event.key == platform::KeyCode::D && !event.repeat) {
                    summary.duplicateShortcutPressed = true;
                }
            } else if (
                event.pressed && !event.repeat && !ctrlDown && !altDown && !currentlyRoaming) {
                if (event.key == platform::KeyCode::W) {
                    summary.gizmoShortcutMode = GizmoMode::Translate;
                } else if (event.key == platform::KeyCode::E) {
                    summary.gizmoShortcutMode = GizmoMode::Rotate;
                } else if (event.key == platform::KeyCode::R) {
                    summary.gizmoShortcutMode = GizmoMode::Scale;
                } else if (event.key == platform::KeyCode::Delete) {
                    summary.deleteShortcutPressed = true;
                } else if (event.key == platform::KeyCode::F) {
                    summary.focusShortcutPressed = true;
                }
            }
            io.AddKeyEvent(ImGuiMod_Ctrl, ctrlDown);
            io.AddKeyEvent(ImGuiMod_Shift, shiftDown);
            io.AddKeyEvent(ImGuiMod_Alt, altDown);
            const ImGuiKey mapped = mapKeyCode(event.key);
            if (mapped != ImGuiKey_None) {
                io.AddKeyEvent(mapped, event.pressed);
            }
            break;
        }
        case platform::UiInputEvent::Kind::Char:
            io.AddInputCharacter(event.codepoint);
            break;
        case platform::UiInputEvent::Kind::MouseMove:
            if (!currentlyRoaming) {
                io.AddMousePosEvent(static_cast<float>(event.x), static_cast<float>(event.y));
            }
            break;
        case platform::UiInputEvent::Kind::MouseButton:
            if (event.mouseButton == platform::MouseButton::Right) {
                m_rmbDown = event.pressed;
            }
            if (!currentlyRoaming) {
                io.AddMouseButtonEvent(static_cast<int>(event.mouseButton), event.pressed);
            }
            break;
        case platform::UiInputEvent::Kind::MouseScroll:
            if (!currentlyRoaming) {
                io.AddMouseWheelEvent(static_cast<float>(event.x), static_cast<float>(event.y));
            }
            break;
        case platform::UiInputEvent::Kind::Focus:
            io.AddFocusEvent(event.pressed);
            if (!event.pressed) {
                m_rmbDown = false;
                m_modCtrlLeft = false;
                m_modCtrlRight = false;
                m_modShiftLeft = false;
                m_modShiftRight = false;
                m_modAltLeft = false;
                m_modAltRight = false;
            }
            break;
        }
    }
    if (currentlyRoaming) {
        const float offscreen = -std::numeric_limits<float>::max();
        io.AddMousePosEvent(offscreen, offscreen);
    }
    return summary;
}

void ImGuiBridge::beginFrame(
    std::uint32_t windowWidth,
    std::uint32_t windowHeight,
    std::uint32_t framebufferWidth,
    std::uint32_t framebufferHeight,
    float deltaSeconds) const {
    ImGui::SetCurrentContext(m_context);
    ImGuiIO& io = ImGui::GetIO();
    const float fbScaleX = static_cast<float>(framebufferWidth) / static_cast<float>(windowWidth);
    const float fbScaleY = static_cast<float>(framebufferHeight) / static_cast<float>(windowHeight);
    io.DisplaySize = ImVec2(static_cast<float>(windowWidth), static_cast<float>(windowHeight));
    io.DisplayFramebufferScale = ImVec2(fbScaleX, fbScaleY);
    io.DeltaTime = std::clamp(deltaSeconds, 1.0F / 1000.F, 0.1F);
    ImGui::NewFrame();
    ImGuizmo::SetImGuiContext(m_context);
    ImGuizmo::BeginFrame();
}

runtime::OverlayDrawList ImGuiBridge::endFrame() const {
    ImGui::SetCurrentContext(m_context);
    ImGui::Render();
    return convertDrawData(ImGui::GetDrawData());
}

bool ImGuiBridge::wantCaptureMouse() const noexcept {
    ImGui::SetCurrentContext(m_context);
    return ImGui::GetIO().WantCaptureMouse;
}

bool ImGuiBridge::wantCaptureKeyboard() const noexcept {
    ImGui::SetCurrentContext(m_context);
    return ImGui::GetIO().WantCaptureKeyboard;
}

bool ImGuiBridge::wantTextInput() const noexcept {
    ImGui::SetCurrentContext(m_context);
    return ImGui::GetIO().WantTextInput;
}

bool ImGuiBridge::isAnyPopupOpen() const noexcept {
    ImGui::SetCurrentContext(m_context);
    return ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
}

bool ImGuiBridge::isLeftMouseDown() const noexcept {
    ImGui::SetCurrentContext(m_context);
    return ImGui::IsMouseDown(ImGuiMouseButton_Left);
}

} // namespace ar::app
