#include "AppPaths.h"
#include "core/Diagnostics.h"
#include "editor/AssetFileImport.h"
#include "editor/ContentBrowserPanel.h"
#include "editor/core/CommandService.h"
#include "editor/core/commands/MaterialCommands.h"
#include "editor/core/commands/TransformCommands.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "editor/EditorPreferences.h"
#include "editor/EditorShell.h"
#include "editor/app/EditorActions.h"
#include "editor/app/EditorWorkspace.h"
#include "editor/app/config/RenderConfig.h"
#include "editor/ui/panels/IEditorPanel.h"
#include "editor/ui/panels/SceneViewPanel.h"
#include "editor/ui/settings/SettingsCommon.h"
#include "editor/ui/viewport/ViewModeCatalog.h"
#include "editor/ui/viewport/ViewModeController.h"
#include <imgui.h>
#include "editor/EditorTypes.h"
#include "editor/MaterialProperties.h"
#include "editor/SceneGizmo.h"
#include "editor/ThumbnailManager.h"
#include "render/lighting/DirectionalShadow.h"
#include "render/lighting/EnvironmentLighting.h"
#include "passes/postprocess/BloomPass.h"
#include "runtime/ObservationSettings.h"
#include "runtime/RuntimeSession.h"
#include "runtime/StaticSceneSession.h"
#include "scene/StaticScene.h"

#include <algorithm>
#include <array>
#include "editor/core/DocumentService.h"
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <imgui.h>
#include <ImGuizmo.h>
#include "core/Math.h"
#include <glm/gtc/type_ptr.hpp>

namespace {

namespace fs = std::filesystem;

fs::path testOutputRoot() {
#ifdef _WIN32
    wchar_t output[4096]{};
    std::size_t length = 0;
    REQUIRE(_wgetenv_s(&length, output, std::size(output), L"AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(length > 1);
    return output;
#else
    const auto* output = std::getenv("AR_TEST_OUTPUT_ROOT");
    REQUIRE(output != nullptr);
    return output;
#endif
}

struct TempDir {
    fs::path path;

    explicit TempDir(const fs::path& root, std::string_view prefix)
        : path(
              root /
              (std::string(prefix) + "-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::optional<ar::app::LaunchOptions>
parseArgs(std::initializer_list<std::wstring_view> args, const ar::app::AppPaths& paths) {
    const std::vector<std::wstring_view> list(args);
    return ar::app::parseLaunchOptions(std::span<const std::wstring_view>(list), paths);
}

std::vector<std::uint32_t> readSpvWords(const fs::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::streamoff>(input.tellg());
    REQUIRE(size > 0);
    REQUIRE(size % 4 == 0);
    std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
    REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
    return words;
}

bool isValidUtf8(std::string_view text) noexcept {
    std::size_t i = 0u;
    while (i < text.size()) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        if (b0 < 0x80u) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u >= text.size() ||
                (static_cast<unsigned char>(text[i + 1u]) & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2u;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2u >= text.size()) {
                return false;
            }
            const auto b1 = static_cast<unsigned char>(text[i + 1u]);
            const auto b2 = static_cast<unsigned char>(text[i + 2u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b0 == 0xE0u && b1 < 0xA0u) ||
                (b0 == 0xEDu && b1 >= 0xA0u)) {
                return false;
            }
            i += 3u;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3u >= text.size()) {
                return false;
            }
            const auto b1 = static_cast<unsigned char>(text[i + 1u]);
            const auto b2 = static_cast<unsigned char>(text[i + 2u]);
            const auto b3 = static_cast<unsigned char>(text[i + 3u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u ||
                (b0 == 0xF0u && b1 < 0x90u) || (b0 == 0xF4u && b1 > 0x8Fu)) {
                return false;
            }
            i += 4u;
            continue;
        }
        return false;
    }
    return true;
}

ar::runtime::FrameInputSnapshot makeSteadyWindowInput(int width = 1280, int height = 720) {
    ar::runtime::FrameInputSnapshot snap{};
    snap.windowSize = {width, height};
    snap.framebufferSize = {width, height};
    snap.focused = true;
    snap.visible = true;
    snap.minimized = false;
    snap.closeRequested = false;
    return snap;
}

} // namespace

namespace {
template <class T>
std::expected<T, ar::core::Error>
commandResult(std::expected<T, ar::runtime::StaticSceneError> value) {
    if (!value) {
        return std::unexpected(
            ar::core::Error{
                ar::core::ErrorCategory::InvalidArguments,
                ar::core::ErrorStage::Validation,
                value.error().message});
    }
    if constexpr (std::is_void_v<T>) {
        return {};
    } else {
        return std::move(*value);
    }
}
class SceneCommandBackend final : public ar::app::ICommandBackend {
public:
    explicit SceneCommandBackend(ar::runtime::StaticSceneSession& session) : s(session) {}
    std::uint64_t activeSceneGeneration() const noexcept override {
        return s.sceneGeneration();
    }
    std::optional<ar::render::DirectionalLight> activeDirectionalLight() const noexcept override {
        if (const auto* scene = s.scene()) {
            if (const auto light = scene->directionalLight()) {
                return ar::render::DirectionalLight{
                    light->direction, light->color, light->intensity, light->castShadows};
            }
            return ar::render::defaultDirectionalLight();
        }
        return std::nullopt;
    }
    std::optional<ar::render::DirectionalLight>
    sceneDirectionalLightOverride() const noexcept override {
        if (const auto* scene = s.scene()) {
            if (const auto light = scene->directionalLight()) {
                return ar::render::DirectionalLight{
                    light->direction, light->color, light->intensity, light->castShadows};
            }
        }
        return std::nullopt;
    }
    std::expected<void, ar::core::Error>
    setDirectionalLight(const ar::render::DirectionalLight& light) override {
        return setDirectionalLightOverride(light);
    }
    std::expected<void, ar::core::Error>
    setDirectionalLightOverride(const std::optional<ar::render::DirectionalLight>& light) override {
        if (!light.has_value()) {
            auto res = commandResult(s.applyDirectionalLight(std::nullopt));
            if (!res) {
                return std::unexpected(std::move(res.error()));
            }
            return {};
        }
        return commandResult(s.setDirectionalLight(
            ar::scene::DirectionalLight{
                light->direction, light->color, light->intensity, light->castShadows}));
    }
    std::optional<ar::runtime::SceneNodeDetails> findSceneNode(std::uint64_t id) const override {
        return s.findSceneNode(id);
    }
    std::optional<ar::runtime::MaterialSnapshot> findNodeMaterial(std::uint64_t id) const override {
        return s.findNodeMaterial(id);
    }
    std::expected<ar::runtime::MaterialSnapshot, ar::core::Error>
    updateNodeMaterial(const ar::runtime::MaterialEditRequest& r) override {
        return commandResult(s.updateNodeMaterial(r));
    }
    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    updateNodeLight(const ar::runtime::LightEditRequest& r) override {
        return commandResult(s.updateNodeLight(r));
    }
    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    updateNodeTransform(const ar::runtime::TransformEditRequest& r) override {
        return commandResult(s.updateNodeTransform(r));
    }
    std::expected<void, ar::core::Error>
    setNodeVisibility(std::uint64_t id, bool v, bool c) override {
        return commandResult(s.setNodeVisibility(id, v, c));
    }
    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    renameNode(std::uint64_t id, std::string_view n) override {
        return commandResult(s.renameNode(id, std::string(n)));
    }
    std::expected<void, ar::core::Error> setNodeParent(
        std::uint64_t id,
        std::uint64_t parent,
        ar::scene::ReparentMode mode,
        std::optional<ar::scene::Transform> t = std::nullopt) override {
        return commandResult(s.setNodeParent(id, parent, mode, {}, t));
    }
    std::expected<std::optional<ar::runtime::SceneNodeDetails>, ar::core::Error> pollMeshSpawn(
        std::uint64_t& ticket,
        const fs::path& path,
        std::string_view n,
        const ar::scene::Transform& t,
        ar::runtime::SceneSubtreeSnapshot* snapshot = nullptr) override {
        if (ticket == 0u) {
            auto start = commandResult(s.requestMeshPrefetch(path));
            if (!start) {
                return std::unexpected(start.error());
            }
            ticket = *start;
            return std::optional<ar::runtime::SceneNodeDetails>{};
        }
        return commandResult(
            s.pollSpawnMeshNode(ticket, std::string(n), t, ar::scene::kNoParent, {}, snapshot));
    }
    void cancelMeshSpawn(std::uint64_t ticket) override {
        s.cancelMeshPrefetch(ticket);
    }
    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error> spawnLightNode(
        const ar::scene::LocalLight& light,
        std::string_view n,
        const ar::scene::Transform& t,
        std::uint64_t parentId = ar::scene::kNoParent,
        ar::runtime::SceneSubtreeSnapshot* snapshot = nullptr) override {
        return commandResult(s.spawnLightNode(light, std::string(n), t, parentId, {}, snapshot));
    }
    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error> duplicateNode(
        std::uint64_t id, ar::runtime::SceneSubtreeSnapshot* snapshot = nullptr) override {
        return commandResult(s.duplicateNode(id, {}, snapshot));
    }
    std::expected<void, ar::core::Error> removeNode(std::uint64_t id) override {
        return commandResult(s.removeNode(id));
    }
    std::optional<ar::runtime::SceneSubtreeSnapshot>
    captureSubtreeSnapshot(std::uint64_t id) const override {
        return s.captureSubtreeSnapshot(id);
    }
    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    restoreSubtreeSnapshot(const ar::runtime::SceneSubtreeSnapshot& v) override {
        return commandResult(s.restoreSubtreeSnapshot(v));
    }

private:
    ar::runtime::StaticSceneSession& s;
};
} // namespace

TEST_CASE(
    "EditorInputRouter arbitrates Scene View RMB roam, focus loss, text/menu gates, F11, and CLI "
    "modes",
    "[editor-input-routing]") {
    using ar::app::EditorInputFrame;
    using ar::app::EditorInputRouter;
    using ar::platform::CursorMode;

    SECTION(
        "RMB roam starts only inside Scene View, persists when dragging outside, and drops "
        "first post-restore cursor delta") {
        EditorInputRouter router(false);

        // Clicking RMB outside Scene View (e.g., over Hierarchy) does not start camera roam.
        EditorInputFrame outsidePress{};
        outsidePress.sceneViewHovered = false;
        outsidePress.sceneViewAvailable = true;
        outsidePress.rmbDown = true;
        outsidePress.rawCursorDeltaX = 12.0;
        const auto d0 = router.step(outsidePress);
        CHECK_FALSE(d0.cameraRoamActive);
        CHECK(d0.desiredCursorMode == CursorMode::Normal);
        CHECK(d0.captureMouseForUi);
        CHECK(d0.captureKeyboardForUi);
        CHECK(d0.cameraCursorDeltaX == 0.0);

        // Release RMB outside first so next press is a clean rising edge inside Scene View.
        EditorInputFrame releaseOutside{};
        releaseOutside.sceneViewHovered = true;
        releaseOutside.sceneViewAvailable = true;
        releaseOutside.rmbDown = false;
        static_cast<void>(router.step(releaseOutside));

        // Pressing RMB inside Scene View enters roam and drops rising-edge delta.
        EditorInputFrame startRoam{};
        startRoam.sceneViewHovered = true;
        startRoam.sceneViewAvailable = true;
        startRoam.rmbDown = true;
        startRoam.rawCursorDeltaX = 50.0;
        startRoam.rawCursorDeltaY = -30.0;
        const auto d1 = router.step(startRoam);
        CHECK(d1.cameraRoamActive);
        CHECK(d1.desiredCursorMode == CursorMode::Disabled);
        CHECK_FALSE(d1.captureMouseForUi);
        CHECK_FALSE(d1.captureKeyboardForUi);
        CHECK(d1.allowCameraMovement);
        CHECK(d1.discardFirstCursorDelta);
        CHECK(d1.cameraCursorDeltaX == 0.0);
        CHECK(d1.cameraCursorDeltaY == 0.0);

        // Dragging cursor outside Scene View panel while holding RMB stays in roam with no jump.
        EditorInputFrame dragOutside{};
        dragOutside.sceneViewHovered = false;
        dragOutside.sceneViewAvailable = true;
        dragOutside.rmbDown = true;
        dragOutside.rawCursorDeltaX = 18.5;
        dragOutside.rawCursorDeltaY = -7.25;
        dragOutside.rawScrollDeltaY = 1.0;
        const auto d2 = router.step(dragOutside);
        CHECK(d2.cameraRoamActive);
        CHECK(d2.desiredCursorMode == CursorMode::Disabled);
        CHECK_FALSE(d2.captureMouseForUi);
        CHECK_FALSE(d2.captureKeyboardForUi);
        CHECK_FALSE(d2.discardFirstCursorDelta);
        CHECK(d2.cameraCursorDeltaX == Catch::Approx(18.5));
        CHECK(d2.cameraCursorDeltaY == Catch::Approx(-7.25));
        CHECK(d2.cameraScrollDeltaY == Catch::Approx(1.0));

        // Releasing RMB exits roam, restores CursorMode::Normal, and discards deltas on exit frame.
        EditorInputFrame releaseRmb{};
        releaseRmb.sceneViewHovered = true;
        releaseRmb.sceneViewAvailable = true;
        releaseRmb.rmbDown = false;
        releaseRmb.rawCursorDeltaX = 95.0;
        releaseRmb.rawCursorDeltaY = 44.0;
        const auto d3 = router.step(releaseRmb);
        CHECK_FALSE(d3.cameraRoamActive);
        CHECK(d3.desiredCursorMode == CursorMode::Normal);
        CHECK(d3.discardFirstCursorDelta);
        CHECK(d3.cameraCursorDeltaX == 0.0);
        CHECK(d3.cameraCursorDeltaY == 0.0);

        // First active frame after cursor restore also discards OS cursor-warp delta.
        EditorInputFrame postRestore{};
        postRestore.sceneViewHovered = true;
        postRestore.sceneViewAvailable = true;
        postRestore.rmbDown = false;
        postRestore.rawCursorDeltaX = 410.0;
        postRestore.rawCursorDeltaY = -220.0;
        const auto d4 = router.step(postRestore);
        CHECK_FALSE(d4.cameraRoamActive);
        CHECK(d4.discardFirstCursorDelta);
        CHECK(d4.cameraCursorDeltaX == 0.0);
        CHECK(d4.cameraCursorDeltaY == 0.0);

        // Subsequent normal frame has cleared the baseline-reset latch.
        EditorInputFrame steady{};
        steady.sceneViewHovered = true;
        steady.sceneViewAvailable = true;
        const auto d5 = router.step(steady);
        CHECK_FALSE(d5.discardFirstCursorDelta);
    }

    SECTION("Alt-Tab focus loss and hidden window restore cursor and discard regain jump") {
        EditorInputRouter router(false);

        EditorInputFrame enter{};
        enter.sceneViewHovered = true;
        enter.sceneViewAvailable = true;
        enter.rmbDown = true;
        REQUIRE(router.step(enter).cameraRoamActive);

        // Focus lost (Alt-Tab): immediately exit roam and restore cursor.
        EditorInputFrame unfocused{};
        unfocused.windowFocused = false;
        unfocused.rmbDown = true;
        unfocused.rawCursorDeltaX = 300.0;
        const auto lost = router.step(unfocused);
        CHECK_FALSE(lost.cameraRoamActive);
        CHECK(lost.desiredCursorMode == CursorMode::Normal);
        CHECK_FALSE(lost.allowCameraMovement);
        CHECK(lost.discardFirstCursorDelta);
        CHECK(lost.cameraCursorDeltaX == 0.0);

        // Staying unfocused keeps the post-restore baseline discard latch armed.
        const auto stillUnfocused = router.step(unfocused);
        CHECK(stillUnfocused.discardFirstCursorDelta);

        // Focus returns with a large OS jump: discarded on first active frame.
        EditorInputFrame regained{};
        regained.windowFocused = true;
        regained.sceneViewHovered = true;
        regained.sceneViewAvailable = true;
        regained.rmbDown = false;
        regained.rawCursorDeltaX = 640.0;
        regained.rawCursorDeltaY = -360.0;
        const auto back = router.step(regained);
        CHECK(back.discardFirstCursorDelta);
        CHECK(back.cameraCursorDeltaX == 0.0);
        CHECK(back.cameraCursorDeltaY == 0.0);

        // Re-enter roam then hide window -> exits roam and restores cursor.
        REQUIRE(router.step(enter).cameraRoamActive);
        EditorInputFrame hidden{};
        hidden.windowVisible = false;
        hidden.rmbDown = true;
        const auto hid = router.step(hidden);
        CHECK_FALSE(hid.cameraRoamActive);
        CHECK(hid.desiredCursorMode == CursorMode::Normal);
        CHECK(hid.discardFirstCursorDelta);
    }

    SECTION("text input, open menu, and gizmo block WASD/QE, roam, and F11 shortcuts") {
        EditorInputRouter router(false);

        EditorInputFrame textTyping{};
        textTyping.sceneViewHovered = true;
        textTyping.sceneViewAvailable = true;
        textTyping.uiWantTextInput = true;
        textTyping.rmbDown = true;
        textTyping.f11Pressed = true;
        const auto dText = router.step(textTyping);
        CHECK_FALSE(dText.cameraRoamActive);
        CHECK_FALSE(dText.allowCameraMovement);
        CHECK_FALSE(dText.allowShortcuts);
        CHECK(dText.captureKeyboardForUi);
        CHECK_FALSE(dText.modeToggledThisFrame);
        CHECK_FALSE(dText.pureViewportMode);

        EditorInputFrame menuOpen{};
        menuOpen.sceneViewHovered = true;
        menuOpen.sceneViewAvailable = true;
        menuOpen.menuOpen = true;
        menuOpen.f11Pressed = true;
        const auto dMenu = router.step(menuOpen);
        CHECK_FALSE(dMenu.allowCameraMovement);
        CHECK_FALSE(dMenu.allowShortcuts);
        CHECK(dMenu.captureKeyboardForUi);
        CHECK_FALSE(dMenu.modeToggledThisFrame);

        EditorInputFrame gizmoDrag{};
        gizmoDrag.sceneViewHovered = true;
        gizmoDrag.sceneViewAvailable = true;
        gizmoDrag.gizmoActive = true;
        gizmoDrag.rmbDown = true;
        const auto dGizmo = router.step(gizmoDrag);
        CHECK_FALSE(dGizmo.cameraRoamActive);
        CHECK(dGizmo.captureMouseForUi);
    }

    SECTION("F11 toggles pure viewport mode in router and preserves EditorShell layout") {
        ar::app::EditorShellConfig cfg{};
        cfg.initialPureViewport = false;
        ar::app::EditorShell shell(cfg);
        static_cast<void>(shell.buildFontAtlas());

        ar::app::EditorFrameInput frame{};
        frame.windowInput = makeSteadyWindowInput();
        // Frame 1 initializes the DockBuilder split; frame 2 settles docked panel geometries.
        static_cast<void>(shell.tick(frame));
        const auto workbenchSteady = shell.tick(frame);
        CHECK_FALSE(workbenchSteady.pureViewportMode);
        CHECK_FALSE(workbenchSteady.drawList.commands.empty());
        CHECK(workbenchSteady.requestedViewport.width > 100u);
        CHECK(workbenchSteady.requestedViewport.width < 1280u);
        CHECK(workbenchSteady.requestedViewport.height > 100u);
        CHECK(workbenchSteady.requestedViewport.height < 720u);

        // Press F11 -> enter Pure Viewport (no overlay draw commands).
        frame.windowInput = makeSteadyWindowInput();
        frame.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                ar::platform::UiInputEvent::Kind::Key,
                ar::platform::KeyCode::F11,
                ar::platform::MouseButton::Left,
                true});
        const auto pureFrame = shell.tick(frame);
        CHECK(pureFrame.pureViewportMode);
        CHECK(pureFrame.modeChanged);
        CHECK(pureFrame.drawList.commands.empty());

        // Press F11 again -> return to Workbench with layout preserved.
        frame.windowInput = makeSteadyWindowInput();
        frame.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                ar::platform::UiInputEvent::Kind::Key,
                ar::platform::KeyCode::F11,
                ar::platform::MouseButton::Left,
                true});
        const auto restored = shell.tick(frame);
        CHECK_FALSE(restored.pureViewportMode);
        CHECK(restored.modeChanged);
        CHECK_FALSE(restored.drawList.commands.empty());
        CHECK(restored.requestedViewport.width == workbenchSteady.requestedViewport.width);
        CHECK(restored.requestedViewport.height == workbenchSteady.requestedViewport.height);
    }

    SECTION(
        "CLI mode selection separates zero-arg workbench, --pure-viewport, and automated runs") {
        const ar::app::AppPaths paths{
            fs::path(u8"C:/ar-app/shaders"),
            fs::path(u8"C:/ar-app/content"),
            fs::path(u8"C:/ar-app/presets"),
            fs::path(u8"C:/ar-app/output"),
        };

        const auto zeroArg = parseArgs({}, paths);
        REQUIRE(zeroArg.has_value());
        CHECK_FALSE(zeroArg->pureViewport);
        CHECK(
            ar::app::resolveStartupDisplayMode(*zeroArg) ==
            ar::app::StartupDisplayMode::EditorWorkbench);

        const auto pureArg = parseArgs({L"--pure-viewport"}, paths);
        REQUIRE(pureArg.has_value());
        CHECK(pureArg->pureViewport);
        CHECK(
            ar::app::resolveStartupDisplayMode(*pureArg) ==
            ar::app::StartupDisplayMode::PureViewport);

        const auto hiddenArg = parseArgs({L"--hidden", L"--frames", L"2"}, paths);
        REQUIRE(hiddenArg.has_value());
        CHECK(
            ar::app::resolveStartupDisplayMode(*hiddenArg) ==
            ar::app::StartupDisplayMode::DirectAutomated);

        const auto shotArg = parseArgs({L"--screenshot", L"out.png", L"--frames", L"2"}, paths);
        REQUIRE(shotArg.has_value());
        CHECK(
            ar::app::resolveStartupDisplayMode(*shotArg) ==
            ar::app::StartupDisplayMode::DirectAutomated);

        const auto benchArg = parseArgs({L"--benchmark", L"bench.json"}, paths);
        REQUIRE(benchArg.has_value());
        CHECK(
            ar::app::resolveStartupDisplayMode(*benchArg) ==
            ar::app::StartupDisplayMode::DirectAutomated);

        CHECK_FALSE(parseArgs({L"--benchmark", L"bench.json", L"--pure-viewport"}, paths));
        CHECK(ar::app::launchUsageText().find("--pure-viewport") != std::string_view::npos);
    }
}

