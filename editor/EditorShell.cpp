#include "editor/EditorShell.h"

#include "core/Profile.h"
#include "editor/ContentBrowserPanel.h"
#include "editor/EditorPreferences.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <numbers>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#include <imgui_internal.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {
namespace {

constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kDegToRad = kPi / 180.F;
constexpr float kRadToDeg = 180.F / kPi;
constexpr float kDefaultFontSizePx = 16.0F;
constexpr std::uintmax_t kMaxFontFileBytes = 64u * 1024u * 1024u;
constexpr std::size_t kTimingHistoryLength = 120u;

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

void directionToAngles(
    const std::array<float, 3>& dir, float& azimuthDeg, float& elevationDeg) noexcept {
    const float sx = -dir[0];
    const float sy = -dir[1];
    const float sz = -dir[2];
    const float len = std::sqrt(sx * sx + sy * sy + sz * sz);
    if (len <= 1e-6F) {
        azimuthDeg = 35.F;
        elevationDeg = 55.F;
        return;
    }
    const float nx = sx / len;
    const float ny = std::clamp(sy / len, -1.F, 1.F);
    const float nz = sz / len;
    elevationDeg = std::asin(ny) * kRadToDeg;
    azimuthDeg = std::atan2(nx, nz) * kRadToDeg;
}

std::array<float, 3> anglesToDirection(float azimuthDeg, float elevationDeg) noexcept {
    const float az = azimuthDeg * kDegToRad;
    const float el = std::clamp(elevationDeg, 5.F, 89.F) * kDegToRad;
    const float cosEl = std::cos(el);
    const float sx = std::sin(az) * cosEl;
    const float sy = std::sin(el);
    const float sz = std::cos(az) * cosEl;
    return {-sx, -sy, -sz};
}

rhi::OverlayDrawList convertDrawData(const ImDrawData* drawData) {
    rhi::OverlayDrawList out{};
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
    static_assert(sizeof(ImDrawVert) == sizeof(rhi::OverlayVertex));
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
            static_cast<std::size_t>(cmdList->VtxBuffer.Size) * sizeof(rhi::OverlayVertex));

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
            rhi::OverlayDrawCommand cmd{};
            cmd.indexOffset = baseIndex + pcmd.IdxOffset;
            cmd.indexCount = pcmd.ElemCount;
            cmd.vertexOffset = baseVertex + static_cast<std::int32_t>(pcmd.VtxOffset);
            cmd.clipX = static_cast<std::int32_t>(x0);
            cmd.clipY = static_cast<std::int32_t>(y0);
            cmd.clipWidth = static_cast<std::uint32_t>(x1 - x0);
            cmd.clipHeight = static_cast<std::uint32_t>(y1 - y0);
            const auto packedTex = static_cast<std::uint64_t>(pcmd.GetTexID());
            const rhi::OverlayTextureId decoded = rhi::unpackOverlayTextureId(packedTex);
            cmd.texture = decoded.valid() ? decoded : rhi::kFontOverlayTextureId;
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

ImVec4 colorForLogLevel(core::LogLevel level) noexcept {
    switch (level) {
    case core::LogLevel::Trace:
    case core::LogLevel::Debug:
        return ImVec4(0.62F, 0.66F, 0.72F, 1.00F);
    case core::LogLevel::Info:
        return ImVec4(0.88F, 0.91F, 0.95F, 1.00F);
    case core::LogLevel::Warning:
        return ImVec4(0.98F, 0.80F, 0.32F, 1.00F);
    case core::LogLevel::Error:
    case core::LogLevel::Critical:
        return ImVec4(0.98F, 0.42F, 0.42F, 1.00F);
    }
    return ImVec4(0.88F, 0.91F, 0.95F, 1.00F);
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

struct EditorShell::Impl {
    EditorShellConfig config;
    std::filesystem::path prefsPath;
    std::filesystem::path layoutPath;

    // Must outlive ImGuiContext because FontDataOwnedByAtlas is false.
    std::vector<std::uint8_t> loadedFontBytes;
    ImGuiContext* context = nullptr;

    EditorPreferences prefs{};
    EditorSelection selection{};
    EditorInputRouter router{};
    ConsoleBuffer console{};
    ConsoleFilter consoleFilter{};
    std::array<char, 128> consoleSearchBuf{};
    ContentBrowserPanel contentBrowser{};
    ThumbnailManager thumbnails{};
    std::filesystem::path lastAssetRoot;
    bool pendingThumbnailInvalidate = false;
    std::array<char, 128> presetFilenameBuf{};
    std::array<char, 256> hdrPathBuf{};
    bool hdrPathInitialized = false;
    std::array<char, 128> nodeRenameBuf{};
    std::uint64_t nodeRenameTargetId = 0u;
    std::string nodeRenameLastSynced;
    runtime::MaterialEditScope materialEditScope = runtime::MaterialEditScope::SharedMaterial;
    EditorCommandHistory history{};
    GizmoMode gizmoMode = GizmoMode::Translate;
    std::optional<GizmoDragState> activeGizmoDrag;

    bool layoutInitialized = false;
    bool loadedIniFromDisk = false;
    bool resetLayoutRequested = false;
    bool unsavedExitPopupRequested = false;
    std::string savedWorkbenchIni;

    bool modCtrlLeft = false;
    bool modCtrlRight = false;
    bool modShiftLeft = false;
    bool modShiftRight = false;
    bool modAltLeft = false;
    bool modAltRight = false;
    bool rmbDown = false;
    bool prevWantTextInput = false;
    bool prevMenuOpen = false;
    bool saveErrorReported = false;

    bool statusOk = true;
    std::string statusMessage;

    std::array<float, kTimingHistoryLength> cpuHistory{};
    std::array<float, kTimingHistoryLength> gpuHistory{};
    std::size_t cpuHistoryOffset = 0u;
    std::size_t gpuHistoryOffset = 0u;
    std::uint64_t lastGpuSampleFrame = 0u;
    double smoothedFrameSeconds = 0.0;

    struct CachedHierarchyTree {
        std::uint64_t sceneGeneration = 0u;
        std::uint64_t revision = 0u;
        std::size_t nodeCount = 0u;
        std::vector<std::size_t> roots;
        std::vector<std::vector<std::size_t>> childrenByNodeIndex;
        std::vector<std::string> labels;
        std::uint64_t buildCount = 0u;
    } cachedTree{};
    struct HierarchyStackFrame {
        std::size_t nodeIndex = 0u;
        bool popTree = false;
    };
    std::vector<HierarchyStackFrame> hierarchyStackScratch;

    void ensureHierarchyTree(const runtime::SceneOutline& outline) {
        if (cachedTree.sceneGeneration == outline.sceneGeneration &&
            cachedTree.revision == outline.revision &&
            cachedTree.nodeCount == outline.nodes.size() && cachedTree.buildCount > 0u) {
            return;
        }
        cachedTree.sceneGeneration = outline.sceneGeneration;
        cachedTree.revision = outline.revision;
        cachedTree.nodeCount = outline.nodes.size();
        cachedTree.roots.clear();
        cachedTree.childrenByNodeIndex.assign(outline.nodes.size(), {});
        cachedTree.labels.clear();
        cachedTree.labels.reserve(outline.nodes.size());

        std::unordered_map<std::uint64_t, std::size_t> indexById;
        indexById.reserve(outline.nodes.size());
        for (std::size_t i = 0u; i < outline.nodes.size(); ++i) {
            indexById.emplace(outline.nodes[i].id, i);
        }
        for (std::size_t i = 0u; i < outline.nodes.size(); ++i) {
            const auto& node = outline.nodes[i];
            if (node.parentId == 0u) {
                cachedTree.roots.push_back(i);
            } else if (const auto parentIt = indexById.find(node.parentId);
                       parentIt != indexById.end()) {
                cachedTree.childrenByNodeIndex[parentIt->second].push_back(i);
            } else {
                cachedTree.roots.push_back(i);
            }
            std::string safeName;
            if (!node.name.empty()) {
                safeName = sanitizeDisplayUtf8(node.name, 96u);
            } else if (!node.assetName.empty()) {
                safeName = sanitizeDisplayUtf8(node.assetName, 80u) + " (#" +
                           std::to_string(node.id) + ")";
            } else {
                safeName = "Node " + std::to_string(node.id);
            }
            const char* kindBadge =
                node.hasMesh ? (node.visible ? "[Mesh]" : "[Hidden]") : "[Group]";
            char labelBuf[256];
            std::snprintf(
                labelBuf,
                sizeof(labelBuf),
                "%s  %s###node_%llu",
                safeName.c_str(),
                kindBadge,
                static_cast<unsigned long long>(node.id));
            cachedTree.labels.emplace_back(labelBuf);
        }
        ++cachedTree.buildCount;
    }

    explicit Impl(EditorShellConfig cfg)
        : config(std::move(cfg)), router(config.initialPureViewport) {
        if (!config.storageDirectory.empty()) {
            prefsPath = config.storageDirectory / "editor_prefs.json";
            layoutPath = config.storageDirectory / "editor_layout.ini";
            const auto loadedPrefs = loadEditorPreferences(prefsPath);
            prefs = loadedPrefs.preferences;
            if (!loadedPrefs.warning.empty()) {
                statusOk = false;
                statusMessage = loadedPrefs.warning;
            }
            const bool layoutSchemaOutdated =
                loadedPrefs.loadedFromFile && prefs.layoutVersion < kCurrentEditorLayoutVersion;
            if (layoutSchemaOutdated) {
                prefs.layoutVersion = kCurrentEditorLayoutVersion;
            } else {
                const auto loadedLayout = loadLayoutIni(layoutPath);
                if (loadedLayout.iniText) {
                    savedWorkbenchIni = *loadedLayout.iniText;
                    loadedIniFromDisk = true;
                } else if (!loadedLayout.warning.empty() && statusMessage.empty()) {
                    statusOk = false;
                    statusMessage = loadedLayout.warning;
                }
            }
        }
        prefs.pureViewport = config.initialPureViewport;
        std::snprintf(
            presetFilenameBuf.data(), presetFilenameBuf.size(), "%s", prefs.presetFilename.c_str());

        IMGUI_CHECKVERSION();
        context = ImGui::CreateContext();
        ImGui::SetCurrentContext(context);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        // Single-window Docking only; multi-viewport OS windows are intentionally out of scope.
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        applyEditorDarkTheme();

        if (loadedIniFromDisk && !savedWorkbenchIni.empty()) {
            ImGui::LoadIniSettingsFromMemory(savedWorkbenchIni.data(), savedWorkbenchIni.size());
        }
    }

    ~Impl() {
        if (context != nullptr) {
            ImGui::SetCurrentContext(context);
            ImGui::DestroyContext(context);
            context = nullptr;
        }
    }

    void captureWorkbenchLayout() {
        if (context == nullptr) {
            return;
        }
        ImGui::SetCurrentContext(context);
        std::size_t iniSize = 0u;
        const char* iniData = ImGui::SaveIniSettingsToMemory(&iniSize);
        if (iniData != nullptr && iniSize > 0u) {
            savedWorkbenchIni.assign(iniData, iniSize);
        }
    }

    void persistLayoutIfConfigured() {
        if (layoutPath.empty() || savedWorkbenchIni.empty()) {
            return;
        }
        if (auto saved = saveLayoutIni(layoutPath, savedWorkbenchIni); !saved) {
            if (!saveErrorReported) {
                statusOk = false;
                statusMessage = saved.error();
                saveErrorReported = true;
            }
        }
    }

    void persistPreferencesIfConfigured() {
        if (prefsPath.empty()) {
            return;
        }
        prefs.pureViewport = router.pureViewportMode();
        prefs.presetFilename = sanitizeDisplayUtf8(presetFilenameBuf.data(), 120u);
        if (auto saved = saveEditorPreferences(prefsPath, prefs); !saved) {
            if (!saveErrorReported) {
                statusOk = false;
                statusMessage = saved.error();
                saveErrorReported = true;
            }
        }
    }

    void buildDefaultDockLayout(ImGuiID dockspaceId, ImVec2 size) {
        ImGui::DockBuilderRemoveNode(dockspaceId);
        ImGui::DockBuilderAddNode(dockspaceId, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(dockspaceId, size);

        // Flower-style large-viewport default (§7):
        // Left ~74% width for Scene View (+ collapsible Console below), right ~26% for tools.
        ImGuiID dockMain = dockspaceId;
        ImGuiID dockRight =
            ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Right, 0.26F, nullptr, &dockMain);
        ImGuiID dockBottom =
            ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Down, 0.20F, nullptr, &dockMain);

        if (size.x >= 1800.F) {
            // Wide screen: inner column Hierarchy (top) + Inspector (bottom), outer column Render
            // Settings (with Renderer Info tabbed on demand); bottom split Content Browser |
            // Console.
            ImGuiID dockRightOuter =
                ImGui::DockBuilderSplitNode(dockRight, ImGuiDir_Right, 0.45F, nullptr, &dockRight);
            ImGuiID dockRightBottom =
                ImGui::DockBuilderSplitNode(dockRight, ImGuiDir_Down, 0.62F, nullptr, &dockRight);
            ImGuiID dockBottomRight = ImGui::DockBuilderSplitNode(
                dockBottom, ImGuiDir_Right, 0.45F, nullptr, &dockBottom);
            ImGui::DockBuilderDockWindow("Hierarchy", dockRight);
            ImGui::DockBuilderDockWindow("Inspector", dockRightBottom);
            ImGui::DockBuilderDockWindow("Render Settings", dockRightOuter);
            ImGui::DockBuilderDockWindow("Renderer Info", dockRightOuter);
            ImGui::DockBuilderDockWindow("Content Browser", dockBottom);
            ImGui::DockBuilderDockWindow("Console", dockBottomRight);
        } else {
            // Compact / laptop screen: single right column (Hierarchy top, Inspector / Render
            // Settings / Renderer Info tabbed below) so 1280x720 retains >= 880 px viewport width.
            ImGuiID dockRightBottom =
                ImGui::DockBuilderSplitNode(dockRight, ImGuiDir_Down, 0.64F, nullptr, &dockRight);
            ImGui::DockBuilderDockWindow("Hierarchy", dockRight);
            ImGui::DockBuilderDockWindow("Inspector", dockRightBottom);
            ImGui::DockBuilderDockWindow("Render Settings", dockRightBottom);
            ImGui::DockBuilderDockWindow("Renderer Info", dockRightBottom);
            ImGui::DockBuilderDockWindow("Content Browser", dockBottom);
            ImGui::DockBuilderDockWindow("Console", dockBottom);
            if (!loadedIniFromDisk && size.x < 1400.F) {
                prefs.panels.console = false;
                prefs.panels.contentBrowser = false;
            }
        }

        ImGui::DockBuilderDockWindow("Scene View", dockMain);
        ImGui::DockBuilderFinish(dockspaceId);
    }

    void drawHierarchyPanel(const runtime::SceneOutline* outline, EditorFrameActions& actions) {
        if (!prefs.panels.hierarchy) {
            return;
        }
        if (ImGui::Begin("Hierarchy", &prefs.panels.hierarchy)) {
            if (outline == nullptr || outline->nodes.empty()) {
                ImGui::TextDisabled("No active scene nodes");
            } else {
                ImGui::TextDisabled(
                    "Gen %llu | Rev %llu | %zu nodes",
                    static_cast<unsigned long long>(outline->sceneGeneration),
                    static_cast<unsigned long long>(outline->revision),
                    outline->nodes.size());
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* payload =
                            ImGui::AcceptDragDropPayload("AR_HIERARCHY_NODE")) {
                        if (payload->DataSize == sizeof(std::uint64_t)) {
                            const auto draggedId =
                                *static_cast<const std::uint64_t*>(payload->Data);
                            actions.requestedNodeReparent =
                                EditorNodeReparentRequest{draggedId, scene::kNoParent};
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
                ImGui::Separator();

                ensureHierarchyTree(*outline);

                // Iterative traversal reuses cached adjacency and scratch stack with zero per-frame
                // hash-map allocations even on 1024-deep hierarchies.
                hierarchyStackScratch.clear();
                for (auto it = cachedTree.roots.rbegin(); it != cachedTree.roots.rend(); ++it) {
                    hierarchyStackScratch.push_back(HierarchyStackFrame{*it, false});
                }
                while (!hierarchyStackScratch.empty()) {
                    const HierarchyStackFrame current = hierarchyStackScratch.back();
                    hierarchyStackScratch.pop_back();
                    if (current.popTree) {
                        ImGui::TreePop();
                        continue;
                    }
                    const auto& node = outline->nodes[current.nodeIndex];
                    const auto& kids = cachedTree.childrenByNodeIndex[current.nodeIndex];
                    const bool hasChildren = !kids.empty();
                    const bool selected = selection.valid() &&
                                          selection.sceneGeneration == outline->sceneGeneration &&
                                          selection.objectId == node.id;

                    ImGuiTreeNodeFlags flags =
                        ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick |
                        ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen;
                    if (!hasChildren) {
                        flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
                    }
                    if (selected) {
                        flags |= ImGuiTreeNodeFlags_Selected;
                    }

                    const bool opened =
                        ImGui::TreeNodeEx(cachedTree.labels[current.nodeIndex].c_str(), flags);
                    if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) {
                        selection = EditorSelection{outline->sceneGeneration, node.id};
                    }
                    if (ImGui::BeginDragDropSource()) {
                        const std::uint64_t payloadId = node.id;
                        ImGui::SetDragDropPayload(
                            "AR_HIERARCHY_NODE", &payloadId, sizeof(payloadId));
                        ImGui::Text("Reparent #%llu", static_cast<unsigned long long>(node.id));
                        ImGui::EndDragDropSource();
                    }
                    if (ImGui::BeginDragDropTarget()) {
                        if (const ImGuiPayload* payload =
                                ImGui::AcceptDragDropPayload("AR_HIERARCHY_NODE")) {
                            if (payload->DataSize == sizeof(std::uint64_t)) {
                                const auto draggedId =
                                    *static_cast<const std::uint64_t*>(payload->Data);
                                if (draggedId != node.id) {
                                    actions.requestedNodeReparent =
                                        EditorNodeReparentRequest{draggedId, node.id};
                                }
                            }
                        }
                        ImGui::EndDragDropTarget();
                    }
                    if (ImGui::BeginPopupContextItem()) {
                        selection = EditorSelection{outline->sceneGeneration, node.id};
                        if (ImGui::MenuItem("Focus", "F")) {
                            actions.requestedFocusNode = node.id;
                        }
                        if (ImGui::MenuItem("Duplicate", "Ctrl+D")) {
                            actions.requestedDuplicateNode = node.id;
                        }
                        if (ImGui::MenuItem(
                                "Move to Root",
                                nullptr,
                                false,
                                node.parentId != scene::kNoParent)) {
                            actions.requestedNodeReparent =
                                EditorNodeReparentRequest{node.id, scene::kNoParent};
                        }
                        ImGui::Separator();
                        if (ImGui::MenuItem("Delete", "Del")) {
                            actions.requestedDeleteNode = node.id;
                        }
                        ImGui::EndPopup();
                    }
                    if (hasChildren && opened) {
                        hierarchyStackScratch.push_back(
                            HierarchyStackFrame{current.nodeIndex, true});
                        for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
                            hierarchyStackScratch.push_back(HierarchyStackFrame{*it, false});
                        }
                    }
                }

                // Bottom drop zone for unparenting nodes to scene root.
                const float remH = std::max(24.F, ImGui::GetContentRegionAvail().y);
                ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, remH));
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* payload =
                            ImGui::AcceptDragDropPayload("AR_HIERARCHY_NODE")) {
                        if (payload->DataSize == sizeof(std::uint64_t)) {
                            const auto draggedId =
                                *static_cast<const std::uint64_t*>(payload->Data);
                            actions.requestedNodeReparent =
                                EditorNodeReparentRequest{draggedId, scene::kNoParent};
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
            }
        }
        ImGui::End();
    }

    void drawInspectorPanel(const EditorFrameInput& input, EditorFrameActions& actions) {
        if (!prefs.panels.inspector) {
            return;
        }
        if (ImGui::Begin("Inspector", &prefs.panels.inspector)) {
            ImGui::SeparatorText("Selected Node");
            if (input.selectedNodeDetails) {
                const auto& node = *input.selectedNodeDetails;
                const std::string safeName = sanitizeDisplayUtf8(node.name, 120u);
                if (nodeRenameTargetId != node.id || nodeRenameLastSynced != safeName) {
                    nodeRenameTargetId = node.id;
                    nodeRenameLastSynced = safeName;
                    std::snprintf(
                        nodeRenameBuf.data(), nodeRenameBuf.size(), "%s", safeName.c_str());
                }
                ImGui::Text(
                    "ID: %llu  |  Parent: %llu",
                    static_cast<unsigned long long>(node.id),
                    static_cast<unsigned long long>(node.parentId));
                ImGui::SetNextItemWidth(-1.F);
                const bool renameSubmitted = ImGui::InputTextWithHint(
                    "##node_name",
                    "(unnamed)",
                    nodeRenameBuf.data(),
                    nodeRenameBuf.size(),
                    ImGuiInputTextFlags_EnterReturnsTrue);
                if (renameSubmitted || ImGui::IsItemDeactivatedAfterEdit()) {
                    const std::string nextName = sanitizeDisplayUtf8(nodeRenameBuf.data(), 120u);
                    if (nextName != safeName) {
                        actions.requestedNodeRename = EditorNodeRenameRequest{node.id, nextName};
                        nodeRenameLastSynced = nextName;
                    }
                }
                if (ImGui::SmallButton("Focus")) {
                    actions.requestedFocusNode = node.id;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Duplicate")) {
                    actions.requestedDuplicateNode = node.id;
                }
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.58F, 0.22F, 0.22F, 0.90F));
                if (ImGui::SmallButton("Delete")) {
                    actions.requestedDeleteNode = node.id;
                }
                ImGui::PopStyleColor();
                if (node.parentId != scene::kNoParent) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Unparent")) {
                        actions.requestedNodeReparent =
                            EditorNodeReparentRequest{node.id, scene::kNoParent};
                    }
                }

                scene::Transform editTransform{node.position, node.rotation, node.scale};
                std::array<float, 3> eulerDeg = quaternionToEulerDegrees(editTransform.rotation);
                bool transformChanged = false;
                bool transformDeactivated = false;
                if (ImGui::DragFloat3("Position", editTransform.position.data(), 0.05F)) {
                    transformChanged = true;
                }
                transformDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
                if (ImGui::DragFloat3("Rotation (deg)", eulerDeg.data(), 0.5F)) {
                    editTransform.rotation = eulerDegreesToQuaternion(eulerDeg);
                    transformChanged = true;
                }
                transformDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
                if (ImGui::DragFloat3("Scale", editTransform.scale.data(), 0.02F, 0.01F, 1000.F)) {
                    transformChanged = true;
                }
                transformDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
                if (transformChanged && !actions.requestedTransformEdit) {
                    if (auto dispatch = history.updateTransformPreview(node, editTransform)) {
                        actions.requestedTransformEdit = std::move(dispatch->request);
                        actions.transformEditFromHistory = true;
                    }
                }
                if (transformDeactivated) {
                    static_cast<void>(history.commitTransformPreview());
                }
                if (node.hasMesh) {
                    const std::string safeAsset = sanitizeDisplayUtf8(node.meshAsset, 160u);
                    ImGui::Text("Mesh: %s", safeAsset.c_str());
                    bool visible = node.visible;
                    bool castShadows = node.castShadows;
                    bool visChanged = false;
                    visChanged |= ImGui::Checkbox("Visible", &visible);
                    ImGui::SameLine();
                    visChanged |= ImGui::Checkbox("Cast Shadows", &castShadows);
                    if (visChanged) {
                        if (auto dispatch =
                                history.commitVisibilitySingleStep(node, visible, castShadows)) {
                            actions.requestedNodeVisibility = EditorNodeVisibilityRequest{
                                dispatch->objectId, dispatch->visible, dispatch->castShadows};
                            actions.visibilityEditFromHistory = true;
                        }
                    }
                } else {
                    ImGui::TextDisabled("Component: Group / Transform Only");
                }
            } else {
                ImGui::TextDisabled("No node selected (click an item in Hierarchy)");
            }

            if (input.selectedMaterial) {
                const auto& mat = *input.selectedMaterial;
                ImGui::SeparatorText("Material Inspector");
                ImGui::Text(
                    "Material #%u | %s (%u inst)",
                    mat.materialId,
                    mat.isInstanceOverride ? "Instance Override" : "Shared Material",
                    mat.affectedInstanceCount);
                ImGui::TextDisabled(
                    "Maps: Normal=%s | Emissive=%s | AO=%s",
                    mat.hasNormalTexture ? "Yes" : "No",
                    mat.hasEmissiveTexture ? "Yes" : "No",
                    mat.hasOcclusionTexture ? "Yes" : "No");
                int scopeIdx =
                    materialEditScope == runtime::MaterialEditScope::InstanceOverride ? 1 : 0;
                if (ImGui::RadioButton("Edit Shared", &scopeIdx, 0)) {
                    materialEditScope = runtime::MaterialEditScope::SharedMaterial;
                }
                ImGui::SameLine();
                if (ImGui::RadioButton("Override Instance", &scopeIdx, 1)) {
                    materialEditScope = runtime::MaterialEditScope::InstanceOverride;
                }
                const runtime::MaterialParameters& params = mat.parameters;
                for (const auto& prop : kMaterialProperties) {
                    MaterialFieldValue value = readMaterialField(params, prop.field);
                    bool propChanged = false;
                    bool singleStep = false;
                    switch (prop.widget) {
                    case PropertyWidgetKind::ColorRgba: {
                        auto color = std::get<std::array<float, 4>>(value);
                        if (ImGui::ColorEdit4(prop.label.data(), color.data())) {
                            value = color;
                            propChanged = true;
                        }
                        break;
                    }
                    case PropertyWidgetKind::ColorRgbHdr: {
                        auto color = std::get<std::array<float, 3>>(value);
                        if (ImGui::ColorEdit3(
                                prop.label.data(),
                                color.data(),
                                ImGuiColorEditFlags_HDR | ImGuiColorEditFlags_Float)) {
                            value = color;
                            propChanged = true;
                        }
                        break;
                    }
                    case PropertyWidgetKind::FloatSlider: {
                        float scalar = std::get<float>(value);
                        if (ImGui::SliderFloat(
                                prop.label.data(), &scalar, prop.minValue, prop.maxValue)) {
                            value = scalar;
                            propChanged = true;
                        }
                        break;
                    }
                    case PropertyWidgetKind::BoolCheckbox: {
                        bool flag = std::get<bool>(value);
                        if (ImGui::Checkbox(prop.label.data(), &flag)) {
                            value = flag;
                            propChanged = true;
                            singleStep = true;
                        }
                        break;
                    }
                    case PropertyWidgetKind::Vec2Drag: {
                        auto v2 = std::get<std::array<float, 2>>(value);
                        if (ImGui::DragFloat2(
                                prop.label.data(),
                                v2.data(),
                                prop.step,
                                prop.minValue,
                                prop.maxValue,
                                "%.2f")) {
                            value = v2;
                            propChanged = true;
                        }
                        break;
                    }
                    }
                    if (propChanged && !actions.requestedMaterialEdit) {
                        auto dispatch =
                            singleStep
                                ? history.commitSingleStep(
                                      mat, prop.field, materialEditScope, value)
                                : history.updatePreview(mat, prop.field, materialEditScope, value);
                        if (dispatch) {
                            actions.requestedMaterialEdit = std::move(dispatch->request);
                            actions.materialEditFromHistory = true;
                        }
                    }
                    if (!singleStep && ImGui::IsItemDeactivatedAfterEdit()) {
                        static_cast<void>(history.commitPreview());
                    }
                }
            }
        }
        ImGui::End();
    }

    void drawRenderSettingsPanel(const EditorFrameInput& input, EditorFrameActions& actions) {
        if (!prefs.panels.renderSettings) {
            return;
        }
        if (ImGui::Begin("Render Settings", &prefs.panels.renderSettings)) {
            ImGui::SeparatorText("Sky & Environment");
            {
                if (!hdrPathInitialized && !input.defaultHdrPath.empty()) {
                    const std::string defUtf8 = pathToUtf8(input.defaultHdrPath);
                    std::snprintf(hdrPathBuf.data(), hdrPathBuf.size(), "%s", defUtf8.c_str());
                    hdrPathInitialized = true;
                }
                const auto& env = input.environmentStatus;
                const char* stateLabel = "Idle";
                switch (env.state) {
                case runtime::EnvironmentLoadState::Idle:
                    stateLabel = "Idle";
                    break;
                case runtime::EnvironmentLoadState::Loading:
                    stateLabel = "Loading...";
                    break;
                case runtime::EnvironmentLoadState::Applied:
                    stateLabel = "Applied";
                    break;
                case runtime::EnvironmentLoadState::Cancelled:
                    stateLabel = "Cancelled";
                    break;
                case runtime::EnvironmentLoadState::Failed:
                    stateLabel = "Failed";
                    break;
                }
                ImGui::Text(
                    "Env: %s (%s)",
                    stateLabel,
                    env.sourceLabel.empty() ? "default" : env.sourceLabel.c_str());
                if (env.sourceWidth > 0u && env.sourceHeight > 0u) {
                    ImGui::TextDisabled(
                        "HDR %ux%u%s | D:%.1fms B:%.1fms P:%.1fms",
                        env.sourceWidth,
                        env.sourceHeight,
                        env.downscaled ? " [Downscaled]" : "",
                        env.lastDecodeMs,
                        env.lastBakeMs,
                        env.lastPublishMs);
                } else if (env.lastBakeMs > 0.0 || env.lastPublishMs > 0.0) {
                    ImGui::TextDisabled(
                        "Bake:%.1fms Publish:%.1fms", env.lastBakeMs, env.lastPublishMs);
                }
                if (env.state == runtime::EnvironmentLoadState::Failed &&
                    !env.errorMessage.empty()) {
                    const std::string safeErr = sanitizeDisplayUtf8(env.errorMessage, 160u);
                    ImGui::TextColored(
                        ImVec4(0.96F, 0.42F, 0.42F, 1.F),
                        "Env Error [%s]: %s",
                        env.errorStage.c_str(),
                        safeErr.c_str());
                }

                rhi::SkySettings sky = input.activeSkySettings;
                bool skyChanged = false;
                skyChanged |= ImGui::Checkbox("Render Skybox", &sky.renderSkybox);
                skyChanged |= ImGui::SliderFloat("Sky Intensity", &sky.intensity, 0.F, 8.F, "%.2f");
                float skyDeg = sky.rotationRadians * (180.F / 3.14159265F);
                if (ImGui::SliderFloat("Sky Rotation", &skyDeg, -180.F, 180.F, "%.1f deg")) {
                    sky.rotationRadians = skyDeg * (3.14159265F / 180.F);
                    skyChanged = true;
                }
                if (skyChanged) {
                    actions.requestedSkySettings = sky;
                }

                ImGui::InputText("HDR Path", hdrPathBuf.data(), hdrPathBuf.size());
                if (ImGui::Button("Load HDR")) {
                    runtime::EnvironmentRequest req{};
                    req.kind = runtime::EnvironmentSourceKind::HdrFile;
                    req.hdrPath = std::filesystem::path(hdrPathBuf.data());
                    rhi::SkySettings nextSky = sky;
                    nextSky.renderSkybox = true;
                    req.applySkySettings = nextSky;
                    actions.requestedEnvironment = std::move(req);
                }
                ImGui::SameLine();
                if (ImGui::Button("Preset: Dir")) {
                    runtime::EnvironmentRequest req{};
                    req.kind = runtime::EnvironmentSourceKind::Preset;
                    req.preset = render::EnvironmentPreset::Directional;
                    rhi::SkySettings nextSky = sky;
                    nextSky.renderSkybox = true;
                    req.applySkySettings = nextSky;
                    actions.requestedEnvironment = std::move(req);
                }
                ImGui::SameLine();
                if (ImGui::Button("Preset: Const")) {
                    runtime::EnvironmentRequest req{};
                    req.kind = runtime::EnvironmentSourceKind::Preset;
                    req.preset = render::EnvironmentPreset::Constant;
                    rhi::SkySettings nextSky = sky;
                    nextSky.renderSkybox = true;
                    req.applySkySettings = nextSky;
                    actions.requestedEnvironment = std::move(req);
                }
            }

            if (ImGui::CollapsingHeader("Post-Processing", ImGuiTreeNodeFlags_DefaultOpen)) {
                render::PostProcessSettings pp = input.activePostProcess;
                bool ppChanged = false;
                constexpr std::array<const char*, render::kToneMapModeCount> kToneMapLabels{
                    "ACES Filmic", "AgX", "Reinhard", "Khronos PBR Neutral"};
                int tmIdx = static_cast<int>(pp.toneMapMode);
                if (ImGui::Combo(
                        "Tone Mapping",
                        &tmIdx,
                        kToneMapLabels.data(),
                        static_cast<int>(kToneMapLabels.size()))) {
                    pp.toneMapMode = static_cast<render::ToneMapMode>(tmIdx);
                    ppChanged = true;
                }
                ppChanged |= ImGui::Checkbox("Bloom (HDR Multi-Mip)", &pp.bloomEnabled);
                if (pp.bloomEnabled) {
                    ppChanged |= ImGui::SliderFloat(
                        "Bloom Threshold", &pp.bloomThreshold, 0.0F, 5.0F, "%.2f");
                    ppChanged |= ImGui::SliderFloat(
                        "Bloom Intensity", &pp.bloomIntensity, 0.0F, 2.0F, "%.2f");
                    ppChanged |=
                        ImGui::SliderFloat("Bloom Knee", &pp.bloomKnee, 0.0F, 1.0F, "%.2f");
                    int mips = static_cast<int>(pp.bloomMipCount);
                    if (ImGui::SliderInt("Bloom Mips", &mips, 1, 7)) {
                        pp.bloomMipCount = static_cast<std::uint32_t>(mips);
                        ppChanged = true;
                    }
                }
                ppChanged |= ImGui::Checkbox("FXAA (Edge Antialiasing)", &pp.fxaaEnabled);
                if (ppChanged) {
                    actions.requestedPostProcess = pp;
                }
            }

            ImGui::SeparatorText("Debug View (8 Channels)");
            constexpr std::array<const char*, rhi::kDebugViewModeCount> kViewLabels{
                "Final (ACES HDR)",
                "BaseColor (Albedo)",
                "View Normal",
                "Metallic / Roughness",
                "Main Depth (Reverse-Z)",
                "Shadow Depth (1:1)",
                "Emissive (ACES HDR)",
                "Ambient Occlusion",
            };
            const bool shadowViewAvailable =
                input.shadowsSupported && input.activeLight.castShadows;
            const int currentMode = static_cast<int>(input.activeViewMode);
            for (int i = 0; i < static_cast<int>(kViewLabels.size()); ++i) {
                const bool isShadowView = (i == static_cast<int>(rhi::DebugViewMode::ShadowDepth));
                const bool disabled = isShadowView && !shadowViewAvailable;
                if (disabled) {
                    ImGui::BeginDisabled();
                }
                const char* label =
                    disabled ? "Shadow Depth (Unavailable: Shadows Off)" : kViewLabels[i];
                if (ImGui::RadioButton(label, currentMode == i)) {
                    actions.requestedViewMode = static_cast<rhi::DebugViewMode>(i);
                }
                if (disabled) {
                    ImGui::EndDisabled();
                }
            }

            ImGui::SeparatorText("Exposure & Directional Light");
            float exposure = input.activeExposureEV;
            if (ImGui::SliderFloat("Exposure (EV)", &exposure, -4.0F, 4.0F, "%.2f")) {
                actions.requestedExposureEV = exposure;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("0")) {
                actions.requestedExposureEV = 0.F;
            }

            render::DirectionalLight light = input.activeLight;
            bool lightChanged = false;
            if (input.shadowsSupported) {
                if (ImGui::Checkbox("Cast Directional Shadows", &light.castShadows)) {
                    lightChanged = true;
                }
            } else {
                ImGui::TextDisabled("Directional Shadows: Disabled at startup");
            }
            if (ImGui::SliderFloat("Intensity", &light.intensity, 0.0F, 12.0F, "%.2f")) {
                lightChanged = true;
            }
            float azimuth = 0.F;
            float elevation = 0.F;
            directionToAngles(light.direction, azimuth, elevation);
            bool anglesChanged = false;
            anglesChanged |=
                ImGui::SliderFloat("Light Azimuth", &azimuth, -180.F, 180.F, "%.1f deg");
            anglesChanged |=
                ImGui::SliderFloat("Light Elevation", &elevation, 8.F, 88.F, "%.1f deg");
            if (anglesChanged) {
                light.direction = anglesToDirection(azimuth, elevation);
                lightChanged = true;
            }
            if (ImGui::ColorEdit3("Light Color", light.color.data())) {
                lightChanged = true;
            }
            if (lightChanged) {
                actions.requestedLight = light;
            }

            ImGui::SeparatorText("Camera & Preset");
            ImGui::Text(
                "Camera: (%.2f, %.2f, %.2f)",
                input.activeCamera.position[0],
                input.activeCamera.position[1],
                input.activeCamera.position[2]);
            if (ImGui::Button("Reset Camera")) {
                actions.requestResetCamera = true;
            }
            ImGui::TextDisabled("RMB in Scene View: Roam | WASD/QE | F11: Pure Viewport");

            ImGui::InputText("Preset File", presetFilenameBuf.data(), presetFilenameBuf.size());
            const std::filesystem::path presetPath =
                input.presetDirectory / std::filesystem::path(presetFilenameBuf.data());
            if (ImGui::Button("Save Preset")) {
                actions.requestSavePreset = presetPath;
            }
            ImGui::SameLine();
            if (ImGui::Button("Load Preset")) {
                actions.requestLoadPreset = presetPath;
            }
            if (!statusMessage.empty()) {
                const ImVec4 color =
                    statusOk ? ImVec4(0.45F, 0.92F, 0.55F, 1.F) : ImVec4(0.96F, 0.42F, 0.42F, 1.F);
                ImGui::TextColored(color, "%s", statusMessage.c_str());
            }
        }
        ImGui::End();
    }

    void drawRendererInfoPanel(const EditorFrameInput& input) {
        if (!prefs.panels.rendererInfo) {
            return;
        }
        if (ImGui::Begin("Renderer Info", &prefs.panels.rendererInfo)) {
            const std::string safeDevice = sanitizeDisplayUtf8(input.deviceName, 128u);
            const std::string safeScene = sanitizeDisplayUtf8(input.sceneRef, 128u);
            ImGui::Text("Device: %s", safeDevice.c_str());
            ImGui::Text("Binding: %s", input.bindingPath.c_str());
            ImGui::Text("Scene: %s (%u instances)", safeScene.c_str(), input.instanceCount);
            ImGui::Text(
                "Swapchain: %d x %d",
                input.windowInput.framebufferSize.width,
                input.windowInput.framebufferSize.height);
            if (input.viewport.available) {
                ImGui::Text(
                    "Viewport:  %u x %u (gen %llu)",
                    input.viewport.width,
                    input.viewport.height,
                    static_cast<unsigned long long>(input.viewport.generation));
            } else {
                ImGui::TextDisabled("Viewport:  inactive / collapsed");
            }

            ImGui::SeparatorText("CPU / GPU Timings");
            ImGui::Text(
                "App Frame: %.2f ms (RHI %.2f | Submit %.2f)",
                input.appFrameMs,
                input.cpuTimings.totalCpuMs,
                input.cpuTimings.recordSubmitMs);
            if (input.cpuTimings.cullMs) {
                ImGui::Text("  CPU Cull: %.3f ms", *input.cpuTimings.cullMs);
            }
            if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
                ImGui::Text(
                    "GPU Total (#%llu): %.3f ms",
                    static_cast<unsigned long long>(input.gpuTimings.frameNumber),
                    *input.gpuTimings.totalGpuMs);
                if (input.gpuTimings.shadowMs) {
                    ImGui::Text("  Shadow:   %.3f ms", *input.gpuTimings.shadowMs);
                }
                if (input.gpuTimings.cullMs) {
                    ImGui::Text("  Cull:     %.3f ms", *input.gpuTimings.cullMs);
                }
                if (input.gpuTimings.geometryMs) {
                    ImGui::Text("  Geometry: %.3f ms", *input.gpuTimings.geometryMs);
                }
                if (input.gpuTimings.lightingMs) {
                    ImGui::Text("  Lighting: %.3f ms", *input.gpuTimings.lightingMs);
                }
                if (input.gpuTimings.skyboxMs) {
                    ImGui::Text("  Skybox:   %.3f ms", *input.gpuTimings.skyboxMs);
                }
                if (input.gpuTimings.displayMs) {
                    ImGui::Text("  Display:  %.3f ms", *input.gpuTimings.displayMs);
                }
                if (input.gpuTimings.overlayMs) {
                    ImGui::Text("  Overlay:  %.3f ms", *input.gpuTimings.overlayMs);
                }
            } else {
                ImGui::TextDisabled(
                    "GPU: unavailable (%s)",
                    input.gpuTimings.unavailableReason.empty()
                        ? "pending"
                        : input.gpuTimings.unavailableReason.c_str());
            }

            ImGui::PlotLines(
                "CPU ms",
                cpuHistory.data(),
                static_cast<int>(cpuHistory.size()),
                static_cast<int>(cpuHistoryOffset),
                nullptr,
                0.F,
                33.3F,
                ImVec2(0.F, 42.F));
            ImGui::PlotLines(
                "GPU ms",
                gpuHistory.data(),
                static_cast<int>(gpuHistory.size()),
                static_cast<int>(gpuHistoryOffset),
                nullptr,
                0.F,
                16.7F,
                ImVec2(0.F, 42.F));
        }
        ImGui::End();
    }

    static std::array<float, 3> computeDefaultSpawnPosition(const render::StaticCamera& cam) {
        const auto ray = buildCameraRay(cam, 1280.F, 720.F, 0.5F, 0.5F);
        if (ray) {
            return {
                ray->origin[0] + ray->direction[0] * 3.0F,
                std::max(0.34F, ray->origin[1] + ray->direction[1] * 3.0F),
                ray->origin[2] + ray->direction[2] * 3.0F};
        }
        return {0.F, 0.5F, 0.F};
    }

    void drawContentBrowserPanel(const EditorFrameInput& input, EditorFrameActions& actions) {
        lastAssetRoot = input.assetRoot;
        ContentBrowserActions cbActions{};
        contentBrowser.draw(
            &prefs.panels.contentBrowser,
            input.assetRoot,
            input.activeCamera,
            input.activeSkySettings,
            thumbnails,
            cbActions);
        if (cbActions.refreshThumbnails) {
            pendingThumbnailInvalidate = true;
        }
        if (cbActions.requestImportAssets) {
            actions.requestImportAssetsDir = cbActions.importTargetRelativeDir;
        }
        if (cbActions.statusMessage) {
            statusOk = cbActions.statusOk;
            statusMessage = *cbActions.statusMessage;
        }
        if (cbActions.spawnMesh) {
            EditorSpawnMeshRequest req{};
            req.assetRef = std::move(cbActions.spawnMesh->assetRef);
            req.name = std::move(cbActions.spawnMesh->name);
            req.localTransform = cbActions.spawnMesh->localTransform;
            actions.requestedSpawnMesh = std::move(req);
        }
        if (cbActions.loadEnvironment) {
            actions.requestedEnvironment = std::move(cbActions.loadEnvironment);
        }
    }

    void drawConsolePanel() {
        if (!prefs.panels.console) {
            return;
        }
        if (ImGui::Begin("Console", &prefs.panels.console)) {
            ImGui::Checkbox("Debug", &consoleFilter.showDebug);
            ImGui::SameLine();
            ImGui::Checkbox("Info", &consoleFilter.showInfo);
            ImGui::SameLine();
            ImGui::Checkbox("Warn", &consoleFilter.showWarning);
            ImGui::SameLine();
            ImGui::Checkbox("Error", &consoleFilter.showError);
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear")) {
                console.clearView();
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(180.F);
            if (ImGui::InputTextWithHint(
                    "##console_filter",
                    "Filter...",
                    consoleSearchBuf.data(),
                    consoleSearchBuf.size())) {
                consoleFilter.searchText = consoleSearchBuf.data();
            }
            ImGui::SameLine();
            ImGui::TextDisabled(
                "Total: %llu | Dropped: %llu",
                static_cast<unsigned long long>(console.totalRecorded()),
                static_cast<unsigned long long>(console.droppedCount()));

            ImGui::Separator();
            const auto visible = console.filtered(consoleFilter);
            if (ImGui::BeginChild(
                    "ConsoleScroll",
                    ImVec2(0.F, 0.F),
                    ImGuiChildFlags_None,
                    ImGuiWindowFlags_HorizontalScrollbar)) {
                ImGuiListClipper clipper;
                clipper.Begin(static_cast<int>(visible.size()));
                while (clipper.Step()) {
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                        const auto& entry = *visible[static_cast<std::size_t>(row)];
                        const std::string safeMod = sanitizeDisplayUtf8(entry.module, 48u);
                        const std::string safeEvent = sanitizeDisplayUtf8(entry.eventId, 64u);
                        const std::string safeMsg = sanitizeDisplayUtf8(entry.message, 256u);
                        ImGui::TextColored(
                            colorForLogLevel(entry.level),
                            "#%llu [%s] [%s:%s] %s",
                            static_cast<unsigned long long>(entry.sequence),
                            core::toString(entry.level),
                            safeMod.c_str(),
                            safeEvent.c_str(),
                            safeMsg.c_str());
                    }
                }
            }
            ImGui::EndChild();
        }
        ImGui::End();
    }
};

