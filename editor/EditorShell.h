#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/Diagnostics.h"
#include "editor/EditorCommandHistory.h"
#include "editor/EditorTypes.h"
#include "editor/SceneGizmo.h"
#include "editor/ThumbnailManager.h"
#include "platform/WindowInput.h"
#include "render/StaticRenderInput.h"
#include "rhi/FrameTimings.h"
#include "rhi/Overlay.h"
#include "rhi/PresentationSpec.h"
#include "runtime/RuntimeSession.h"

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
    rhi::OverlayFontAtlas atlas;
    EditorFontInfo info;
};

struct EditorFrameInput {
    float deltaSeconds = 1.0F / 60.F;
    runtime::FrameInputSnapshot windowInput{};
    rhi::ViewportSnapshot viewport{};
    const runtime::SceneOutline* outline = nullptr;
    std::optional<runtime::SceneNodeDetails> selectedNodeDetails;
    std::optional<runtime::MaterialSnapshot> selectedMaterial;
    std::optional<core::LogRingSnapshot> diagnosticsSnapshot;
    std::string sceneRef;
    std::string bindingPath;
    std::string deviceName;
    std::uint32_t instanceCount = 0u;
    rhi::CpuFrameTimings cpuTimings{};
    double appFrameMs = 0.0;
    rhi::GpuFrameTimings gpuTimings{};
    render::StaticCamera activeCamera{};
    float activeExposureEV = 0.F;
    render::PostProcessSettings activePostProcess{};
    render::DirectionalLight activeLight{};
    bool shadowsSupported = false;
    rhi::DebugViewMode activeViewMode = rhi::DebugViewMode::Final;
    rhi::SkySettings activeSkySettings{};
    runtime::EnvironmentStatus environmentStatus{};
    std::filesystem::path defaultHdrPath;
    std::filesystem::path presetDirectory;
    std::filesystem::path assetRoot;
};

struct EditorSpawnMeshRequest {
    std::filesystem::path assetRef;
    std::string name;
    scene::Transform localTransform{};
};

struct EditorNodeVisibilityRequest {
    std::uint64_t objectId = 0u;
    bool visible = true;
    bool castShadows = true;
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
    bool pureViewportMode = false;
    bool modeChanged = false;
    bool requestExit = false;
    bool requestSaveAndExit = false;
    bool wantCaptureKeyboard = false;
    bool wantCaptureMouse = false;
    bool cameraRoamActive = false;
    bool discardFirstCursorDelta = false;
    platform::CursorMode desiredCursorMode = platform::CursorMode::Normal;
    rhi::ViewportRequest requestedViewport{};
    rhi::ViewportRect sceneViewRect{};
    bool sceneViewHovered = false;
    EditorSelection selection{};
    std::optional<float> requestedExposureEV;
    std::optional<render::PostProcessSettings> requestedPostProcess;
    std::optional<render::DirectionalLight> requestedLight;
    std::optional<rhi::DebugViewMode> requestedViewMode;
    std::optional<rhi::SkySettings> requestedSkySettings;
    std::optional<runtime::EnvironmentRequest> requestedEnvironment;
    std::optional<runtime::MaterialEditRequest> requestedMaterialEdit;
    bool materialEditFromHistory = false;
    std::optional<runtime::TransformEditRequest> requestedTransformEdit;
    bool transformEditFromHistory = false;
    std::optional<Ray3> requestedPickRay;
    bool requestUndo = false;
    bool requestRedo = false;
    bool requestSaveScene = false;
    bool escapeConsumed = false;
    std::optional<EditorNodeVisibilityRequest> requestedNodeVisibility;
    bool visibilityEditFromHistory = false;
    std::optional<EditorSpawnMeshRequest> requestedSpawnMesh;
    std::optional<EditorNodeRenameRequest> requestedNodeRename;
    std::optional<std::uint64_t> requestedDuplicateNode;
    std::optional<std::uint64_t> requestedDeleteNode;
    std::optional<EditorNodeReparentRequest> requestedNodeReparent;
    std::optional<std::uint64_t> requestedFocusNode;
    std::optional<std::filesystem::path> requestImportAssetsDir;
    bool requestResetCamera = false;
    std::optional<std::filesystem::path> requestSavePreset;
    std::optional<std::filesystem::path> requestLoadPreset;
    rhi::OverlayDrawList drawList;
};