TEST_CASE(
    "SceneOutline caching, duplicate-name selection, UTF-8 safety, preferences recovery, fonts, "
    "and ConsoleBuffer behave deterministically",
    "[editor-layout-and-selection]") {
    const TempDir temp(testOutputRoot(), "editor-layout");
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const fs::path showroomAssets = showroomDir / "assets";

    SECTION(
        "SceneOutline rebuilds only on revision/generation change and distinguishes duplicate "
        "Chinese names by stable ID") {
        const fs::path sceneA = temp.path / "scene_a.json";
        const fs::path sceneB = temp.path / "scene_b.json";
        const std::string dupName = reinterpret_cast<const char*>(u8"重复球体");
        const std::string rootName = reinterpret_cast<const char*>(u8"中文场景根节点");
        const std::string altName = reinterpret_cast<const char*>(u8"新场景节点");

        const nlohmann::json jsonA = {
            {"version", 2},
            {"camera",
             {{"position", {0.0, 2.0, 6.0}},
              {"orientation", {0.0, 0.0, 0.0, 1.0}},
              {"fov_y", 0.7853982},
              {"near", 0.1},
              {"far", 100.0}}},
            {"objects",
             {
                 {{"id", 1},
                  {"name", rootName},
                  {"position", {0.0, 0.0, 0.0}},
                  {"rotation", {0.0, 0.0, 0.0, 1.0}},
                  {"scale", {1.0, 1.0, 1.0}}},
                 {{"id", 10},
                  {"parent", 1},
                  {"name", dupName},
                  {"asset", "roughness_0.gltf"},
                  {"visible", true},
                  {"cast_shadows", true},
                  {"position", {-1.5, 0.0, 0.0}},
                  {"rotation", {0.0, 0.0, 0.0, 1.0}},
                  {"scale", {1.0, 1.0, 1.0}}},
                 {{"id", 20},
                  {"parent", 1},
                  {"name", dupName},
                  {"asset", "metallic_4.gltf"},
                  {"visible", true},
                  {"cast_shadows", false},
                  {"position", {1.5, 0.0, 0.0}},
                  {"rotation", {0.0, 0.0, 0.0, 1.0}},
                  {"scale", {1.0, 1.0, 1.0}}},
             }},
        };
        const nlohmann::json jsonB = {
            {"version", 2},
            {"camera", jsonA["camera"]},
            {"objects",
             {
                 {{"id", 10},
                  {"name", altName},
                  {"asset", "floor.gltf"},
                  {"visible", true},
                  {"cast_shadows", true},
                  {"position", {0.0, 1.0, 0.0}},
                  {"rotation", {0.0, 0.0, 0.0, 1.0}},
                  {"scale", {1.0, 1.0, 1.0}}},
             }},
        };
        {
            std::ofstream outA(sceneA, std::ios::binary);
            outA << jsonA.dump(2);
            REQUIRE(outA.good());
            std::ofstream outB(sceneB, std::ios::binary);
            outB << jsonB.dump(2);
            REQUIRE(outB.good());
        }

        ar::runtime::StaticSceneSession session(showroomAssets, true);
        REQUIRE(session.open(sceneA).has_value());
        CHECK(session.sceneGeneration() == 1u);
        CHECK(session.revision() == 1u);

        const auto& outline1 = session.sceneOutline();
        CHECK(outline1.sceneGeneration == 1u);
        CHECK(outline1.revision == 1u);
        CHECK(outline1.nodes.size() == 3u);
        CHECK(session.sceneOutlineBuildCount() == 1u);

        // Steady frames must reuse the cached outline with zero rebuilds.
        for (int i = 0; i < 5; ++i) {
            CHECK(&session.sceneOutline() == &outline1);
        }
        CHECK(session.sceneOutlineBuildCount() == 1u);
        const ar::runtime::SceneOutline outline1Snap = outline1;

        // Duplicate-named nodes remain uniquely addressable by stable uint64_t ID.
        const auto node10 = session.findSceneNode(10u);
        const auto node20 = session.findSceneNode(20u);
        REQUIRE(node10.has_value());
        REQUIRE(node20.has_value());
        CHECK(node10->name == dupName);
        CHECK(node20->name == dupName);
        CHECK(node10->position[0] == Catch::Approx(-1.5F));
        CHECK(node20->position[0] == Catch::Approx(1.5F));
        CHECK(node10->castShadows);
        CHECK_FALSE(node20->castShadows);

        ar::app::EditorSelection sel{outline1.sceneGeneration, 20u};
        CHECK_FALSE(ar::app::reconcileSelection(sel, outline1));
        CHECK(sel.objectId == 20u);

        // Editing a node bumps revision and triggers exactly one outline rebuild.
        REQUIRE(session.setNodeVisibility(20u, false, true).has_value());
        CHECK(session.sceneGeneration() == 1u);
        CHECK(session.revision() == 2u);
        const auto& outline2 = session.sceneOutline();
        CHECK(session.sceneOutlineBuildCount() == 2u);
        CHECK(outline2.revision == 2u);
        const auto it20 =
            std::ranges::find_if(outline2.nodes, [](const auto& n) { return n.id == 20u; });
        REQUIRE(it20 != outline2.nodes.end());
        CHECK_FALSE(it20->visible);
        CHECK(it20->castShadows);
        // Same scene generation keeps selection valid.
        CHECK_FALSE(ar::app::reconcileSelection(sel, outline2));
        const ar::runtime::SceneOutline outline2Snap = outline2;

        // Material parameter and transform edits advance session.revision() without invalidating
        // SceneOutline or triggering Hierarchy tree rebuilds.
        const auto mat20Before = session.findNodeMaterial(20u);
        REQUIRE(mat20Before.has_value());
        ar::runtime::MaterialEditRequest matEdit{
            mat20Before->sceneGeneration,
            20u,
            mat20Before->materialId,
            ar::runtime::MaterialEditScope::SharedMaterial,
            mat20Before->parameters};
        matEdit.parameters.roughnessFactor = 0.25F;
        REQUIRE(session.updateNodeMaterial(matEdit).has_value());
        CHECK(session.revision() == 3u);
        CHECK(session.findNodeMaterial(20u)->parameters.roughnessFactor == Catch::Approx(0.25F));
        CHECK(session.sceneOutlineBuildCount() == 2u);
        CHECK(session.sceneOutline().revision == 2u);
        CHECK(&session.sceneOutline() == &outline2);

        ar::scene::Transform moved20{};
        moved20.position = {2.5F, 0.F, 0.F};
        REQUIRE(session.setNodeTransform(20u, moved20).has_value());
        CHECK(session.revision() == 4u);
        CHECK(session.sceneOutlineBuildCount() == 2u);
        CHECK(session.sceneOutline().revision == 2u);
        const ar::runtime::SceneOutline outlineAfterNonStructuralEditSnap = session.sceneOutline();

        // Reopening a different scene increments sceneGeneration and invalidates stale selection,
        // even if the new scene happens to contain an identical numeric ID (10).
        ar::app::EditorSelection selId10{outline2.sceneGeneration, 10u};
        REQUIRE(session.open(sceneB).has_value());
        CHECK(session.sceneGeneration() == 2u);
        CHECK(session.revision() == 1u);
        const auto& outlineB = session.sceneOutline();
        CHECK(session.sceneOutlineBuildCount() == 3u);
        CHECK(outlineB.sceneGeneration == 2u);
        CHECK(ar::app::reconcileSelection(selId10, outlineB));
        CHECK_FALSE(selId10.valid());
        const ar::runtime::SceneOutline outlineBSnap = outlineB;

        // EditorShell Hierarchy tree index caches by (sceneGeneration, revision) so steady frames
        // and non-structural material/transform edits never rebuild adjacency maps.
        ar::app::EditorShellConfig shellCfg{};
        shellCfg.storageDirectory = temp.path / "tree-cache-shell";
        ar::app::EditorShell shell(shellCfg);
        static_cast<void>(shell.buildFontAtlas());
        ar::app::EditorFrameInput fi{};
        fi.windowInput = makeSteadyWindowInput(1280, 720);
        fi.outline = &outline1Snap;
        static_cast<void>(shell.tick(fi));
        CHECK(shell.hierarchyTreeBuildCount() == 1u);
        for (int i = 0; i < 4; ++i) {
            static_cast<void>(shell.tick(fi));
        }
        CHECK(shell.hierarchyTreeBuildCount() == 1u);
        fi.outline = &outline2Snap;
        static_cast<void>(shell.tick(fi));
        CHECK(shell.hierarchyTreeBuildCount() == 2u);
        fi.outline = &outlineAfterNonStructuralEditSnap;
        static_cast<void>(shell.tick(fi));
        CHECK(shell.hierarchyTreeBuildCount() == 2u);
        fi.outline = &outlineBSnap;
        static_cast<void>(shell.tick(fi));
        CHECK(shell.hierarchyTreeBuildCount() == 3u);
    }

    SECTION(
        "UTF-8 sanitization handles Chinese text, corrupt bytes, control chars, and truncation") {
        const std::string chinese = reinterpret_cast<const char*>(u8"展示室/金属球_测试");
        CHECK(ar::app::sanitizeDisplayUtf8(chinese, 64u) == chinese);

        std::string broken = "abc";
        broken.push_back(static_cast<char>(0xFF));
        broken.push_back(static_cast<char>(0xFE));
        broken.push_back('\n');
        broken += "ok";
        const std::string cleaned = ar::app::sanitizeDisplayUtf8(broken, 64u);
        CHECK(isValidUtf8(cleaned));
        CHECK(cleaned == "abc?? ok");

        // Truncation of multi-byte UTF-8 must stay on valid codepoint boundaries.
        const std::string longChinese =
            reinterpret_cast<const char*>(u8"一二三四五六七八九十甲乙丙丁");
        const std::string clipped = ar::app::sanitizeDisplayUtf8(longChinese, 14u);
        CHECK(clipped.size() <= 14u);
        CHECK(clipped.ends_with("..."));
        CHECK(isValidUtf8(clipped));
    }

    SECTION("Preferences and layout ini recover safely from corruption and unwritable paths") {
        const fs::path prefsFile = temp.path / "editor_prefs.json";
        ar::app::EditorPreferences custom{};
        custom.pureViewport = true;
        custom.panels.console = false;
        custom.panels.hierarchy = true;
        custom.presetFilename = "custom_preset.json";
        REQUIRE(ar::app::saveEditorPreferences(prefsFile, custom).has_value());

        const auto reloaded = ar::app::loadEditorPreferences(prefsFile);
        CHECK(reloaded.loadedFromFile);
        CHECK(reloaded.warning.empty());
        CHECK(reloaded.preferences == custom);

        // Corrupt JSON falls back to factory defaults with warning.
        {
            std::ofstream out(prefsFile, std::ios::binary | std::ios::trunc);
            out << "{corrupt_json";
            REQUIRE(out.good());
        }
        const auto recovered = ar::app::loadEditorPreferences(prefsFile);
        CHECK_FALSE(recovered.loadedFromFile);
        CHECK_FALSE(recovered.warning.empty());
        CHECK(recovered.preferences == ar::app::EditorPreferences{});

        // Unwritable target (directory path) fails gracefully without throwing.
        const fs::path dirAsTarget = temp.path / "unwritable_dir";
        fs::create_directories(dirAsTarget);
        CHECK_FALSE(ar::app::saveEditorPreferences(dirAsTarget, custom).has_value());

        // Corrupted layout ini falls back cleanly.
        const fs::path layoutFile = temp.path / "editor_layout.ini";
        {
            std::ofstream out(layoutFile, std::ios::binary | std::ios::trunc);
            out << "garbage without sections";
            REQUIRE(out.good());
        }
        const auto badIni = ar::app::loadLayoutIni(layoutFile);
        CHECK_FALSE(badIni.iniText.has_value());
        CHECK_FALSE(badIni.warning.empty());

        const std::string validIni = "[Window][Scene View]\nPos=10,10\nSize=640,360\n";
        REQUIRE(ar::app::saveLayoutIni(layoutFile, validIni).has_value());
        const auto okIni = ar::app::loadLayoutIni(layoutFile);
        REQUIRE(okIni.iniText.has_value());
        CHECK(*okIni.iniText == validIni);
    }

    SECTION("Font fallback handles missing candidates and atlas extent budget without failing") {
        // Default Windows font lookup succeeds (or cleanly falls back on headless images).
        {
            ar::app::EditorShell shell{};
            const auto built = shell.buildFontAtlas();
            CHECK(built.atlas.width > 0u);
            CHECK(built.atlas.height > 0u);
            CHECK(built.atlas.width <= 4096u);
            CHECK(built.atlas.height <= 4096u);
            CHECK(built.atlas.rgba.size() == built.atlas.width * built.atlas.height * 4u);
        }
        // Missing font paths fall back to built-in default font.
        {
            ar::app::EditorShellConfig cfg{};
            cfg.fontCandidates = {temp.path / "missing_font_1.ttf", temp.path / "missing_2.ttc"};
            ar::app::EditorShell shell(cfg);
            const auto built = shell.buildFontAtlas();
            CHECK(built.info.fallbackToBuiltin);
            CHECK_FALSE(built.info.reason.empty());
            CHECK(built.atlas.width > 0u);
            CHECK(built.atlas.height > 0u);
        }
        // Tight atlas budget forces safe fallback to built-in default font.
        {
            ar::app::EditorShellConfig cfg{};
            cfg.maxAtlasExtent = 64u;
            ar::app::EditorShell shell(cfg);
            const auto built = shell.buildFontAtlas();
            CHECK(built.info.fallbackToBuiltin);
            CHECK(built.atlas.width > 0u);
            CHECK(built.atlas.height > 0u);
        }
    }

    SECTION("Flower large-viewport default layout proportions and modifier shortcuts") {
        struct Case {
            std::int32_t width;
            std::int32_t height;
            float minViewportWidth;
            bool expectConsoleCollapsed;
        };
        constexpr std::array<Case, 3> kCases{{
            {2560, 1440, 1800.F, false},
            {1920, 1080, 1340.F, false},
            {1280, 720, 880.F, true},
        }};
        for (const auto& c : kCases) {
            ar::app::EditorShellConfig cfg{};
            cfg.storageDirectory =
                temp.path / ("layout-" + std::to_string(c.width) + "x" + std::to_string(c.height));
            ar::app::EditorShell shell(cfg);
            static_cast<void>(shell.buildFontAtlas());
            ar::app::EditorFrameInput fi{};
            fi.windowInput = makeSteadyWindowInput(c.width, c.height);
            fi.viewport.available = true;
            fi.viewport.width = static_cast<std::uint32_t>(c.width);
            fi.viewport.height = static_cast<std::uint32_t>(c.height);
            fi.viewport.texture = ar::render::OverlayTextureId{1u, 1u};
            ar::app::EditorFrameActions acts{};
            for (int frame = 0; frame < 3; ++frame) {
                acts = shell.tick(fi);
            }
            CHECK(acts.sceneViewRect.width >= c.minViewportWidth);
            CHECK(acts.sceneViewRect.width / static_cast<float>(c.width) >= 0.70F);
            CHECK(shell.panelVisibility().renderSettings);
            CHECK_FALSE(shell.panelVisibility().rendererInfo);
            CHECK(shell.panelVisibility().profilerOverlay);
            CHECK(shell.panelVisibility().console == !c.expectConsoleCollapsed);
        }

        // Modifier bit alone (without prior LeftCtrl press) triggers Ctrl+S save shortcut.
        {
            ar::app::EditorShellConfig cfg{};
            cfg.storageDirectory = temp.path / "shortcut-mods";
            ar::app::EditorShell shell(cfg);
            static_cast<void>(shell.buildFontAtlas());
            ar::app::EditorFrameInput fi{};
            fi.windowInput = makeSteadyWindowInput(1280, 720);
            static_cast<void>(shell.tick(fi));

            ar::platform::UiInputEvent saveKey{};
            saveKey.kind = ar::platform::UiInputEvent::Kind::Key;
            saveKey.key = ar::platform::KeyCode::S;
            saveKey.pressed = true;
            saveKey.modifiers = ar::platform::kKeyModCtrl;
            fi.windowInput.uiEvents.push_back(saveKey);
            const auto acts = shell.tick(fi);
            CHECK(acts.requestSaveScene);
        }

        // B-01 / B-02 / B-05 / B-07 targeted editor regressions.
        {
            // B-05: DeferredLighting pass label jumps to Sun & Sky; shadowsSupported == false
            // disables ShadowDepth & SDSM debug views and resolves active mode back to Lit.
            CHECK(
                ar::app::effectPageForPassLabel("DeferredLighting") ==
                ar::app::EffectPageId::SunAndSky);
            {
                ar::app::EditorFrameInput noShInput{};
                noShInput.shadowsSupported = false;
                noShInput.activeLight.castShadows = true;
                noShInput.activeShadowSettings.mode = ar::render::DirectionalShadowMode::Csm;
                noShInput.activeShadowSettings.splitMode =
                    ar::render::ShadowSplitMode::AdaptiveRange;
                noShInput.activeViewMode = ar::runtime::DebugViewMode::ShadowDepth;
                CHECK_FALSE(
                    ar::app::evaluateViewModeAvailability(
                        ar::app::ViewModeId::ShadowDepth, noShInput)
                        .available);
                CHECK_FALSE(
                    ar::app::evaluateViewModeAvailability(
                        ar::app::ViewModeId::SdsmTexelDensity, noShInput)
                        .available);
                CHECK(ar::app::resolveActiveViewMode(noShInput) == ar::app::ViewModeId::Lit);
            }

            // B-02: Same-frame edits across GTAO, TAA, Sharpen, Bloom, HZB, and SDSM preserve both
            // parameter edits and debug-view changes without overwriting each other.
            {
                ar::app::EditorFrameInput fi{};
                fi.shadowsSupported = true;
                fi.activeLight.castShadows = true;
                fi.hzbSupport.supported = true;
                fi.sharpenSupport.supported = true;
                fi.gtaoTemporalSupport.supported = true;
                fi.activePostProcess.gtao.enabled = true;
                fi.activePostProcess.gtao.strength = 1.0F;
                fi.activePostProcess.aaMode = ar::render::AntiAliasingMode::Taa;
                fi.activePostProcess.sharpen.mode = ar::render::SharpenMode::Cas;
                fi.activePostProcess.sharpen.strength = 0.5F;
                fi.activePostProcess.bloom.enabled = true;
                fi.activeShadowSettings.mode = ar::render::DirectionalShadowMode::Csm;
                fi.activeShadowSettings.splitMode = ar::render::ShadowSplitMode::AdaptiveRange;

                ar::app::EditorFrameActions act{};
                ar::app::ensurePostProcessEdit(fi, act).gtao.radiusMeters = 2.25F;
                ar::app::ensurePostProcessEdit(fi, act).bloom.intensity = 0.85F;
                ar::app::ensurePostProcessEdit(fi, act).taa.varianceGamma = 1.75F;
                ar::app::ensurePostProcessEdit(fi, act).sharpen.strength = 0.72F;
                REQUIRE(ar::app::applyViewModeSelection(ar::app::ViewModeId::GtaoRaw, fi, act));
                REQUIRE(act.requestedPostProcess.has_value());
                CHECK(act.requestedPostProcess->gtao.radiusMeters == Catch::Approx(2.25F));
                CHECK(act.requestedPostProcess->bloom.intensity == Catch::Approx(0.85F));
                CHECK(act.requestedPostProcess->taa.varianceGamma == Catch::Approx(1.75F));
                CHECK(act.requestedPostProcess->sharpen.strength == Catch::Approx(0.72F));
                CHECK(act.requestedPostProcess->gtao.debugView == ar::render::GtaoDebugView::RawAo);

                // Cross-domain: HZB inspectedInstanceIndex > 255 + SDSM debug view in same frame.
                ar::app::ensureHzbEdit(fi, act).inspectedInstanceIndex = 412u;
                ar::app::ensureShadowEdit(fi, act).adaptiveRangePadding = 0.12F;
                REQUIRE(
                    ar::app::applyViewModeSelection(
                        ar::app::ViewModeId::SdsmTexelDensity, fi, act));
                REQUIRE(act.requestedHzbSettings.has_value());
                REQUIRE(act.requestedShadowSettings.has_value());
                CHECK(act.requestedHzbSettings->inspectedInstanceIndex == 412u);
                CHECK(act.requestedShadowSettings->adaptiveRangePadding == Catch::Approx(0.12F));
                CHECK(
                    act.requestedShadowSettings->debugView ==
                    ar::render::ShadowDebugView::TexelDensity);
            }

            // B-07: Repeated F11 key-repeat events do not rapidly bounce Pure Viewport mode,
            // and entering Pure Viewport clears any active gizmo drag so roaming is never stuck.
            {
                ar::app::EditorShellConfig cfg{};
                cfg.storageDirectory = temp.path / "f11-repeat";
                ar::app::EditorShell shell(cfg);
                static_cast<void>(shell.buildFontAtlas());
                ar::app::EditorFrameInput fi{};
                fi.windowInput = makeSteadyWindowInput(1280, 720);
                fi.viewport.available = true;
                fi.viewport.width = 1280u;
                fi.viewport.height = 720u;
                fi.viewport.texture = ar::render::OverlayTextureId{1u, 1u};
                static_cast<void>(shell.tick(fi));

                ar::platform::UiInputEvent f11Rep{};
                f11Rep.kind = ar::platform::UiInputEvent::Kind::Key;
                f11Rep.key = ar::platform::KeyCode::F11;
                f11Rep.pressed = true;
                f11Rep.repeat = true;
                fi.windowInput.uiEvents.push_back(f11Rep);
                const auto repActs = shell.tick(fi);
                CHECK_FALSE(repActs.pureViewportMode);
                CHECK_FALSE(repActs.modeChanged);

                fi.windowInput.uiEvents.clear();
                f11Rep.repeat = false;
                fi.windowInput.uiEvents.push_back(f11Rep);
                const auto toggleActs = shell.tick(fi);
                CHECK(toggleActs.pureViewportMode);
                CHECK(toggleActs.modeChanged);
            }

            // B-01: Real SceneViewPanel drag-drop path with Profiler HUD enabled (collapsed AND
            // expanded): dropping on open viewport spawns mesh; dropping over Profiler HUD is
            // blocked.
            {
                for (bool expanded : {false, true}) {
                    ar::app::EditorShellConfig cfg{};
                    cfg.storageDirectory = temp.path / (expanded ? "dnd-prof-exp" : "dnd-prof-col");
                    ar::app::EditorShell shell(cfg);
                    static_cast<void>(shell.buildFontAtlas());
                    auto vis = shell.panelVisibility();
                    vis.profilerOverlay = true;
                    vis.profilerExpanded = expanded;
                    shell.setPanelVisibility(vis);

                    ar::app::EditorFrameInput fi{};
                    fi.windowInput = makeSteadyWindowInput(1280, 720);
                    fi.viewport.available = true;
                    fi.viewport.width = 1280u;
                    fi.viewport.height = 720u;
                    fi.viewport.texture = ar::render::OverlayTextureId{1u, 1u};
                    ar::app::EditorFrameActions baseActs{};
                    for (int f = 0; f < 3; ++f) {
                        baseActs = shell.tick(fi);
                    }
                    REQUIRE(baseActs.sceneViewRect.width > 300.F);
                    REQUIRE(baseActs.sceneViewRect.height > 200.F);

                    // Verify real ImGui drag-drop source -> SceneViewPanel target path while
                    // Profiler HUD is visible in the top-left corner (both collapsed & expanded).
                    ImGuiIO& io = ImGui::GetIO();
                    io.DisplaySize = ImVec2(1280.F, 720.F);
                    io.DisplayFramebufferScale = ImVec2(1.F, 1.F);
                    io.DeltaTime = 1.0F / 60.F;
                    const auto runRealDragDrop = [&](const ImVec2& targetPos) {
                        ar::app::SceneViewPanel panel{};
                        ar::app::EditorPreferences prefs{};
                        prefs.panels.sceneView = true;
                        prefs.panels.profilerOverlay = true;
                        prefs.panels.profilerExpanded = expanded;
                        ar::app::EditorSelection sel{};
                        ar::app::CommandService cmds{};
                        ar::app::ConsoleBuffer console{};
                        ar::app::ContentBrowserPanel cb{};
                        ar::app::ThumbnailManager thumbs{};
                        std::filesystem::path lastRoot{};
                        bool thumbInv = false;
                        std::array<char, 128> presetBuf{};
                        ar::app::GizmoMode gMode = ar::app::GizmoMode::Translate;
                        std::optional<ar::app::GizmoDragState> gDrag{};
                        ar::app::RenderSettingsNavigation nav{};
                        bool stOk = true;
                        std::string stMsg{};
                        std::array<float, ar::app::kEditorTimingHistoryLength> cH{}, gH{};
                        double smDt = 1.0 / 60.0;
                        bool svHov = false;
                        ar::app::EditorPanelContext pctx{
                            prefs,     sel,   cmds,  console, cb,   thumbs, lastRoot, thumbInv,
                            presetBuf, gMode, gDrag, nav,     stOk, stMsg,  cH,       0u,
                            gH,        0u,    smDt,  1.F,     1.F,  false,  svHov};
                        const ImVec2 svPos(40.F, 40.F);
                        const ImVec2 svSize(920.F, 560.F);
                        ImVec2 srcBtnCenter(1080.F, 650.F);
                        const auto stepFrame = [&](ImVec2 mouse, bool down) {
                            io.AddMousePosEvent(mouse.x, mouse.y);
                            io.AddMouseButtonEvent(ImGuiMouseButton_Left, down);
                            ImGui::NewFrame();
                            ImGui::SetNextWindowPos(svPos);
                            ImGui::SetNextWindowSize(svSize);
                            ar::app::EditorFrameActions outActs{};
                            panel.onDraw(pctx, fi, outActs);
                            ImGui::SetNextWindowPos(ImVec2(1020.F, 610.F));
                            ImGui::SetNextWindowSize(ImVec2(160.F, 90.F));
                            ImGui::Begin("##dnd_test_src");
                            ImGui::Button("Mesh##src", ImVec2(120.F, 40.F));
                            const ImVec2 bMin = ImGui::GetItemRectMin();
                            const ImVec2 bMax = ImGui::GetItemRectMax();
                            srcBtnCenter =
                                ImVec2((bMin.x + bMax.x) * 0.5F, (bMin.y + bMax.y) * 0.5F);
                            if (ImGui::BeginDragDropSource()) {
                                const char asset[] = "assets/unit_box.gltf";
                                ImGui::SetDragDropPayload("AR_ASSET_MESH", asset, sizeof(asset));
                                ImGui::EndDragDropSource();
                            }
                            ImGui::End();
                            ImGui::Render();
                            return outActs;
                        };
                        static_cast<void>(stepFrame(srcBtnCenter, false));
                        static_cast<void>(stepFrame(srcBtnCenter, false));
                        static_cast<void>(stepFrame(srcBtnCenter, true));
                        static_cast<void>(
                            stepFrame(ImVec2(srcBtnCenter.x - 16.F, srcBtnCenter.y - 16.F), true));
                        static_cast<void>(stepFrame(targetPos, true));
                        return stepFrame(targetPos, false).requestedSpawnMesh;
                    };
                    const auto okDrop = runRealDragDrop(ImVec2(620.F, 360.F));
                    REQUIRE(okDrop.has_value());
                    CHECK(okDrop->assetRef == std::filesystem::path("assets/unit_box.gltf"));
                    const auto blockedHudDrop = runRealDragDrop(ImVec2(90.F, 120.F));
                    CHECK_FALSE(blockedHudDrop.has_value());
                }
            }
        }
    }

    SECTION("ConsoleBuffer merges incrementally by sequence, filters copies, and tracks drops") {
        ar::core::DiagnosticConfig diagCfg{};
        diagCfg.outputRoot = temp.path / "diag";
        diagCfg.runId = "console-ring-test";
        diagCfg.minLevel = ar::core::LogLevel::Debug;
        diagCfg.quota.memoryRingCapacity = 4u;
        ar::core::RunSummaryIdentity id{};
        id.buildId = "test-build";
        id.inputHash = "test-hash";
        id.configuration = "Debug";

        auto diag = ar::core::DiagnosticSession::create(diagCfg, id);
        REQUIRE(diag.has_value());

        for (int i = 0; i < 6; ++i) {
            ar::core::Event ev{};
            ev.level = (i % 2 == 0) ? ar::core::LogLevel::Info : ar::core::LogLevel::Warning;
            ev.module = "editor";
            ev.eventId = "test.event." + std::to_string(i);
            ev.message = (i == 5) ? "Validation warning spike" : ("Message #" + std::to_string(i));
            REQUIRE((*diag)->emit(ev).has_value());
        }

        ar::app::ConsoleBuffer console;
        const auto snap1 = (*diag)->recentEntries();
        CHECK(snap1.entries.size() == 4u);
        CHECK(snap1.droppedCount == 2u);
        CHECK(snap1.totalRecorded == 6u);

        console.merge(snap1);
        CHECK(console.entries().size() == 4u);
        CHECK(console.droppedCount() == 2u);
        const auto seqAfterSnap1 = console.lastSequence();

        // Re-merging identical snapshot must not duplicate entries.
        console.merge(snap1);
        CHECK(console.entries().size() == 4u);
        CHECK(console.lastSequence() == seqAfterSnap1);

        // Filter by level & text on lock-free local copy.
        ar::app::ConsoleFilter filter{};
        filter.showInfo = false;
        filter.searchText = "validation";
        const auto matches = console.filtered(filter);
        REQUIRE(matches.size() == 1u);
        CHECK(matches[0]->message == "Validation warning spike");

        // Clear UI view keeps lastSequence so older entries do not reappear, while new ones append.
        console.clearView();
        CHECK(console.entries().empty());
        console.merge(snap1);
        CHECK(console.entries().empty());

        ar::core::Event nextEv{};
        nextEv.level = ar::core::LogLevel::Error;
        nextEv.module = "rhi";
        nextEv.eventId = "test.error";
        nextEv.message = "Post-clear error";
        REQUIRE((*diag)->emit(nextEv).has_value());
        console.merge((*diag)->recentEntries());
        REQUIRE(console.entries().size() == 1u);
        CHECK(console.entries()[0].message == "Post-clear error");

        ar::core::RunSummaryInput summary{};
        summary.runId = diagCfg.runId;
        summary.identity = id;
        const auto ended = (*diag)->finish(summary);
        CHECK(ended.diagnosticsComplete);
    }
}