EditorShell::EditorShell(EditorShellConfig config)
    : m_impl(std::make_unique<Impl>(std::move(config))) {}

EditorShell::~EditorShell() = default;

EditorFontBuildResult EditorShell::buildFontAtlas() {
    ImGui::SetCurrentContext(m_impl->context);
    ImGuiIO& io = ImGui::GetIO();

    const std::uint32_t maxExtent = std::max<std::uint32_t>(1u, m_impl->config.maxAtlasExtent);
    const std::vector<std::filesystem::path> candidates = m_impl->config.fontCandidates.empty()
                                                              ? defaultWindowsFontCandidates()
                                                              : m_impl->config.fontCandidates;

    EditorFontBuildResult result{};
    std::string lastFailureReason = "no candidate system font found";

    for (const auto& candidate : candidates) {
        auto bytes = readFontFileBytes(candidate);
        if (!bytes) {
            continue;
        }
        io.Fonts->Clear();
        m_impl->loadedFontBytes = std::move(*bytes);
        // Honor maxExtent directly when >= 512 so valid atlases pack inside budget without
        // overshooting, while keeping >= 512 floor to avoid ImGui's Debug assert on tiny budgets.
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
            m_impl->loadedFontBytes.data(),
            static_cast<int>(m_impl->loadedFontBytes.size()),
            kDefaultFontSizePx,
            &fontCfg,
            glyphRanges);
        if (added == nullptr) {
            lastFailureReason = "failed to parse font: " + pathToUtf8(candidate);
            m_impl->loadedFontBytes.clear();
            continue;
        }
        unsigned char* pixels = nullptr;
        int width = 0;
        int height = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
        if (pixels == nullptr || width <= 0 || height <= 0) {
            lastFailureReason = "font atlas build produced empty bitmap: " + pathToUtf8(candidate);
            m_impl->loadedFontBytes.clear();
            continue;
        }
        if (static_cast<std::uint32_t>(width) > maxExtent ||
            static_cast<std::uint32_t>(height) > maxExtent) {
            lastFailureReason = "font atlas " + std::to_string(width) + "x" +
                                std::to_string(height) + " exceeded limit " +
                                std::to_string(maxExtent) + "x" + std::to_string(maxExtent);
            m_impl->loadedFontBytes.clear();
            continue;
        }

        io.Fonts->SetTexID(
            static_cast<ImTextureID>(rhi::packOverlayTextureId(rhi::kFontOverlayTextureId)));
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

    // Fallback to ImGui built-in default font so startup never fails when system fonts are absent
    // or atlas budget is tighter than a CJK atlas.
    io.Fonts->Clear();
    m_impl->loadedFontBytes.clear();
    io.Fonts->TexMaxWidth = 4096;
    io.Fonts->TexMaxHeight = 4096;
    io.Fonts->AddFontDefault();
    unsigned char* pixels = nullptr;
    int width = 0;
    int height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    io.Fonts->SetTexID(
        static_cast<ImTextureID>(rhi::packOverlayTextureId(rhi::kFontOverlayTextureId)));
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

EditorFrameActions EditorShell::tick(const EditorFrameInput& input) {
    AR_PROFILE_SCOPE_N("Editor.BuildUi");
    ImGui::SetCurrentContext(m_impl->context);
    ImGuiIO& io = ImGui::GetIO();

    if (input.outline != nullptr) {
        m_impl->history.onSceneGenerationChanged(input.outline->sceneGeneration);
        static_cast<void>(reconcileSelection(m_impl->selection, *input.outline));
    } else {
        m_impl->history.onSceneGenerationChanged(0u);
        m_impl->selection = EditorSelection{};
    }

    if (input.diagnosticsSnapshot) {
        AR_PROFILE_SCOPE_N("Console.Snapshot");
        m_impl->console.merge(*input.diagnosticsSnapshot);
    }

    if (std::isfinite(input.deltaSeconds) && input.deltaSeconds > 1e-5F &&
        input.deltaSeconds < 2.0F) {
        const double dt = static_cast<double>(input.deltaSeconds);
        m_impl->smoothedFrameSeconds = (m_impl->smoothedFrameSeconds <= 0.0)
                                           ? dt
                                           : (m_impl->smoothedFrameSeconds * 0.90 + dt * 0.10);
    }
    if (std::isfinite(input.appFrameMs) && input.appFrameMs >= 0.0) {
        m_impl->cpuHistory[m_impl->cpuHistoryOffset] = static_cast<float>(input.appFrameMs);
        m_impl->cpuHistoryOffset = (m_impl->cpuHistoryOffset + 1u) % kTimingHistoryLength;
    }
    if (input.gpuTimings.available && input.gpuTimings.totalGpuMs &&
        input.gpuTimings.frameNumber != m_impl->lastGpuSampleFrame) {
        m_impl->lastGpuSampleFrame = input.gpuTimings.frameNumber;
        m_impl->gpuHistory[m_impl->gpuHistoryOffset] =
            static_cast<float>(*input.gpuTimings.totalGpuMs);
        m_impl->gpuHistoryOffset = (m_impl->gpuHistoryOffset + 1u) % kTimingHistoryLength;
    }

    bool f11Pressed = false;
    bool escapePressed = false;
    bool undoShortcutPressed = false;
    bool redoShortcutPressed = false;
    bool saveShortcutPressed = false;
    bool duplicateShortcutPressed = false;
    bool deleteShortcutPressed = false;
    bool focusShortcutPressed = false;
    std::optional<GizmoMode> gizmoShortcutMode;
    const bool currentlyRoaming = m_impl->router.cameraRoamActive();
    for (const auto& event : input.windowInput.uiEvents) {
        switch (event.kind) {
        case platform::UiInputEvent::Kind::Key: {
            if (event.key == platform::KeyCode::F11 && event.pressed) {
                f11Pressed = true;
            }
            if (event.key == platform::KeyCode::Escape && event.pressed) {
                escapePressed = true;
            }
            if (event.key == platform::KeyCode::LeftCtrl) {
                m_impl->modCtrlLeft = event.pressed;
            } else if (event.key == platform::KeyCode::RightCtrl) {
                m_impl->modCtrlRight = event.pressed;
            } else if (event.key == platform::KeyCode::LeftShift) {
                m_impl->modShiftLeft = event.pressed;
            } else if (event.key == platform::KeyCode::RightShift) {
                m_impl->modShiftRight = event.pressed;
            } else if (event.key == platform::KeyCode::LeftAlt) {
                m_impl->modAltLeft = event.pressed;
            } else if (event.key == platform::KeyCode::RightAlt) {
                m_impl->modAltRight = event.pressed;
            }
            const bool ctrlDown = m_impl->modCtrlLeft || m_impl->modCtrlRight ||
                                  ((event.modifiers & platform::kKeyModCtrl) != 0u);
            const bool shiftDown = m_impl->modShiftLeft || m_impl->modShiftRight ||
                                   ((event.modifiers & platform::kKeyModShift) != 0u);
            const bool altDown = m_impl->modAltLeft || m_impl->modAltRight ||
                                 ((event.modifiers & platform::kKeyModAlt) != 0u);
            if (event.pressed && ctrlDown) {
                if (event.key == platform::KeyCode::Z) {
                    if (shiftDown) {
                        redoShortcutPressed = true;
                    } else {
                        undoShortcutPressed = true;
                    }
                } else if (event.key == platform::KeyCode::Y) {
                    redoShortcutPressed = true;
                } else if (event.key == platform::KeyCode::S && !event.repeat) {
                    saveShortcutPressed = true;
                } else if (event.key == platform::KeyCode::D && !event.repeat) {
                    duplicateShortcutPressed = true;
                }
            } else if (
                event.pressed && !event.repeat && !ctrlDown && !altDown && !currentlyRoaming) {
                if (event.key == platform::KeyCode::W) {
                    gizmoShortcutMode = GizmoMode::Translate;
                } else if (event.key == platform::KeyCode::E) {
                    gizmoShortcutMode = GizmoMode::Rotate;
                } else if (event.key == platform::KeyCode::R) {
                    gizmoShortcutMode = GizmoMode::Scale;
                } else if (event.key == platform::KeyCode::Delete) {
                    deleteShortcutPressed = true;
                } else if (event.key == platform::KeyCode::F) {
                    focusShortcutPressed = true;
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
                m_impl->rmbDown = event.pressed;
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
                m_impl->rmbDown = false;
                m_impl->modCtrlLeft = false;
                m_impl->modCtrlRight = false;
                m_impl->modShiftLeft = false;
                m_impl->modShiftRight = false;
                m_impl->modAltLeft = false;
                m_impl->modAltRight = false;
            }
            break;
        }
    }
    if (currentlyRoaming) {
        const float offscreen = -std::numeric_limits<float>::max();
        io.AddMousePosEvent(offscreen, offscreen);
    }

    const bool windowActive =
        input.windowInput.focused && input.windowInput.visible && !input.windowInput.minimized;
    const bool allowF11Now =
        f11Pressed && windowActive && !m_impl->prevWantTextInput && !m_impl->prevMenuOpen;
    if (allowF11Now) {
        if (!m_impl->router.pureViewportMode()) {
            // Preserve the workbench docking layout before leaving for pure viewport.
            m_impl->captureWorkbenchLayout();
            m_impl->persistLayoutIfConfigured();
        } else if (!m_impl->savedWorkbenchIni.empty()) {
            ImGui::LoadIniSettingsFromMemory(
                m_impl->savedWorkbenchIni.data(), m_impl->savedWorkbenchIni.size());
        }
    }

    const bool targetPureViewport =
        allowF11Now ? !m_impl->router.pureViewportMode() : m_impl->router.pureViewportMode();

    EditorFrameActions actions{};
    bool menuOpen = false;
    bool menuRequestedPureToggle = false;
    bool sceneViewHovered = false;
    bool uiWantCaptureMouse = false;
    bool uiWantCaptureKeyboard = false;
    bool uiWantTextInput = false;

    const bool canDrawImGui = !targetPureViewport && input.windowInput.windowSize.width > 0 &&
                              input.windowInput.windowSize.height > 0 &&
                              input.windowInput.framebufferSize.width > 0 &&
                              input.windowInput.framebufferSize.height > 0;
    if (canDrawImGui) {
        const float fbScaleX = static_cast<float>(input.windowInput.framebufferSize.width) /
                               static_cast<float>(input.windowInput.windowSize.width);
        const float fbScaleY = static_cast<float>(input.windowInput.framebufferSize.height) /
                               static_cast<float>(input.windowInput.windowSize.height);
        io.DisplaySize = ImVec2(
            static_cast<float>(input.windowInput.windowSize.width),
            static_cast<float>(input.windowInput.windowSize.height));
        io.DisplayFramebufferScale = ImVec2(fbScaleX, fbScaleY);
        io.DeltaTime = std::clamp(input.deltaSeconds, 1.0F / 1000.F, 0.1F);

        ImGui::NewFrame();

        const ImGuiViewport* mainVp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(mainVp->WorkPos);
        ImGui::SetNextWindowSize(mainVp->WorkSize);
        ImGui::SetNextWindowViewport(mainVp->ID);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.F);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.F);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.F, 0.F));
        constexpr ImGuiWindowFlags kHostFlags =
            ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoTitleBar |
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;
        ImGui::Begin("##AREngineDockHost", nullptr, kHostFlags);
        ImGui::PopStyleVar(3);

        if (ImGui::BeginMenuBar()) {
            if (ImGui::BeginMenu("File")) {
                const char* saveLabel = m_impl->history.isDirty() ? "Save Scene *" : "Save Scene";
                if (ImGui::MenuItem(saveLabel, "Ctrl+S")) {
                    actions.requestSaveScene = true;
                }
                if (ImGui::MenuItem("Import Assets...")) {
                    actions.requestImportAssetsDir = m_impl->contentBrowser.currentDirectory();
                }
                ImGui::Separator();
                const std::filesystem::path presetPath =
                    input.presetDirectory / std::filesystem::path(m_impl->presetFilenameBuf.data());
                if (ImGui::MenuItem("Save Observation Preset")) {
                    actions.requestSavePreset = presetPath;
                }
                if (ImGui::MenuItem("Load Observation Preset")) {
                    actions.requestLoadPreset = presetPath;
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Exit")) {
                    if (m_impl->history.isDirty()) {
                        m_impl->unsavedExitPopupRequested = true;
                    } else {
                        actions.requestExit = true;
                    }
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Edit")) {
                if (ImGui::MenuItem("Undo", "Ctrl+Z", false, m_impl->history.canUndo())) {
                    actions.requestUndo = true;
                }
                if (ImGui::MenuItem("Redo", "Ctrl+Y", false, m_impl->history.canRedo())) {
                    actions.requestRedo = true;
                }
                ImGui::Separator();
                const bool hasSel = m_impl->selection.valid();
                if (ImGui::MenuItem("Duplicate", "Ctrl+D", false, hasSel)) {
                    actions.requestedDuplicateNode = m_impl->selection.objectId;
                }
                if (ImGui::MenuItem("Delete", "Del", false, hasSel)) {
                    actions.requestedDeleteNode = m_impl->selection.objectId;
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("View")) {
                ImGui::MenuItem("Scene View", nullptr, &m_impl->prefs.panels.sceneView);
                ImGui::MenuItem("Hierarchy", nullptr, &m_impl->prefs.panels.hierarchy);
                ImGui::MenuItem("Inspector", nullptr, &m_impl->prefs.panels.inspector);
                ImGui::MenuItem("Render Settings", nullptr, &m_impl->prefs.panels.renderSettings);
                ImGui::MenuItem("Profiler Overlay", nullptr, &m_impl->prefs.panels.profilerOverlay);
                ImGui::MenuItem("Renderer Info", nullptr, &m_impl->prefs.panels.rendererInfo);
                ImGui::MenuItem("Content Browser", nullptr, &m_impl->prefs.panels.contentBrowser);
                ImGui::MenuItem("Console", nullptr, &m_impl->prefs.panels.console);
                ImGui::Separator();
                if (ImGui::MenuItem("Reset Layout")) {
                    m_impl->resetLayoutRequested = true;
                    m_impl->prefs.panels = EditorPanelVisibility{};
                }
                if (ImGui::MenuItem("Pure Viewport", "F11")) {
                    menuRequestedPureToggle = true;
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Render")) {
                constexpr std::array<const char*, rhi::kDebugViewModeCount> kMenuViews{
                    "Final (ACES HDR)",
                    "BaseColor (Albedo)",
                    "View Normal",
                    "Metallic / Roughness",
                    "Main Depth (Reverse-Z)",
                    "Shadow Depth (1:1)",
                    "Emissive (ACES HDR)",
                    "Ambient Occlusion",
                };
                const bool shadowAvail = input.shadowsSupported && input.activeLight.castShadows;
                for (int i = 0; i < static_cast<int>(kMenuViews.size()); ++i) {
                    const auto mode = static_cast<rhi::DebugViewMode>(i);
                    const bool enabled = (mode != rhi::DebugViewMode::ShadowDepth) || shadowAvail;
                    if (ImGui::MenuItem(
                            kMenuViews[i], nullptr, input.activeViewMode == mode, enabled)) {
                        actions.requestedViewMode = mode;
                    }
                }
                ImGui::EndMenu();
            }
            if (!m_impl->prefs.panels.console) {
                std::size_t errorCount = 0u;
                for (const auto& entry : m_impl->console.entries()) {
                    if (entry.level == core::LogLevel::Error) {
                        ++errorCount;
                    }
                }
                char consoleBtn[48]{};
                if (errorCount > 0u) {
                    std::snprintf(consoleBtn, sizeof(consoleBtn), "Console (%zu err)", errorCount);
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68F, 0.20F, 0.20F, 0.90F));
                } else {
                    std::snprintf(consoleBtn, sizeof(consoleBtn), "Console");
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18F, 0.20F, 0.25F, 0.85F));
                }
                ImGui::SameLine(std::max(0.F, ImGui::GetWindowWidth() - 132.F));
                if (ImGui::SmallButton(consoleBtn)) {
                    m_impl->prefs.panels.console = true;
                }
                ImGui::PopStyleColor();
            }
            ImGui::EndMenuBar();
        }

        const ImGuiID dockspaceId = ImGui::GetID("AREngineDockSpace");
        if (!m_impl->layoutInitialized || m_impl->resetLayoutRequested) {
            if (!m_impl->resetLayoutRequested && m_impl->loadedIniFromDisk &&
                ImGui::DockBuilderGetNode(dockspaceId) != nullptr) {
                m_impl->layoutInitialized = true;
            } else {
                m_impl->buildDefaultDockLayout(dockspaceId, mainVp->WorkSize);
                m_impl->layoutInitialized = true;
                m_impl->resetLayoutRequested = false;
            }
        }
        ImGui::DockSpace(dockspaceId, ImVec2(0.F, 0.F), ImGuiDockNodeFlags_None);
        ImGui::End();

        // 1. Scene View panel
        if (m_impl->prefs.panels.sceneView) {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.F, 0.F));
            const bool open = ImGui::Begin("Scene View", &m_impl->prefs.panels.sceneView);
            ImGui::PopStyleVar();
            if (open) {
                const ImVec2 contentPos = ImGui::GetCursorScreenPos();
                const ImVec2 contentSize = ImGui::GetContentRegionAvail();
                actions.sceneViewRect =
                    rhi::ViewportRect{contentPos.x, contentPos.y, contentSize.x, contentSize.y};
                actions.requestedViewport =
                    rhi::computeViewportRenderExtent(actions.sceneViewRect, fbScaleX, fbScaleY);
                if (input.viewport.available && input.viewport.texture.valid() &&
                    contentSize.x > 0.F && contentSize.y > 0.F) {
                    const auto texId =
                        static_cast<ImTextureID>(rhi::packOverlayTextureId(input.viewport.texture));
                    ImGui::Image(ImTextureRef(texId), contentSize);
                    sceneViewHovered = ImGui::IsItemHovered();

                    if (ImGui::BeginDragDropTarget()) {
                        if (const ImGuiPayload* payload =
                                ImGui::AcceptDragDropPayload("AR_ASSET_MESH")) {
                            const char* relStr = static_cast<const char*>(payload->Data);
                            if (relStr != nullptr && relStr[0] != '\0') {
                                const ImVec2 dropMouse = ImGui::GetMousePos();
                                const float du = (dropMouse.x - contentPos.x) / contentSize.x;
                                const float dv = (dropMouse.y - contentPos.y) / contentSize.y;
                                const auto dropRay = buildCameraRay(
                                    input.activeCamera, contentSize.x, contentSize.y, du, dv);
                                std::array<float, 3> spawnPos =
                                    m_impl->computeDefaultSpawnPosition(input.activeCamera);
                                if (dropRay) {
                                    // Intersect ground plane y=0 if ray points downward; otherwise
                                    // place 3m along ray.
                                    if (dropRay->direction[1] < -1e-4F) {
                                        const float t = -dropRay->origin[1] / dropRay->direction[1];
                                        if (t > 0.2F && t < 30.F) {
                                            spawnPos = {
                                                dropRay->origin[0] + dropRay->direction[0] * t,
                                                0.34F,
                                                dropRay->origin[2] + dropRay->direction[2] * t};
                                        }
                                    } else {
                                        spawnPos = {
                                            dropRay->origin[0] + dropRay->direction[0] * 3.0F,
                                            std::max(
                                                0.34F,
                                                dropRay->origin[1] + dropRay->direction[1] * 3.0F),
                                            dropRay->origin[2] + dropRay->direction[2] * 3.0F};
                                    }
                                }
                                EditorSpawnMeshRequest req{};
                                req.assetRef = std::filesystem::path(relStr);
                                req.name = req.assetRef.stem().string();
                                req.localTransform.position = spawnPos;
                                actions.requestedSpawnMesh = std::move(req);
                            }
                        }
                        ImGui::EndDragDropTarget();
                    }

                    // Floating Gizmo mode toolbar at top-right of Scene View (clear of top-left
                    // Profiler overlay).
                    bool toolbarHovered = false;
                    const float toolbarX =
                        std::max(contentPos.x + 8.F, contentPos.x + contentSize.x - 220.F);
                    ImGui::SetCursorScreenPos(ImVec2(toolbarX, contentPos.y + 8.F));
                    const auto drawModeBtn = [&](const char* label, GizmoMode mode) {
                        const bool active = (m_impl->gizmoMode == mode);
                        if (active) {
                            ImGui::PushStyleColor(
                                ImGuiCol_Button, ImVec4(0.24F, 0.48F, 0.78F, 0.92F));
                        } else {
                            ImGui::PushStyleColor(
                                ImGuiCol_Button, ImVec4(0.14F, 0.16F, 0.20F, 0.80F));
                        }
                        if (ImGui::SmallButton(label)) {
                            m_impl->gizmoMode = mode;
                        }
                        toolbarHovered |= ImGui::IsItemHovered();
                        ImGui::PopStyleColor();
                    };
                    drawModeBtn("Move (W)", GizmoMode::Translate);
                    ImGui::SameLine(0.F, 4.F);
                    drawModeBtn("Rotate (E)", GizmoMode::Rotate);
                    ImGui::SameLine(0.F, 4.F);
                    drawModeBtn("Scale (R)", GizmoMode::Scale);

                    // Compact non-intrusive Profiler overlay at top-left of Scene View (§7).
                    // Background & graph use ImDrawList so mouse picking/gizmo/roam pass through;
                    // only explicit toggle/details buttons consume hits.
                    if (m_impl->prefs.panels.profilerOverlay && contentSize.x >= 240.F &&
                        contentSize.y >= 80.F) {
                        ImDrawList* dl = ImGui::GetWindowDrawList();
                        const bool expanded = m_impl->prefs.panels.profilerExpanded;
                        const bool compactCard = contentSize.x < 520.F;
                        const float cardW = expanded ? 276.F : (compactCard ? 228.F : 264.F);
                        float cardH = compactCard ? 54.F : 46.F;

                        struct NamedPassMs {
                            const char* name;
                            double ms;
                        };
                        std::vector<NamedPassMs> topPasses;
                        if (expanded && input.gpuTimings.available) {
                            const auto pushIf = [&](const char* name,
                                                    const std::optional<double>& value) {
                                if (value.has_value() && std::isfinite(*value)) {
                                    topPasses.push_back(NamedPassMs{name, *value});
                                }
                            };
                            pushIf("Shadow", input.gpuTimings.shadowMs);
                            pushIf("Cull", input.gpuTimings.cullMs);
                            pushIf("GBuffer", input.gpuTimings.geometryMs);
                            pushIf("Lighting", input.gpuTimings.lightingMs);
                            pushIf("Skybox", input.gpuTimings.skyboxMs);
                            pushIf("Display", input.gpuTimings.displayMs);
                            pushIf("Overlay", input.gpuTimings.overlayMs);
                            std::ranges::sort(topPasses, [](const auto& a, const auto& b) {
                                return a.ms > b.ms;
                            });
                            if (topPasses.size() > 3u) {
                                topPasses.resize(3u);
                            }
                        }
                        if (expanded) {
                            cardH = 114.F + static_cast<float>(
                                                std::max<std::size_t>(topPasses.size(), 1u)) *
                                                16.F;
                        }

                        const ImVec2 cardMin(contentPos.x + 10.F, contentPos.y + 10.F);
                        const ImVec2 cardMax(cardMin.x + cardW, cardMin.y + cardH);
                        dl->AddRectFilled(cardMin, cardMax, IM_COL32(14, 17, 22, 188), 5.F);
                        dl->AddRect(cardMin, cardMax, IM_COL32(72, 84, 102, 160), 5.F);

                        const double fps =
                            m_impl->smoothedFrameSeconds > 1e-5
                                ? (1.0 / m_impl->smoothedFrameSeconds)
                                : (input.deltaSeconds > 1e-5F
                                       ? (1.0 / static_cast<double>(input.deltaSeconds))
                                       : 0.0);
                        char line1[128]{};
                        std::snprintf(
                            line1,
                            sizeof(line1),
                            "%.1f FPS | %ux%u",
                            fps,
                            input.viewport.width,
                            input.viewport.height);
                        char gpuBuf[48]{};
                        if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
                            std::snprintf(
                                gpuBuf, sizeof(gpuBuf), "%.2f ms", *input.gpuTimings.totalGpuMs);
                        } else if (input.gpuTimings.available) {
                            std::snprintf(gpuBuf, sizeof(gpuBuf), "waiting");
                        } else {
                            std::snprintf(gpuBuf, sizeof(gpuBuf), "n/a");
                        }
                        char line2[128]{};
                        std::snprintf(
                            line2, sizeof(line2), "CPU %.2f ms | GPU %s", input.appFrameMs, gpuBuf);

                        dl->AddText(
                            ImVec2(cardMin.x + 8.F, cardMin.y + 6.F),
                            IM_COL32(235, 240, 248, 245),
                            line1);
                        dl->AddText(
                            ImVec2(cardMin.x + 8.F, cardMin.y + 24.F),
                            IM_COL32(182, 206, 232, 235),
                            line2);

                        // Explicit small button for expand/collapse only.
                        ImGui::SetCursorScreenPos(ImVec2(cardMax.x - 26.F, cardMin.y + 5.F));
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18F, 0.22F, 0.29F, 0.85F));
                        if (ImGui::SmallButton(expanded ? "-##prof" : "+##prof")) {
                            m_impl->prefs.panels.profilerExpanded = !expanded;
                        }
                        toolbarHovered |= ImGui::IsItemHovered();
                        ImGui::PopStyleColor();

                        if (expanded) {
                            char frameLine[96]{};
                            if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
                                std::snprintf(
                                    frameLine,
                                    sizeof(frameLine),
                                    "GPU Frame #%llu",
                                    static_cast<unsigned long long>(input.gpuTimings.frameNumber));
                            } else {
                                std::snprintf(
                                    frameLine, sizeof(frameLine), "GPU Frame: waiting...");
                            }
                            dl->AddText(
                                ImVec2(cardMin.x + 8.F, cardMin.y + 44.F),
                                IM_COL32(150, 168, 192, 220),
                                frameLine);

                            ImGui::SetCursorScreenPos(ImVec2(cardMax.x - 62.F, cardMin.y + 42.F));
                            ImGui::PushStyleColor(
                                ImGuiCol_Button, ImVec4(0.20F, 0.28F, 0.40F, 0.85F));
                            if (ImGui::SmallButton("Details##prof")) {
                                m_impl->prefs.panels.rendererInfo =
                                    !m_impl->prefs.panels.rendererInfo;
                            }
                            toolbarHovered |= ImGui::IsItemHovered();
                            ImGui::PopStyleColor();

                            // Sparkline for recent GPU frame times (120-frame ring buffer).
                            const ImVec2 graphMin(cardMin.x + 8.F, cardMin.y + 62.F);
                            const ImVec2 graphMax(cardMax.x - 8.F, cardMin.y + 102.F);
                            dl->AddRectFilled(graphMin, graphMax, IM_COL32(10, 12, 16, 175), 3.F);
                            float maxMs = 16.67F;
                            for (float v : m_impl->gpuHistory) {
                                maxMs = std::max(maxMs, v);
                            }
                            const float graphW = graphMax.x - graphMin.x;
                            const float graphH = graphMax.y - graphMin.y;
                            ImVec2 prevPt{};
                            bool hasPrev = false;
                            for (std::size_t i = 0u; i < kTimingHistoryLength; ++i) {
                                const std::size_t idx =
                                    (m_impl->gpuHistoryOffset + i) % kTimingHistoryLength;
                                const float val = m_impl->gpuHistory[idx];
                                const float t = static_cast<float>(i) /
                                                static_cast<float>(kTimingHistoryLength - 1u);
                                const float normY = std::clamp(val / maxMs, 0.F, 1.F);
                                const ImVec2 pt(
                                    graphMin.x + t * graphW,
                                    graphMax.y - normY * (graphH - 4.F) - 2.F);
                                if (hasPrev) {
                                    dl->AddLine(prevPt, pt, IM_COL32(95, 198, 245, 235), 1.4F);
                                }
                                prevPt = pt;
                                hasPrev = true;
                            }

                            // Top 3 GPU passes by duration.
                            float passY = cardMin.y + 108.F;
                            if (topPasses.empty()) {
                                dl->AddText(
                                    ImVec2(cardMin.x + 8.F, passY),
                                    IM_COL32(150, 160, 174, 210),
                                    "Top Passes: waiting for GPU timestamps");
                            } else {
                                for (const auto& pass : topPasses) {
                                    char passLine[128]{};
                                    std::snprintf(
                                        passLine,
                                        sizeof(passLine),
                                        "%.2f ms  %s",
                                        pass.ms,
                                        pass.name);
                                    dl->AddText(
                                        ImVec2(cardMin.x + 8.F, passY),
                                        IM_COL32(212, 224, 240, 235),
                                        passLine);
                                    passY += 16.F;
                                }
                            }
                        }
                    }

                    // 3D Gizmo rendering & interaction + viewport Ray-OBB picking.
                    const ImVec2 mouse = ImGui::GetMousePos();
                    const ScreenPoint mousePt{mouse.x, mouse.y};
                    const float u = (mouse.x - contentPos.x) / contentSize.x;
                    const float v = (mouse.y - contentPos.y) / contentSize.y;
                    const auto mouseRay =
                        buildCameraRay(input.activeCamera, contentSize.x, contentSize.y, u, v);
                    const auto viewProj =
                        buildEditorViewProj(input.activeCamera, contentSize.x, contentSize.y);

                    if (m_impl->activeGizmoDrag &&
                        (!input.selectedNodeDetails ||
                         input.selectedNodeDetails->id != m_impl->activeGizmoDrag->objectId ||
                         input.selectedNodeDetails->sceneGeneration !=
                             m_impl->activeGizmoDrag->sceneGeneration)) {
                        m_impl->activeGizmoDrag.reset();
                    }

                    GizmoAxis hoveredAxis = GizmoAxis::None;
                    if (input.selectedNodeDetails) {
                        const auto& node = *input.selectedNodeDetails;
                        const std::array<float, 3> origin{
                            node.worldMatrix[12], node.worldMatrix[13], node.worldMatrix[14]};
                        const float axisLen = computeGizmoAxisLength(
                            input.activeCamera.position,
                            origin,
                            input.activeCamera.verticalFovRadians);

                        hoveredAxis =
                            m_impl->activeGizmoDrag
                                ? m_impl->activeGizmoDrag->axis
                                : ((sceneViewHovered && !toolbarHovered && !currentlyRoaming)
                                       ? hitTestGizmo(
                                             m_impl->gizmoMode,
                                             viewProj,
                                             node.worldMatrix,
                                             axisLen,
                                             actions.sceneViewRect,
                                             mousePt)
                                       : GizmoAxis::None);

                        ImDrawList* dl = ImGui::GetWindowDrawList();
                        const auto originPx =
                            projectWorldToViewport(viewProj, origin, actions.sceneViewRect);
                        constexpr std::array<GizmoAxis, 3> kAxes{
                            GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z};
                        const auto axisColor = [&](GizmoAxis axis) -> ImU32 {
                            if (axis == hoveredAxis) {
                                return IM_COL32(255, 230, 70, 255);
                            }
                            switch (axis) {
                            case GizmoAxis::X:
                                return IM_COL32(235, 78, 78, 255);
                            case GizmoAxis::Y:
                                return IM_COL32(78, 220, 98, 255);
                            case GizmoAxis::Z:
                                return IM_COL32(78, 148, 245, 255);
                            case GizmoAxis::None:
                                break;
                            }
                            return IM_COL32(220, 220, 220, 255);
                        };

                        if (originPx) {
                            if (m_impl->gizmoMode == GizmoMode::Rotate) {
                                for (GizmoAxis axis : kAxes) {
                                    const auto pts = sampleRotateRingScreenPoints(
                                        viewProj, origin, axis, axisLen, actions.sceneViewRect, 48);
                                    if (pts.size() >= 2u) {
                                        const float thickness = (axis == hoveredAxis) ? 3.5F : 2.2F;
                                        const ImU32 col = axisColor(axis);
                                        for (std::size_t i = 1u; i < pts.size(); ++i) {
                                            dl->AddLine(
                                                ImVec2(pts[i - 1u].x, pts[i - 1u].y),
                                                ImVec2(pts[i].x, pts[i].y),
                                                col,
                                                thickness);
                                        }
                                    }
                                }
                            } else {
                                for (GizmoAxis axis : kAxes) {
                                    const auto dir = gizmoAxisDirectionWorld(
                                        m_impl->gizmoMode, axis, node.worldMatrix);
                                    const std::array<float, 3> tipWorld{
                                        origin[0] + dir[0] * axisLen,
                                        origin[1] + dir[1] * axisLen,
                                        origin[2] + dir[2] * axisLen};
                                    const auto tipPx = projectWorldToViewport(
                                        viewProj, tipWorld, actions.sceneViewRect);
                                    if (!tipPx) {
                                        continue;
                                    }
                                    const float thickness = (axis == hoveredAxis) ? 3.5F : 2.5F;
                                    const ImU32 col = axisColor(axis);
                                    dl->AddLine(
                                        ImVec2(originPx->x, originPx->y),
                                        ImVec2(tipPx->x, tipPx->y),
                                        col,
                                        thickness);
                                    if (m_impl->gizmoMode == GizmoMode::Scale) {
                                        dl->AddRectFilled(
                                            ImVec2(tipPx->x - 4.5F, tipPx->y - 4.5F),
                                            ImVec2(tipPx->x + 4.5F, tipPx->y + 4.5F),
                                            col);
                                    } else {
                                        dl->AddCircleFilled(ImVec2(tipPx->x, tipPx->y), 5.0F, col);
                                    }
                                }
                            }
                            dl->AddCircleFilled(
                                ImVec2(originPx->x, originPx->y),
                                3.5F,
                                IM_COL32(255, 255, 255, 220));
                        }

                        // Handle gizmo drag start / update / release.
                        if (!m_impl->activeGizmoDrag && hoveredAxis != GizmoAxis::None &&
                            ImGui::IsMouseClicked(ImGuiMouseButton_Left) && mouseRay) {
                            const scene::Transform startLocal{
                                node.position, node.rotation, node.scale};
                            m_impl->activeGizmoDrag = beginGizmoDrag(
                                m_impl->gizmoMode,
                                hoveredAxis,
                                node.sceneGeneration,
                                node.id,
                                startLocal,
                                node.parentWorldMatrix,
                                node.worldMatrix,
                                axisLen,
                                *mouseRay);
                        } else if (m_impl->activeGizmoDrag) {
                            if (ImGui::IsMouseDown(ImGuiMouseButton_Left) && mouseRay) {
                                if (auto nextLocal =
                                        evaluateGizmoDrag(*m_impl->activeGizmoDrag, *mouseRay)) {
                                    if (auto dispatch = m_impl->history.updateTransformPreview(
                                            node, *nextLocal)) {
                                        actions.requestedTransformEdit =
                                            std::move(dispatch->request);
                                        actions.transformEditFromHistory = true;
                                    }
                                }
                            } else {
                                m_impl->activeGizmoDrag.reset();
                                static_cast<void>(m_impl->history.commitTransformPreview());
                            }
                        }
                    }

                    // Viewport left-click picking when not dragging gizmo or roaming.
                    if (!m_impl->activeGizmoDrag && hoveredAxis == GizmoAxis::None &&
                        sceneViewHovered && !toolbarHovered && !currentlyRoaming &&
                        ImGui::IsMouseClicked(ImGuiMouseButton_Left) && mouseRay) {
                        actions.requestedPickRay = *mouseRay;
                    }
                } else {
                    if (contentSize.x <= 0.F || contentSize.y <= 0.F) {
                        ImGui::TextDisabled("Viewport collapsed");
                    } else {
                        ImGui::TextDisabled("Preparing offscreen viewport...");
                    }
                    sceneViewHovered = ImGui::IsWindowHovered();
                }
            }
            ImGui::End();
        }

        // 2..7. Remaining fixed workbench panels
        m_impl->drawHierarchyPanel(input.outline, actions);
        m_impl->drawInspectorPanel(input, actions);
        m_impl->drawRenderSettingsPanel(input, actions);
        m_impl->drawRendererInfoPanel(input);
        m_impl->drawContentBrowserPanel(input, actions);
        m_impl->drawConsolePanel();

        if (m_impl->unsavedExitPopupRequested) {
            ImGui::OpenPopup("Unsaved Scene Changes");
            m_impl->unsavedExitPopupRequested = false;
        }
        if (ImGui::BeginPopupModal(
                "Unsaved Scene Changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("The current scene has unsaved modifications.");
            ImGui::TextUnformatted("Save changes before exiting AR Engine?");
            ImGui::Spacing();
            if (ImGui::Button("Save & Exit", ImVec2(110.F, 0.F))) {
                actions.requestSaveAndExit = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.58F, 0.22F, 0.22F, 0.92F));
            if (ImGui::Button("Discard & Exit", ImVec2(110.F, 0.F))) {
                actions.requestExit = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(80.F, 0.F))) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        menuOpen = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
        uiWantCaptureMouse = io.WantCaptureMouse;
        uiWantCaptureKeyboard = io.WantCaptureKeyboard;
        uiWantTextInput = io.WantTextInput;

        ImGui::Render();
        if (io.WantSaveIniSettings) {
            io.WantSaveIniSettings = false;
            m_impl->captureWorkbenchLayout();
            m_impl->persistLayoutIfConfigured();
        }
        actions.drawList = convertDrawData(ImGui::GetDrawData());
    }

    EditorInputFrame routerFrame{};
    routerFrame.windowFocused = input.windowInput.focused;
    routerFrame.windowVisible = input.windowInput.visible;
    routerFrame.windowMinimized = input.windowInput.minimized;
    routerFrame.rmbDown = m_impl->rmbDown;
    routerFrame.f11Pressed = allowF11Now;
    routerFrame.sceneViewHovered = sceneViewHovered;
    routerFrame.sceneViewAvailable = input.viewport.available &&
                                     actions.requestedViewport.width > 0u &&
                                     actions.requestedViewport.height > 0u;
    routerFrame.uiWantCaptureMouse = uiWantCaptureMouse;
    routerFrame.uiWantCaptureKeyboard = uiWantCaptureKeyboard;
    routerFrame.uiWantTextInput = uiWantTextInput;
    routerFrame.menuOpen = menuOpen;
    routerFrame.gizmoActive = m_impl->activeGizmoDrag.has_value();

    EditorInputDecision decision = m_impl->router.step(routerFrame);
    if (menuRequestedPureToggle && !decision.pureViewportMode) {
        m_impl->captureWorkbenchLayout();
        m_impl->persistLayoutIfConfigured();
        m_impl->router.setPureViewportMode(true);
        decision.pureViewportMode = true;
        decision.modeToggledThisFrame = true;
        decision.cameraRoamActive = false;
        decision.desiredCursorMode = platform::CursorMode::Normal;
        actions.drawList = {};
    }

    m_impl->prevWantTextInput = !decision.pureViewportMode && uiWantTextInput;
    m_impl->prevMenuOpen = !decision.pureViewportMode && menuOpen;

    if (escapePressed && (m_impl->activeGizmoDrag || m_impl->history.hasActiveTransformPreview()) &&
        input.selectedNodeDetails) {
        m_impl->activeGizmoDrag.reset();
        if (auto revert = m_impl->history.cancelTransformPreview(*input.selectedNodeDetails)) {
            actions.requestedTransformEdit = std::move(revert->request);
            actions.transformEditFromHistory = true;
            actions.escapeConsumed = true;
            m_impl->statusOk = true;
            m_impl->statusMessage = "Transform preview cancelled";
        } else {
            actions.escapeConsumed = true;
        }
    } else if (escapePressed && m_impl->history.hasActivePreview() && input.selectedMaterial) {
        if (auto revert = m_impl->history.cancelPreview(*input.selectedMaterial)) {
            actions.requestedMaterialEdit = std::move(revert->request);
            actions.materialEditFromHistory = true;
            actions.escapeConsumed = true;
            m_impl->statusOk = true;
            m_impl->statusMessage = "Preview cancelled";
        }
    }

    if (decision.allowShortcuts && !decision.pureViewportMode && !actions.escapeConsumed) {
        if (saveShortcutPressed) {
            actions.requestSaveScene = true;
        } else if (undoShortcutPressed) {
            if (!m_impl->activeGizmoDrag &&
                (!canDrawImGui || !ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
                static_cast<void>(m_impl->history.commitPreview());
                static_cast<void>(m_impl->history.commitTransformPreview());
            }
            if (m_impl->history.canUndo()) {
                actions.requestUndo = true;
            }
        } else if (redoShortcutPressed) {
            if (!m_impl->activeGizmoDrag &&
                (!canDrawImGui || !ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
                static_cast<void>(m_impl->history.commitPreview());
                static_cast<void>(m_impl->history.commitTransformPreview());
            }
            if (m_impl->history.canRedo()) {
                actions.requestRedo = true;
            }
        } else if (duplicateShortcutPressed && m_impl->selection.valid()) {
            actions.requestedDuplicateNode = m_impl->selection.objectId;
        } else if (deleteShortcutPressed && m_impl->selection.valid()) {
            actions.requestedDeleteNode = m_impl->selection.objectId;
        } else if (focusShortcutPressed && m_impl->selection.valid()) {
            actions.requestedFocusNode = m_impl->selection.objectId;
        } else if (gizmoShortcutMode && !m_impl->activeGizmoDrag) {
            m_impl->gizmoMode = *gizmoShortcutMode;
        }
    }

    actions.pureViewportMode = decision.pureViewportMode;
    actions.modeChanged = decision.modeToggledThisFrame;
    actions.wantCaptureKeyboard = decision.captureKeyboardForUi;
    actions.wantCaptureMouse = decision.captureMouseForUi;
    actions.cameraRoamActive = decision.cameraRoamActive;
    actions.discardFirstCursorDelta = decision.discardFirstCursorDelta;
    actions.desiredCursorMode = decision.desiredCursorMode;
    actions.sceneViewHovered = sceneViewHovered;
    actions.selection = m_impl->selection;
    return actions;
}

void EditorShell::setPureViewportMode(bool pure) {
    if (m_impl->router.pureViewportMode() == pure) {
        return;
    }
    if (pure) {
        m_impl->captureWorkbenchLayout();
        m_impl->persistLayoutIfConfigured();
    } else if (!m_impl->savedWorkbenchIni.empty()) {
        ImGui::SetCurrentContext(m_impl->context);
        ImGui::LoadIniSettingsFromMemory(
            m_impl->savedWorkbenchIni.data(), m_impl->savedWorkbenchIni.size());
    }
    m_impl->router.setPureViewportMode(pure);
}

bool EditorShell::pureViewportMode() const noexcept {
    return m_impl->router.pureViewportMode();
}

void EditorShell::setSelection(EditorSelection selection) noexcept {
    m_impl->selection = selection;
}

EditorSelection EditorShell::selection() const noexcept {
    return m_impl->selection;
}

void EditorShell::setPanelVisibility(EditorPanelVisibility visibility) noexcept {
    m_impl->prefs.panels = visibility;
}

EditorPanelVisibility EditorShell::panelVisibility() const noexcept {
    return m_impl->prefs.panels;
}

void EditorShell::requestResetLayout() noexcept {
    m_impl->resetLayoutRequested = true;
    m_impl->prefs.panels = EditorPanelVisibility{};
}

void EditorShell::setStatus(bool ok, std::string message) {
    m_impl->statusOk = ok;
    m_impl->statusMessage = std::move(message);
}

void EditorShell::saveStateNow() {
    if (!m_impl->router.pureViewportMode()) {
        m_impl->captureWorkbenchLayout();
    }
    m_impl->persistLayoutIfConfigured();
    m_impl->persistPreferencesIfConfigured();
}

std::uint64_t EditorShell::hierarchyTreeBuildCount() const noexcept {
    return m_impl->cachedTree.buildCount;
}

bool EditorShell::hasActiveMaterialPreview() const noexcept {
    return m_impl->history.hasActivePreview();
}

bool EditorShell::commitActiveMaterialPreview() noexcept {
    return m_impl->history.commitPreview();
}

bool EditorShell::hasActiveTransformPreview() const noexcept {
    return m_impl->history.hasActiveTransformPreview();
}

bool EditorShell::commitActiveTransformPreview() noexcept {
    return m_impl->history.commitTransformPreview();
}

std::optional<UndoRedoTarget> EditorShell::nextUndoTarget() const noexcept {
    return m_impl->history.nextUndoTarget();
}

std::optional<UndoRedoTarget> EditorShell::nextRedoTarget() const noexcept {
    return m_impl->history.nextRedoTarget();
}

std::optional<std::uint64_t> EditorShell::nextUndoObjectId() const noexcept {
    return m_impl->history.nextUndoObjectId();
}

std::optional<std::uint64_t> EditorShell::nextRedoObjectId() const noexcept {
    return m_impl->history.nextRedoObjectId();
}

std::expected<MaterialCommandDispatch, std::string> EditorShell::beginUndo(
    const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration) {
    return m_impl->history.requestUndo(targetSnapshot, activeSceneGeneration);
}

std::expected<MaterialCommandDispatch, std::string> EditorShell::beginRedo(
    const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration) {
    return m_impl->history.requestRedo(targetSnapshot, activeSceneGeneration);
}

std::expected<TransformCommandDispatch, std::string> EditorShell::beginTransformUndo(
    const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration) {
    return m_impl->history.requestTransformUndo(targetSnapshot, activeSceneGeneration);
}

std::expected<TransformCommandDispatch, std::string> EditorShell::beginTransformRedo(
    const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration) {
    return m_impl->history.requestTransformRedo(targetSnapshot, activeSceneGeneration);
}

std::expected<VisibilityCommandDispatch, std::string> EditorShell::beginVisibilityUndo(
    const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration) {
    return m_impl->history.requestVisibilityUndo(targetSnapshot, activeSceneGeneration);
}

std::expected<VisibilityCommandDispatch, std::string> EditorShell::beginVisibilityRedo(
    const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration) {
    return m_impl->history.requestVisibilityRedo(targetSnapshot, activeSceneGeneration);
}

void EditorShell::notifyMaterialEditResult(
    bool succeeded,
    const std::optional<runtime::MaterialSnapshot>& resultingSnapshot,
    std::string errorMessage) {
    m_impl->history.onMaterialEditResult(succeeded, resultingSnapshot);
    if (!succeeded && !errorMessage.empty()) {
        setStatus(false, std::move(errorMessage));
    }
}

void EditorShell::notifyTransformEditResult(
    bool succeeded,
    const std::optional<runtime::SceneNodeDetails>& resultingSnapshot,
    std::string errorMessage) {
    m_impl->history.onTransformEditResult(succeeded, resultingSnapshot);
    if (!succeeded && !errorMessage.empty()) {
        setStatus(false, std::move(errorMessage));
    }
}

void EditorShell::notifyVisibilityEditResult(bool succeeded, std::string errorMessage) {
    m_impl->history.onVisibilityEditResult(succeeded);
    if (!succeeded && !errorMessage.empty()) {
        setStatus(false, std::move(errorMessage));
    }
}

void EditorShell::recordRenameCommand(RenameNodeCommand cmd) {
    m_impl->history.recordRename(std::move(cmd));
}

void EditorShell::recordReparentCommand(ReparentNodeCommand cmd) {
    m_impl->history.recordReparent(std::move(cmd));
}

void EditorShell::recordCreateSubtreeCommand(CreateSubtreeCommand cmd) {
    m_impl->history.recordCreateSubtree(std::move(cmd));
}

void EditorShell::recordDeleteSubtreeCommand(DeleteSubtreeCommand cmd) {
    m_impl->history.recordDeleteSubtree(std::move(cmd));
}

std::expected<SceneOpCommandDispatch, std::string>
EditorShell::beginSceneOpUndo(std::uint64_t activeSceneGeneration) {
    return m_impl->history.requestSceneOpUndo(activeSceneGeneration);
}

std::expected<SceneOpCommandDispatch, std::string>
EditorShell::beginSceneOpRedo(std::uint64_t activeSceneGeneration) {
    return m_impl->history.requestSceneOpRedo(activeSceneGeneration);
}

void EditorShell::notifySceneOpResult(
    bool succeeded,
    const std::vector<std::pair<std::uint64_t, std::uint32_t>>& restoredMaterialIds,
    std::string errorMessage) {
    m_impl->history.onSceneOpResult(succeeded, restoredMaterialIds);
    if (!succeeded && !errorMessage.empty()) {
        setStatus(false, std::move(errorMessage));
    }
}

void EditorShell::notifySceneSaved(bool succeeded, std::string message) {
    m_impl->history.onSaveResult(succeeded);
    if (!message.empty()) {
        setStatus(succeeded, std::move(message));
    }
}

void EditorShell::markSceneDirty() noexcept {
    m_impl->history.markDirty();
}

bool EditorShell::isSceneDirty() const noexcept {
    return m_impl->history.isDirty();
}

void EditorShell::setGizmoMode(GizmoMode mode) noexcept {
    m_impl->gizmoMode = mode;
}

GizmoMode EditorShell::gizmoMode() const noexcept {
    return m_impl->gizmoMode;
}

std::size_t EditorShell::pumpThumbnails(
    const ThumbnailManager::RegisterFn& registerFn,
    const ThumbnailManager::UnregisterFn& unregisterFn) {
    if (m_impl->pendingThumbnailInvalidate) {
        m_impl->thumbnails.invalidateAll(unregisterFn);
        m_impl->pendingThumbnailInvalidate = false;
    }
    m_impl->thumbnails.setAssetRoot(m_impl->lastAssetRoot, unregisterFn);
    return m_impl->thumbnails.pump(registerFn, unregisterFn);
}

void EditorShell::shutdownThumbnails(const ThumbnailManager::UnregisterFn& unregisterFn) {
    m_impl->thumbnails.shutdown(unregisterFn);
}

void EditorShell::refreshContentBrowser(const std::filesystem::path& selectRelativePath) {
    m_impl->contentBrowser.refresh();
    if (!selectRelativePath.empty()) {
        m_impl->contentBrowser.selectAsset(selectRelativePath);
    }
}

} // namespace ar::app
