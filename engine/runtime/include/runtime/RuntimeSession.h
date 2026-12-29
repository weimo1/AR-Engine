#pragma once
#include <string_view>

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/Diagnostics.h"
#include "core/Error.h"
#include "platform/Window.h"
#include "platform/WindowInput.h"
#include "render/scene/StaticRenderInput.h"
#include "render/View.h"
#include "render/scene/WorldUploadStats.h"
#include "rhi/Capabilities.h"
#include "render/lighting/EnvironmentUpload.h"
#include "render/frame/FrameOutput.h"
#include "render/frame/FrameTimings.h"
#include "render/presentation/OverlayTypes.h"
#include "render/presentation/PresentationSpec.h"
#include "render/scene/StaticSceneDraw.h"
#include "rhi/Query.h"
#include "runtime/EnvironmentTypes.h"
#include "runtime/FrameTypes.h"
#include "runtime/PresentationTypes.h"
#include "runtime/ObservationSettings.h"
#include "runtime/RuntimeConfig.h"
#include "runtime/SceneEdits.h"
#include "scene/StaticScene.h"

namespace ar::runtime {

// Owned result of a failed start. The caller learns what was established, what was rolled back and
// which diagnostic run ended, without guessing which module exists.
struct StartFailure {
    // Verdict of the failed start. result carries the business outcome, primary_error the earliest
    // cause, cleanup_errors the cleanup failures and diagnostic_errors the output failures.
    core::EndResult endResult;
    // Whatever the query had established. Unexecuted stages stay at their not-queried values.
    rhi::CapabilityReport report;
    // False when the diagnostic session could not be created, so no run directory exists.
    bool diagnosticsAvailable = false;
};

// Owns diagnostics, an optional platform window and one RHI session.
// Single owner thread, not copyable and not movable, so the address stays stable for rhi.
class RuntimeSession;

// Move-only RAII scope owning one polled input cycle on a RuntimeSession.
// Lifetime: borrows RuntimeSession* for at most one frame; callers must destroy or release the
// scope before destroying RuntimeSession. Each scope carries a monotonic cycle token so stale
// scopes (e.g. after manual finishFrameWithoutPresent()/presentFrame() or close()) become inactive,
// reject present(), and never disturb a later input cycle on destruction or move assignment.
class InputFrameScope {
public:
    InputFrameScope() = default;
    ~InputFrameScope() noexcept;
    InputFrameScope(const InputFrameScope&) = delete;
    InputFrameScope& operator=(const InputFrameScope&) = delete;
    InputFrameScope(InputFrameScope&& other) noexcept;
    InputFrameScope& operator=(InputFrameScope&& other) noexcept;

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] const FrameInputSnapshot& input() const noexcept {
        return m_input;
    }
    [[nodiscard]] std::expected<FrameStatus, core::Error> present(
        render::FrameScreenshot* screenshot = nullptr,
        const render::OverlayDrawList* overlay = nullptr);
    void finishWithoutPresent() noexcept;

private:
    friend class RuntimeSession;
    InputFrameScope(
        RuntimeSession& session, std::uint64_t inputCycle, FrameInputSnapshot input) noexcept;

    RuntimeSession* m_session = nullptr;
    std::uint64_t m_inputCycle = 0u;
    FrameInputSnapshot m_input{};
};

class RuntimeSession final : public ISceneEdits, public IViewportResources {
public:
    static std::expected<std::unique_ptr<RuntimeSession>, StartFailure>
    start(const RuntimeConfig& config);

    ~RuntimeSession() override;
    [[nodiscard]] ISceneEdits& sceneEdits() noexcept {
        return *this;
    }
    [[nodiscard]] IViewportResources& viewportResources() noexcept {
        return *this;
    }
    [[nodiscard]] std::uint64_t activeSceneGeneration() const noexcept override {
        return sceneOutline().sceneGeneration;
    }

    RuntimeSession(const RuntimeSession&) = delete;
    RuntimeSession& operator=(const RuntimeSession&) = delete;
    RuntimeSession(RuntimeSession&&) = delete;
    RuntimeSession& operator=(RuntimeSession&&) = delete;

    // Runtime-owned snapshot: readable after close and unchanged by it. The reference dies with
    // the session, so copy before destroying it.
    [[nodiscard]] const rhi::CapabilityReport& report() const noexcept;