TEST_CASE(
    "EditorShell full 5-panel workbench renders across Set and Heap and toggles cleanly via F11",
    "[sample-editor-workbench]") {
    const TempDir temp(testOutputRoot(), "editor-workbench");
    const fs::path shaderDir(AR_TRIANGLE_DEPLOYED_SHADER_DIR);
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const fs::path scenePath = showroomDir / "scene.json";
    const fs::path assetRoot = showroomDir / "assets";

    bool supportsHeap = false;
    {
        ar::runtime::RuntimeConfig probe{};
        probe.mode = ar::runtime::QueryMode::Inspect;
        probe.query.loader = ar::rhi::SystemLoader{};
        probe.query.requestedApi = ar::rhi::makeApiVersion(1, 3);
        probe.query.device = ar::rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = temp.path / "probe";
        probe.diagnostics.runId = "heap-probe";
        auto probed = ar::runtime::RuntimeSession::start(probe);
        REQUIRE(probed.has_value());
        const auto& rep = (*probed)->report();
        supportsHeap = rep.loaderApi >= ar::rhi::kApiVersion1_4 &&
                       rep.deviceApi >= ar::rhi::kApiVersion1_4 &&
                       rep.descriptorHeap == ar::rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const auto envPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const ar::render::EnvironmentUpload envUpload{
        envPacked.diffuse, envPacked.specular, envPacked.brdf};
    const ar::runtime::TriangleShaders directShaders{
        readSpvWords(shaderDir / "gbuffer.vert.spv"),
        readSpvWords(shaderDir / "gbuffer_bindless.frag.spv")};
    const ar::runtime::StaticIndirectShaders indirectShaders{
        {readSpvWords(shaderDir / "static_indirect.vert.spv"),
         readSpvWords(shaderDir / "static_indirect.frag.spv")},
        readSpvWords(shaderDir / "static_indirect.comp.spv"),
        UINT32_MAX};
    const ar::runtime::ShadowMapConfig shadowCfg{
        readSpvWords(shaderDir / "shadow_direct.vert.spv"),
        readSpvWords(shaderDir / "shadow_indirect.vert.spv"),
        1024u};
    const ar::runtime::DeferredLighting deferredLighting{
        readSpvWords(shaderDir / "fullscreen.vert.spv"),
        readSpvWords(shaderDir / "deferred_ibl_shadow.frag.spv"),
        readSpvWords(shaderDir / "display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg};
    const ar::render::OverlayShaders overlayShaders{
        readSpvWords(shaderDir / "overlay.vert.spv"), readSpvWords(shaderDir / "overlay.frag.spv")};

    struct WorkbenchRunResult {
        ar::render::FrameScreenshot directBaseline;
        ar::render::FrameScreenshot workbenchShot;
        ar::render::FrameScreenshot f11PureShot;
        ar::render::FrameScreenshot postProcessShot;
        ar::render::ViewportRect sceneViewRect;
    };

    const auto runPath = [&](bool useHeap, const std::string& label) -> WorkbenchRunResult {
        ar::runtime::RuntimeConfig config{};
        config.mode =
            useHeap ? ar::runtime::QueryMode::RequireProduct : ar::runtime::QueryMode::Development;
        config.query.loader = ar::rhi::SystemLoader{};
        config.query.requestedApi =
            useHeap ? ar::rhi::kApiVersion1_4 : ar::rhi::makeApiVersion(1, 3);
        config.query.device = ar::rhi::ExplicitDeviceIndex{0};
        config.query.createGraphicsDevice = true;
        config.query.enableDescriptorHeap = useHeap;
        config.query.enableSetBinding = !useHeap;
        config.query.enableGBuffer = true;
        config.query.enableScreenshot = true;
        config.query.triangleShaders = directShaders;
        config.query.staticIndirect = indirectShaders;
        config.query.deferredLighting = deferredLighting;
        config.query.overlayShaders = overlayShaders;
        config.staticAssetRoot = assetRoot;
        config.window.emplace();
        config.window->width = 960;
        config.window->height = 540;
        config.window->title = "AR Engine Workbench Test";
        config.window->visible = false;
        config.diagnostics.outputRoot = temp.path / ("diag-" + label);
        config.diagnostics.runId = "workbench-" + label;

        auto started = ar::runtime::RuntimeSession::start(config);
        REQUIRE(started.has_value());
        auto& session = **started;

        REQUIRE(session.openStaticScene(scenePath).has_value());
        REQUIRE(session.replaceEnvironment(envUpload, false).has_value());

        // Verify RuntimeSession::sceneOutline() exposes all 14 showroom nodes and caches without
        // rebuilding across consecutive reads.
        const auto& outline = session.sceneOutline();
        CHECK(outline.sceneGeneration == 1u);
        CHECK(outline.revision == 1u);
        CHECK(outline.nodes.size() == 14u);
        CHECK(session.sceneOutlineBuildCount() == 1u);
        CHECK(&session.sceneOutline() == &outline);
        CHECK(session.sceneOutlineBuildCount() == 1u);

        const auto node101 = session.findSceneNode(101u);
        REQUIRE(node101.has_value());
        CHECK(node101->hasMesh);

        // 1. Pure Direct baseline capture (no overlay, SceneOutputMode::Direct).
        WorkbenchRunResult out{};
        REQUIRE(session.setSceneOutputMode(ar::render::SceneOutputMode::Direct).has_value());
        REQUIRE(session.presentFrame(nullptr, nullptr, true).has_value());
        REQUIRE(session.presentFrame(&out.directBaseline, nullptr, true).has_value());
        REQUIRE(out.directBaseline.width == 960u);
        REQUIRE(out.directBaseline.height == 540u);

        // 2. Construct real EditorShell, upload font atlas, emit a diagnostic log into Console.
        ar::app::EditorShellConfig shellCfg{};
        shellCfg.storageDirectory = temp.path / ("editor-state-" + label);
        shellCfg.initialPureViewport = false;
        ar::app::EditorWorkspace workspace;
        workspace.shell = std::make_unique<ar::app::EditorShell>(shellCfg);
        auto& shell = *workspace.shell;
        const auto fontBuilt = shell.buildFontAtlas();
        REQUIRE(fontBuilt.atlas.width > 0u);
        REQUIRE(session.uploadOverlayFont(fontBuilt.atlas).has_value());

        ar::core::Event diagEv{};
        diagEv.level = ar::core::LogLevel::Info;
        diagEv.module = "editor";
        diagEv.eventId = "editor.test.start";
        diagEv.message = reinterpret_cast<const char*>(u8"工作台验证启动: showroom");
        REQUIRE(session.emitDiagnostic(diagEv).has_value());

        shell.setSelection({outline.sceneGeneration, 101u});
        REQUIRE(
            session.setSceneOutputMode(ar::render::SceneOutputMode::EditorViewport).has_value());

        const auto makeFrameInput = [&](bool pressF11) {
            ar::app::EditorFrameInput fi{};
            fi.deltaSeconds = 1.0F / 60.F;
            fi.windowInput = makeSteadyWindowInput(960, 540);
            if (pressF11) {
                fi.windowInput.uiEvents.push_back(
                    ar::platform::UiInputEvent{
                        ar::platform::UiInputEvent::Kind::Key,
                        ar::platform::KeyCode::F11,
                        ar::platform::MouseButton::Left,
                        true});
            }
            fi.viewport = session.viewportSnapshot();
            fi.outline = &session.sceneOutline();
            const auto sel = shell.selection();
            if (sel.valid()) {
                fi.selectedNodeDetails = session.findSceneNode(sel.objectId);
            }
            fi.diagnosticsSnapshot = session.recentDiagnostics();
            fi.sceneRef = "showroom/scene.json";
            fi.bindingPath = useHeap ? "Vulkan 1.4 Descriptor Heap" : "Vulkan 1.3 Descriptor Set";
            fi.deviceName = session.report().deviceName;
            fi.instanceCount = session.activeInstanceCount();
            fi.cpuTimings = session.lastCpuTimings();
            fi.appFrameMs = 16.6;
            // Use deterministic GPU timing numbers so Set vs Heap pixel parity does not flake on
            // live GPU timestamp jitter in the top-left Profiler overlay.
            fi.gpuTimings = ar::render::GpuFrameTimings{};
            fi.gpuTimings.available = true;
            fi.gpuTimings.frameNumber = 2u;
            fi.gpuTimings.totalGpuMs = 1.25;
            fi.activeCamera = *session.activeCamera();
            fi.activeExposureEV = session.activeExposureEV();
            fi.activeLight = *session.activeDirectionalLight();
            fi.shadowsSupported = true;
            fi.activeViewMode = session.activeDebugView();
            fi.presetDirectory = temp.path / "presets";
            return fi;
        };

        // Frame 1: initial layout computes Scene View size, presents UI chrome, then configures
        // offscreen ViewportResources so Frame 2..4 render and sample live 3D Scene View.
        auto actions1 = shell.tick(makeFrameInput(false));
        REQUIRE_FALSE(actions1.pureViewportMode);
        REQUIRE(actions1.requestedViewport.width > 120u);
        REQUIRE(actions1.requestedViewport.height > 120u);
        REQUIRE(session.presentFrame(nullptr, &actions1.drawList, true).has_value());
        REQUIRE(session.configureViewport(actions1.requestedViewport).has_value());

        // Frame 2 & 3: steady workbench frames sampling live ViewportColor + font atlas.
        ar::app::EditorFrameActions steadyActions{};
        for (int f = 0; f < 2; ++f) {
            steadyActions = shell.tick(makeFrameInput(false));
            bool sawFontTex = false;
            bool sawViewportTex = false;
            for (const auto& cmd : steadyActions.drawList.commands) {
                if (cmd.texture == ar::render::kFontOverlayTextureId) {
                    sawFontTex = true;
                }
                if (cmd.texture.index == ar::render::kOverlayViewportTextureIndex &&
                    cmd.texture.valid()) {
                    sawViewportTex = true;
                }
            }
            CHECK(sawFontTex);
            CHECK(sawViewportTex);
            ar::render::FrameScreenshot* targetShot = (f == 1) ? &out.workbenchShot : nullptr;
            REQUIRE(session.presentFrame(targetShot, &steadyActions.drawList, true).has_value());
            const auto curVp = session.viewportSnapshot();
            if (steadyActions.requestedViewport.width != curVp.width ||
                steadyActions.requestedViewport.height != curVp.height) {
                REQUIRE(session.configureViewport(steadyActions.requestedViewport).has_value());
            }
        }
        out.sceneViewRect = steadyActions.sceneViewRect;
        CHECK(session.sceneOutlineBuildCount() == 1u);

        // Verify Scene View interior has non-flat rendered 3D colors.
        REQUIRE(out.workbenchShot.width == 960u);
        REQUIRE(out.workbenchShot.height == 540u);
        std::set<std::uint32_t> sceneColors;
        const int sx0 = std::max(0, static_cast<int>(out.sceneViewRect.x) + 8);
        const int sy0 = std::max(0, static_cast<int>(out.sceneViewRect.y) + 8);
        const int sx1 =
            std::min(960, static_cast<int>(out.sceneViewRect.x + out.sceneViewRect.width) - 8);
        const int sy1 =
            std::min(540, static_cast<int>(out.sceneViewRect.y + out.sceneViewRect.height) - 8);
        REQUIRE(sx1 > sx0 + 32);
        REQUIRE(sy1 > sy0 + 32);
        for (int y = sy0; y < sy1; y += 4) {
            for (int x = sx0; x < sx1; x += 4) {
                const std::size_t off =
                    (static_cast<std::size_t>(y) * 960u + static_cast<std::size_t>(x)) * 4u;
                const std::uint32_t packedRgb =
                    (static_cast<std::uint32_t>(out.workbenchShot.rgba[off]) << 16) |
                    (static_cast<std::uint32_t>(out.workbenchShot.rgba[off + 1u]) << 8) |
                    static_cast<std::uint32_t>(out.workbenchShot.rgba[off + 2u]);
                sceneColors.insert(packedRgb);
            }
        }
        CHECK(sceneColors.size() >= 32u);

        // 3. F11 -> switch to Pure Viewport (Direct) and verify exact parity with baseline!
        const auto f11ToPure = shell.tick(makeFrameInput(true));
        REQUIRE(f11ToPure.pureViewportMode);
        REQUIRE(f11ToPure.modeChanged);
        REQUIRE(f11ToPure.drawList.commands.empty());
        REQUIRE(session.setSceneOutputMode(ar::render::SceneOutputMode::Direct).has_value());
        REQUIRE(session.presentFrame(nullptr, nullptr, true).has_value());
        REQUIRE(session.presentFrame(&out.f11PureShot, nullptr, true).has_value());

        int maxPureDiff = 0;
        for (std::size_t i = 0u; i < out.directBaseline.rgba.size(); ++i) {
            maxPureDiff = std::max(
                maxPureDiff,
                std::abs(
                    static_cast<int>(out.directBaseline.rgba[i]) -
                    static_cast<int>(out.f11PureShot.rgba[i])));
        }
        CHECK(maxPureDiff <= 1);

        // 4. F11 again -> return cleanly to EditorViewport workbench and persist layout/prefs.
        const auto f11Back = shell.tick(makeFrameInput(true));
        REQUIRE_FALSE(f11Back.pureViewportMode);
        REQUIRE(f11Back.modeChanged);
        REQUIRE_FALSE(f11Back.drawList.commands.empty());
        REQUIRE(
            session.setSceneOutputMode(ar::render::SceneOutputMode::EditorViewport).has_value());
        REQUIRE(session.presentFrame(nullptr, &f11Back.drawList, true).has_value());

        shell.saveStateNow();
        CHECK(fs::is_regular_file(shellCfg.storageDirectory / "editor_prefs.json"));
        CHECK(fs::is_regular_file(shellCfg.storageDirectory / "editor_layout.ini"));

        // 5. E1c Post-Processing: enable HDR multi-mip Bloom + FXAA + AgX tone mapping and verify
        // visual delta vs baseline with zero validation errors.
        ar::render::PostProcessSettings pp{};
        pp.bloom.enabled = true;
        pp.bloom.threshold = 0.6F;
        pp.bloom.intensity = 0.35F;
        pp.bloom.knee = 0.5F;
        pp.bloom.mipCount = 5u;
        pp.fxaa.enabled = true;
        pp.toneMapping.mode = ar::render::ToneMapMode::AgX;
        REQUIRE(session.setSceneOutputMode(ar::render::SceneOutputMode::Direct).has_value());
        REQUIRE(session.setPostProcess(pp).has_value());
        CHECK(session.activePostProcess() == pp);
        REQUIRE(session.pollFrameInput().has_value());
        // N2 single-poll guard: requesting PollAtEntry after pollFrameInput() in the same frame
        // must fail explicitly rather than double-draining the OS event queue.
        const auto doublePoll = session.presentFrame(
            ar::runtime::PresentFrameRequest{
                .screenshot = nullptr,
                .overlay = nullptr,
                .pollPolicy = ar::runtime::EventPollPolicy::PollAtEntry,
            });
        CHECK_FALSE(doublePoll.has_value());
        CHECK(doublePoll.error().category == ar::core::ErrorCategory::InvalidState);
        REQUIRE(session
                    .presentFrame(
                        ar::runtime::PresentFrameRequest{
                            .screenshot = &out.postProcessShot,
                            .overlay = nullptr,
                            .pollPolicy = ar::runtime::EventPollPolicy::AlreadyPolled,
                        })
                    .has_value());
        REQUIRE(out.postProcessShot.rgba.size() == out.directBaseline.rgba.size());
        std::size_t ppChangedPixels = 0u;
        for (std::size_t i = 0u; i < out.postProcessShot.rgba.size(); i += 4u) {
            if (std::abs(
                    static_cast<int>(out.postProcessShot.rgba[i]) -
                    static_cast<int>(out.directBaseline.rgba[i])) > 4) {
                ++ppChangedPixels;
            }
        }
        CHECK(ppChangedPixels > 100u);

        // 6. N1 persistent directional-light edit failure must block same-frame Save and
        //    Save & Exit through CommandService/FrameEditReceipt/DocumentService without writing
        //    stale scene data or reporting success.
        {
            const fs::path saveTarget = shellCfg.storageDirectory / "n1_light_save.json";
            REQUIRE(session.saveStaticScene(saveTarget).has_value());
            auto readBytes = [](const fs::path& p) {
                std::ifstream in(p, std::ios::binary);
                REQUIRE(in.good());
                return std::string(
                    std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            };
            const std::string initialBytes = readBytes(saveTarget);

            ar::app::RenderConfigStore renderCfgStore;
            const ar::app::DocumentService doc(saveTarget);
            const auto initialCam = session.activeCamera();
            REQUIRE(initialCam.has_value());
            auto freeCam = ar::render::FreeCameraController::create(*initialCam);
            REQUIRE(freeCam.has_value());

            // Make the scene dirty first so we verify failed save preserves dirty state.
            const auto activeLightOpt = session.activeDirectionalLight();
            REQUIRE(activeLightOpt.has_value());
            auto dirtyLight = *activeLightOpt;
            dirtyLight.intensity = 3.25F;
            REQUIRE(session.setDirectionalLight(dirtyLight).has_value());
            shell.markSceneDirty();
            REQUIRE(shell.isSceneDirty());

            ar::render::DirectionalLight badLight = dirtyLight;
            badLight.direction = {0.F, 0.F, 0.F}; // Invalid zero direction vector.

            const ar::app::EditorActionEnvironment actionEnv{assetRoot, {}, "showroom", initialCam};
            const ar::app::EditorActionContext actionCtx{
                session, shell, doc, renderCfgStore, *freeCam, actionEnv};

            // Same-frame failed light edit + Save -> blocked, file untouched, dirty preserved.
            ar::app::EditorFrameActions badSaveActions{};
            badSaveActions.requestedLight = badLight;
            badSaveActions.requestSaveScene = true;
            const auto badSaveRes = ar::app::processEditorActions(actionCtx, badSaveActions);
            REQUIRE(badSaveRes.has_value());
            CHECK(*badSaveRes == ar::app::EditorActionOutcome::Continue);
            CHECK(shell.isSceneDirty());
            CHECK(readBytes(saveTarget) == initialBytes);

            // Same-frame failed light edit + Save & Exit -> blocked (does NOT exit), file
            // untouched.
            ar::app::EditorFrameActions badSaveExitActions{};
            badSaveExitActions.requestedLight = badLight;
            badSaveExitActions.requestSaveAndExit = true;
            const auto badSaveExitRes =
                ar::app::processEditorActions(actionCtx, badSaveExitActions);
            REQUIRE(badSaveExitRes.has_value());
            CHECK(*badSaveExitRes == ar::app::EditorActionOutcome::Continue);
            CHECK(shell.isSceneDirty());
            CHECK(readBytes(saveTarget) == initialBytes);

            // Subsequent valid light edit + Save & Exit -> succeeds, writes updated light, exits.
            ar::render::DirectionalLight goodLight = dirtyLight;
            goodLight.intensity = 4.5F;
            ar::app::EditorFrameActions goodSaveExitActions{};
            goodSaveExitActions.requestedLight = goodLight;
            goodSaveExitActions.requestSaveAndExit = true;
            const auto goodSaveExitRes =
                ar::app::processEditorActions(actionCtx, goodSaveExitActions);
            REQUIRE(goodSaveExitRes.has_value());
            CHECK(*goodSaveExitRes == ar::app::EditorActionOutcome::ExitRequested);
            CHECK_FALSE(shell.isSceneDirty());
            const std::string savedBytes = readBytes(saveTarget);
            CHECK(savedBytes != initialBytes);
            CHECK(savedBytes.find("4.5") != std::string::npos);

            // F4: Directional light edit entered unified CommandService undo history.
            REQUIRE(shell.commands().canUndo());
            shell.commands().requestUndo();
            REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
            REQUIRE(session.activeDirectionalLight().has_value());
            CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(3.25F));
            shell.commands().requestRedo();
            REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
            CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(4.5F));

            // Boundary 1: Observation preset directional light participates in unified Undo/Redo.
            {
                auto baseLight = *session.activeDirectionalLight();
                baseLight.intensity = 1.0F;
                REQUIRE(session.setDirectionalLight(baseLight).has_value());
                shell.commands().clear();
                shell.commands().onSceneGenerationChanged(session.activeSceneGeneration());
                REQUIRE_FALSE(shell.isSceneDirty());

                // Save a preset with intensity = 8.0 and distinct exposure/view/camera.
                const fs::path presetPath = temp.path / "preset_intensity_8.json";
                auto capturedPreset = session.captureObservationSettings("bright", "showroom");
                REQUIRE(capturedPreset.has_value());
                capturedPreset->directionalLight = baseLight;
                capturedPreset->directionalLight.intensity = 8.0F;
                capturedPreset->exposureEV = 1.25F;
                capturedPreset->viewMode = ar::render::DebugViewMode::ViewNormal;
                REQUIRE(
                    ar::runtime::saveObservationSettings(presetPath, *capturedPreset).has_value());

                // 1 -> manual 3
                auto light3 = baseLight;
                light3.intensity = 3.0F;
                ar::app::EditorFrameActions manual3{};
                manual3.requestedLight = light3;
                REQUIRE(ar::app::processEditorActions(actionCtx, manual3).has_value());
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(3.0F));
                CHECK(shell.commands().undoCount() == 1u);
                CHECK(shell.isSceneDirty());

                // 3 -> load preset 8
                ar::app::EditorFrameActions loadPreset{};
                loadPreset.requestLoadPreset = presetPath;
                REQUIRE(ar::app::processEditorActions(actionCtx, loadPreset).has_value());
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(8.0F));
                CHECK(session.activeExposureEV() == Catch::Approx(1.25F));
                CHECK(session.activeDebugView() == ar::render::DebugViewMode::ViewNormal);
                CHECK(shell.commands().undoCount() == 2u);
                CHECK(shell.isSceneDirty());

                // Reloading identical preset produces no redundant undo step.
                REQUIRE(ar::app::processEditorActions(actionCtx, loadPreset).has_value());
                CHECK(shell.commands().undoCount() == 2u);

                // Loading a missing/invalid preset fails without mutating light or history.
                ar::app::EditorFrameActions loadMissing{};
                loadMissing.requestLoadPreset = temp.path / "does_not_exist.json";
                REQUIRE(ar::app::processEditorActions(actionCtx, loadMissing).has_value());
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(8.0F));
                CHECK(shell.commands().undoCount() == 2u);

                // Undo 8 -> 3 -> 1 (clean at saved cursor), Redo 1 -> 3 -> 8.
                shell.commands().requestUndo();
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(3.0F));
                CHECK(shell.isSceneDirty());

                shell.commands().requestUndo();
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(1.0F));
                CHECK_FALSE(shell.isSceneDirty());

                shell.commands().requestRedo();
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(3.0F));
                CHECK(shell.isSceneDirty());

                shell.commands().requestRedo();
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(8.0F));
                CHECK(shell.isSceneDirty());

                // Save -> clean -> reload identical preset stays clean -> Undo becomes dirty.
                ar::app::EditorFrameActions saveAct{};
                saveAct.requestSaveScene = true;
                REQUIRE(ar::app::processEditorActions(actionCtx, saveAct).has_value());
                CHECK_FALSE(shell.isSceneDirty());
                REQUIRE(ar::app::processEditorActions(actionCtx, loadPreset).has_value());
                CHECK_FALSE(shell.isSceneDirty());
                shell.commands().requestUndo();
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(3.0F));
                CHECK(shell.isSceneDirty());
            }

            // Boundary 2: Unset directional_light scene restores nullopt (no JSON field) on undo
            // and preview cancel, while explicit directional_light scenes preserve their values.
            {
                auto loadedScene = ar::scene::StaticScene::load(showroomDir / "scene.json");
                REQUIRE(loadedScene.has_value());
                loadedScene->clearDirectionalLight();
                const fs::path unsetScenePath = temp.path / "unset_dir_light.json";
                REQUIRE(loadedScene->save(unsetScenePath).has_value());
                REQUIRE(
                    readBytes(unsetScenePath).find("\"directional_light\"") == std::string::npos);

                REQUIRE(session.openStaticScene(unsetScenePath).has_value());
                const std::uint64_t unsetGen = session.activeSceneGeneration();
                shell.commands().onSceneGenerationChanged(unsetGen);
                REQUIRE_FALSE(session.sceneDirectionalLightOverride().has_value());
                const auto defaultEffective = session.activeDirectionalLight();
                REQUIRE(defaultEffective.has_value());

                const ar::app::DocumentService unsetDoc(unsetScenePath);
                const ar::app::EditorActionContext unsetCtx{
                    session, shell, unsetDoc, renderCfgStore, *freeCam, actionEnv};

                // Preview drag -> cancel restores unset state and JSON still omits
                // directional_light.
                auto dragged = *defaultEffective;
                dragged.intensity = 5.25F;
                shell.commands().updatePreview(
                    ar::app::makeDirectionalLightPreview(
                        unsetGen, std::nullopt, dragged, "dir_light_intensity", "Intensity"));
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                REQUIRE(session.sceneDirectionalLightOverride().has_value());
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(5.25F));

                shell.commands().requestCancelPreview();
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                CHECK_FALSE(session.sceneDirectionalLightOverride().has_value());
                CHECK(
                    session.activeDirectionalLight()->intensity ==
                    Catch::Approx(defaultEffective->intensity));
                const fs::path afterCancelSave = temp.path / "after_cancel.json";
                REQUIRE(session.saveStaticScene(afterCancelSave).has_value());
                CHECK(
                    readBytes(afterCancelSave).find("\"directional_light\"") == std::string::npos);

                // First committed edit -> Undo restores unset state, default render light, and JSON
                // without directional_light.
                auto committedLight = *defaultEffective;
                committedLight.intensity = 6.25F;
                ar::app::EditorFrameActions editUnset{};
                editUnset.requestedLight = committedLight;
                REQUIRE(ar::app::processEditorActions(unsetCtx, editUnset).has_value());
                REQUIRE(session.sceneDirectionalLightOverride().has_value());
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(6.25F));

                shell.commands().requestUndo();
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                CHECK_FALSE(session.sceneDirectionalLightOverride().has_value());
                CHECK(
                    session.activeDirectionalLight()->intensity ==
                    Catch::Approx(defaultEffective->intensity));
                CHECK_FALSE(shell.isSceneDirty());
                const fs::path afterUndoSave = temp.path / "after_undo.json";
                REQUIRE(session.saveStaticScene(afterUndoSave).has_value());
                CHECK(readBytes(afterUndoSave).find("\"directional_light\"") == std::string::npos);

                // Scene with explicit default directional_light keeps the field after edit + undo.
                auto explicitDefault = ar::render::defaultDirectionalLight();
                REQUIRE(session.setDirectionalLight(explicitDefault).has_value());
                shell.commands().clear();
                shell.commands().onSceneGenerationChanged(unsetGen);
                REQUIRE(session.sceneDirectionalLightOverride().has_value());

                auto editedFromDefault = explicitDefault;
                editedFromDefault.intensity = 7.5F;
                ar::app::EditorFrameActions editExplicit{};
                editExplicit.requestedLight = editedFromDefault;
                REQUIRE(ar::app::processEditorActions(unsetCtx, editExplicit).has_value());
                CHECK(session.activeDirectionalLight()->intensity == Catch::Approx(7.5F));

                shell.commands().requestUndo();
                REQUIRE_FALSE(shell.flushCommands(session.sceneEdits()).anyFailed);
                REQUIRE(session.sceneDirectionalLightOverride().has_value());
                CHECK(
                    session.sceneDirectionalLightOverride()->intensity ==
                    Catch::Approx(explicitDefault.intensity));
                const fs::path afterExplicitUndoSave = temp.path / "after_explicit_undo.json";
                REQUIRE(session.saveStaticScene(afterExplicitUndoSave).has_value());
                CHECK(
                    readBytes(afterExplicitUndoSave).find("\"directional_light\"") !=
                    std::string::npos);
            }
        }

        REQUIRE(ImGui::GetCurrentContext() != nullptr);
        workspace.close(session);
        CHECK_FALSE(workspace.shell);
        CHECK(ImGui::GetCurrentContext() == nullptr);
        CHECK(session.pollFrameInput()
                  .has_value());  // Window/runtime still exist after UI destruction.
        workspace.close(session); // Idempotent before the runtime is closed.
        const auto ended = session.close();
        CHECK(ended.resourcesReleased);
        CHECK(ended.diagnosticsComplete);

        // Ensure zero Vulkan validation errors across the full workbench lifecycle.
        const fs::path eventsPath =
            config.diagnostics.outputRoot / config.diagnostics.runId / "events.jsonl";
        REQUIRE(fs::is_regular_file(eventsPath));
        std::ifstream evStream(eventsPath);
        std::string line;
        while (std::getline(evStream, line)) {
            if (line.empty()) {
                continue;
            }
            const auto parsed = nlohmann::json::parse(line, nullptr, false);
            REQUIRE_FALSE(parsed.is_discarded());
            CHECK(parsed.value("event_id", std::string{}) != "rhi.validation.error");
        }
        return out;
    };

    const auto setResult = runPath(false, "set");
    if (supportsHeap) {
        const auto heapResult = runPath(true, "heap");
        REQUIRE(setResult.workbenchShot.rgba.size() == heapResult.workbenchShot.rgba.size());
        // Compare Scene View region + overall layout parity between Set and Heap.
        int maxSceneDiff = 0;
        std::size_t mismatchCount = 0u;
        const int sx0 = std::max(0, static_cast<int>(setResult.sceneViewRect.x) + 4);
        const int sy0 = std::max(0, static_cast<int>(setResult.sceneViewRect.y) + 4);
        const int sx1 = std::min(
            960, static_cast<int>(setResult.sceneViewRect.x + setResult.sceneViewRect.width) - 4);
        const int sy1 = std::min(
            540, static_cast<int>(setResult.sceneViewRect.y + setResult.sceneViewRect.height) - 4);
        for (int y = sy0; y < sy1; ++y) {
            for (int x = sx0; x < sx1; ++x) {
                const std::size_t off =
                    (static_cast<std::size_t>(y) * 960u + static_cast<std::size_t>(x)) * 4u;
                for (std::size_t c = 0u; c < 3u; ++c) {
                    const int diff = std::abs(
                        static_cast<int>(setResult.workbenchShot.rgba[off + c]) -
                        static_cast<int>(heapResult.workbenchShot.rgba[off + c]));
                    maxSceneDiff = std::max(maxSceneDiff, diff);
                    if (diff > 2) {
                        ++mismatchCount;
                    }
                }
            }
        }
        CHECK(maxSceneDiff <= 2);
        CHECK(mismatchCount == 0u);

        // Verify E1c Bloom + FXAA + AgX output parity between Set 1.3 and Heap 1.4.
        REQUIRE(setResult.postProcessShot.rgba.size() == heapResult.postProcessShot.rgba.size());
        int maxPpDiff = 0;
        std::size_t ppMismatchCount = 0u;
        for (std::size_t i = 0u; i < setResult.postProcessShot.rgba.size(); i += 4u) {
            for (std::size_t c = 0u; c < 3u; ++c) {
                const int diff = std::abs(
                    static_cast<int>(setResult.postProcessShot.rgba[i + c]) -
                    static_cast<int>(heapResult.postProcessShot.rgba[i + c]));
                maxPpDiff = std::max(maxPpDiff, diff);
                if (diff > 2) {
                    ++ppMismatchCount;
                }
            }
        }
        CHECK(maxPpDiff <= 2);
        CHECK(ppMismatchCount == 0u);
    }
}

