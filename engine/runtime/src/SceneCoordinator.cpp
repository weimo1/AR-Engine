#include "SceneCoordinator.h"
#include <utility>
#include <type_traits>

namespace ar::runtime::detail {
namespace {
core::Error sceneError(const StaticSceneError& error) {
    const auto path = error.source.u8string();
    return {
        core::ErrorCategory::InvalidArguments,
        core::ErrorStage::Validation,
        std::string(path.begin(), path.end()) + ": " + error.message,
        std::nullopt};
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
    auto opened = m_session->pollOpen(
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = prepare(input, nullptr, true, verify);
            if (!ready) {
                renderError = std::move(ready.error());
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, source, renderError->message});
            }
            publication = std::move(*ready);
            return {};
        });
    if (!opened) {
        m_error = renderError ? std::move(*renderError) : sceneError(opened.error());
        return std::unexpected(*m_error);
    }
    if (*opened) {
        m_published = std::move(*publication);
        m_error.reset();
    }
    return *opened;
}
std::expected<void, core::Error>
SceneCoordinator::editGeometry(const SceneGeometryEdit& edit, const Prepare& prepare) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<ScenePublication> publication;
    std::optional<core::Error> renderError;
    StaticSceneSession::PrepareRender bridge =
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
        auto ready = prepare(input, m_session->pendingRenderDelta(), false, false);
        if (!ready) {
            renderError = ready.error();
            return std::unexpected(
                StaticSceneError{StaticSceneStage::Asset, {}, renderError->message});
        }
        publication = std::move(*ready);
        return {};
    };
    auto result = std::visit(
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
    if (!result) {
        return std::unexpected(
            renderError ? std::move(*renderError)
                        : core::Error{
                              core::ErrorCategory::InvalidArguments,
                              core::ErrorStage::Validation,
                              result.error().message});
    }
    if (publication) {
        m_published = std::move(*publication);
    }
    return {};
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
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = prepare(input, m_session->pendingRenderDelta());
            if (!ready) {
                renderError = ready.error();
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, {}, renderError->message});
            }
            return {};
        });
    if (!result) {
        return std::unexpected(
            renderError ? std::move(*renderError)
                        : core::Error{
                              core::ErrorCategory::InvalidArguments,
                              core::ErrorStage::Validation,
                              result.error().message});
    }
    return *result;
}
std::expected<SceneNodeDetails, core::Error>
SceneCoordinator::updateNodeLight(const LightEditRequest& request, const Prepare& prepare) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<ScenePublication> publication;
    std::optional<core::Error> renderError;
    auto result = m_session->updateNodeLight(
        request,
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = prepare(input, m_session->pendingRenderDelta(), false, false);
            if (!ready) {
                renderError = ready.error();
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, {}, renderError->message});
            }
            publication = std::move(*ready);
            return {};
        });
    if (!result) {
        return std::unexpected(
            renderError ? std::move(*renderError)
                        : core::Error{
                              core::ErrorCategory::InvalidArguments,
                              core::ErrorStage::Validation,
                              result.error().message});
    }
    if (publication) {
        m_published = std::move(*publication);
    }
    return *result;
}
std::expected<SceneNodeDetails, core::Error> SceneCoordinator::spawnLightNode(
    const scene::LocalLight& light,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const Prepare& prepare,
    SceneSubtreeSnapshot* undoSnapshot) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<ScenePublication> publication;
    std::optional<core::Error> renderError;
    auto result = m_session->spawnLightNode(
        light,
        std::move(name),
        localTransform,
        parentId,
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = prepare(input, m_session->pendingRenderDelta(), false, false);
            if (!ready) {
                renderError = ready.error();
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, {}, renderError->message});
            }
            publication = std::move(*ready);
            return {};
        },
        undoSnapshot);
    if (!result) {
        return std::unexpected(
            renderError ? std::move(*renderError)
                        : core::Error{
                              core::ErrorCategory::InvalidArguments,
                              core::ErrorStage::Validation,
                              result.error().message});
    }
    if (publication) {
        m_published = std::move(*publication);
    }
    return *result;
}
std::expected<SceneNodeDetails, core::Error> SceneCoordinator::spawnMeshNode(
    const std::filesystem::path& assetRef,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const Prepare& prepare,
    SceneSubtreeSnapshot* undoSnapshot) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<ScenePublication> publication;
    std::optional<core::Error> renderError;
    auto result = m_session->spawnMeshNode(
        assetRef,
        std::move(name),
        localTransform,
        parentId,
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = prepare(input, m_session->pendingRenderDelta(), false, false);
            if (!ready) {
                renderError = ready.error();
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, assetRef, renderError->message});
            }
            publication = std::move(*ready);
            return {};
        },
        undoSnapshot);
    if (!result) {
        return std::unexpected(
            renderError ? std::move(*renderError)
                        : core::Error{
                              core::ErrorCategory::InvalidArguments,
                              core::ErrorStage::Validation,
                              result.error().message});
    }
    if (publication) {
        m_published = std::move(*publication);
    }
    return *result;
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
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                result.error().message});
    }
    return *result;
}
std::expected<SceneNodeDetails, core::Error> SceneCoordinator::duplicateNode(
    std::uint64_t id, const Prepare& prepare, SceneSubtreeSnapshot* undoSnapshot) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<ScenePublication> publication;
    std::optional<core::Error> renderError;
    auto result = m_session->duplicateNode(
        id,
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = prepare(input, m_session->pendingRenderDelta(), false, false);
            if (!ready) {
                renderError = ready.error();
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, {}, renderError->message});
            }
            publication = std::move(*ready);
            return {};
        },
        undoSnapshot);
    if (!result) {
        return std::unexpected(
            renderError ? std::move(*renderError)
                        : core::Error{
                              core::ErrorCategory::InvalidArguments,
                              core::ErrorStage::Validation,
                              result.error().message});
    }
    if (publication) {
        m_published = std::move(*publication);
    }
    return *result;
}
std::expected<void, core::Error>
SceneCoordinator::removeNode(std::uint64_t id, const Prepare& prepare) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<ScenePublication> publication;
    std::optional<core::Error> renderError;
    auto result = m_session->removeNode(
        id, [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = prepare(input, m_session->pendingRenderDelta(), false, false);
            if (!ready) {
                renderError = ready.error();
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, {}, renderError->message});
            }
            publication = std::move(*ready);
            return {};
        });
    if (!result) {
        return std::unexpected(
            renderError ? std::move(*renderError)
                        : core::Error{
                              core::ErrorCategory::InvalidArguments,
                              core::ErrorStage::Validation,
                              result.error().message});
    }
    if (publication) {
        m_published = std::move(*publication);
    }
    return {};
}
std::optional<SceneSubtreeSnapshot>
SceneCoordinator::captureSubtreeSnapshot(std::uint64_t rootId) const {
    return m_session ? m_session->captureSubtreeSnapshot(rootId) : std::nullopt;
}
std::expected<SceneNodeDetails, core::Error> SceneCoordinator::restoreSubtreeSnapshot(
    const SceneSubtreeSnapshot& snapshot, const Prepare& prepare) {
    if (!m_session) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"});
    }
    std::optional<ScenePublication> publication;
    std::optional<core::Error> renderError;
    auto result = m_session->restoreSubtreeSnapshot(
        snapshot,
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = prepare(input, m_session->pendingRenderDelta(), false, false);
            if (!ready) {
                renderError = ready.error();
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, {}, renderError->message});
            }
            publication = std::move(*ready);
            return {};
        });
    if (!result) {
        return std::unexpected(
            renderError ? std::move(*renderError)
                        : core::Error{
                              core::ErrorCategory::InvalidArguments,
                              core::ErrorStage::Validation,
                              result.error().message});
    }
    if (publication) {
        m_published = std::move(*publication);
    }
    return *result;
}
void SceneCoordinator::acceptLighting(
    const render::EffectiveDirectionalLight& light,
    const rhi::DirectionalLightingState& state) noexcept {
    m_published.light = light;
    m_published.lighting = state;
    if (m_session) {
        scene::DirectionalLight sceneLight{};
        sceneLight.direction = light.directionWorld;
        sceneLight.color = light.color;
        sceneLight.intensity = light.intensity;
        sceneLight.castShadows = light.castShadows;
        static_cast<void>(m_session->setDirectionalLight(sceneLight));
    }
}
void SceneCoordinator::acceptObservation(
    const render::StaticCamera& camera,
    const render::EffectiveDirectionalLight& light,
    const rhi::DirectionalLightingState& state) noexcept {
    m_published.camera = camera;
    acceptLighting(light, state);
}
std::shared_ptr<const render::StaticRenderInput> SceneCoordinator::input() const {
    return m_session ? m_session->input() : nullptr;
}
std::uint64_t SceneCoordinator::generation() const noexcept {
    return m_session ? m_session->sceneGeneration() : 0;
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
        return std::unexpected(
            core::Error{
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                result.error().message});
    }
    return {};
}
} // namespace ar::runtime::detail
