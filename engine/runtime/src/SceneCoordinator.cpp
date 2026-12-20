#include "SceneCoordinator.h"
#include <utility>
#include <type_traits>

namespace ar::runtime::detail {
namespace {
core::Error sceneError(const StaticSceneError& error) {
    const core::ErrorCategory category = error.stage == StaticSceneStage::Save
                                             ? core::ErrorCategory::OutputFailed
                                             : core::ErrorCategory::InvalidArguments;
    const core::ErrorStage stage = error.stage == StaticSceneStage::Save
                                       ? core::ErrorStage::Output
                                       : core::ErrorStage::Validation;
    const auto path = error.source.u8string();
    std::string message =
        path.empty() ? error.message : std::string(path.begin(), path.end()) + ": " + error.message;
    return {category, stage, std::move(message), std::nullopt};
}

// Bridges StaticSceneSession's synchronous prepare callback to core::Error without losing the
// original render error category, stage, or origin on rollback.
template <typename Fn>
StaticSceneSession::PrepareRender makePrepareBridge(
    std::optional<core::Error>& capturedRenderError,
    const std::filesystem::path& diagnosticSource,
    Fn&& onPrepare) {
    return [&capturedRenderError, diagnosticSource, fn = std::forward<Fn>(onPrepare)](
               const ScenePrepareView& view) -> std::expected<void, StaticSceneError> {
        auto ready = fn(view);
        if (!ready) {
            capturedRenderError = std::move(ready.error());
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Asset, diagnosticSource, capturedRenderError->message});
        }
        return {};
    };
}

core::Error resolveBridgeError(
    std::optional<core::Error>& capturedRenderError, const StaticSceneError& sceneErr) {
    return capturedRenderError ? std::move(*capturedRenderError) : sceneError(sceneErr);
}

core::Error lightingPublishError(const StaticSceneError& error, std::uint64_t sceneGen) {
    const core::ErrorCategory category = error.stage == StaticSceneStage::Save
                                             ? core::ErrorCategory::OutputFailed
                                             : core::ErrorCategory::InvalidArguments;
    const core::ErrorStage stage = error.stage == StaticSceneStage::Save
                                       ? core::ErrorStage::Output
                                       : core::ErrorStage::Validation;
    const auto path = error.source.u8string();
    std::string prefix = "sceneGeneration=" + std::to_string(sceneGen);
    if (!path.empty()) {
        prefix += " (" + std::string(path.begin(), path.end()) + ")";
    }
    return {category, stage, prefix + ": " + error.message, std::nullopt};
}
} // namespace
void SceneCoordinator::initialize(
    const std::filesystem::path& root, bool opaqueMaterials, core::JobSystem* jobs) {
    m_session = std::make_unique<StaticSceneSession>(root, opaqueMaterials, jobs);
}
std::expected<std::uint64_t, core::Error>
SceneCoordinator::requestOpen(const std::filesystem::path& source, bool verifyRollback) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session",
                std::nullopt});
    }
    auto pendingSource = source; // Allocate before accepting or replacing a request.
    auto request = m_session->requestOpen(source);
    if (!request) {
        return std::unexpected(sceneError(request.error()));
    }
    m_pendingSource = std::move(pendingSource);
    m_verifyRollback = verifyRollback;
    m_error.reset();
    return *request;
}
bool SceneCoordinator::hasPendingOpen() const noexcept {
    return m_session && m_session->hasPendingOpen();
}
std::expected<bool, core::Error> SceneCoordinator::pollOpen(const Prepare& prepare) {
    if (!hasPendingOpen()) {
        return false;
    }
    // Own the diagnostic source across the synchronous callback (never a borrowed scene path).
    const auto source = m_pendingSource;
    const auto verify = m_verifyRollback;
    std::optional<core::Error> renderError;
    std::optional<ScenePublication> publication;
    auto opened = m_session->pollOpen(makePrepareBridge(
        renderError, source, [&](const ScenePrepareView& view) -> std::expected<void, core::Error> {
            auto ready = prepare(view.input, view.delta, true, verify);
            if (!ready) {
                return std::unexpected(std::move(ready.error()));
            }
            publication = std::move(*ready);
            return {};
        }));
    if (!opened) {
        m_error = resolveBridgeError(renderError, opened.error());
        return std::unexpected(*m_error);
    }
    if (*opened) {
        m_published = std::move(*publication);
        m_error.reset();
    }
    return *opened;
}