TEST_CASE(
    "Editor material property transactions, scopes, undo/redo, and save roundtrip",
    "[editor-material-transactions]") {
    using ar::app::MaterialField;
    using ar::app::MaterialFieldValue;
    using ar::runtime::MaterialEditScope;
    using ar::runtime::StaticSceneSession;

    SECTION("Fixed property table preserves interactive bounds and validates domains") {
        const auto* roughness = ar::app::findMaterialPropertyDesc(MaterialField::Roughness);
        const auto* baseColor = ar::app::findMaterialPropertyDesc(MaterialField::BaseColor);
        REQUIRE(roughness != nullptr);
        REQUIRE(baseColor != nullptr);
        CHECK(roughness->minValue == Catch::Approx(0.04F));
        CHECK(roughness->maxValue == Catch::Approx(1.0F));
        CHECK(ar::app::validateMaterialFieldValue(MaterialField::Roughness, 0.04F));
        CHECK(ar::app::validateMaterialFieldValue(MaterialField::Roughness, 0.5F));
        CHECK_FALSE(ar::app::validateMaterialFieldValue(MaterialField::Roughness, 0.01F));
        CHECK_FALSE(ar::app::validateMaterialFieldValue(MaterialField::Roughness, 1.2F));
        CHECK_FALSE(
            ar::app::validateMaterialFieldValue(
                MaterialField::Roughness, std::numeric_limits<float>::quiet_NaN()));
        CHECK(
            ar::app::validateMaterialFieldValue(
                MaterialField::BaseColor, std::array<float, 4>{0.2F, 0.4F, 0.6F, 1.F}));
        CHECK_FALSE(
            ar::app::validateMaterialFieldValue(
                MaterialField::BaseColor, std::array<float, 4>{-0.1F, 0.4F, 0.6F, 1.F}));
        const auto* alphaModeDesc = ar::app::findMaterialPropertyDesc(MaterialField::AlphaMode);
        const auto* alphaCutoffDesc = ar::app::findMaterialPropertyDesc(MaterialField::AlphaCutoff);
        REQUIRE(alphaModeDesc != nullptr);
        REQUIRE(alphaCutoffDesc != nullptr);
        CHECK(
            ar::app::validateMaterialFieldValue(
                MaterialField::AlphaMode, ar::scene::AlphaMode::Opaque));
        CHECK(
            ar::app::validateMaterialFieldValue(
                MaterialField::AlphaMode, ar::scene::AlphaMode::Mask));
        CHECK(
            ar::app::validateMaterialFieldValue(
                MaterialField::AlphaMode, ar::scene::AlphaMode::Blend));
        CHECK_FALSE(
            ar::app::validateMaterialFieldValue(
                MaterialField::AlphaMode, static_cast<ar::scene::AlphaMode>(99u)));
        CHECK(ar::app::validateMaterialFieldValue(MaterialField::AlphaCutoff, 0.0F));
        CHECK(ar::app::validateMaterialFieldValue(MaterialField::AlphaCutoff, 0.5F));
        CHECK(ar::app::validateMaterialFieldValue(MaterialField::AlphaCutoff, 1.25F));
        CHECK_FALSE(ar::app::validateMaterialFieldValue(MaterialField::AlphaCutoff, -0.01F));
        CHECK_FALSE(
            ar::app::validateMaterialFieldValue(
                MaterialField::AlphaCutoff, std::numeric_limits<float>::quiet_NaN()));
    }

    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const fs::path showroomScene = showroomDir / "scene.json";
    const fs::path showroomAssets = showroomDir / "assets";
    REQUIRE(fs::is_regular_file(showroomScene));

    // Showroom objects 3 and 4 both reference pillar.gltf and share one material.
    constexpr std::uint64_t kPillarA = 3u;
    constexpr std::uint64_t kPillarB = 4u;

    StaticSceneSession session(showroomAssets, true);
    REQUIRE(session.open(showroomScene).has_value());
    const auto initA = session.findNodeMaterial(kPillarA);
    const auto initB = session.findNodeMaterial(kPillarB);
    REQUIRE(initA.has_value());
    REQUIRE(initB.has_value());
    REQUIRE(initA->materialId == initB->materialId);
    REQUIRE_FALSE(initA->isInstanceOverride);
    REQUIRE_FALSE(initB->isInstanceOverride);
    REQUIRE(initA->affectedInstanceCount == 2u);

    ar::app::CommandService history;
    SceneCommandBackend backend(session);
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};
    const auto flush = [&] { REQUIRE_FALSE(history.flush(env).anyFailed); };
    const auto sharedInitial = *initA;
    for (float step : {0.2F, 0.5F, 0.8F}) {
        auto params = sharedInitial.parameters;
        params.roughnessFactor = step;
        history.updatePreview(
            ar::app::makeMaterialPreview(
                sharedInitial,
                MaterialEditScope::SharedMaterial,
                params,
                "roughness",
                "Edit Roughness"));
        flush();
    }
    history.requestCommitPreview();
    flush();
    CHECK(history.undoCount() == 1u);
    CHECK(session.findNodeMaterial(kPillarB)->parameters.roughnessFactor == Catch::Approx(0.8F));
    history.requestUndo();
    flush();
    CHECK(
        session.findNodeMaterial(kPillarA)->parameters.roughnessFactor ==
        Catch::Approx(initA->parameters.roughnessFactor));
    history.requestRedo();
    flush();
    CHECK(session.findNodeMaterial(kPillarB)->parameters.roughnessFactor == Catch::Approx(0.8F));
    const auto live = *session.findNodeMaterial(kPillarA);
    auto params = live.parameters;
    params.roughnessFactor = 0.9F;
    history.updatePreview(
        ar::app::makeMaterialPreview(
            live, MaterialEditScope::InstanceOverride, params, "override", "Override"));
    flush();
    CHECK(session.findNodeMaterial(kPillarA)->isInstanceOverride);
    history.requestCancelPreview();
    flush();
    CHECK_FALSE(session.findNodeMaterial(kPillarA)->isInstanceOverride);
    CHECK(history.undoCount() == 1u);
    params.baseColorFactor = {0.1F, 0.3F, 0.7F, 1.F};
    params.roughnessFactor = 0.77F;
    history.enqueue(
        std::make_unique<ar::app::MaterialEditCmd>(
            live.sceneGeneration,
            kPillarA,
            live.materialId,
            MaterialEditScope::InstanceOverride,
            live.parameters,
            params,
            "Override",
            false));
    flush();
    CHECK(session.findNodeMaterial(kPillarA)->isInstanceOverride);
    CHECK_FALSE(session.findNodeMaterial(kPillarB)->isInstanceOverride);
    history.requestUndo();
    flush();
    CHECK_FALSE(session.findNodeMaterial(kPillarA)->isInstanceOverride);
    history.requestRedo();
    flush();
    TempDir temp(testOutputRoot(), "editor-material-save");
    const fs::path savedScene = temp.path / "saved_scene.json";
    history.onSaveResult(false);
    CHECK(history.isDirty());
    REQUIRE(session.save(savedScene));
    history.onSaveResult(true);
    CHECK_FALSE(history.isDirty());
    StaticSceneSession reopened(showroomAssets, true);
    REQUIRE(reopened.open(savedScene));
    CHECK(reopened.findNodeMaterial(kPillarA)->isInstanceOverride);
    CHECK_FALSE(reopened.findNodeMaterial(kPillarB)->isInstanceOverride);
    CHECK(
        reopened.findNodeMaterial(kPillarA)->parameters.baseColorFactor == params.baseColorFactor);
    CHECK(reopened.findNodeMaterial(kPillarA)->parameters.roughnessFactor == Catch::Approx(0.77F));
    CHECK(reopened.findNodeMaterial(kPillarB)->parameters.roughnessFactor == Catch::Approx(0.8F));

    // T108: AlphaMode Opaque/Mask toggle, alphaCutoff preview/commit, castShadows toggle,
    // undo/redo, and save/reopen persistence.
    {
        const auto matBefore = *session.findNodeMaterial(kPillarB);
        REQUIRE(matBefore.parameters.alphaMode == ar::scene::AlphaMode::Opaque);
        REQUIRE(matBefore.parameters.alphaCutoff == Catch::Approx(0.5F));

        auto maskParams = matBefore.parameters;
        maskParams.alphaMode = ar::scene::AlphaMode::Mask;
        history.enqueue(
            std::make_unique<ar::app::MaterialEditCmd>(
                matBefore.sceneGeneration,
                kPillarB,
                matBefore.materialId,
                MaterialEditScope::SharedMaterial,
                matBefore.parameters,
                maskParams,
                "Alpha Mode",
                false));
        flush();
        CHECK(
            session.findNodeMaterial(kPillarB)->parameters.alphaMode == ar::scene::AlphaMode::Mask);
        // kPillarA is an instance override, so its mode remains Opaque while shared kPillarB is
        // Mask.
        CHECK(
            session.findNodeMaterial(kPillarA)->parameters.alphaMode ==
            ar::scene::AlphaMode::Opaque);

        const auto afterMode = *session.findNodeMaterial(kPillarB);
        for (float cutoff : {0.25F, 0.65F}) {
            auto next = afterMode.parameters;
            next.alphaCutoff = cutoff;
            history.updatePreview(
                ar::app::makeMaterialPreview(
                    afterMode,
                    MaterialEditScope::SharedMaterial,
                    next,
                    "alpha_cutoff",
                    "Alpha Cutoff"));
            flush();
        }
        history.requestCommitPreview();
        flush();
        CHECK(session.findNodeMaterial(kPillarB)->parameters.alphaCutoff == Catch::Approx(0.65F));

        // Invalid cutoff / unknown AlphaMode rejected without mutating live state.
        ar::runtime::MaterialEditRequest invalidReq{};
        invalidReq.sceneGeneration = session.sceneGeneration();
        invalidReq.objectId = kPillarB;
        invalidReq.scope = MaterialEditScope::SharedMaterial;
        invalidReq.parameters = session.findNodeMaterial(kPillarB)->parameters;
        invalidReq.parameters.alphaCutoff = -0.2F;
        CHECK_FALSE(session.updateNodeMaterial(invalidReq).has_value());
        invalidReq.parameters.alphaCutoff = 0.65F;
        invalidReq.parameters.alphaMode = static_cast<ar::scene::AlphaMode>(99u);
        CHECK_FALSE(session.updateNodeMaterial(invalidReq).has_value());
        CHECK(
            session.findNodeMaterial(kPillarB)->parameters.alphaMode == ar::scene::AlphaMode::Mask);
        CHECK(session.findNodeMaterial(kPillarB)->parameters.alphaCutoff == Catch::Approx(0.65F));

        // T112 Blend material editing: switch Opaque/Mask -> Blend, edit Base Opacity (alpha),
        // edit another property (roughness), undo/redo full chain, and persist via save & reopen.
        {
            const auto beforeBlend = session.findNodeMaterial(kPillarB);
            REQUIRE(beforeBlend.has_value());
            REQUIRE(beforeBlend->parameters.alphaMode == ar::scene::AlphaMode::Mask);

            const auto toBlendParams = ar::app::writeMaterialField(
                beforeBlend->parameters, MaterialField::AlphaMode, ar::scene::AlphaMode::Blend);
            history.enqueue(
                std::make_unique<ar::app::MaterialEditCmd>(
                    session.sceneGeneration(),
                    kPillarB,
                    beforeBlend->materialId,
                    MaterialEditScope::InstanceOverride,
                    beforeBlend->parameters,
                    toBlendParams,
                    "Alpha Mode -> Blend",
                    true));
            flush();
            const auto blendSnap = session.findNodeMaterial(kPillarB);
            REQUIRE(blendSnap.has_value());
            CHECK(blendSnap->parameters.alphaMode == ar::scene::AlphaMode::Blend);

            // Edit Base Opacity (baseColorFactor[3]) and roughness while preserving Blend mode.
            auto opacityParams = blendSnap->parameters;
            opacityParams.baseColorFactor[3] = 0.35F;
            history.enqueue(
                std::make_unique<ar::app::MaterialEditCmd>(
                    session.sceneGeneration(),
                    kPillarB,
                    blendSnap->materialId,
                    MaterialEditScope::InstanceOverride,
                    blendSnap->parameters,
                    opacityParams,
                    "Base Opacity",
                    true));
            flush();
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.baseColorFactor[3] ==
                Catch::Approx(0.35F));
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.alphaMode ==
                ar::scene::AlphaMode::Blend);

            const auto editedParams =
                ar::app::writeMaterialField(opacityParams, MaterialField::Roughness, 0.25F);
            CHECK(editedParams.alphaMode == ar::scene::AlphaMode::Blend);
            history.enqueue(
                std::make_unique<ar::app::MaterialEditCmd>(
                    session.sceneGeneration(),
                    kPillarB,
                    blendSnap->materialId,
                    MaterialEditScope::InstanceOverride,
                    opacityParams,
                    editedParams,
                    "Edit Blend Roughness",
                    true));
            flush();
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.alphaMode ==
                ar::scene::AlphaMode::Blend);
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.roughnessFactor ==
                Catch::Approx(0.25F));

            // Save & reopen while Blend + Base Opacity 0.35 are active.
            const fs::path blendSavedScene = temp.path / "blend_saved_scene.json";
            REQUIRE(session.save(blendSavedScene));
            StaticSceneSession reopenedBlend(showroomAssets, true);
            REQUIRE(reopenedBlend.open(blendSavedScene));
            const auto reopenedSnap = reopenedBlend.findNodeMaterial(kPillarB);
            REQUIRE(reopenedSnap.has_value());
            CHECK(reopenedSnap->parameters.alphaMode == ar::scene::AlphaMode::Blend);
            CHECK(reopenedSnap->parameters.baseColorFactor[3] == Catch::Approx(0.35F));
            CHECK(reopenedSnap->parameters.roughnessFactor == Catch::Approx(0.25F));

            // Undo roughness -> Base Opacity -> AlphaMode back to Mask, then Redo & Undo cleanly.
            history.requestUndo(); // undo roughness
            history.requestUndo(); // undo opacity
            history.requestUndo(); // undo Blend -> Mask
            flush();
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.alphaMode ==
                ar::scene::AlphaMode::Mask);
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.baseColorFactor[3] ==
                Catch::Approx(beforeBlend->parameters.baseColorFactor[3]));

            history.requestRedo(); // redo Blend
            history.requestRedo(); // redo Base Opacity 0.35
            flush();
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.alphaMode ==
                ar::scene::AlphaMode::Blend);
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.baseColorFactor[3] ==
                Catch::Approx(0.35F));

            // Undo back to Mask so subsequent castShadows/maskSave assertions stay unchanged.
            history.requestUndo();
            history.requestUndo();
            flush();
            CHECK(
                session.findNodeMaterial(kPillarB)->parameters.alphaMode ==
                ar::scene::AlphaMode::Mask);
        }

        // Toggle castShadows on kPillarB and undo/redo both castShadows and cutoff/mode.
        const auto nodeBeforeVis = *session.findSceneNode(kPillarB);
        REQUIRE(nodeBeforeVis.castShadows);
        history.enqueue(
            std::make_unique<ar::app::VisibilityEditCmd>(
                session.sceneGeneration(),
                kPillarB,
                nodeBeforeVis.visible,
                true,
                nodeBeforeVis.visible,
                false));
        flush();
        CHECK_FALSE(session.findSceneNode(kPillarB)->castShadows);
        CHECK(session.findSceneNode(kPillarA)->castShadows);

        history.requestUndo(); // undo castShadows
        flush();
        CHECK(session.findSceneNode(kPillarB)->castShadows);
        history.requestUndo(); // undo alphaCutoff
        flush();
        CHECK(session.findNodeMaterial(kPillarB)->parameters.alphaCutoff == Catch::Approx(0.5F));
        history.requestUndo(); // undo alphaMode
        flush();
        CHECK(
            session.findNodeMaterial(kPillarB)->parameters.alphaMode ==
            ar::scene::AlphaMode::Opaque);

        history.requestRedo(); // redo alphaMode -> Mask
        history.requestRedo(); // redo alphaCutoff -> 0.65
        history.requestRedo(); // redo castShadows -> false
        flush();
        CHECK(
            session.findNodeMaterial(kPillarB)->parameters.alphaMode == ar::scene::AlphaMode::Mask);
        CHECK(session.findNodeMaterial(kPillarB)->parameters.alphaCutoff == Catch::Approx(0.65F));
        CHECK_FALSE(session.findSceneNode(kPillarB)->castShadows);

        const fs::path maskSavedScene = temp.path / "mask_saved_scene.json";
        REQUIRE(session.save(maskSavedScene));
        StaticSceneSession reopenedMask(showroomAssets, true);
        REQUIRE(reopenedMask.open(maskSavedScene));
        CHECK(
            reopenedMask.findNodeMaterial(kPillarB)->parameters.alphaMode ==
            ar::scene::AlphaMode::Mask);
        CHECK(
            reopenedMask.findNodeMaterial(kPillarB)->parameters.alphaCutoff ==
            Catch::Approx(0.65F));
        CHECK_FALSE(reopenedMask.findSceneNode(kPillarB)->castShadows);
        CHECK(
            reopenedMask.findNodeMaterial(kPillarA)->parameters.alphaMode ==
            ar::scene::AlphaMode::Opaque);
    }

    history.markDirty();
    history.onSceneGenerationChanged(session.sceneGeneration() + 1);
    CHECK_FALSE(history.isDirty());
    CHECK(history.undoCount() == 0u);
}