// Application-owned single-window dockable editor workbench. Dear ImGui types stay private inside
// EditorShell.cpp; draw commands are exported as RHI OverlayDrawList referencing logical texture
// IDs (font + offscreen Scene View).
class EditorShell {
public:
    explicit EditorShell(EditorShellConfig config = {});
    ~EditorShell();

    EditorShell(const EditorShell&) = delete;
    EditorShell& operator=(const EditorShell&) = delete;

    [[nodiscard]] EditorFontBuildResult buildFontAtlas();
    [[nodiscard]] EditorFrameActions tick(const EditorFrameInput& input);

    void setPureViewportMode(bool pure);
    [[nodiscard]] bool pureViewportMode() const noexcept;

    void setSelection(EditorSelection selection) noexcept;
    [[nodiscard]] EditorSelection selection() const noexcept;

    void setPanelVisibility(EditorPanelVisibility visibility) noexcept;
    [[nodiscard]] EditorPanelVisibility panelVisibility() const noexcept;

    void requestResetLayout() noexcept;
    void setStatus(bool ok, std::string message);
    void saveStateNow();
    [[nodiscard]] std::uint64_t hierarchyTreeBuildCount() const noexcept;

    [[nodiscard]] bool hasActiveMaterialPreview() const noexcept;
    bool commitActiveMaterialPreview() noexcept;
    [[nodiscard]] bool hasActiveTransformPreview() const noexcept;
    bool commitActiveTransformPreview() noexcept;
    [[nodiscard]] std::optional<UndoRedoTarget> nextUndoTarget() const noexcept;
    [[nodiscard]] std::optional<UndoRedoTarget> nextRedoTarget() const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> nextUndoObjectId() const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> nextRedoObjectId() const noexcept;
    [[nodiscard]] std::expected<MaterialCommandDispatch, std::string>
    beginUndo(const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration);
    [[nodiscard]] std::expected<MaterialCommandDispatch, std::string>
    beginRedo(const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration);
    [[nodiscard]] std::expected<TransformCommandDispatch, std::string> beginTransformUndo(
        const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration);
    [[nodiscard]] std::expected<TransformCommandDispatch, std::string> beginTransformRedo(
        const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration);
    [[nodiscard]] std::expected<VisibilityCommandDispatch, std::string> beginVisibilityUndo(
        const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration);
    [[nodiscard]] std::expected<VisibilityCommandDispatch, std::string> beginVisibilityRedo(
        const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration);
    void notifyMaterialEditResult(
        bool succeeded,
        const std::optional<runtime::MaterialSnapshot>& resultingSnapshot,
        std::string errorMessage = {});
    void notifyTransformEditResult(
        bool succeeded,
        const std::optional<runtime::SceneNodeDetails>& resultingSnapshot,
        std::string errorMessage = {});
    void notifyVisibilityEditResult(bool succeeded, std::string errorMessage = {});
    void recordRenameCommand(RenameNodeCommand cmd);
    void recordReparentCommand(ReparentNodeCommand cmd);
    void recordCreateSubtreeCommand(CreateSubtreeCommand cmd);
    void recordDeleteSubtreeCommand(DeleteSubtreeCommand cmd);
    [[nodiscard]] std::expected<SceneOpCommandDispatch, std::string>
    beginSceneOpUndo(std::uint64_t activeSceneGeneration);
    [[nodiscard]] std::expected<SceneOpCommandDispatch, std::string>
    beginSceneOpRedo(std::uint64_t activeSceneGeneration);
    void notifySceneOpResult(
        bool succeeded,
        const std::vector<std::pair<std::uint64_t, std::uint32_t>>& restoredMaterialIds = {},
        std::string errorMessage = {});
    void notifySceneSaved(bool succeeded, std::string message = {});
    void markSceneDirty() noexcept;
    [[nodiscard]] bool isSceneDirty() const noexcept;
    void setGizmoMode(GizmoMode mode) noexcept;
    [[nodiscard]] GizmoMode gizmoMode() const noexcept;
    std::size_t pumpThumbnails(
        const ThumbnailManager::RegisterFn& registerFn,
        const ThumbnailManager::UnregisterFn& unregisterFn);
    void shutdownThumbnails(const ThumbnailManager::UnregisterFn& unregisterFn);
    void refreshContentBrowser(const std::filesystem::path& selectRelativePath = {});

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::app