std::expected<MaterialSnapshot, core::Error> SceneCoordinator::updateMaterial(
    const MaterialEditRequest& request, const PrepareMaterial& prepare) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<core::Error> renderError;
    auto result = m_session->updateNodeMaterial(
        request,
        makePrepareBridge(
            renderError, {}, [&](const ScenePrepareView& view) -> std::expected<void, core::Error> {
                return prepare(view.input, view.delta);
            }));
    if (!result) {
        return std::unexpected(resolveBridgeError(renderError, result.error()));
    }
    return *result;
}
// Only publish coordinator state after the authoritative scene accepted the edit.
// A pending asynchronous edit produces no publication and leaves the current view intact.
template <class T, class Edit>
std::expected<T, core::Error> SceneCoordinator::publishEdit(const Prepare& prepare, Edit&& edit) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<ScenePublication> publication;
    std::optional<core::Error> renderError;
    auto result = edit(makePrepareBridge(
        renderError, {}, [&](const ScenePrepareView& view) -> std::expected<void, core::Error> {
            auto ready = prepare(view.input, view.delta, false, false);
            if (!ready) {
                return std::unexpected(std::move(ready.error()));
            }
            publication = std::move(*ready);
            return {};
        }));
    if (!result) {
        return std::unexpected(resolveBridgeError(renderError, result.error()));
    }
    if (publication) {
        m_published = std::move(*publication);
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*result);
    } else {
        return {};
    }
}

std::expected<SceneNodeDetails, core::Error>
SceneCoordinator::updateTransform(const TransformEditRequest& request, const Prepare& prepare) {
    if (request.sceneGeneration != generation()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "stale sceneGeneration in transform edit request"});
    }
    const scene::Transform target{request.position, request.rotation, request.scale};
    if (auto updated = editGeometry(SetNodeTransform{request.objectId, target}, prepare);
        !updated) {
        return std::unexpected(std::move(updated.error()));
    }
    const auto details = findNode(request.objectId);
    if (!details) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "transformed node disappeared"});
    }
    return *details;
}

std::expected<void, core::Error>
SceneCoordinator::editGeometry(const SceneGeometryEdit& edit, const Prepare& prepare) {
    return publishEdit<void>(prepare, [&](const StaticSceneSession::PrepareRender& bridge) {
        return std::visit(
            [&](const auto& command) {
                using T = std::decay_t<decltype(command)>;
                if constexpr (std::is_same_v<T, SetNodeVisibility>) {
                    return m_session->setNodeVisibility(
                        command.id, command.visible, command.castShadows, bridge);
                } else if constexpr (std::is_same_v<T, SetNodeTransform>) {
                    return m_session->setNodeTransform(command.id, command.value, bridge);
                } else {
                    return m_session->setNodeParent(
                        command.id, command.parent, command.mode, bridge, command.localTransform);
                }
            },
            edit);
    });
}