TEST_CASE(
    "Editor viewport picking, parent-child gizmo transforms, cancel, and stale generation guard",
    "[editor-scene-picking-and-gizmo]") {
    using ar::app::GizmoMode;
    using ar::runtime::StaticSceneSession;

    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const fs::path showroomScene = showroomDir / "scene.json";
    const fs::path showroomAssets = showroomDir / "assets";
    REQUIRE(fs::is_regular_file(showroomScene));

    // 1. Viewport Ray-OBB picking matches Hierarchy node IDs and ignores hidden nodes.
    {
        StaticSceneSession session(showroomAssets, true);
        REQUIRE(session.open(showroomScene).has_value());
        constexpr std::uint64_t kPillarA = 3u;
        const auto pillarA = session.findSceneNode(kPillarA);
        REQUIRE(pillarA.has_value());

        const ar::render::StaticCamera cam = session.input()->camera;
        const ar::render::ViewportRect rect{0.F, 0.F, 1280.F, 720.F};
        const auto viewProj = ar::app::buildEditorViewProj(cam, rect.width, rect.height);
        const std::array<float, 3> worldCenter{
            pillarA->worldMatrix[12], pillarA->worldMatrix[13], pillarA->worldMatrix[14]};
        const auto screenPt = ar::app::projectWorldToViewport(viewProj, worldCenter, rect);
        REQUIRE(screenPt.has_value());
        const float u = (screenPt->x - rect.x) / rect.width;
        const float v = (screenPt->y - rect.y) / rect.height;
        const auto ray = ar::app::buildCameraRay(cam, rect.width, rect.height, u, v);
        REQUIRE(ray.has_value());

        const auto picked = session.pickNodeByRay(ray->origin, ray->direction);
        REQUIRE(picked.has_value());
        CHECK(*picked == kPillarA);

        // Aiming straight up into empty sky returns nullopt.
        CHECK_FALSE(session.pickNodeByRay(cam.position, {0.F, 1.F, 0.F}).has_value());

        // Hiding pillar A prevents picking it along the same ray.
        REQUIRE(session.setNodeVisibility(kPillarA, false, true).has_value());
        const auto pickedAfterHide = session.pickNodeByRay(ray->origin, ray->direction);
        CHECK((!pickedAfterHide.has_value() || *pickedAfterHide != kPillarA));
    }

    // 2. Parent-child world/local transform accuracy with Gizmo Translate/Rotate/Scale,
    //    drag coalescing, Esc cancel, unified material+transform undo/redo, and stale gen guard.
    TempDir temp(testOutputRoot(), "editor-gizmo-hierarchy");
    const fs::path hierarchyScene = temp.path / "hierarchy.json";
    {
        // Parent (id=10) at (1, 0, 0) rotated +90 deg around Y; child (id=20) at local (0, 0, 2).
        // World position of child = (1, 0, 0) + RotY(90)*(0, 0, 2) = (3, 0, 0).
        const float s45 = std::sin(3.14159265F * 0.25F);
        const float c45 = std::cos(3.14159265F * 0.25F);
        nlohmann::json doc = {
            {"version", 2},
            {"camera",
             {{"position", {3.0, 2.0, 8.0}},
              {"orientation", {0.0, 0.0, 0.0, 1.0}},
              {"fov_y", 0.7853982},
              {"near", 0.1},
              {"far", 100.0}}},
            {"objects",
             {{{"id", 10},
               {"name", "ParentRig"},
               {"position", {1.0, 0.0, 0.0}},
               {"rotation", {0.0, s45, 0.0, c45}},
               {"scale", {1.0, 1.0, 1.0}}},
              {{"id", 20},
               {"name", "ChildPillar"},
               {"parent", 10},
               {"asset", "pillar.gltf"},
               {"position", {0.0, 0.0, 2.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.0, 1.0, 1.0}},
               {"visible", true},
               {"cast_shadows", true}}}}};
        std::ofstream out(hierarchyScene, std::ios::binary);
        out << doc.dump(2);
    }

    StaticSceneSession session(showroomAssets, true);
    REQUIRE(session.open(hierarchyScene).has_value());
    const auto child0 = session.findSceneNode(20u);
    REQUIRE(child0.has_value());
    CHECK(child0->worldMatrix[12] == Catch::Approx(3.0F).margin(1e-3F));
    CHECK(child0->worldMatrix[13] == Catch::Approx(0.0F).margin(1e-3F));
    CHECK(child0->worldMatrix[14] == Catch::Approx(0.0F).margin(1e-3F));

    ar::app::CommandService history;
    SceneCommandBackend backend(session);
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};
    const auto flush = [&] { REQUIRE_FALSE(history.flush(env).anyFailed); };
    const ar::scene::Transform startLocal{child0->position, child0->rotation, child0->scale};
    for (float dx : {0.5F, 1.2F, 2.F}) {
        auto matrix = child0->worldMatrix;
        matrix[12] += dx;
        const auto local = ar::app::localTransformFromGizmo(
            GizmoMode::Translate, startLocal, child0->parentWorldMatrix, matrix);
        REQUIRE(local);
        ar::app::PreviewTransaction preview{};
        preview.key = "transform";
        preview.sceneGeneration = session.sceneGeneration();
        preview.applyLatest =
            [&, target = *local](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
            auto r = e.nodes.updateNodeTransform(
                {session.sceneGeneration(), 20u, target.position, target.rotation, target.scale});
            if (!r) {
                return std::unexpected(r.error());
            }
            return {};
        };
        preview.revertToInitial =
            [&](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
            auto r = e.nodes.updateNodeTransform(
                {session.sceneGeneration(),
                 20u,
                 startLocal.position,
                 startLocal.rotation,
                 startLocal.scale});
            if (!r) {
                return std::unexpected(r.error());
            }
            return {};
        };
        preview.buildCommitCommand = [&, target = *local] {
            return std::make_unique<ar::app::TransformEditCmd>(
                session.sceneGeneration(), 20, startLocal, target);
        };
        history.updatePreview(std::move(preview));
        flush();
    }
    history.requestCommitPreview();
    flush();
    CHECK(history.undoCount() == 1u);
    const auto moved = *session.findSceneNode(20);
    CHECK(moved.worldMatrix[12] == Catch::Approx(5.F).margin(1e-3F));
    CHECK(moved.position[2] == Catch::Approx(4.F).margin(1e-3F));
    auto scaledWorld = moved.worldMatrix;
    for (std::size_t i = 4; i < 8; ++i) {
        scaledWorld[i] *= 2.F;
    }
    const auto scaled = ar::app::localTransformFromGizmo(
        GizmoMode::Scale,
        {moved.position, moved.rotation, moved.scale},
        moved.parentWorldMatrix,
        scaledWorld);
    REQUIRE(scaled);
    ar::app::PreviewTransaction preview{};
    preview.key = "scale";
    preview.sceneGeneration = session.sceneGeneration();
    preview.applyLatest = [&](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
        auto r = e.nodes.updateNodeTransform(
            {session.sceneGeneration(), 20u, scaled->position, scaled->rotation, scaled->scale});
        if (!r) {
            return std::unexpected(r.error());
        }
        return {};
    };
    preview.revertToInitial = [&](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
        auto r = e.nodes.updateNodeTransform(
            {session.sceneGeneration(), 20u, moved.position, moved.rotation, moved.scale});
        if (!r) {
            return std::unexpected(r.error());
        }
        return {};
    };
    history.updatePreview(std::move(preview));
    flush();
    CHECK(session.findSceneNode(20)->scale[1] == Catch::Approx(2.F).margin(1e-2F));
    history.requestCancelPreview();
    flush();
    CHECK(history.undoCount() == 1u);
    CHECK(session.findSceneNode(20)->scale[1] == Catch::Approx(1.F).margin(1e-3F));
    auto mat = *session.findNodeMaterial(20);
    auto params = mat.parameters;
    params.roughnessFactor = 0.25F;
    history.enqueue(
        std::make_unique<ar::app::MaterialEditCmd>(
            mat.sceneGeneration,
            20,
            mat.materialId,
            ar::runtime::MaterialEditScope::SharedMaterial,
            mat.parameters,
            params));
    flush();
    CHECK(history.nextUndoLabel() == "Edit Material");
    history.requestUndo();
    flush();
    history.requestUndo();
    flush();
    CHECK(session.findSceneNode(20)->worldMatrix[12] == Catch::Approx(3.F).margin(1e-3F));
    history.enqueue(
        std::make_unique<ar::app::VisibilityEditCmd>(
            session.sceneGeneration(), 20, true, true, false, false));
    flush();
    CHECK_FALSE(session.findSceneNode(20)->visible);
    history.requestUndo();
    flush();
    CHECK(session.findSceneNode(20)->visible);

    // Stale generation guard: reopening scene increments sceneGeneration so old request is
    // rejected.
    const std::uint64_t oldGen = session.sceneGeneration();
    REQUIRE(session.open(hierarchyScene).has_value());
    CHECK(session.sceneGeneration() == oldGen + 1u);
    ar::runtime::TransformEditRequest staleReq{};
    staleReq.sceneGeneration = oldGen;
    staleReq.objectId = 20u;
    staleReq.position = {99.F, 0.F, 0.F};
    CHECK_FALSE(session.updateNodeTransform(staleReq).has_value());
    CHECK(session.findSceneNode(20u)->worldMatrix[12] == Catch::Approx(3.0F).margin(1e-3F));

    // E4a: Spawning a mesh node from asset root, failure rollback, and save/reopen persistence.
    {
        const std::size_t nodeCountBefore = session.sceneOutline().nodes.size();
        ar::scene::Transform spawnTr{};
        spawnTr.position = {1.5F, 0.34F, -0.5F};
        CHECK_FALSE(session.spawnMeshNode("nonexistent_asset.gltf", "Bad", spawnTr).has_value());
        CHECK(session.sceneOutline().nodes.size() == nodeCountBefore);

        auto spawned = session.spawnMeshNode("pillar.gltf", "SpawnedPillar", spawnTr);
        REQUIRE(spawned.has_value());
        CHECK(session.sceneOutline().nodes.size() == nodeCountBefore + 1u);
        CHECK(spawned->name == "SpawnedPillar");
        CHECK(spawned->position[0] == Catch::Approx(1.5F));

        const fs::path savedSpawnScene = temp.path / "spawned_saved.json";
        REQUIRE(session.save(savedSpawnScene).has_value());

        StaticSceneSession reopened(showroomAssets, true);
        REQUIRE(reopened.open(savedSpawnScene).has_value());
        const auto reloadedSpawn = reopened.findSceneNode(spawned->id);
        REQUIRE(reloadedSpawn.has_value());
        CHECK(reloadedSpawn->name == "SpawnedPillar");
        CHECK(reloadedSpawn->position[0] == Catch::Approx(1.5F));
    }
}

TEST_CASE(
    "Content Browser thumbnails, LRU eviction, invalidation, and Hierarchy asset labels",
    "[editor-scene-picking-and-gizmo]") {
    using ar::app::AssetEntryKind;
    using ar::app::ThumbnailManager;
    using ar::app::ThumbnailState;

    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const fs::path showroomAssets = showroomDir / "assets";
    const fs::path showroomScene = showroomDir / "scene.json";
    REQUIRE(fs::is_directory(showroomAssets));

    // 1. Real thumbnail pixel generation for Texture, HDR, and 3D glTF mesh.
    {
        auto texThumb = ar::app::generateAssetThumbnailPixels(
            showroomAssets, "floor_grid.png", AssetEntryKind::Texture, 64u);
        REQUIRE(texThumb.has_value());
        CHECK(texThumb->width == 64u);
        CHECK(texThumb->height == 64u);
        CHECK(texThumb->srgb);
        CHECK(texThumb->rgba.size() == 64u * 64u * 4u);

        auto hdrThumb = ar::app::generateAssetThumbnailPixels(
            showroomAssets, "studio_sky.hdr", AssetEntryKind::Hdr, 64u);
        REQUIRE(hdrThumb.has_value());
        CHECK(hdrThumb->rgba.size() == 64u * 64u * 4u);

        auto meshThumb = ar::app::generateAssetThumbnailPixels(
            showroomAssets, "pillar.gltf", AssetEntryKind::Mesh, 64u);
        REQUIRE(meshThumb.has_value());
        CHECK(meshThumb->rgba.size() == 64u * 64u * 4u);
        // Verify the 3D rasterizer produced non-uniform shaded pixels (not a flat solid fill).
        std::uint8_t minLuma = 255u;
        std::uint8_t maxLuma = 0u;
        for (std::size_t i = 0u; i < meshThumb->rgba.size(); i += 4u) {
            const std::uint8_t luma = static_cast<std::uint8_t>(
                (static_cast<std::uint32_t>(meshThumb->rgba[i]) +
                 static_cast<std::uint32_t>(meshThumb->rgba[i + 1u]) +
                 static_cast<std::uint32_t>(meshThumb->rgba[i + 2u])) /
                3u);
            minLuma = std::min(minLuma, luma);
            maxLuma = std::max(maxLuma, luma);
        }
        CHECK(static_cast<int>(maxLuma) - static_cast<int>(minLuma) > 20);

        auto missingThumb = ar::app::generateAssetThumbnailPixels(
            showroomAssets, "missing_asset.gltf", AssetEntryKind::Mesh, 64u);
        CHECK_FALSE(missingThumb.has_value());
    }

    // 2. Budgeted pump, (mtime, size) invalidation, LRU eviction, async worker, glTF dependency
    // fingerprint invalidation, and same-frame thrash protection.
    {
        ThumbnailManager mgr(2u, 1u, false); // synchronous mode for deterministic budget checks
        std::uint32_t nextSlot = 2u;
        std::vector<ar::render::OverlayTextureId> unregistered;
        auto registerFn = [&](const ar::render::OverlayTextureDesc& desc)
            -> std::expected<ar::render::OverlayTextureId, ar::core::Error> {
            REQUIRE(desc.width == 128u);
            REQUIRE(desc.height == 128u);
            REQUIRE(desc.rgba.size() == 128u * 128u * 4u);
            ar::render::OverlayTextureId id{};
            id.index = nextSlot++;
            id.generation = 1u;
            return id;
        };
        auto unregisterFn =
            [&](ar::render::OverlayTextureId id) -> std::expected<void, ar::core::Error> {
            unregistered.push_back(id);
            return {};
        };

        mgr.setAssetRoot(showroomAssets, unregisterFn);

        const auto v1 = mgr.requestVisible("floor_grid.png", AssetEntryKind::Texture, 100, 10u);
        const auto v2 = mgr.requestVisible("studio_sky.hdr", AssetEntryKind::Hdr, 200, 20u);
        const auto v3 = mgr.requestVisible("pillar.gltf", AssetEntryKind::Mesh, 300, 30u);
        CHECK(v1.state == ThumbnailState::Pending);
        CHECK(v2.state == ThumbnailState::Pending);
        CHECK(v3.state == ThumbnailState::Pending);

        // Budget = 1: only 1 thumbnail uploaded per pump.
        CHECK(mgr.pump(registerFn, unregisterFn) == 1u);
        CHECK(mgr.stats().readyCount == 1u);
        CHECK(mgr.pump(registerFn, unregisterFn) == 1u);
        CHECK(mgr.stats().readyCount == 2u);
        CHECK(unregistered.empty());

        // 3rd thumbnail exceeds capacity 2 (older entries from prior frames are evictable).
        CHECK(mgr.pump(registerFn, unregisterFn) == 1u);
        CHECK(mgr.stats().readyCount == 2u);
        CHECK(mgr.stats().evictedCount == 1u);
        CHECK(unregistered.size() == 1u);

        // Modifying mtime invalidates a ready entry and re-queues it.
        const auto beforeMod = mgr.requestVisible("pillar.gltf", AssetEntryKind::Mesh, 300, 30u);
        CHECK(beforeMod.state == ThumbnailState::Ready);
        const auto afterMod = mgr.requestVisible("pillar.gltf", AssetEntryKind::Mesh, 999, 35u);
        CHECK(afterMod.state == ThumbnailState::Pending);

        // Shutdown retires all remaining GPU textures cleanly.
        const std::size_t unregBeforeShutdown = unregistered.size();
        mgr.shutdown(unregisterFn);
        CHECK(unregistered.size() > unregBeforeShutdown);
        CHECK(mgr.stats().readyCount == 0u);

        // 2b. Same-frame thrash protection: when visible count (3) > capacity (2) on the SAME
        // frame, pump does not thrash already-visible entries.
        ThumbnailManager thrashMgr(2u, 4u, false);
        thrashMgr.setAssetRoot(showroomAssets, unregisterFn);
        static_cast<void>(
            thrashMgr.requestVisible("floor_grid.png", AssetEntryKind::Texture, 100, 10u));
        static_cast<void>(
            thrashMgr.requestVisible("studio_sky.hdr", AssetEntryKind::Hdr, 200, 20u));
        CHECK(thrashMgr.pump(registerFn, unregisterFn) == 2u);
        // Re-mark both ready entries AND a 3rd entry visible in the same frame -> must not evict.
        static_cast<void>(
            thrashMgr.requestVisible("floor_grid.png", AssetEntryKind::Texture, 100, 10u));
        static_cast<void>(
            thrashMgr.requestVisible("studio_sky.hdr", AssetEntryKind::Hdr, 200, 20u));
        static_cast<void>(thrashMgr.requestVisible("pillar.gltf", AssetEntryKind::Mesh, 300, 30u));
        CHECK(thrashMgr.pump(registerFn, unregisterFn) == 0u);
        CHECK(thrashMgr.stats().evictedCount == 0u);
        thrashMgr.shutdown(unregisterFn);

        // 2c. Background async worker generates thumbnails off the main thread, re-queues stale
        // in-flight modifications cleanly (T103), and joins safely on shutdown.
        ThumbnailManager asyncMgr(8u, 4u, true);
        asyncMgr.setAssetRoot(showroomAssets, unregisterFn);
        static_cast<void>(
            asyncMgr.requestVisible("floor_grid.png", AssetEntryKind::Texture, 100, 10u, 1001ull));
        static_cast<void>(
            asyncMgr.requestVisible("pillar.gltf", AssetEntryKind::Mesh, 300, 30u, 2001ull));
        // First pump dispatches jobs to worker thread.
        static_cast<void>(asyncMgr.pump(registerFn, unregisterFn));
        asyncMgr.waitForBackgroundJobs();
        // T103 interleaved modification: asset changes while old job result is still undrained.
        const auto midChange =
            asyncMgr.requestVisible("pillar.gltf", AssetEntryKind::Mesh, 301, 31u, 2002ull);
        CHECK(midChange.state == ThumbnailState::Pending);
        // Drain: floor_grid.png uploads (1), stale pillar.gltf result is discarded and re-queued.
        CHECK(asyncMgr.pump(registerFn, unregisterFn) == 1u);
        asyncMgr.waitForBackgroundJobs();
        // Next drain uploads the fresh pillar.gltf thumbnail -> Ready (never stuck in Pending).
        CHECK(asyncMgr.pump(registerFn, unregisterFn) == 1u);
        CHECK(asyncMgr.stats().readyCount == 2u);
        const auto afterFresh =
            asyncMgr.requestVisible("pillar.gltf", AssetEntryKind::Mesh, 301, 31u, 2002ull);
        CHECK(afterFresh.state == ThumbnailState::Ready);
        asyncMgr.shutdown(unregisterFn);

        // 2d. glTF dependency fingerprint changes when an external companion (.bin) is modified
        // even if the .gltf file itself is untouched.
        TempDir depTemp(testOutputRoot(), "thumb-dep-fp");
        fs::copy_file(showroomAssets / "pillar.gltf", depTemp.path / "pillar.gltf");
        fs::copy_file(showroomAssets / "unit_box.bin", depTemp.path / "unit_box.bin");
        fs::copy_file(showroomAssets / "white.png", depTemp.path / "white.png");
        const auto fp1 = ar::app::computeAssetContentFingerprint(
            depTemp.path, "pillar.gltf", AssetEntryKind::Mesh, 100, 10u);
        {
            std::ofstream appendBin(
                depTemp.path / "unit_box.bin", std::ios::binary | std::ios::app);
            appendBin << "extra_bytes";
        }
        const auto fp2 = ar::app::computeAssetContentFingerprint(
            depTemp.path, "pillar.gltf", AssetEntryKind::Mesh, 100, 10u);
        CHECK(fp1 != fp2);
    }

    // 3. Hierarchy SceneOutlineNode populates assetName from mesh asset stem.
    {
        ar::runtime::StaticSceneSession session(showroomAssets, true);
        REQUIRE(session.open(showroomScene).has_value());
        const auto& outline = session.sceneOutline();
        bool foundPillarAssetName = false;
        for (const auto& node : outline.nodes) {
            if (node.assetName == "pillar") {
                foundPillarAssetName = true;
                break;
            }
        }
        CHECK(foundPillarAssetName);
    }

    // 4. Transactional AssetImporter: glTF isolation, conflict Rename/Skip safety, missing-dep
    // atomic rollback, and Succeeded/Partial/Failed outcomes.
    {
        TempDir temp(testOutputRoot(), "asset-import");
        const fs::path dstAssets = temp.path / "assets";
        fs::create_directories(dstAssets);

        // Default options isolate .gltf into <target>/<stem>/ so shared texture names never
        // collide.
        const auto imported = ar::app::importAssetFiles(
            {showroomAssets / "pillar.gltf",
             showroomAssets / "floor_grid.png",
             showroomAssets / "studio_sky.hdr"},
            dstAssets,
            "imported");
        REQUIRE(imported.outcome() == ar::app::AssetImportOutcome::Succeeded);
        CHECK(imported.importedRelativePaths.size() == 3u);
        CHECK(imported.copiedDependencyCount >= 1u);
        CHECK(imported.errors.empty());
        CHECK(fs::is_regular_file(dstAssets / "imported" / "pillar" / "pillar.gltf"));
        CHECK(fs::is_regular_file(dstAssets / "imported" / "pillar" / "unit_box.bin"));
        CHECK(fs::is_regular_file(dstAssets / "imported" / "floor_grid.png"));
        CHECK(fs::is_regular_file(dstAssets / "imported" / "studio_sky.hdr"));

        // Re-importing same files under default Rename policy creates _1 copies without clobbering.
        const auto renamedDup = ar::app::importAssetFiles(
            {showroomAssets / "pillar.gltf", showroomAssets / "floor_grid.png"},
            dstAssets,
            "imported");
        REQUIRE(renamedDup.outcome() == ar::app::AssetImportOutcome::Succeeded);
        CHECK(fs::is_regular_file(dstAssets / "imported" / "pillar_1" / "pillar.gltf"));
        CHECK(fs::is_regular_file(dstAssets / "imported" / "floor_grid_1.png"));

        // Skip policy skips existing assets cleanly and reports Partial/Failed accurately.
        ar::app::AssetImportOptions skipOpts{};
        skipOpts.conflictPolicy = ar::app::ImportConflictPolicy::Skip;
        const auto skipped = ar::app::importAssetFiles(
            {showroomAssets / "floor_grid.png", showroomAssets / "white.png"},
            dstAssets,
            "imported",
            skipOpts);
        CHECK(skipped.outcome() == ar::app::AssetImportOutcome::Partial);
        CHECK(skipped.importedRelativePaths.size() == 1u);
        CHECK(skipped.skippedFiles.size() == 1u);

        // Missing companion .bin rejects the entire glTF atomically with zero partial files left.
        const fs::path brokenSrc = temp.path / "broken_model.gltf";
        {
            std::ofstream outGltf(brokenSrc);
            outGltf
                << R"({"asset":{"version":"2.0"},"buffers":[{"uri":"nonexistent.bin","byteLength":4}]})";
        }
        const auto brokenRes = ar::app::importAssetFiles({brokenSrc}, dstAssets, "imported");
        CHECK(brokenRes.outcome() == ar::app::AssetImportOutcome::Failed);
        CHECK_FALSE(fs::exists(dstAssets / "imported" / "broken_model"));

        const auto badExt = ar::app::importAssetFiles({showroomScene}, dstAssets, "imported");
        CHECK(badExt.outcome() == ar::app::AssetImportOutcome::Failed);
        CHECK_FALSE(badExt.errors.empty());

        const auto badTarget =
            ar::app::importAssetFiles({showroomAssets / "white.png"}, dstAssets, "../escape");
        CHECK(badTarget.outcome() == ar::app::AssetImportOutcome::Failed);
        CHECK_FALSE(badTarget.errors.empty());

        // T104: Non-isolated flat glTF import stages all files before publishing, respects conflict
        // policies, leaves zero temp/backup files, and rejects incomplete glTF atomically.
        ar::app::AssetImportOptions flatOpts{};
        flatOpts.isolateGltfDirectory = false;
        flatOpts.conflictPolicy = ar::app::ImportConflictPolicy::Skip;
        const auto flatFirst = ar::app::importAssetFiles(
            {showroomAssets / "pillar.gltf"}, dstAssets, "flat", flatOpts);
        REQUIRE(flatFirst.outcome() == ar::app::AssetImportOutcome::Succeeded);
        CHECK(fs::is_regular_file(dstAssets / "flat" / "pillar.gltf"));
        CHECK(fs::is_regular_file(dstAssets / "flat" / "unit_box.bin"));

        const auto flatSkip = ar::app::importAssetFiles(
            {showroomAssets / "pillar.gltf"}, dstAssets, "flat", flatOpts);
        CHECK(flatSkip.outcome() == ar::app::AssetImportOutcome::Failed);
        CHECK(flatSkip.skippedFiles.size() == 1u);

        flatOpts.conflictPolicy = ar::app::ImportConflictPolicy::Overwrite;
        const auto flatOverwrite = ar::app::importAssetFiles(
            {showroomAssets / "pillar.gltf"}, dstAssets, "flat", flatOpts);
        REQUIRE(flatOverwrite.outcome() == ar::app::AssetImportOutcome::Succeeded);
        for (const auto& e : fs::directory_iterator(dstAssets / "flat")) {
            const auto name = e.path().filename().string();
            CHECK(name.rfind(".ar_imp_", 0u) != 0u);
        }

        const auto flatBroken = ar::app::importAssetFiles({brokenSrc}, dstAssets, "flat", flatOpts);
        CHECK(flatBroken.outcome() == ar::app::AssetImportOutcome::Failed);
        CHECK_FALSE(fs::exists(dstAssets / "flat" / "broken_model.gltf"));
    }

    // 5. Node rename, duplicate, remove (subtree), reparent (cycle guard), directional light save
    // roundtrip, and Ctrl+D / Delete shortcuts.
    {
        TempDir temp(testOutputRoot(), "node-ops");
        ar::runtime::StaticSceneSession session(showroomAssets, true);
        REQUIRE(session.open(showroomScene).has_value());

        const auto origNodes = session.sceneOutline().nodes;
        REQUIRE(origNodes.size() >= 2u);
        const std::uint64_t nodeA = origNodes[0].id;
        const std::uint64_t nodeB = origNodes[1].id;

        // Rename nodeA and verify outline updates immediately.
        auto renamed = session.renameNode(nodeA, "HeroFloor");
        REQUIRE(renamed.has_value());
        CHECK(renamed->name == "HeroFloor");
        CHECK(session.findSceneNode(nodeA)->name == "HeroFloor");

        // Duplicate nodeB: offset X by +0.5m, gets "Copy" suffix, draws increase by 1.
        const std::size_t drawsBeforeDup = session.input()->draws.size();
        auto dup = session.duplicateNode(nodeB);
        REQUIRE(dup.has_value());
        CHECK(dup->id != nodeB);
        CHECK(dup->name.find("Copy") != std::string::npos);
        CHECK(session.input()->draws.size() == drawsBeforeDup + 1u);

        // Reparent dup under nodeA (KeepWorld), then verify cycle rejection (nodeA under dup).
        REQUIRE(
            session.setNodeParent(dup->id, nodeA, ar::scene::ReparentMode::KeepWorld).has_value());
        CHECK(session.findSceneNode(dup->id)->parentId == nodeA);
        CHECK_FALSE(
            session.setNodeParent(nodeA, dup->id, ar::scene::ReparentMode::KeepWorld).has_value());

        // Directional light persistence via save/reopen.
        ar::scene::DirectionalLight customLight{};
        customLight.direction = {-0.2F, -0.9F, -0.35F};
        customLight.color = {1.0F, 0.85F, 0.7F};
        customLight.intensity = 9.5F;
        customLight.castShadows = false;
        REQUIRE(session.setDirectionalLight(customLight).has_value());

        const fs::path savedPath = temp.path / "node_ops_saved.json";
        REQUIRE(session.save(savedPath).has_value());

        ar::runtime::StaticSceneSession reopened(showroomAssets, true);
        REQUIRE(reopened.open(savedPath).has_value());
        CHECK(reopened.findSceneNode(nodeA)->name == "HeroFloor");
        REQUIRE(reopened.findSceneNode(dup->id).has_value());
        CHECK(reopened.findSceneNode(dup->id)->parentId == nodeA);
        REQUIRE(reopened.scene()->directionalLight().has_value());
        CHECK(reopened.scene()->directionalLight()->intensity == Catch::Approx(9.5F));
        CHECK_FALSE(reopened.scene()->directionalLight()->castShadows);

        // Removing nodeA removes both nodeA and its child dup cleanly from scene and draws.
        const std::size_t drawsBeforeRemove = session.input()->draws.size();
        REQUIRE(session.removeNode(nodeA).has_value());
        CHECK_FALSE(session.findSceneNode(nodeA).has_value());
        CHECK_FALSE(session.findSceneNode(dup->id).has_value());
        CHECK(session.input()->draws.size() == drawsBeforeRemove - 2u);

        // Ctrl+D and Delete shortcuts in EditorShell emit expected actions when a node is selected.
        ar::app::EditorShell shell(ar::app::EditorShellConfig{});
        REQUIRE(shell.buildFontAtlas().atlas.width > 0u);
        shell.setSelection({session.sceneGeneration(), nodeB});

        auto makeKeyInput = [&](ar::platform::KeyCode key, std::uint8_t mods) {
            ar::app::EditorFrameInput fi{};
            fi.deltaSeconds = 1.0F / 60.F;
            fi.windowInput = makeSteadyWindowInput(1280, 720);
            fi.outline = &session.sceneOutline();
            ar::platform::UiInputEvent ev{};
            ev.kind = ar::platform::UiInputEvent::Kind::Key;
            ev.key = key;
            ev.pressed = true;
            ev.modifiers = mods;
            fi.windowInput.uiEvents.push_back(ev);
            return fi;
        };
        const auto dupAct =
            shell.tick(makeKeyInput(ar::platform::KeyCode::D, ar::platform::kKeyModCtrl));
        REQUIRE(dupAct.requestedDuplicateNode.has_value());
        CHECK(*dupAct.requestedDuplicateNode == nodeB);

        const auto delAct = shell.tick(makeKeyInput(ar::platform::KeyCode::Delete, 0u));
        REQUIRE(delAct.requestedDeleteNode.has_value());
        CHECK(*delAct.requestedDeleteNode == nodeB);
    }

    // 6. E1c PostProcessSettings validation and Bloom mip chain clamping (1x1, odd, large).
    {
        ar::render::PostProcessSettings defaults{};
        CHECK(ar::render::isValidPostProcessSettings(defaults));
        CHECK_FALSE(defaults.bloom.enabled);
        CHECK_FALSE(defaults.fxaa.enabled);
        CHECK(defaults.toneMapping.mode == ar::render::ToneMapMode::ACES);

        auto bad = defaults;
        bad.bloom.threshold = -0.1F;
        CHECK_FALSE(ar::render::isValidPostProcessSettings(bad));
        bad = defaults;
        bad.bloom.intensity = std::numeric_limits<float>::quiet_NaN();
        CHECK_FALSE(ar::render::isValidPostProcessSettings(bad));
        bad = defaults;
        bad.bloom.mipCount = 0u;
        CHECK_FALSE(ar::render::isValidPostProcessSettings(bad));

        CHECK(ar::render::BloomPass::computeMipCount({1u, 1u}, 5u) == 1u);
        CHECK(ar::render::BloomPass::computeMipCount({17u, 9u}, 5u) == 4u);
        CHECK(ar::render::BloomPass::computeMipCount({1920u, 1080u}, 5u) == 5u);
    }

    // 7. Unified undo/redo for Material -> Transform -> Rename -> Reparent -> Delete Subtree ->
    // Undo Delete -> Undo Reparent -> Undo Rename -> Undo Transform -> Undo Material ->
    // Save/Reopen, plus F-key focus shortcut.
    {
        TempDir temp(testOutputRoot(), "unified-undo");
        ar::runtime::StaticSceneSession session(showroomAssets, true);
        REQUIRE(session.open(showroomScene).has_value());
        ar::app::CommandService history;
        SceneCommandBackend backend(session);
        ar::app::EditorSelection selection{};
        ar::app::CommandEnv env{backend, selection, {}};
        const auto flush = [&] { REQUIRE_FALSE(history.flush(env).anyFailed); };
        const auto gen = session.sceneGeneration();
        const auto origNodes = session.sceneOutline().nodes;
        REQUIRE(origNodes.size() >= 2u);
        const auto parentId = origNodes[0].id, targetId = origNodes[1].id;
        const auto origTarget = session.findSceneNode(targetId);
        const auto origMat = session.findNodeMaterial(targetId);
        REQUIRE(origTarget);
        REQUIRE(origMat);
        const float origRoughness = origMat->parameters.roughnessFactor;
        auto params = origMat->parameters;
        params.roughnessFactor = 0.91F;
        history.enqueue(
            std::make_unique<ar::app::MaterialEditCmd>(
                gen,
                targetId,
                origMat->materialId,
                ar::runtime::MaterialEditScope::InstanceOverride,
                origMat->parameters,
                params,
                "Override",
                origMat->isInstanceOverride));
        flush();
        ar::scene::Transform before{origTarget->position, origTarget->rotation, origTarget->scale};
        auto moved = before;
        moved.position[0] += 2.F;
        history.enqueue(std::make_unique<ar::app::TransformEditCmd>(gen, targetId, before, moved));
        flush();
        ar::app::EditorFrameActions actions{};
        actions.requestedNodeRename = ar::app::EditorNodeRenameRequest{targetId, "EditedNode"};
        ar::app::enqueueSceneNodeActions(history, gen, actions);
        flush();
        actions = {};
        actions.requestedNodeReparent = ar::app::EditorNodeReparentRequest{targetId, parentId};
        ar::app::enqueueSceneNodeActions(history, gen, actions);
        flush();
        actions = {};
        actions.requestedDeleteNode = parentId;
        selection = {gen, targetId};
        ar::app::enqueueSceneNodeActions(history, gen, actions);
        flush();
        CHECK_FALSE(selection.valid());
        CHECK_FALSE(session.findSceneNode(targetId));
        history.requestUndo();
        flush();
        REQUIRE(session.findSceneNode(targetId));
        CHECK(session.findSceneNode(targetId)->parentId == parentId);
        CHECK(
            session.findNodeMaterial(targetId)->parameters.roughnessFactor == Catch::Approx(0.91F));
        history.requestUndo();
        flush();
        CHECK(session.findSceneNode(targetId)->parentId == origTarget->parentId);
        history.requestUndo();
        flush();
        CHECK(session.findSceneNode(targetId)->name == origTarget->name);
        history.requestUndo();
        flush();
        CHECK(session.findSceneNode(targetId)->position == origTarget->position);
        history.requestUndo();
        flush();
        CHECK_FALSE(session.findNodeMaterial(targetId)->isInstanceOverride);
        CHECK(
            session.findNodeMaterial(targetId)->parameters.roughnessFactor ==
            Catch::Approx(origRoughness));
        // A rejected GPU preparation cannot publish the node or overwrite caller recovery state.
        ar::runtime::SceneSubtreeSnapshot rejectedUndo{};
        rejectedUndo.rootId = 999;
        const auto rejectedCount = session.sceneOutline().nodes.size();
        auto rejectedSpawn = session.spawnMeshNode(
            "pillar.gltf",
            "Rejected",
            {},
            ar::scene::kNoParent,
            [](const ar::runtime::ScenePrepareView&)
                -> std::expected<void, ar::runtime::StaticSceneError> {
                return std::unexpected(
                    ar::runtime::StaticSceneError{
                        ar::runtime::StaticSceneStage::Asset, {}, "rejected publication"});
            },
            &rejectedUndo);
        CHECK_FALSE(rejectedSpawn);
        CHECK(rejectedUndo.rootId == 999);
        CHECK(session.sceneOutline().nodes.size() == rejectedCount);
        // Creation uses the same deferred path and prepared snapshot; redo keeps stable IDs.
        actions = {};
        actions.requestedSpawnMesh = ar::app::EditorSpawnMeshRequest{"pillar.gltf", "Queued", {}};
        const auto countBefore = session.sceneOutline().nodes.size();
        ar::app::enqueueSceneNodeActions(history, gen, actions);
        CHECK(session.sceneOutline().nodes.size() == countBefore);
        const auto historyBefore = history.undoCount();
        const auto pendingReceipt = history.flush(env);
        REQUIRE(pendingReceipt.hasPendingCommands);
        REQUIRE(history.hasPendingCommands());
        CHECK(history.isDirty());
        CHECK(history.undoCount() == historyBefore);
        CHECK(session.sceneOutline().nodes.size() == countBefore);
        bool wrotePending = false;
        const ar::app::DocumentService pendingDocument("pending.json");
        CHECK_FALSE(pendingDocument.save(
            history, env, pendingReceipt, [&](const auto&) -> std::expected<void, ar::core::Error> {
                wrotePending = true;
                return {};
            }));
        CHECK_FALSE(wrotePending);
        CHECK(history.hasPendingCommands());
        REQUIRE(history.cancelPendingEdits(env));
        CHECK_FALSE(history.hasPendingCommands());
        CHECK(history.undoCount() == historyBefore);
        ar::app::enqueueSceneNodeActions(history, gen, actions);
        flush();
        REQUIRE(history.hasPendingCommands());
        const auto importDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (history.hasPendingCommands() && std::chrono::steady_clock::now() < importDeadline) {
            flush();
            std::this_thread::yield();
        }
        REQUIRE_FALSE(history.hasPendingCommands());
        CHECK(history.undoCount() == historyBefore + 1u);
        const auto spawnedId = selection.objectId;
        REQUIRE(session.findSceneNode(spawnedId));
        history.requestUndo();
        flush();
        CHECK_FALSE(session.findSceneNode(spawnedId));
        history.requestRedo();
        flush();
        REQUIRE(session.findSceneNode(spawnedId));
        actions = {};
        actions.requestedDuplicateNode = spawnedId;
        ar::app::enqueueSceneNodeActions(history, gen, actions);
        flush();
        const auto duplicateId = selection.objectId;
        CHECK(duplicateId != spawnedId);
        history.requestUndo();
        flush();
        CHECK_FALSE(session.findSceneNode(duplicateId));
        history.requestUndo();
        flush();
        CHECK_FALSE(session.findSceneNode(spawnedId));

        // Save and reopen roundtrip confirms clean restored state.
        const fs::path savedPath = temp.path / "unified_undo_saved.json";
        REQUIRE(session.save(savedPath).has_value());
        ar::runtime::StaticSceneSession reopened(showroomAssets, true);
        REQUIRE(reopened.open(savedPath).has_value());
        CHECK(reopened.findSceneNode(targetId)->name == origTarget->name);
        CHECK(reopened.findSceneNode(targetId)->parentId == origTarget->parentId);
        CHECK(
            reopened.findNodeMaterial(targetId)->parameters.roughnessFactor ==
            Catch::Approx(origRoughness).margin(1e-3F));

        // F-key focus shortcut in EditorShell emits requestedFocusNode.
        ar::app::EditorShell shell(ar::app::EditorShellConfig{});
        REQUIRE(shell.buildFontAtlas().atlas.width > 0u);
        shell.setSelection({gen, targetId});
        ar::app::EditorFrameInput fi{};
        fi.deltaSeconds = 1.0F / 60.F;
        fi.windowInput = makeSteadyWindowInput(1280, 720);
        fi.outline = &session.sceneOutline();
        ar::platform::UiInputEvent fEv{};
        fEv.kind = ar::platform::UiInputEvent::Kind::Key;
        fEv.key = ar::platform::KeyCode::F;
        fEv.pressed = true;
        fi.windowInput.uiEvents.push_back(fEv);
        const auto fAct = shell.tick(fi);
        REQUIRE(fAct.requestedFocusNode.has_value());
        CHECK(*fAct.requestedFocusNode == targetId);

        // Switching scenes while a mesh prefetch is pending clears queues/history without
        // publishing a late node or leaving a stale runtime prefetch behind.
        actions = {};
        actions.requestedSpawnMesh =
            ar::app::EditorSpawnMeshRequest{"pillar.gltf", "PendingBeforeSwitch", {}};
        ar::app::enqueueSceneNodeActions(history, gen, actions);
        flush();
        REQUIRE(history.hasPendingCommands());
        REQUIRE(session.open(showroomScene).has_value());
        const auto switchedGen = session.sceneGeneration();
        REQUIRE(switchedGen != gen);
        const auto switchedNodeCount = session.sceneOutline().nodes.size();
        for (int frame = 0; frame < 4; ++frame) {
            flush();
            std::this_thread::yield();
        }
        CHECK_FALSE(history.hasPendingCommands());
        CHECK(history.undoCount() == 0u);
        CHECK(history.redoCount() == 0u);
        CHECK_FALSE(history.isDirty());
        CHECK(session.sceneOutline().nodes.size() == switchedNodeCount);
        for (const auto& outlineNode : session.sceneOutline().nodes) {
            CHECK(outlineNode.name != "PendingBeforeSwitch");
        }
    }
}