    // A paused call waits briefly for window events and does not count as a presented frame.
    // Prefer PresentFrameRequest with explicit EventPollPolicy (PollAtEntry vs AlreadyPolled).
    [[nodiscard]] std::expected<FrameStatus, core::Error>
    presentFrame(const PresentFrameRequest& request);
    [[nodiscard]] std::expected<FrameStatus, core::Error> presentFrame(
        render::FrameScreenshot* screenshot = nullptr,
        const render::OverlayDrawList* overlay = nullptr,
        bool pollEvents = true);

    [[nodiscard]] std::expected<void, core::Error>
    openStaticScene(const std::filesystem::path& source, bool verifyRollback = false);
    // Stages loading while the old scene remains active. poll/presentFrame performs owner-thread
    // preparation and publication. A failed async request is retained in lastSceneLoadError().
    [[nodiscard]] std::expected<std::uint64_t, core::Error>
    requestStaticScene(const std::filesystem::path& source, bool verifyRollback = false);
    [[nodiscard]] std::expected<bool, core::Error> pollStaticSceneUpdates();
    [[nodiscard]] bool hasPendingStaticScene() const noexcept;
    [[nodiscard]] std::optional<core::Error> lastSceneLoadError() const;
    [[nodiscard]] std::expected<void, core::Error>
    setCamera(const render::StaticCamera& camera, bool cameraCut = false);
    // Signals a discontinuous camera transition (teleport/cut) for the next committed frame.
    void notifyCameraCut() noexcept;
    [[nodiscard]] std::optional<render::StaticCamera> activeCamera() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    setDirectionalLight(const render::DirectionalLight& light) override;
    [[nodiscard]] std::expected<void, core::Error>
    setDirectionalLightOverride(const std::optional<render::DirectionalLight>& light) override;
    [[nodiscard]] std::optional<render::DirectionalLight>
    activeDirectionalLight() const noexcept override;
    [[nodiscard]] std::optional<render::DirectionalLight>
    sceneDirectionalLightOverride() const noexcept override;
    [[nodiscard]] bool shadowsAvailable() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    setShadowSettings(const render::DirectionalShadowSettings& settings);
    [[nodiscard]] render::DirectionalShadowSettings activeShadowSettings() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    setHzbSettings(const render::HzbSettings& settings);
    [[nodiscard]] render::HzbSettings activeHzbSettings() const noexcept;
    [[nodiscard]] render::HzbSupport hzbSupport() const noexcept;
    [[nodiscard]] std::expected<void, core::Error> setExposureEV(float exposureEV);
    [[nodiscard]] float activeExposureEV() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    setPostProcess(const render::PostProcessSettings& settings);
    [[nodiscard]] render::PostProcessSettings activePostProcess() const noexcept;
    [[nodiscard]] render::OitSupport oitSupport() const noexcept;
    [[nodiscard]] render::GtaoDepthComputeSupport gtaoDepthComputeSupport() const noexcept;
    [[nodiscard]] render::GtaoComputeSupport gtaoComputeSupport() const noexcept;
    [[nodiscard]] render::GtaoComputeSupport gtaoTemporalSupport() const noexcept;
    [[nodiscard]] render::MotionVectorSupport motionVectorSupport() const noexcept;
    [[nodiscard]] render::TaaSupport taaSupport() const noexcept;
    [[nodiscard]] render::SharpenSupport sharpenSupport() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    setTransparencyMode(render::TransparencyMode mode);
    [[nodiscard]] render::TransparencyMode activeTransparencyMode() const noexcept;
    [[nodiscard]] std::expected<void, core::Error> setDebugView(render::DebugViewMode mode);
    [[nodiscard]] render::DebugViewMode activeDebugView() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    applyObservationSettings(const ObservationSettings& settings);
    [[nodiscard]] std::expected<ObservationSettings, core::Error>
    captureObservationSettings(std::string name, std::string sceneRef) const;
    [[nodiscard]] std::expected<void, core::Error> setSceneOutputMode(render::SceneOutputMode mode);
    [[nodiscard]] render::SceneOutputMode sceneOutputMode() const noexcept;
    [[nodiscard]] std::expected<render::ViewportSnapshot, core::Error>
    configureViewport(render::ViewportRequest request) override;
    [[nodiscard]] render::ViewportSnapshot viewportSnapshot() const noexcept override;
    [[nodiscard]] std::expected<void, core::Error>
    uploadOverlayFont(const render::OverlayFontAtlas& atlas);
    [[nodiscard]] std::expected<render::OverlayTextureId, core::Error>
    registerOverlayTexture(const render::OverlayTextureDesc& desc) override;
    [[nodiscard]] std::expected<void, core::Error>
    unregisterOverlayTexture(render::OverlayTextureId id) override;
    [[nodiscard]] rhi::PresentMode activePresentMode() const noexcept;
    [[nodiscard]] render::CpuFrameTimings lastCpuTimings() const noexcept;
    [[nodiscard]] render::GpuFrameTimings latestGpuTimings() const noexcept;
    [[nodiscard]] render::FrameProfile latestFrameProfile() const;
    [[nodiscard]] std::vector<render::GpuFrameTimings> takeCompletedGpuTimings();
    [[nodiscard]] std::expected<std::vector<render::GpuFrameTimings>, core::Error>
    drainCompletedGpuTimings();
    [[nodiscard]] std::uint32_t activeInstanceCount() const noexcept;