std::expected<SceneNodeDetails, core::Error>
SceneCoordinator::updateNodeLight(const LightEditRequest& request, const Prepare& prepare) {
    return publishEdit<SceneNodeDetails>(
        prepare, [&](const StaticSceneSession::PrepareRender& bridge) {
            return m_session->updateNodeLight(request, bridge);
        });
}
std::expected<SceneNodeDetails, core::Error> SceneCoordinator::spawnLightNode(
    const scene::LocalLight& light,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const Prepare& prepare,
    SceneSubtreeSnapshot* undoSnapshot) {
    return publishEdit<SceneNodeDetails>(
        prepare, [&](const StaticSceneSession::PrepareRender& bridge) {
            return m_session->spawnLightNode(
                light, std::move(name), localTransform, parentId, bridge, undoSnapshot);
        });
}
std::expected<std::optional<SceneNodeDetails>, core::Error> SceneCoordinator::pollMeshSpawn(
    std::uint64_t& ticket,
    const std::filesystem::path& assetRef,
    std::string_view name,
    const scene::Transform& localTransform,
    const Prepare& prepare,
    SceneSubtreeSnapshot* undoSnapshot) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    if (ticket == 0u) {
        auto started = m_session->requestMeshPrefetch(assetRef);
        if (!started) {
            return std::unexpected(sceneError(started.error()));
        }
        ticket = *started;
        return std::optional<SceneNodeDetails>{};
    }
    auto result = publishEdit<std::optional<SceneNodeDetails>>(
        prepare, [&](const StaticSceneSession::PrepareRender& bridge) {
            return m_session->pollSpawnMeshNode(
                ticket, std::string(name), localTransform, scene::kNoParent, bridge, undoSnapshot);
        });
    if (!result || result->has_value()) {
        if (!result) {
            m_session->cancelMeshPrefetch(ticket);
        }
        ticket = 0u;
    }
    return result;
}
void SceneCoordinator::cancelMeshSpawn(std::uint64_t ticket) {
    if (m_session && ticket != 0u) {
        m_session->cancelMeshPrefetch(ticket);
    }
}

std::expected<SceneNodeDetails, core::Error> SceneCoordinator::spawnMeshNode(
    const std::filesystem::path& assetRef,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const Prepare& prepare,
    SceneSubtreeSnapshot* undoSnapshot) {
    return publishEdit<SceneNodeDetails>(
        prepare, [&](const StaticSceneSession::PrepareRender& bridge) {
            return m_session->spawnMeshNode(
                assetRef, std::move(name), localTransform, parentId, bridge, undoSnapshot);
        });
}
std::expected<SceneNodeDetails, core::Error>
SceneCoordinator::renameNode(std::uint64_t id, std::string name) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    auto result = m_session->renameNode(id, std::move(name));
    if (!result) {
        return std::unexpected(sceneError(result.error()));
    }
    return *result;
}
std::expected<SceneNodeDetails, core::Error> SceneCoordinator::duplicateNode(
    std::uint64_t id, const Prepare& prepare, SceneSubtreeSnapshot* undoSnapshot) {
    return publishEdit<SceneNodeDetails>(
        prepare, [&](const StaticSceneSession::PrepareRender& bridge) {
            return m_session->duplicateNode(id, bridge, undoSnapshot);
        });
}
std::expected<void, core::Error>
SceneCoordinator::removeNode(std::uint64_t id, const Prepare& prepare) {
    return publishEdit<void>(prepare, [&](const StaticSceneSession::PrepareRender& bridge) {
        return m_session->removeNode(id, bridge);
    });
}
std::optional<SceneSubtreeSnapshot>
SceneCoordinator::captureSubtreeSnapshot(std::uint64_t rootId) const {
    return m_session ? m_session->captureSubtreeSnapshot(rootId) : std::nullopt;
}
std::expected<SceneNodeDetails, core::Error> SceneCoordinator::restoreSubtreeSnapshot(
    const SceneSubtreeSnapshot& snapshot, const Prepare& prepare) {
    return publishEdit<SceneNodeDetails>(
        prepare, [&](const StaticSceneSession::PrepareRender& bridge) {
            return m_session->restoreSubtreeSnapshot(snapshot, bridge);
        });
}
std::expected<bool, core::Error>
SceneCoordinator::publishLighting(const PreparedLighting& candidate, LightingIntent intent) {
    if (m_publishingLighting || (m_session && m_session->isPublishing())) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "sceneGeneration=" + std::to_string(generation()) +
                    ": directional light publication cannot re-enter an active scene publication"});
    }
    struct PublishGuard {
        bool& active;
        ~PublishGuard() noexcept {
            active = false;
        }
    } guard{m_publishingLighting};
    m_publishingLighting = true;

    const std::uint64_t currentGen = generation();
    if (candidate.expectedGeneration != currentGen) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "directional light publication targets stale sceneGeneration=" +
                    std::to_string(candidate.expectedGeneration) + " (current " +
                    std::to_string(currentGen) + ")"});
    }

    bool contentChanged = false;
    if (intent == LightingIntent::EditScene) {
        if (!hasActiveScene()) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Validation,
                    "sceneGeneration=" + std::to_string(currentGen) +
                        ": cannot persist directional light without an active scene"});
        }
        auto written = m_session->applyDirectionalLight(
            candidate.source, candidate.expectedGeneration, candidate.expectedContentRevision);
        if (!written) {
            return std::unexpected(lightingPublishError(written.error(), currentGen));
        }
        contentChanged = (*written == DirectionalLightWriteOutcome::Updated);
    }

    // No-fail swap only after persistent source validation and write have succeeded.
    m_published.light = candidate.effective;
    m_published.lighting = candidate.state;
    return contentChanged;
}