TEST_CASE(
    "ImGuizmo standard projection and parent conversion reject invalid transforms",
    "[editor-scene-picking-and-gizmo]") {
    ar::render::StaticCamera camera{};
    camera.position = {0.F, 0.F, 5.F};
    camera.orientation = {0.F, 0.F, 0.F, 1.F};
    camera.nearPlane = 0.1F;
    camera.farPlane = 100.F;
    const auto matrices = ar::app::buildGizmoCameraMatrices(camera, 800.F, 600.F);
    const glm::mat4 projection = glm::make_mat4(matrices.projection.data());
    for (const auto [distance, expected] : {std::pair{0.1F, -1.F}, std::pair{100.F, 1.F}}) {
        const glm::vec4 clip = projection * glm::vec4(0.F, 0.F, -distance, 1.F);
        CHECK(clip.z / clip.w == Catch::Approx(expected).margin(1e-5F));
    }
    std::array<float, 16> parent{};
    const auto parentMatrix = ar::core::composeTrs(
        {2.F, 3.F, 4.F}, glm::angleAxis(0.7F, glm::vec3(0.F, 1.F, 0.F)), {2.F, 3.F, 4.F});
    std::copy_n(glm::value_ptr(parentMatrix), 16u, parent.begin());
    ar::scene::Transform initial{};
    initial.position = {1.F, 2.F, 3.F};
    auto worldMatrix =
        parentMatrix *
        ar::core::composeTrs({1.F, 2.F, 3.F}, glm::quat(1.F, 0.F, 0.F, 0.F), {1.F, 1.F, 1.F});
    worldMatrix[3].x += 2.F;
    std::array<float, 16> world{};
    std::copy_n(glm::value_ptr(worldMatrix), 16u, world.begin());
    const auto result =
        ar::app::localTransformFromGizmo(ar::app::GizmoMode::Translate, initial, parent, world);
    REQUIRE(result);
    const auto recovered = parentMatrix * ar::core::composeTrs(
                                              glm::make_vec3(result->position.data()),
                                              glm::quat(1.F, 0.F, 0.F, 0.F),
                                              {1.F, 1.F, 1.F});
    for (int i = 0; i < 3; ++i) {
        CHECK(recovered[3][i] == Catch::Approx(worldMatrix[3][i]).margin(1e-4F));
    }
    CHECK(result->rotation == initial.rotation);
    CHECK(result->scale == initial.scale);
    parent.fill(0.F);
    CHECK_FALSE(
        ar::app::localTransformFromGizmo(ar::app::GizmoMode::Translate, initial, parent, world));
}

TEST_CASE(
    "Native ImGuizmo screen drag is continuous and owns viewport hit testing",
    "[editor-scene-picking-and-gizmo]") {
    struct ContextScope {
        ImGuiContext* previous = ImGui::GetCurrentContext();
        ImGuiContext* current = ImGui::CreateContext();
        ~ContextScope() {
            ImGuizmo::Enable(false);
            ImGui::DestroyContext(current);
            ImGui::SetCurrentContext(previous);
            ImGuizmo::SetImGuiContext(previous);
        }
    } scope;
    ImGuizmo::SetImGuiContext(scope.current);
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1200.F, 900.F};
    io.DeltaTime = 1.F / 60.F;
    io.ConfigInputTrickleEventQueue = false;
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    ar::render::StaticCamera camera{};
    camera.position = {0.F, 0.F, 5.F};
    camera.orientation = {0.F, 0.F, 0.F, 1.F};
    camera.nearPlane = .1F;
    camera.farPlane = 100.F;
    auto matrices = ar::app::buildGizmoCameraMatrices(camera, 800.F, 600.F);
    const ar::render::ViewportRect rect{100.F, 80.F, 800.F, 600.F};
    std::array<float, 16> world{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    auto frame = [&](float x, float y, bool down, bool enabled = true) {
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGuizmo::BeginFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({1200, 900});
        ImGui::Begin("Gizmo regression", nullptr, ImGuiWindowFlags_NoDecoration);
        const auto interaction =
            ar::app::drawSceneGizmo(matrices, ar::app::GizmoMode::Translate, rect, world, enabled);
        ImGui::End();
        ImGui::Render();
        return interaction;
    };
    frame(0, 0, false);
    float grabX = 0.F;
    // Locate the actual X-axis handle, outside the central/free-translation control.
    for (float x = 525.F; x < 590.F; x += 2.F) {
        if (frame(x, 380.F, false).hovered) {
            grabX = x;
            break;
        }
    }
    REQUIRE(grabX > 0.F);
    REQUIRE(frame(grabX, 380.F, true).usingGizmo);
    float previousX = world[12];
    for (float dx : {10.F, 20.F, 30.F, 40.F}) {
        REQUIRE(frame(grabX + dx, 380.F, true).usingGizmo);
        CHECK(world[12] > previousX);
        CHECK(world[13] == Catch::Approx(0.F).margin(1e-5F));
        CHECK(world[14] == Catch::Approx(0.F).margin(1e-5F));
        previousX = world[12];
    }
    const auto stopped = world;
    CHECK_FALSE(frame(grabX + 40.F, 380.F, true, false).usingGizmo);
    CHECK(world == stopped);
    frame(grabX + 40.F, 380.F, false, false);
    // The original bug was Z: test both screen directions with a camera looking at the origin.
    for (float yaw : {0.65F, -0.65F}) {
        world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        camera.position = {5.F * std::sin(yaw), 0.F, 5.F * std::cos(yaw)};
        const glm::quat orientation = glm::angleAxis(yaw, glm::vec3(0.F, 1.F, 0.F));
        camera.orientation = {orientation.x, orientation.y, orientation.z, orientation.w};
        matrices = ar::app::buildGizmoCameraMatrices(camera, 800.F, 600.F);
        const auto vp = ar::app::buildEditorViewProj(camera, 800.F, 600.F);
        const auto center = ar::app::projectWorldToViewport(vp, {0.F, 0.F, 0.F}, rect);
        const auto tip = ar::app::projectWorldToViewport(vp, {0.F, 0.F, 1.F}, rect);
        REQUIRE(center);
        REQUIRE(tip);
        const float length = std::hypot(tip->x - center->x, tip->y - center->y);
        const float sx = (tip->x - center->x) / length;
        const float sy = (tip->y - center->y) / length;
        bool found = false;
        float x = 0.F, y = 0.F;
        for (float distance = 24.F; distance < 100.F; distance += 2.F) {
            x = center->x + sx * distance;
            y = center->y + sy * distance;
            frame(x, y, false);
            if (ImGuizmo::IsOver(ImGuizmo::TRANSLATE_Z)) {
                found = true;
                break;
            }
        }
        REQUIRE(found);
        REQUIRE(frame(x, y, true).usingGizmo);
        float lastZ = world[14];
        for (float distance : {8.F, 16.F, 24.F, 32.F}) {
            REQUIRE(frame(x + sx * distance, y + sy * distance, true).usingGizmo);
            CHECK(world[14] > lastZ);
            CHECK(world[12] == Catch::Approx(0.F).margin(1e-4F));
            CHECK(world[13] == Catch::Approx(0.F).margin(1e-4F));
            lastZ = world[14];
        }
        REQUIRE(frame(x + sx * 8.F, y + sy * 8.F, true).usingGizmo);
        CHECK(world[14] < lastZ); // Reversing the pointer reverses movement without a mode switch.
        frame(x + sx * 8.F, y + sy * 8.F, false);
        ImGuizmo::Enable(false);
    }
}

TEST_CASE(
    "Editor OS close requests use the document guard even from pure viewport",
    "[editor-input-routing]") {
    ar::app::EditorShell shell{};
    static_cast<void>(shell.buildFontAtlas());
    ar::app::EditorFrameInput frame{};
    frame.windowInput = makeSteadyWindowInput(1280, 720);
    SECTION("clean document may close") {
        shell.requestExit();
        CHECK(shell.tick(frame).requestExit);
    }
    SECTION("dirty document shows modal and continues running") {
        shell.markSceneDirty();
        shell.setPureViewportMode(true);
        shell.requestExit();
        CHECK_FALSE(shell.pureViewportMode());
        const auto actions = shell.tick(frame);
        CHECK(actions.modeChanged);
        CHECK_FALSE(actions.requestExit);
        CHECK_FALSE(actions.requestSaveAndExit);
        CHECK(shell.isSceneDirty());
        CHECK_FALSE(shell.tick(frame).requestExit);
    }
    SECTION("escape while unsaved modal is open is consumed without re-arming exit") {
        shell.markSceneDirty();
        shell.requestExit();
        CHECK_FALSE(shell.tick(frame).requestExit);
        ar::app::EditorFrameInput escFrame = frame;
        ar::platform::UiInputEvent escEvent{};
        escEvent.kind = ar::platform::UiInputEvent::Kind::Key;
        escEvent.key = ar::platform::KeyCode::Escape;
        escEvent.pressed = true;
        escFrame.windowInput.uiEvents.push_back(escEvent);
        const auto escActions = shell.tick(escFrame);
        CHECK(escActions.escapeConsumed);
        CHECK_FALSE(escActions.requestExit);
        CHECK(shell.isSceneDirty());
    }
}

TEST_CASE("EditorShell command flush shares authoritative UI selection", "[editor-input-routing]") {
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    ar::runtime::StaticSceneSession session(showroomDir / "assets", true);
    REQUIRE(session.open(showroomDir / "scene.json"));
    SceneCommandBackend backend(session);
    ar::app::EditorShell shell;
    const auto gen = session.sceneGeneration();
    const auto id = session.sceneOutline().nodes.front().id;
    shell.setSelection({gen, id});
    ar::app::EditorFrameActions actions{};
    actions.requestedDeleteNode = id;
    ar::app::enqueueSceneNodeActions(shell.commands(), gen, actions);
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK_FALSE(shell.selection().valid());
    shell.commands().requestUndo();
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK(shell.selection() == ar::app::EditorSelection{gen, id});
}

