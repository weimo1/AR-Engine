#pragma once

#include "runtime/PresentationTypes.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/Diagnostics.h"
#include "editor/EditorTypes.h"
#include "editor/SceneGizmo.h"
#include "editor/app/config/RenderConfig.h"
#include "platform/WindowInput.h"
#include "render/scene/StaticRenderInput.h"
#include "runtime/FrameTypes.h"
#include "runtime/EnvironmentTypes.h"
#include "runtime/SceneOutline.h"
#include "render/View.h"

namespace ar::app {

struct EditorShellConfig {
    std::filesystem::path storageDirectory;
    bool initialPureViewport = false;
    // Empty uses defaultWindowsFontCandidates().
    std::vector<std::filesystem::path> fontCandidates;
    std::uint32_t maxAtlasExtent = 4096u;
};

struct EditorFontInfo {
    std::string fontName;
    std::filesystem::path fontPath;
    float fontSizePx = 16.F;
    std::uint32_t atlasWidth = 0u;
    std::uint32_t atlasHeight = 0u;
    bool fallbackToBuiltin = false;
    std::string reason;
};

struct EditorFontBuildResult {
    runtime::OverlayFontAtlas atlas;
    EditorFontInfo info;
};

struct DemoScene {
    const char* title;
    const char* sceneRef;
};
inline constexpr DemoScene demoScenes[] = {
    {"Lake Showcase", "showcase/scene.json"},
    {"Feature Test", "showcase/feature_test.json"},
    {"Occlusion Stress", "showcase/occlusion_test.json"},
    {"Sponza Atrium", "demos/sponza/scene.json"},
    {"Sculpture Studio", "demos/sculptures/scene.json"},
    {"GI Test Room", "demos/room/scene.json"}};

struct EditorFrameInput {
    std::filesystem::path sceneLibraryRoot;
    float deltaSeconds = 1.0F / 60.F;
    runtime::FrameInputSnapshot windowInput{};
    runtime::ViewportSnapshot viewport{};
    const runtime::SceneOutline* outline = nullptr;
    std::optional<runtime::SceneNodeDetails> selectedNodeDetails;
    std::optional<runtime::MaterialSnapshot> selectedMaterial;
    std::optional<core::LogRingSnapshot> diagnosticsSnapshot;
    std::string sceneRef;
    std::string bindingPath;
    std::string deviceName;
    std::uint32_t instanceCount = 0u;
    runtime::CpuFrameTimings cpuTimings{};
    double appFrameMs = 0.0;
    runtime::GpuFrameTimings gpuTimings{};
    runtime::FrameProfile frameProfile{};
    render::ViewHistoryStats mainViewHistoryStats{};
    render::StaticCamera activeCamera{};
    float activeExposureEV = 0.F;
    render::PostProcessSettings activePostProcess{};
    render::TransparencyMode activeTransparencyMode = render::TransparencyMode::SortedAlpha;
    render::OitSupport oitSupport{};
    render::GtaoDepthComputeSupport gtaoDepthComputeSupport{};
    render::GtaoComputeSupport gtaoComputeSupport{};
    render::GtaoComputeSupport gtaoTemporalSupport{};
    render::SharpenSupport sharpenSupport{};
    render::DirectionalLight activeLight{};
    std::optional<render::DirectionalLight> activeSceneLightOverride;
    render::DirectionalShadowSettings activeShadowSettings{};
    render::HzbSettings activeHzbSettings{};
    render::HzbSupport hzbSupport{};
    bool shadowsSupported = false;
    runtime::DebugViewMode activeViewMode = runtime::DebugViewMode::Final;
    runtime::SkySettings activeSkySettings{};
    runtime::EnvironmentStatus environmentStatus{};
    std::filesystem::path defaultHdrPath;
    std::filesystem::path presetDirectory;
    std::filesystem::path assetRoot;
    // Borrowed read-only cached snapshot owned by EditorApp's RenderConfigStore for this frame.
    const RenderConfigSnapshot* renderConfig = nullptr;
};

struct EditorSpawnMeshRequest {
    std::filesystem::path assetRef;
    std::string name;
    scene::Transform localTransform{};
};

struct EditorSpawnLightRequest {
    scene::LocalLight light{};
    std::string name;
    scene::Transform localTransform{};
    std::uint64_t parentId = scene::kNoParent;
};

struct EditorNodeRenameRequest {
    std::uint64_t objectId = 0u;
    std::string name;
};

struct EditorNodeReparentRequest {
    std::uint64_t objectId = 0u;
    std::uint64_t newParentId = scene::kNoParent;
};

struct EditorFrameActions {
    std::optional<std::filesystem::path> openScene;
    bool pureViewportMode = false;
    bool modeChanged = false;
    bool requestExit = false;
    bool requestSaveAndExit = false;
    bool wantCaptureKeyboard = false;
    bool wantCaptureMouse = false;
    bool cameraRoamActive = false;
    bool discardFirstCursorDelta = false;
    platform::CursorMode desiredCursorMode = platform::CursorMode::Normal;
    runtime::ViewportRequest requestedViewport{};
    runtime::ViewportRect sceneViewRect{};
    bool sceneViewHovered = false;
    EditorSelection selection{};
    std::optional<float> requestedExposureEV;
    std::optional<render::PostProcessSettings> requestedPostProcess;
    std::optional<render::TransparencyMode> requestedTransparencyMode;
    std::optional<render::DirectionalLight> requestedLight;
    std::optional<render::DirectionalShadowSettings> requestedShadowSettings;
    std::optional<render::HzbSettings> requestedHzbSettings;
    std::optional<runtime::DebugViewMode> requestedViewMode;
    std::optional<runtime::SkySettings> requestedSkySettings;
    std::optional<runtime::EnvironmentRequest> requestedEnvironment;
    std::optional<Ray3> requestedPickRay;
    bool requestUndo = false;
    bool requestRedo = false;
    bool requestSaveScene = false;
    bool requestReloadShaders = false;
    bool requestSaveRenderConfig = false;
    bool requestExportDefaultConfig = false;
    std::optional<std::string> requestResetRenderKeyToInherited;
    std::optional<std::string> requestResetRenderKeyToFactory;
    bool escapeConsumed = false;
    std::optional<EditorSpawnMeshRequest> requestedSpawnMesh;
    std::optional<EditorSpawnLightRequest> requestedSpawnLight;
    std::optional<EditorNodeRenameRequest> requestedNodeRename;
    std::optional<std::uint64_t> requestedDuplicateNode;
    std::optional<std::uint64_t> requestedDeleteNode;
    std::optional<EditorNodeReparentRequest> requestedNodeReparent;
    std::optional<std::uint64_t> requestedFocusNode;
    std::optional<std::filesystem::path> requestImportAssetsDir;
    bool requestResetCamera = false;
    std::optional<std::filesystem::path> requestSavePreset;
    std::optional<std::filesystem::path> requestLoadPreset;
    runtime::OverlayDrawList drawList;
};

} // namespace ar::app