    [[nodiscard]] std::expected<FrameInputSnapshot, core::Error> pollFrameInput();
    // Polls window events once and returns a move-only RAII scope that automatically finishes the
    // input cycle if the caller exits early without calling present().
    [[nodiscard]] std::expected<InputFrameScope, core::Error> beginInputFrame();
    // Ends the current frame's polled-input cycle when a caller skips presentFrame() (e.g. early
    // exit or standalone tool input sampling loops), allowing the next iteration to poll again.
    void finishFrameWithoutPresent() noexcept;
    // Defer OS close while the editor resolves save/discard/cancel. Does not close resources.
    void cancelCloseRequest() noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    setUiCapture(bool captureKeyboard, bool captureMouse);
    [[nodiscard]] std::expected<platform::InputState, core::Error> sampleCameraInput();
    [[nodiscard]] std::expected<platform::InputState, core::Error> sampleWindowInput();
    [[nodiscard]] std::expected<void, core::Error> setCursorMode(platform::CursorMode mode);
    [[nodiscard]] std::optional<platform::CursorMode> cursorMode() const noexcept;
    [[nodiscard]] std::uint64_t staticSceneUploadCount() const noexcept;
    // Last accepted scene candidate geometry/texture bytes + last prepared frame row copies.
    // Logical successful upload bytes, not total traffic including failed candidate draining.
    // Geometry/texture: last accepted candidate; table bytes: most recently prepared frame.
    // Counts successful logical copies, excluding failed-candidate traffic.
    [[nodiscard]] render::WorldUploadStats lastWorldUpdateStats() const noexcept;
    [[nodiscard]] render::ViewHistoryStats mainViewHistoryStats() const noexcept;
    [[nodiscard]] const SceneOutline& sceneOutline() const noexcept;
    [[nodiscard]] std::uint64_t sceneOutlineBuildCount() const noexcept;
    [[nodiscard]] std::uint64_t sceneContentRevision() const noexcept;
    [[nodiscard]] bool hasActiveStaticScene() const noexcept;
    [[nodiscard]] std::optional<SceneNodeDetails> findSceneNode(std::uint64_t id) const override;
    [[nodiscard]] std::optional<MaterialSnapshot> findNodeMaterial(std::uint64_t id) const override;
    [[nodiscard]] std::optional<std::uint64_t>
    pickNodeByRay(std::array<float, 3> rayOrigin, std::array<float, 3> rayDirection) const;
    [[nodiscard]] std::expected<MaterialSnapshot, core::Error>
    updateNodeMaterial(const MaterialEditRequest& request) override;
    [[nodiscard]] std::expected<SceneNodeDetails, core::Error>
    updateNodeLight(const LightEditRequest& request) override;
    [[nodiscard]] std::expected<void, core::Error>
    setNodeVisibility(std::uint64_t id, bool visible, bool castShadows) override;
    [[nodiscard]] std::expected<void, core::Error>
    setNodeTransform(std::uint64_t id, const scene::Transform&);
    [[nodiscard]] std::expected<SceneNodeDetails, core::Error>
    updateNodeTransform(const TransformEditRequest& request) override;
    // Start with ticket 0. Empty success means pending. Keep arguments fixed until
    // completion or cancellation. Only a successful publication creates an undo snapshot.
    [[nodiscard]] std::expected<std::optional<SceneNodeDetails>, core::Error> pollMeshSpawn(
        std::uint64_t& ticket,
        const std::filesystem::path& assetRef,
        std::string_view name,
        const scene::Transform& localTransform,
        SceneSubtreeSnapshot* undoSnapshot) override;
    void cancelMeshSpawn(std::uint64_t ticket) override;
    [[nodiscard]] std::expected<SceneNodeDetails, core::Error> spawnMeshNode(
        const std::filesystem::path& assetRef,
        std::string name,
        const scene::Transform& localTransform,
        std::uint64_t parentId = scene::kNoParent,
        SceneSubtreeSnapshot* undoSnapshot = nullptr);
    [[nodiscard]] std::expected<SceneNodeDetails, core::Error> spawnLightNode(
        const scene::LocalLight& light,
        std::string_view name,
        const scene::Transform& localTransform,
        std::uint64_t parentId = scene::kNoParent,
        SceneSubtreeSnapshot* undoSnapshot = nullptr) override;
    [[nodiscard]] std::expected<SceneNodeDetails, core::Error>
    renameNode(std::uint64_t id, std::string_view name) override;
    [[nodiscard]] std::expected<SceneNodeDetails, core::Error>
    duplicateNode(std::uint64_t id, SceneSubtreeSnapshot* undoSnapshot = nullptr) override;
    [[nodiscard]] std::expected<void, core::Error> removeNode(std::uint64_t id) override;
    [[nodiscard]] std::optional<SceneSubtreeSnapshot>
    captureSubtreeSnapshot(std::uint64_t rootId) const override;
    [[nodiscard]] std::expected<SceneNodeDetails, core::Error>
    restoreSubtreeSnapshot(const SceneSubtreeSnapshot& snapshot) override;
    [[nodiscard]] std::expected<void, core::Error> setNodeParent(
        std::uint64_t id,
        std::uint64_t parent,
        scene::ReparentMode mode = scene::ReparentMode::KeepLocal,
        std::optional<scene::Transform> localTransform = std::nullopt) override;