TEST_CASE(
    "Editor local light create, Inspector edit, Gizmo transform, duplicate, undo/redo, and "
    "save/reopen",
    "[editor-material-transactions]") {
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    ar::runtime::StaticSceneSession session(showroomDir / "assets", true);
    REQUIRE(session.open(showroomDir / "scene.json"));
    SceneCommandBackend backend(session);
    ar::app::EditorShell shell;
    const auto gen = session.sceneGeneration();

    // 1. Spawn standalone Point Light via editor action.
    ar::app::EditorFrameActions spawnPt{};
    spawnPt.requestedSpawnLight = ar::app::EditorSpawnLightRequest{
        ar::scene::LocalLight{
            ar::scene::LocalLightKind::Point,
            {1.F, 0.9F, 0.75F},
            45.F,
            10.F,
            0.F,
            0.78539816F,
            true},
        "Key Point",
        ar::scene::Transform{{1.5F, 2.5F, 0.5F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}},
        ar::scene::kNoParent};
    ar::app::enqueueSceneNodeActions(shell.commands(), gen, spawnPt);
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    REQUIRE(shell.selection().valid());
    const std::uint64_t pointId = shell.selection().objectId;
    const auto pointDetails = session.findSceneNode(pointId);
    REQUIRE(pointDetails.has_value());
    CHECK_FALSE(pointDetails->hasMesh);
    REQUIRE(pointDetails->light.has_value());
    CHECK(pointDetails->light->kind == ar::scene::LocalLightKind::Point);
    REQUIRE(session.input()->localLights.size() == 1u);

    // 2. Spawn standalone Spot Light via editor action.
    ar::app::EditorFrameActions spawnSpot{};
    spawnSpot.requestedSpawnLight = ar::app::EditorSpawnLightRequest{
        ar::scene::LocalLight{
            ar::scene::LocalLightKind::Spot, {0.4F, 0.8F, 1.0F}, 80.F, 14.F, 0.30F, 0.60F, true},
        "Rim Spot",
        ar::scene::Transform{{-2.F, 3.F, 1.F}, {-0.5F, 0.F, 0.F, 0.8660254F}, {1.F, 1.F, 1.F}},
        ar::scene::kNoParent};
    ar::app::enqueueSceneNodeActions(shell.commands(), gen, spawnSpot);
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    const std::uint64_t spotId = shell.selection().objectId;
    REQUIRE(session.input()->localLights.size() == 2u);

    // Outline advertises standalone light nodes properly.
    bool sawPointOutline = false;
    bool sawSpotOutline = false;
    for (const auto& n : session.sceneOutline().nodes) {
        if (n.id == pointId) {
            sawPointOutline = !n.hasMesh && n.hasLight &&
                              n.lightKind == ar::scene::LocalLightKind::Point && n.lightEnabled;
        }
        if (n.id == spotId) {
            sawSpotOutline = !n.hasMesh && n.hasLight &&
                             n.lightKind == ar::scene::LocalLightKind::Spot && n.lightEnabled;
        }
    }
    CHECK(sawPointOutline);
    CHECK(sawSpotOutline);

    // 3. Edit Spot Light via preview -> cancel -> preview -> commit + Gizmo transform.
    const auto spotBefore = *session.findSceneNode(spotId)->light;
    auto spotEdited = spotBefore;
    spotEdited.intensity = 140.F;
    spotEdited.innerConeRadians = 0.20F;
    spotEdited.outerConeRadians = 0.50F;
    shell.commands().updatePreview(
        ar::app::makeLightPreview(gen, spotId, spotBefore, spotEdited, "spot_edit", "Edit Spot"));
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK(session.findSceneNode(spotId)->light->intensity == Catch::Approx(140.F));
    shell.commands().requestCancelPreview();
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK(session.findSceneNode(spotId)->light->intensity == Catch::Approx(80.F));

    shell.commands().updatePreview(
        ar::app::makeLightPreview(gen, spotId, spotBefore, spotEdited, "spot_edit", "Edit Spot"));
    shell.commands().requestCommitPreview();
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK(session.findSceneNode(spotId)->light->intensity == Catch::Approx(140.F));

    const auto spotNodeBeforeMove = *session.findSceneNode(spotId);
    const ar::scene::Transform moveBefore{
        spotNodeBeforeMove.position, spotNodeBeforeMove.rotation, spotNodeBeforeMove.scale};
    ar::scene::Transform moveAfter = moveBefore;
    moveAfter.position = {0.F, 4.5F, -1.F};
    shell.commands().enqueue(
        std::make_unique<ar::app::TransformEditCmd>(gen, spotId, moveBefore, moveAfter, "Move"));
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK(session.findSceneNode(spotId)->position[1] == Catch::Approx(4.5F));

    // 4. Duplicate & Delete Point Light, then Undo/Redo back to edited state.
    ar::app::EditorFrameActions dupAct{};
    dupAct.requestedDuplicateNode = pointId;
    ar::app::enqueueSceneNodeActions(shell.commands(), gen, dupAct);
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    const std::uint64_t dupId = shell.selection().objectId;
    CHECK(session.input()->localLights.size() == 3u);

    ar::app::EditorFrameActions delAct{};
    delAct.requestedDeleteNode = dupId;
    ar::app::enqueueSceneNodeActions(shell.commands(), gen, delAct);
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK(session.input()->localLights.size() == 2u);

    // Undo delete -> dup restored; Undo dup -> back to 2 lights.
    shell.commands().requestUndo();
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK(session.input()->localLights.size() == 3u);
    shell.commands().requestUndo();
    REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
    CHECK(session.input()->localLights.size() == 2u);

    // 5. Save and reopen scene verifying both local lights & edits persist.
    const TempDir temp(testOutputRoot(), "editor-local-lights");
    const fs::path tempScene = temp.path / "editor_local_lights_roundtrip.json";
    REQUIRE(session.save(tempScene).has_value());

    ar::runtime::StaticSceneSession reopened(showroomDir / "assets", true);
    REQUIRE(reopened.open(tempScene).has_value());
    REQUIRE(reopened.input()->localLights.size() == 2u);
    const auto reloadedPoint = reopened.findSceneNode(pointId);
    const auto reloadedSpot = reopened.findSceneNode(spotId);
    REQUIRE(reloadedPoint.has_value());
    REQUIRE(reloadedSpot.has_value());
    REQUIRE(reloadedPoint->light.has_value());
    REQUIRE(reloadedSpot->light.has_value());
    CHECK(reloadedPoint->light->intensity == Catch::Approx(45.F));
    CHECK(reloadedSpot->light->intensity == Catch::Approx(140.F));
    CHECK(reloadedSpot->light->innerConeRadians == Catch::Approx(0.20F));
    CHECK(reloadedSpot->light->outerConeRadians == Catch::Approx(0.50F));
    CHECK(reloadedSpot->position[1] == Catch::Approx(4.5F));
}

TEST_CASE(
    "EV1-EV3 unified view mode catalog, mutual exclusion, same-frame merge, search, and dual Depth "
    "Bias",
    "[editor-layout-and-selection]") {
    using namespace ar::app;

    // 1. Catalog integrity: unique stable IDs, Material AO distinct from GTAO.
    const auto catalog = viewModeCatalog();
    REQUIRE(catalog.size() >= 30u);
    std::set<std::string_view> seenIds;
    for (const auto& entry : catalog) {
        CHECK(seenIds.insert(entry.stableId).second);
        CHECK(findViewModeByStableId(entry.stableId) == entry.id);
    }
    const auto& matAo = findViewModeEntry(ViewModeId::GBufferMaterialAo);
    const auto& gtaoRaw = findViewModeEntry(ViewModeId::GtaoRaw);
    CHECK(matAo.group == ViewModeGroup::GBuffer);
    CHECK(gtaoRaw.group == ViewModeGroup::AmbientOcclusion);
    CHECK(std::string_view(matAo.label).find("Material AO") != std::string_view::npos);

    // 2. Full sequence: Lit -> Material AO -> GTAO Raw -> HZB Furthest -> Shadow Depth -> TAA ->
    // Lit.
    EditorFrameInput fi{};
    fi.shadowsSupported = true;
    fi.activeLight.castShadows = true;
    fi.activeShadowSettings.mode = ar::render::DirectionalShadowMode::Csm;
    fi.activeShadowSettings.visualizeCascades = true;
    fi.activePostProcess.gtao.enabled = true;
    fi.activePostProcess.gtao.temporalEnabled = true;
    fi.activePostProcess.aaMode = ar::render::AntiAliasingMode::Taa;
    fi.activePostProcess.sharpen.mode = ar::render::SharpenMode::Cas;
    fi.gtaoTemporalSupport.supported = true;
    fi.hzbSupport.supported = true;
    fi.hzbSupport.supported = true;
    fi.sharpenSupport.supported = true;
    fi.activeHzbSettings.cullingMode = ar::render::OcclusionCullingMode::HzbTwoPass;
    fi.activeHzbSettings.freezeCullingCamera = true;
    fi.activeExposureEV = 0.75F;

    const auto applyAndSync = [&](ViewModeId id) {
        EditorFrameActions act{};
        std::string reason;
        REQUIRE(applyViewModeSelection(id, fi, act, &reason));
        if (act.requestedViewMode) {
            fi.activeViewMode = *act.requestedViewMode;
        }
        if (act.requestedPostProcess) {
            fi.activePostProcess = *act.requestedPostProcess;
        }
        if (act.requestedShadowSettings) {
            fi.activeShadowSettings = *act.requestedShadowSettings;
        }
        if (act.requestedHzbSettings) {
            fi.activeHzbSettings = *act.requestedHzbSettings;
        }
        CHECK(resolveActiveViewMode(fi) == id);
    };

    applyAndSync(ViewModeId::GBufferMaterialAo);
    CHECK(fi.activeViewMode == ar::runtime::DebugViewMode::AmbientOcclusion);
    CHECK(fi.activePostProcess.gtao.debugView == ar::render::GtaoDebugView::None);
    CHECK(fi.activeHzbSettings.debugView == ar::render::HzbDebugView::None);

    applyAndSync(ViewModeId::GtaoRaw);
    CHECK(fi.activeViewMode == ar::runtime::DebugViewMode::Final);
    CHECK(fi.activePostProcess.gtao.debugView == ar::render::GtaoDebugView::RawAo);
    CHECK(fi.activePostProcess.gtao.debugVisualize);
    CHECK(fi.activePostProcess.gtao.debugRaw);

    applyAndSync(ViewModeId::HzbFurthest);
    CHECK(fi.activeViewMode == ar::runtime::DebugViewMode::Final);
    CHECK(fi.activePostProcess.gtao.debugView == ar::render::GtaoDebugView::None);
    CHECK_FALSE(fi.activePostProcess.gtao.debugVisualize);
    CHECK(fi.activeHzbSettings.debugView == ar::render::HzbDebugView::FurthestMip);

    applyAndSync(ViewModeId::ShadowDepth);
    CHECK(fi.activeViewMode == ar::runtime::DebugViewMode::ShadowDepth);
    CHECK(fi.activeHzbSettings.debugView == ar::render::HzbDebugView::None);

    // T145.5 SDSM view modes require AdaptiveRange, switch mutually exclusively, and map
    // SceneDepthRange / CascadePrepare passes to Shadows settings page.
    {
        std::string reason;
        EditorFrameActions blocked{};
        CHECK_FALSE(applyViewModeSelection(ViewModeId::SdsmValidDepthRange, fi, blocked, &reason));
        CHECK_FALSE(reason.empty());

        fi.activeShadowSettings.splitMode = ar::render::ShadowSplitMode::AdaptiveRange;
        applyAndSync(ViewModeId::SdsmFixedVsAdaptive);
        CHECK(fi.activeViewMode == ar::runtime::DebugViewMode::Final);
        CHECK(fi.activeShadowSettings.debugView == ar::render::ShadowDebugView::FixedVsAdaptive);
        CHECK(resolveActiveViewMode(fi) == ViewModeId::SdsmFixedVsAdaptive);

        fi.activeShadowSettings.freezeAdaptiveRange = true;
        CHECK(inspectActiveFreezes(fi).shadowAdaptiveRange);
        EditorFrameActions unfreeze{};
        clearAllFreezes(fi, unfreeze);
        REQUIRE(unfreeze.requestedShadowSettings.has_value());
        CHECK_FALSE(unfreeze.requestedShadowSettings->freezeAdaptiveRange);
        fi.activeShadowSettings.freezeAdaptiveRange = false;

        CHECK(effectPageForPassLabel("SceneDepthRangeReduce") == EffectPageId::Shadows);
        CHECK(effectPageForPassLabel("CascadePrepare") == EffectPageId::Shadows);
        CHECK(effectPageForPassLabel("SdsmDebugVis") == EffectPageId::Shadows);
        fi.activeShadowSettings.splitMode = ar::render::ShadowSplitMode::Fixed;
    }

    applyAndSync(ViewModeId::TaaResolvedColor);
    CHECK(fi.activeViewMode == ar::runtime::DebugViewMode::Final);
    CHECK(fi.activePostProcess.taa.debugView == ar::render::TaaDebugView::ResolvedColor);

    applyAndSync(ViewModeId::Lit);
    CHECK(fi.activeViewMode == ar::runtime::DebugViewMode::Final);
    CHECK(fi.activePostProcess.gtao.debugView == ar::render::GtaoDebugView::None);
    CHECK(fi.activePostProcess.temporal.debugView == ar::render::TemporalDebugView::None);
    CHECK(fi.activePostProcess.taa.debugView == ar::render::TaaDebugView::None);
    CHECK(fi.activePostProcess.sharpen.debugView == ar::render::SharpenDebugView::None);
    CHECK(fi.activeHzbSettings.debugView == ar::render::HzbDebugView::None);
    CHECK_FALSE(fi.activeShadowSettings.visualizeCascades);
    // Returning to Lit must NEVER alter production algorithms or freeze locks.
    CHECK(fi.activeHzbSettings.cullingMode == ar::render::OcclusionCullingMode::HzbTwoPass);
    CHECK(fi.activeHzbSettings.freezeCullingCamera);
    CHECK(fi.activePostProcess.aaMode == ar::render::AntiAliasingMode::Taa);
    CHECK(fi.activeShadowSettings.mode == ar::render::DirectionalShadowMode::Csm);
    CHECK(fi.activeExposureEV == Catch::Approx(0.75F));

    // 3. Same-frame multi-domain merge: Bloom edit + TAA debug switch must NOT overwrite each
    // other.
    {
        EditorFrameActions merged{};
        auto& pp = ensurePostProcessEdit(fi, merged);
        pp.bloom.enabled = true;
        pp.bloom.intensity = 0.85F;
        REQUIRE(applyViewModeSelection(ViewModeId::TaaHistoryWeight, fi, merged));
        REQUIRE(merged.requestedPostProcess.has_value());
        CHECK(merged.requestedPostProcess->bloom.enabled);
        CHECK(merged.requestedPostProcess->bloom.intensity == Catch::Approx(0.85F));
        CHECK(
            merged.requestedPostProcess->taa.debugView == ar::render::TaaDebugView::HistoryWeight);
    }

    // 4. Disabled effect / unsupported capability rejects cleanly and preserves previous state.
    {
        EditorFrameInput disabledInput = fi;
        disabledInput.activePostProcess.gtao.enabled = false;
        disabledInput.hzbSupport.supported = false;
        EditorFrameActions untouched{};
        std::string reason;
        CHECK_FALSE(applyViewModeSelection(ViewModeId::GtaoRaw, disabledInput, untouched, &reason));
        CHECK_FALSE(reason.empty());
        CHECK_FALSE(untouched.requestedPostProcess.has_value());
        CHECK_FALSE(
            applyViewModeSelection(ViewModeId::HzbFurthest, disabledInput, untouched, &reason));
        CHECK_FALSE(untouched.requestedHzbSettings.has_value());
    }

    // 5. Temporary debug view changes must NEVER dirty RenderConfigStore (INI persistence).
    {
        const TempDir dir(testOutputRoot(), "ev1-debug-ini-clean");
        RenderConfigStore cfgStore;
        const auto loaded = cfgStore.load(
            RenderConfigBaseline::Standard,
            dir.path / "project.ini",
            dir.path / "user.ini",
            dir.path / "default.ini");
        REQUIRE(loaded.errors.empty());
        CHECK_FALSE(cfgStore.hasUnsavedChanges());

        auto dbgPp = loaded.resolved;
        dbgPp.gtao.debugView = ar::render::GtaoDebugView::RawAo;
        dbgPp.gtao.debugVisualize = true;
        dbgPp.gtao.debugRaw = true;
        dbgPp.taa.debugView = ar::render::TaaDebugView::HistoryWeight;
        const auto stagedPp = cfgStore.stagePostProcessEdit(loaded.resolved, dbgPp);
        REQUIRE(stagedPp.has_value());
        CHECK_FALSE(stagedPp->anyManagedChange);
        cfgStore.commitStagedEdit(*stagedPp);
        CHECK_FALSE(cfgStore.hasUnsavedChanges());

        auto dbgHzb = loaded.resolvedHzb;
        dbgHzb.debugView = ar::render::HzbDebugView::FurthestMip;
        dbgHzb.debugMipLevel = 4u;
        const auto stagedHzb = cfgStore.stageHzbEdit(loaded.resolvedHzb, dbgHzb);
        REQUIRE(stagedHzb.has_value());
        CHECK_FALSE(stagedHzb->anyManagedChange);
        cfgStore.commitStagedEdit(*stagedHzb);
        CHECK_FALSE(cfgStore.hasUnsavedChanges());

        auto dbgShadow = loaded.resolvedShadow;
        dbgShadow.visualizeCascades = true;
        dbgShadow.debugLayer = 2u;
        const auto stagedSh = cfgStore.stageShadowEdit(loaded.resolvedShadow, dbgShadow);
        REQUIRE(stagedSh.has_value());
        CHECK_FALSE(stagedSh->anyManagedChange);
        cfgStore.commitStagedEdit(*stagedSh);
        CHECK_FALSE(cfgStore.hasUnsavedChanges());
    }

    // 6. Cross-page search distinguishes duplicate "Depth Bias" (Shadows vs HZB) and key terms.
    {
        bool foundShadowBias = false;
        bool foundHzbBias = false;
        for (const auto& entry : settingsSearchCatalog()) {
            if (settingsQueryMatches(entry.title, "Bias") ||
                settingsQueryMatches(entry.keywords, "Bias")) {
                if (entry.page == EffectPageId::Shadows) {
                    foundShadowBias = true;
                }
                if (entry.page == EffectPageId::Visibility) {
                    foundHzbBias = true;
                }
            }
        }
        CHECK(foundShadowBias);
        CHECK(foundHzbBias);
        CHECK(effectPageForPassLabel("ShadowCascade0") == EffectPageId::Shadows);
        CHECK(effectPageForPassLabel("CullCascade0") == EffectPageId::Shadows);
        CHECK(effectPageForPassLabel("CullMaskCascade2") == EffectPageId::Shadows);
        CHECK(effectPageForPassLabel("HzbBuild") == EffectPageId::Visibility);
        CHECK(effectPageForPassLabel("HzbOcclusionCull") == EffectPageId::Visibility);
        CHECK(effectPageForPassLabel("DepthPrepass") == EffectPageId::Visibility);
        CHECK(effectPageForPassLabel("TwoPassClassify") == EffectPageId::Visibility);
        CHECK(effectPageForPassLabel("TwoPassRetest") == EffectPageId::Visibility);
        CHECK(effectPageForPassLabel("GtaoEvaluate") == EffectPageId::AmbientOcclusion);
        CHECK(effectPageForPassLabel("TaaResolve") == EffectPageId::AntiAliasing);
        CHECK(effectPageForPassLabel("BloomDownsample") == EffectPageId::Bloom);
        CHECK(effectPageForPassLabel("DisplayPass") == EffectPageId::ColorAndExposure);

        // B2 regression: openPage MUST clear stale searchBuf so cross-panel navigation shows the
        // target effect detail page rather than remaining stuck on previous search results.
        {
            RenderSettingsNavigation nav{};
            std::snprintf(nav.searchBuf.data(), nav.searchBuf.size(), "Bloom");
            nav.focusSearchRequested = true;
            EditorPanelVisibility panels{};
            panels.renderSettings = false;
            nav.openPage(EffectPageId::Shadows, panels);
            CHECK(panels.renderSettings);
            CHECK(nav.activePage == EffectPageId::Shadows);
            CHECK(nav.searchBuf[0] == '\0');
            CHECK_FALSE(nav.focusSearchRequested);
            CHECK(nav.focusRenderSettingsRequested);
        }

        // BLOCK-06 availability check: GTAO with enabled=true but strength=0 is inactive.
        EditorFrameInput gtaoZero = fi;
        gtaoZero.activePostProcess.gtao.enabled = true;
        gtaoZero.activePostProcess.gtao.strength = 0.0F;
        CHECK_FALSE(evaluateViewModeAvailability(ViewModeId::GtaoRaw, gtaoZero).available);
        CHECK_FALSE(evaluateViewModeAvailability(ViewModeId::GtaoSpatial, gtaoZero).available);
    }

    // 7. Two Depth Bias fields stay independent across ShadowSettings & HzbSettings.
    {
        EditorFrameActions biasAct{};
        ensureShadowEdit(fi, biasAct).depthBias = 0.0025F;
        ensureHzbEdit(fi, biasAct).depthBias = 0.0004F;
        REQUIRE(biasAct.requestedShadowSettings.has_value());
        REQUIRE(biasAct.requestedHzbSettings.has_value());
        CHECK(biasAct.requestedShadowSettings->depthBias == Catch::Approx(0.0025F));
        CHECK(biasAct.requestedHzbSettings->depthBias == Catch::Approx(0.0004F));
    }

    // 8. Preferences compatibility: legacy JSON missing new fields & unknown page ID fallback.
    {
        const TempDir dir(testOutputRoot(), "ev-legacy-prefs");
        const fs::path prefsFile = dir.path / "editor_prefs.json";
        {
            std::ofstream out(prefsFile, std::ios::binary | std::ios::trunc);
            out << R"({"version":1,"layout_version":2,"pure_viewport":false,"panels":{"scene_view":true,"render_settings":true}})";
        }
        const auto legacy = loadEditorPreferences(prefsFile);
        CHECK(legacy.loadedFromFile);
        CHECK(legacy.warning.empty());
        CHECK(legacy.preferences.panels.showGizmo == true);
        CHECK(
            effectPageFromKey(legacy.preferences.activeRenderSettingsPage) ==
            EffectPageId::Overview);
        CHECK(effectPageFromKey("unknown_future_page") == EffectPageId::Overview);
        CHECK(effectPageFromKey("visibility") == EffectPageId::Visibility);
    }
}