std::expected<bool, core::Error>
SceneCoordinator::publishObservation(const PreparedObservation& candidate, LightingIntent intent) {
    auto changed = publishLighting(candidate.lighting, intent);
    if (!changed) {
        return std::unexpected(std::move(changed.error()));
    }
    // No-fail camera swap paired with the already-validated lighting publication.
    m_published.camera = candidate.camera;
    return *changed;
}
std::optional<render::DirectionalLight>
SceneCoordinator::sceneDirectionalLightOverride() const noexcept {
    if (!hasActiveScene()) {
        return std::nullopt;
    }
    const auto light = m_session->scene()->directionalLight();
    if (!light.has_value()) {
        return std::nullopt;
    }
    return render::DirectionalLight{
        light->direction, light->color, light->intensity, light->castShadows};
}
std::shared_ptr<const render::StaticRenderInput> SceneCoordinator::input() const {
    return m_session ? m_session->input() : nullptr;
}
std::uint64_t SceneCoordinator::generation() const noexcept {
    return m_session ? m_session->sceneGeneration() : 0;
}
std::uint64_t SceneCoordinator::contentRevision() const noexcept {
    return m_session ? m_session->contentRevision() : 0u;
}
const SceneOutline& SceneCoordinator::outline() const noexcept {
    static const SceneOutline empty;
    return m_session ? m_session->sceneOutline() : empty;
}
std::uint64_t SceneCoordinator::outlineBuildCount() const noexcept {
    return m_session ? m_session->sceneOutlineBuildCount() : 0;
}
std::optional<SceneNodeDetails> SceneCoordinator::findNode(std::uint64_t id) const {
    return m_session ? m_session->findSceneNode(id) : std::nullopt;
}
std::optional<MaterialSnapshot> SceneCoordinator::findMaterial(std::uint64_t id) const {
    return m_session ? m_session->findNodeMaterial(id) : std::nullopt;
}
std::optional<std::uint64_t> SceneCoordinator::pickNodeByRay(
    std::array<float, 3> rayOrigin, std::array<float, 3> rayDirection) const {
    return m_session ? m_session->pickNodeByRay(rayOrigin, rayDirection) : std::nullopt;
}
void SceneCoordinator::closeAssetRequests() {
    if (m_session) {
        m_session->closeAssetRequests();
    }
}
std::expected<void, core::Error> SceneCoordinator::save(const std::filesystem::path& path) const {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    auto result = m_session->save(path);
    if (!result) {
        return std::unexpected(sceneError(result.error()));
    }
    return {};
}
} // namespace ar::runtime::detail