    [[nodiscard]] core::LogRingSnapshot recentDiagnostics(
        std::optional<core::LogLevel> minLevel = std::nullopt, std::size_t maxEntries = 0u) const;
    std::expected<void, core::Error> emitDiagnostic(const core::Event& event);
    [[nodiscard]] std::expected<void, core::Error>
    saveStaticScene(const std::filesystem::path& destination) const;

    [[nodiscard]] std::expected<void, core::Error>
    replaceEnvironment(const render::EnvironmentUpload& upload, bool verifyRollback = false);
    // Rejected calls return an error without changing accepted work or environmentStatus().
    [[nodiscard]] std::expected<EnvironmentRequestId, core::Error>
    requestEnvironment(const EnvironmentRequest& request);
    bool pollEnvironmentUpdates();
    [[nodiscard]] EnvironmentStatus environmentStatus() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    setSkySettings(const render::SkySettings& settings);
    [[nodiscard]] render::SkySettings activeSkySettings() const noexcept;

    // Checks loaded manifest shaders against on-disk .armeta/.spv and transactionally reloads
    // modified shaders via RHI PipelineCache rebuilds; failed reloads retain previous pipelines.
    [[nodiscard]] std::expected<ShaderReloadSummary, core::Error> reloadChangedShaders();

    // First call cancels & joins background workers, closes rhi, then finishes the diagnostic run.
    // Repeated calls return the cached result without cleaning again or writing a second summary.
    core::EndResult close();

private:
    friend class InputFrameScope;
    struct Impl;

    explicit RuntimeSession(std::unique_ptr<Impl> impl) noexcept;
    [[nodiscard]] bool isInputCycleActive(std::uint64_t cycle) const noexcept;
    void finishInputCycle(std::uint64_t cycle) noexcept;
    [[nodiscard]] std::expected<FrameStatus, core::Error> presentInputCycle(
        std::uint64_t cycle,
        render::FrameScreenshot* screenshot,
        const render::OverlayDrawList* overlay);

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::runtime