TEST_CASE(
    "EV2-EV4 Scene View toolbar input isolation, multi-resolution & high-DPI rects, F11 roundtrip, "
    "and light drag page switch",
    "[editor-input-routing]") {
    using namespace ar::app;

    const TempDir dir(testOutputRoot(), "ev2-multires");
    EditorShellConfig cfg{};
    cfg.storageDirectory = dir.path;
    EditorShell shell(cfg);
    REQUIRE(shell.buildFontAtlas().atlas.width > 0u);

    auto makeInput = [](int winW, int winH, int fbW, int fbH, bool hzbDebug = false) {
        EditorFrameInput fi{};
        fi.deltaSeconds = 1.0F / 60.F;
        fi.windowInput = makeSteadyWindowInput(winW, winH);
        fi.windowInput.framebufferSize = {fbW, fbH};
        fi.viewport.available = true;
        fi.viewport.width = static_cast<std::uint32_t>(fbW);
        fi.viewport.height = static_cast<std::uint32_t>(fbH);
        fi.viewport.texture = ar::runtime::OverlayTextureId{42u, 1u};
        fi.activeCamera.position = {0.F, 1.8F, 5.0F};
        fi.hzbSupport.supported = true;
        fi.shadowsSupported = true;
        fi.activeLight.castShadows = true;
        fi.activeShadowSettings.mode = ar::render::DirectionalShadowMode::Csm;
        if (hzbDebug) {
            fi.activeHzbSettings.debugView = ar::render::HzbDebugView::FurthestMip;
            fi.activeHzbSettings.debugMipLevel = 3u;
        }
        return fi;
    };

    // 1. Multi-resolution & high-DPI check (1280x720, 1920x1080, 2560x1440, 1.5x DPI).
    struct ResCase {
        int winW, winH, fbW, fbH;
    };
    for (const auto rc : std::array<ResCase, 4>{
             {{1280, 720, 1280, 720},
              {1920, 1080, 1920, 1080},
              {2560, 1440, 2560, 1440},
              {1280, 720, 1920, 1080}}}) {
        EditorShell resShell;
        REQUIRE(resShell.buildFontAtlas().atlas.width > 0u);
        EditorFrameActions act{};
        for (int f = 0; f < 3; ++f) {
            act = resShell.tick(makeInput(rc.winW, rc.winH, rc.fbW, rc.fbH, false));
        }
        CHECK(act.sceneViewRect.width > 200.F);
        CHECK(act.sceneViewRect.height > 200.F);
        // Toolbar sits above the 3D image rect so sceneViewRect.y must leave space for
        // menu+tab+toolbar.
        CHECK(act.sceneViewRect.y >= 40.F);
        const float scaleX = static_cast<float>(rc.fbW) / static_cast<float>(rc.winW);
        CHECK(
            act.requestedViewport.width ==
            Catch::Approx(act.sceneViewRect.width * scaleX).margin(2.0F));

        // Enabling a non-Lit debug view adds the context strip and shifts sceneViewRect.y downward.
        const float litY = act.sceneViewRect.y;
        const float litH = act.sceneViewRect.height;
        EditorFrameActions dbgAct{};
        for (int f = 0; f < 2; ++f) {
            dbgAct = resShell.tick(makeInput(rc.winW, rc.winH, rc.fbW, rc.fbH, true));
        }
        CHECK(dbgAct.sceneViewRect.y > litY + 10.F);
        CHECK(dbgAct.sceneViewRect.height < litH - 10.F);
    }

    // 2. Toolbar click isolation vs true image rect picking.
    EditorFrameActions steady{};
    for (int f = 0; f < 3; ++f) {
        steady = shell.tick(makeInput(1920, 1080, 1920, 1080, false));
    }
    const auto vpRect = steady.sceneViewRect;
    REQUIRE(vpRect.width > 300.F);
    REQUIRE(vpRect.height > 300.F);
    REQUIRE(
        ar::app::buildCameraRay(
            makeInput(1920, 1080, 1920, 1080, false).activeCamera,
            vpRect.width,
            vpRect.height,
            0.5F,
            0.5F)
            .has_value());

    // Sanity check: direct click inside the 3D image rect BEFORE touching the toolbar.
    {
        const double imgX = static_cast<double>(vpRect.x + vpRect.width * 0.5F);
        const double imgY = static_cast<double>(vpRect.y + vpRect.height * 0.5F);
        auto moveImg0 = makeInput(1920, 1080, 1920, 1080, false);
        moveImg0.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseMove,
                .x = imgX,
                .y = imgY,
            });
        const auto h0 = shell.tick(moveImg0);
        auto clickImg0 = makeInput(1920, 1080, 1920, 1080, false);
        clickImg0.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseButton,
                .mouseButton = ar::platform::MouseButton::Left,
                .pressed = true,
                .x = imgX,
                .y = imgY,
            });
        const auto p0 = shell.tick(clickImg0);
        INFO(
            "preToolbar h0.sv=" << h0.sceneViewHovered << " p0.sv=" << p0.sceneViewHovered
                                << " p0.ray=" << p0.requestedPickRay.has_value());
        CHECK(p0.requestedPickRay.has_value());
        auto rel0 = makeInput(1920, 1080, 1920, 1080, false);
        rel0.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseButton,
                .mouseButton = ar::platform::MouseButton::Left,
                .pressed = false,
                .x = imgX,
                .y = imgY,
            });
        static_cast<void>(shell.tick(rel0));
    }

    // Click inside top toolbar area (above image rect) -> must NOT trigger scene picking.
    {
        auto clickToolbar = makeInput(1920, 1080, 1920, 1080, false);
        const double tbX = static_cast<double>(vpRect.x + 24.F);
        const double tbY = static_cast<double>(vpRect.y - 12.F);
        clickToolbar.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseMove,
                .x = tbX,
                .y = tbY,
            });
        static_cast<void>(shell.tick(clickToolbar));

        clickToolbar.windowInput.uiEvents.clear();
        clickToolbar.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseButton,
                .mouseButton = ar::platform::MouseButton::Left,
                .pressed = true,
                .x = tbX,
                .y = tbY,
            });
        const auto tbAct = shell.tick(clickToolbar);
        CHECK_FALSE(tbAct.requestedPickRay.has_value());

        // Release mouse on toolbar button -> opens Camera popup cleanly without picking.
        auto releaseToolbar = makeInput(1920, 1080, 1920, 1080, false);
        releaseToolbar.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseButton,
                .mouseButton = ar::platform::MouseButton::Left,
                .pressed = false,
                .x = tbX,
                .y = tbY,
            });
        const auto relAct = shell.tick(releaseToolbar);
        CHECK_FALSE(relAct.requestedPickRay.has_value());

        // Press and release Escape on subsequent frames to dismiss the opened popup.
        auto escDown = makeInput(1920, 1080, 1920, 1080, false);
        escDown.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::Key,
                .key = ar::platform::KeyCode::Escape,
                .pressed = true,
            });
        static_cast<void>(shell.tick(escDown));

        auto escUp = makeInput(1920, 1080, 1920, 1080, false);
        escUp.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::Key,
                .key = ar::platform::KeyCode::Escape,
                .pressed = false,
            });
        static_cast<void>(shell.tick(escUp));
    }

    // Click inside the actual 3D image rect -> MUST trigger a valid scene pick ray.
    {
        const double imgX = static_cast<double>(vpRect.x + vpRect.width * 0.5F);
        const double imgY = static_cast<double>(vpRect.y + vpRect.height * 0.5F);
        auto moveImg = makeInput(1920, 1080, 1920, 1080, false);
        moveImg.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseMove,
                .x = imgX,
                .y = imgY,
            });
        const auto hoverAct = shell.tick(moveImg);
        static_cast<void>(shell.tick(makeInput(1920, 1080, 1920, 1080, false)));

        auto clickImg = makeInput(1920, 1080, 1920, 1080, false);
        clickImg.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseButton,
                .mouseButton = ar::platform::MouseButton::Left,
                .pressed = true,
                .x = imgX,
                .y = imgY,
            });
        const auto pickAct = shell.tick(clickImg);
        INFO(
            "vpRect=" << vpRect.x << "," << vpRect.y << " " << vpRect.width << "x" << vpRect.height
                      << " hoverSv=" << hoverAct.sceneViewHovered << " pickSv="
                      << pickAct.sceneViewHovered << " wantMouse=" << pickAct.wantCaptureMouse
                      << " imgXY=" << imgX << "," << imgY);
        CHECK(pickAct.requestedPickRay.has_value());

        auto releaseImg = makeInput(1920, 1080, 1920, 1080, false);
        releaseImg.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseButton,
                .mouseButton = ar::platform::MouseButton::Left,
                .pressed = false,
                .x = imgX,
                .y = imgY,
            });
        static_cast<void>(shell.tick(releaseImg));
    }

    // E06: Clicking on the Profiler HUD card body (not just its buttons) must NOT trigger picking.
    {
        const double cardX = static_cast<double>(vpRect.x + 60.F);
        const double cardY = static_cast<double>(vpRect.y + 24.F);
        auto moveCard = makeInput(1920, 1080, 1920, 1080, false);
        moveCard.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseMove,
                .x = cardX,
                .y = cardY,
            });
        static_cast<void>(shell.tick(moveCard));

        auto clickCard = makeInput(1920, 1080, 1920, 1080, false);
        clickCard.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseButton,
                .mouseButton = ar::platform::MouseButton::Left,
                .pressed = true,
                .x = cardX,
                .y = cardY,
            });
        const auto cardAct = shell.tick(clickCard);
        CHECK_FALSE(cardAct.requestedPickRay.has_value());
        CHECK_FALSE(cardAct.sceneViewHovered);

        auto relCard = makeInput(1920, 1080, 1920, 1080, false);
        relCard.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::MouseButton,
                .mouseButton = ar::platform::MouseButton::Left,
                .pressed = false,
                .x = cardX,
                .y = cardY,
            });
        static_cast<void>(shell.tick(relCard));
    }

    // 3. F11 roundtrip preserves active Render Settings page and panel visibility.
    shell.openRenderSettingsPage("visibility");
    static_cast<void>(shell.tick(makeInput(1920, 1080, 1920, 1080, false)));
    CHECK(shell.activeRenderSettingsPageKey() == "visibility");
    {
        auto f11In = makeInput(1920, 1080, 1920, 1080, false);
        f11In.windowInput.uiEvents.push_back(
            ar::platform::UiInputEvent{
                .kind = ar::platform::UiInputEvent::Kind::Key,
                .key = ar::platform::KeyCode::F11,
                .pressed = true,
            });
        const auto pureAct = shell.tick(f11In);
        CHECK(pureAct.pureViewportMode);
        CHECK(pureAct.drawList.commands.empty());

        const auto backAct = shell.tick(f11In);
        CHECK_FALSE(backAct.pureViewportMode);
        CHECK(shell.activeRenderSettingsPageKey() == "visibility");
    }

    // 4. Dragging directional light then switching Render Settings page commits preview cleanly &
    // supports Undo.
    {
        const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
        ar::runtime::StaticSceneSession session(showroomDir / "assets", true);
        REQUIRE(session.open(showroomDir / "scene.json"));
        SceneCommandBackend backend(session);
        const auto gen = session.sceneGeneration();
        const auto initOverride = backend.sceneDirectionalLightOverride();
        const auto origLight = *backend.activeDirectionalLight();

        shell.openRenderSettingsPage("sun_sky");
        auto edited = origLight;
        edited.intensity = 9.5F;
        shell.commands().updatePreview(
            makeDirectionalLightPreview(gen, initOverride, edited, "dir_light_intensity", "Light"));
        REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
        CHECK(backend.activeDirectionalLight()->intensity == Catch::Approx(9.5F));

        // Switch page to Shadows while drag preview is active.
        auto pageFrame = makeInput(1920, 1080, 1920, 1080, false);
        pageFrame.outline = &session.sceneOutline();
        pageFrame.activeLight = edited;
        static_cast<void>(shell.tick(pageFrame));
        shell.openRenderSettingsPage("shadows");
        static_cast<void>(shell.tick(pageFrame));
        REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
        CHECK_FALSE(shell.commands().hasActivePreview());
        CHECK(shell.commands().canUndo());

        shell.commands().requestUndo();
        REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
        CHECK(backend.activeDirectionalLight()->intensity == Catch::Approx(origLight.intensity));

        shell.commands().requestRedo();
        REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
        CHECK(backend.activeDirectionalLight()->intensity == Catch::Approx(9.5F));

        // B3 non-interference regression: switching Render Settings pages MUST NOT commit an
        // unrelated active preview (such as a gizmo or material drag preview).
        {
            PreviewTransaction foreign{};
            foreign.key = "gizmo_transform_99";
            foreign.sceneGeneration = gen;
            foreign.applyLatest = [](CommandEnv&) -> std::expected<void, ar::core::Error> {
                return {};
            };
            foreign.revertToInitial = [](CommandEnv&) -> std::expected<void, ar::core::Error> {
                return {};
            };
            foreign.buildCommitCommand = []() -> std::unique_ptr<IEditorCommand> {
                return nullptr;
            };
            shell.openRenderSettingsPage("sun_sky");
            static_cast<void>(shell.tick(pageFrame));
            shell.commands().updatePreview(std::move(foreign));
            REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
            REQUIRE(shell.commands().hasActivePreview());

            shell.openRenderSettingsPage("shadows");
            static_cast<void>(shell.tick(pageFrame));
            REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
            CHECK(shell.commands().hasActivePreview());

            shell.commands().requestCancelPreview();
            REQUIRE_FALSE(shell.flushCommands(backend).anyFailed);
            CHECK_FALSE(shell.commands().hasActivePreview());
        }
    }
}

namespace {

bool writeTestPngRgba(
    const fs::path& dst, std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgba) {
    if (w == 0u || h == 0u || rgba.size() < static_cast<std::size_t>(w) * h * 4u) {
        return false;
    }
    const auto appendBe32 = [](std::string& s, std::uint32_t v) {
        s.push_back(static_cast<char>((v >> 24u) & 0xFFu));
        s.push_back(static_cast<char>((v >> 16u) & 0xFFu));
        s.push_back(static_cast<char>((v >> 8u) & 0xFFu));
        s.push_back(static_cast<char>(v & 0xFFu));
    };
    const auto crc32 = [](std::string_view bytes) -> std::uint32_t {
        std::uint32_t crc = 0xFFFFFFFFu;
        for (unsigned char b : bytes) {
            crc ^= static_cast<std::uint32_t>(b);
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1u) != 0u ? ((crc >> 1u) ^ 0xEDB88320u) : (crc >> 1u);
            }
        }
        return ~crc;
    };
    const auto appendChunk = [&](std::string& out, std::string_view type, std::string_view data) {
        appendBe32(out, static_cast<std::uint32_t>(data.size()));
        const std::size_t off = out.size();
        out.append(type);
        out.append(data);
        appendBe32(out, crc32(std::string_view(out.data() + off, type.size() + data.size())));
    };

    const std::size_t rowBytes = static_cast<std::size_t>(w) * 4u;
    std::string raw;
    raw.reserve(static_cast<std::size_t>(h) * (rowBytes + 1u));
    for (std::uint32_t y = 0u; y < h; ++y) {
        raw.push_back('\0');
        raw.append(reinterpret_cast<const char*>(rgba.data() + y * rowBytes), rowBytes);
    }

    std::string zstream;
    zstream.reserve(raw.size() + (raw.size() / 65535u + 2u) * 5u + 6u);
    zstream.push_back(static_cast<char>(0x78u));
    zstream.push_back(static_cast<char>(0x01u));
    std::uint32_t a = 1u;
    std::uint32_t b = 0u;
    std::size_t pos = 0u;
    while (pos < raw.size()) {
        const std::size_t len = (std::min)(static_cast<std::size_t>(65535u), raw.size() - pos);
        const bool last = (pos + len) == raw.size();
        const auto l16 = static_cast<std::uint16_t>(len);
        const auto nl16 = static_cast<std::uint16_t>(~l16);
        zstream.push_back(static_cast<char>(last ? 0x01u : 0x00u));
        zstream.push_back(static_cast<char>(l16 & 0xFFu));
        zstream.push_back(static_cast<char>((l16 >> 8u) & 0xFFu));
        zstream.push_back(static_cast<char>(nl16 & 0xFFu));
        zstream.push_back(static_cast<char>((nl16 >> 8u) & 0xFFu));
        zstream.append(raw.data() + pos, len);
        for (std::size_t i = 0u; i < len; ++i) {
            a = (a + static_cast<unsigned char>(raw[pos + i])) % 65521u;
            b = (b + a) % 65521u;
        }
        pos += len;
    }
    appendBe32(zstream, (b << 16u) | a);

    std::string png;
    static constexpr std::array<unsigned char, 8> kSig{
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    png.append(reinterpret_cast<const char*>(kSig.data()), kSig.size());
    std::string ihdr;
    appendBe32(ihdr, w);
    appendBe32(ihdr, h);
    ihdr.push_back(8);
    ihdr.push_back(6);
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    appendChunk(png, "IHDR", ihdr);
    appendChunk(png, "IDAT", zstream);
    appendChunk(png, "IEND", {});

    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(png.data(), static_cast<std::streamsize>(png.size()));
    return out.good();
}

} // namespace

TEST_CASE(
    "EV1-EV4 live GPU workbench renders Lit, HZB, GTAO, CSM, TAA views and compact 720p layout",
    "[sample-editor-workbench]") {
    const TempDir temp(testOutputRoot(), "ev-live-workbench");
    const fs::path shaderDir(AR_TRIANGLE_DEPLOYED_SHADER_DIR);
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const fs::path showcaseDir = showroomDir.parent_path() / "showcase";
    const bool hasOcclusionScene = fs::is_regular_file(showcaseDir / "occlusion_test.json") &&
                                   fs::is_directory(showcaseDir / "assets");
    const fs::path scenePath =
        hasOcclusionScene ? (showcaseDir / "occlusion_test.json") : (showroomDir / "scene.json");
    const fs::path assetRoot =
        hasOcclusionScene ? (showcaseDir / "assets") : (showroomDir / "assets");

    fs::path captureDir;
#ifdef _WIN32
    wchar_t envBuf[4096]{};
    std::size_t envLen = 0;
    if (_wgetenv_s(&envLen, envBuf, std::size(envBuf), L"AR_EV_SCREENSHOT_DIR") == 0 &&
        envLen > 1) {
        captureDir = fs::path(envBuf);
    }
#else
    if (const char* envDir = std::getenv("AR_EV_SCREENSHOT_DIR");
        envDir != nullptr && envDir[0] != '\0') {
        captureDir = fs::path(envDir);
    }
#endif

    auto runCaptureAtSize = [&](int w, int h, const std::string& tag, bool captureAllViews) {
        ar::runtime::ProductWindowRuntimeOptions rtOpts{};
        rtOpts.descriptorHeap = true;
        rtOpts.visible = false;
        rtOpts.windowTitle = "AR Engine EV Workbench";
        rtOpts.enableScreenshot = true;
        rtOpts.shadowResolution = 2048u;
        rtOpts.staticAssetRoot = assetRoot;
        rtOpts.shaderDirectory = shaderDir;
        rtOpts.diagnosticsOutputRoot = temp.path / ("diag-" + tag);
        rtOpts.diagnosticsRunId = "ev-" + tag;
        auto cfg = ar::runtime::RuntimeConfig::forProductWindow(rtOpts);
        cfg.window->width = w;
        cfg.window->height = h;

        auto started = ar::runtime::RuntimeSession::start(cfg);
        if (!started) {
            rtOpts.descriptorHeap = false;
            cfg = ar::runtime::RuntimeConfig::forProductWindow(rtOpts);
            cfg.window->width = w;
            cfg.window->height = h;
            started = ar::runtime::RuntimeSession::start(cfg);
        }
        REQUIRE(started.has_value());
        auto& session = **started;

        REQUIRE(session.openStaticScene(scenePath).has_value());
        const auto envPacked = ar::render::packEnvironmentLighting(
            ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Constant));
        REQUIRE(
            session
                .replaceEnvironment({envPacked.diffuse, envPacked.specular, envPacked.brdf}, false)
                .has_value());
        REQUIRE(
            session.setSceneOutputMode(ar::render::SceneOutputMode::EditorViewport).has_value());

        // Enable CSM + GTAO + TAA + TwoPass HZB so all diagnostic views have live real data.
        auto sh = session.activeShadowSettings();
        sh.mode = ar::render::DirectionalShadowMode::Csm;
        REQUIRE(session.setShadowSettings(sh).has_value());

        auto pp = session.activePostProcess();
        pp.gtao.enabled = true;
        pp.aaMode = ar::render::AntiAliasingMode::Taa;
        REQUIRE(session.setPostProcess(pp).has_value());

        auto hzb = session.activeHzbSettings();
        hzb.cullingMode = ar::render::OcclusionCullingMode::HzbTwoPass;
        REQUIRE(session.setHzbSettings(hzb).has_value());

        ar::app::EditorShellConfig shellCfg{};
        shellCfg.storageDirectory = temp.path / ("shell-" + tag);
        ar::app::EditorShell shell(shellCfg);
        const auto fontBuilt = shell.buildFontAtlas();
        REQUIRE(fontBuilt.atlas.width > 0u);
        REQUIRE(session.uploadOverlayFont(fontBuilt.atlas).has_value());

        const auto renderStage = [&](std::string_view pageKey,
                                     ar::app::ViewModeId viewId,
                                     bool showRendererInfo,
                                     const char* fileName) -> ar::render::FrameScreenshot {
            shell.openRenderSettingsPage(pageKey);
            auto vis = shell.panelVisibility();
            vis.rendererInfo = showRendererInfo;
            vis.profilerOverlay = true;
            shell.setPanelVisibility(vis);

            ar::render::FrameScreenshot shot{};
            for (int frame = 0; frame < 5; ++frame) {
                ar::app::EditorFrameInput fi{};
                fi.deltaSeconds = 1.0F / 60.F;
                fi.windowInput = makeSteadyWindowInput(w, h);
                fi.viewport = session.viewportSnapshot();
                fi.outline = &session.sceneOutline();
                fi.sceneRef =
                    hasOcclusionScene ? "showcase/occlusion_test.json" : "showroom/scene.json";
                fi.bindingPath = cfg.query.enableDescriptorHeap ? "Vulkan 1.4 Descriptor Heap"
                                                                : "Vulkan 1.3 Descriptor Set";
                fi.deviceName = session.report().deviceName;
                fi.instanceCount = session.activeInstanceCount();
                fi.cpuTimings = session.lastCpuTimings();
                fi.appFrameMs = 2.4;
                fi.gpuTimings = session.latestGpuTimings();
                fi.frameProfile = session.latestFrameProfile();
                fi.mainViewHistoryStats = session.mainViewHistoryStats();
                fi.activeCamera = session.activeCamera().value_or(ar::render::StaticCamera{});
                fi.activeExposureEV = session.activeExposureEV();
                fi.activePostProcess = session.activePostProcess();
                fi.activeTransparencyMode = session.activeTransparencyMode();
                fi.oitSupport = session.oitSupport();
                fi.gtaoDepthComputeSupport = session.gtaoDepthComputeSupport();
                fi.gtaoComputeSupport = session.gtaoComputeSupport();
                fi.gtaoTemporalSupport = session.gtaoTemporalSupport();
                fi.sharpenSupport = session.sharpenSupport();
                fi.activeLight = session.activeDirectionalLight().value_or(
                    ar::render::defaultDirectionalLight());
                fi.activeShadowSettings = session.activeShadowSettings();
                fi.activeHzbSettings = session.activeHzbSettings();
                fi.hzbSupport = session.hzbSupport();
                fi.shadowsSupported = true;
                fi.activeViewMode = session.activeDebugView();
                fi.activeSkySettings = session.activeSkySettings();
                fi.environmentStatus = session.environmentStatus();

                ar::app::EditorFrameActions act = shell.tick(fi);
                if (frame == 0) {
                    REQUIRE(ar::app::applyViewModeSelection(viewId, fi, act));
                    if (viewId == ar::app::ViewModeId::HzbFurthest) {
                        ar::app::ensureHzbEdit(fi, act).debugMipLevel = 3u;
                    }
                    if (act.requestedPostProcess) {
                        REQUIRE(session.setPostProcess(*act.requestedPostProcess).has_value());
                    }
                    if (act.requestedShadowSettings) {
                        REQUIRE(
                            session.setShadowSettings(*act.requestedShadowSettings).has_value());
                    }
                    if (act.requestedHzbSettings) {
                        REQUIRE(session.setHzbSettings(*act.requestedHzbSettings).has_value());
                    }
                    if (act.requestedViewMode) {
                        REQUIRE(session.setDebugView(*act.requestedViewMode).has_value());
                    }
                }
                const bool wantShot = (frame == 4);
                REQUIRE(session
                            .presentFrame(
                                ar::runtime::PresentFrameRequest{
                                    .screenshot = wantShot ? &shot : nullptr,
                                    .overlay = &act.drawList,
                                    .pollPolicy = ar::runtime::EventPollPolicy::PollAtEntry,
                                })
                            .has_value());
                if (act.requestedViewport.width > 0u && act.requestedViewport.height > 0u) {
                    REQUIRE(session.configureViewport(act.requestedViewport).has_value());
                }
            }
            REQUIRE(shot.width == static_cast<std::uint32_t>(w));
            REQUIRE(shot.height == static_cast<std::uint32_t>(h));
            if (!captureDir.empty() && fileName != nullptr) {
                REQUIRE(
                    writeTestPngRgba(captureDir / fileName, shot.width, shot.height, shot.rgba));
            }
            return shot;
        };

        const auto litShot = renderStage(
            "overview",
            ar::app::ViewModeId::Lit,
            false,
            captureAllViews ? "01_default_workbench_1080p.png" : "06_compact_layout_720p.png");
        if (captureAllViews) {
            const auto hzbShot = renderStage(
                "visibility",
                ar::app::ViewModeId::HzbFurthest,
                false,
                "02_hzb_furthest_debug_1080p.png");
            const auto gtaoShot = renderStage(
                "ambient_occlusion",
                ar::app::ViewModeId::GtaoRaw,
                false,
                "03_gtao_raw_debug_1080p.png");
            const auto csmShot = renderStage(
                "shadows",
                ar::app::ViewModeId::ShadowDepth,
                false,
                "04_csm_shadow_debug_1080p.png");
            const auto taaShot = renderStage(
                "anti_aliasing",
                ar::app::ViewModeId::TaaHistoryWeight,
                true,
                "05_taa_debug_and_renderer_info_1080p.png");
            CHECK(litShot.rgba != hzbShot.rgba);
            CHECK(litShot.rgba != gtaoShot.rgba);
            CHECK(litShot.rgba != csmShot.rgba);
            CHECK(litShot.rgba != taaShot.rgba);

            // BLOCK-04 regression: formal editor session (readIndirectCounts == false) receives
            // real async GPU occlusion statistics in Mode D without synchronous GPU waits, and
            // clears them when returning to FrustumOnly.
            {
                const auto gpuStats = session.latestGpuTimings();
                REQUIRE(gpuStats.frustumVisible.has_value());
                REQUIRE(gpuStats.mainVisible.has_value());
                REQUIRE(gpuStats.recovered.has_value());
                REQUIRE(gpuStats.finalVisible.has_value());
                CHECK(*gpuStats.mainVisible + *gpuStats.recovered == *gpuStats.finalVisible);
                REQUIRE(gpuStats.sampledOcclusionMode.has_value());
                CHECK(
                    *gpuStats.sampledOcclusionMode ==
                    static_cast<std::uint8_t>(ar::render::OcclusionCullingMode::HzbTwoPass));

                auto hzbOff = session.activeHzbSettings();
                hzbOff.cullingMode = ar::render::OcclusionCullingMode::FrustumOnly;
                hzbOff.debugView = ar::render::HzbDebugView::None;
                REQUIRE(session.setHzbSettings(hzbOff).has_value());
                for (int f = 0; f < 5; ++f) {
                    REQUIRE(session
                                .presentFrame(
                                    ar::runtime::PresentFrameRequest{
                                        .pollPolicy = ar::runtime::EventPollPolicy::PollAtEntry,
                                    })
                                .has_value());
                }
                const auto afterOff = session.latestGpuTimings();
                CHECK_FALSE(afterOff.frustumVisible.has_value());
            }

            // BLOCK-05 & BLOCK-06 real Runtime regressions via processEditorActions.
            {
                const ar::app::DocumentService doc(scenePath);
                ar::app::RenderConfigStore cfgStore;
                const auto initialCam = session.activeCamera();
                REQUIRE(initialCam.has_value());
                auto freeCam = ar::render::FreeCameraController::create(*initialCam);
                REQUIRE(freeCam.has_value());
                const ar::app::EditorActionEnvironment actionEnv{
                    assetRoot, temp.path / "presets", "scene.json", initialCam};
                const ar::app::EditorActionContext actionCtx{
                    session, shell, doc, cfgStore, *freeCam, actionEnv};

                // BLOCK-05: while viewing ShadowDepth, a same-frame batch disabling shadows AND
                // submitting invalid HZB settings must roll back BOTH shadow mode AND ShadowDepth.
                REQUIRE(session.setDebugView(ar::runtime::DebugViewMode::ShadowDepth).has_value());
                ar::app::EditorFrameActions failBatch{};
                auto offShadow = session.activeShadowSettings();
                offShadow.mode = ar::render::DirectionalShadowMode::Off;
                failBatch.requestedShadowSettings = offShadow;
                auto badHzb = session.activeHzbSettings();
                badHzb.depthBias = -5.0F; // invalid -> forces runtime rejection
                failBatch.requestedHzbSettings = badHzb;
                REQUIRE(ar::app::processEditorActions(actionCtx, failBatch).has_value());
                CHECK(
                    session.activeShadowSettings().mode == ar::render::DirectionalShadowMode::Csm);
                CHECK(session.activeDebugView() == ar::runtime::DebugViewMode::ShadowDepth);

                // BLOCK-06: GTAO Raw active, then strength set to 0 -> must clear hidden debugView
                // so raising strength again does NOT resurrect GtaoRaw.
                REQUIRE(session.setDebugView(ar::runtime::DebugViewMode::Final).has_value());
                auto gtaoRaw = session.activePostProcess();
                gtaoRaw.gtao.enabled = true;
                gtaoRaw.gtao.strength = 1.0F;
                gtaoRaw.gtao.debugView = ar::render::GtaoDebugView::RawAo;
                REQUIRE(session.setPostProcess(gtaoRaw).has_value());

                ar::app::EditorFrameActions zeroStrengthAct{};
                auto gtaoZero = session.activePostProcess();
                gtaoZero.gtao.strength = 0.0F;
                zeroStrengthAct.requestedPostProcess = gtaoZero;
                REQUIRE(ar::app::processEditorActions(actionCtx, zeroStrengthAct).has_value());
                CHECK(
                    session.activePostProcess().gtao.resolvedDebugView() ==
                    ar::render::GtaoDebugView::None);

                ar::app::EditorFrameActions restoreStrengthAct{};
                auto gtaoRestored = session.activePostProcess();
                gtaoRestored.gtao.strength = 1.0F;
                restoreStrengthAct.requestedPostProcess = gtaoRestored;
                REQUIRE(ar::app::processEditorActions(actionCtx, restoreStrengthAct).has_value());
                CHECK(
                    session.activePostProcess().gtao.resolvedDebugView() ==
                    ar::render::GtaoDebugView::None);
            }
        }
        REQUIRE(session.close().resourcesReleased);
    };

    runCaptureAtSize(1920, 1080, "1080p", true);
    runCaptureAtSize(1280, 720, "720p", false);
}
