#include "scene/SceneEditTransaction.h"

#include <atomic>
#include <cmath>
#include <utility>

#include <glm/glm.hpp>

#include "RuntimeTestHooks.h"

namespace ar::runtime {
#if defined(AR_ENABLE_TEST_HOOKS)
namespace {
std::atomic<const char*> gFailNextDirectionalLightWriteMessage{nullptr};
} // namespace

namespace detail {
void failNextDirectionalLightWriteForTesting(const char* message) noexcept {
    gFailNextDirectionalLightWriteMessage.store(message, std::memory_order_release);
}
} // namespace detail
#endif

namespace detail {
namespace {

render::LocalLightKind toRenderLocalLightKind(scene::LocalLightKind kind) noexcept {
    return (kind == scene::LocalLightKind::Spot) ? render::LocalLightKind::Spot
                                                 : render::LocalLightKind::Point;
}

} // namespace

std::expected<render::LocalLight, StaticSceneError> extractWorldLocalLight(
    std::uint64_t objectId,
    const scene::LocalLight& src,
    const std::array<float, 16>& worldMatrix,
    const std::filesystem::path& source) {
    render::LocalLight out{};
    out.objectId = objectId;
    out.kind = toRenderLocalLightKind(src.kind);
    out.worldPosition = {worldMatrix[12], worldMatrix[13], worldMatrix[14]};
    // Local -Z propagation axis transformed by node world matrix (handles non-uniform parent
    // scale).
    const glm::vec3 rawDir{-worldMatrix[8], -worldMatrix[9], -worldMatrix[10]};
    const float dirLen = glm::length(rawDir);
    if (!std::isfinite(dirLen) || dirLen <= 1e-6F) {
        if (src.kind == scene::LocalLightKind::Spot) {
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    source,
                    "spot light node " + std::to_string(objectId) + " has singular world Z axis"});
        }
        out.worldDirection = {0.F, 0.F, -1.F};
    } else {
        const glm::vec3 unitDir = rawDir / dirLen;
        out.worldDirection = {unitDir.x, unitDir.y, unitDir.z};
    }
    out.color = src.color;
    out.intensity = src.intensity;
    out.range = src.range;
    out.innerConeRadians = src.innerConeRadians;
    out.outerConeRadians = src.outerConeRadians;
    out.enabled = src.enabled;
    return out;
}

} // namespace detail

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::updateNodeLight(
    const LightEditRequest& request, const PrepareRender& prepareRender) {
    struct UndoState {
        std::uint64_t id = 0u;
        std::optional<scene::LocalLight> prevLight;
        bool applied = false;
    } undo{request.objectId, std::nullopt, false};

    auto tx = State::EditTransaction::begin(
        *m_state, request.sceneGeneration, "stale sceneGeneration in light edit request");
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& active = tx->active();
    const auto before = active.scene.findNode(request.objectId);
    if (!before) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "unknown object ID " + std::to_string(request.objectId)});
    }
    if (before->light == request.light) {
        return *findSceneNode(request.objectId);
    }
    undo.prevLight = before->light;
    // Register rollback before mutating authoritative scene; never acknowledge unrelated pending
    // scene changes.
    tx->onRollback([&active, &undo]() {
        if (undo.applied) {
            static_cast<void>(active.scene.setNodeLight(undo.id, undo.prevLight));
        }
    });
    if (auto updated = active.scene.setNodeLight(request.objectId, request.light); !updated) {
        return std::unexpected(detail::sceneError(std::move(updated.error())));
    }
    undo.applied = true;
    auto published =
        tx->publish(prepareRender, {.rebuildOutline = true, .bumpRevisionWhenUnchanged = true});
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    return *findSceneNode(request.objectId);
}

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::spawnLightNode(
    const scene::LocalLight& light,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const PrepareRender& prepareRender,
    SceneSubtreeSnapshot* undoSnapshot) {
    struct UndoState {
        std::uint64_t newId = 0u;
    } undo{};

    auto tx = State::EditTransaction::begin(*m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& active = tx->active();
    tx->onRollback([&active, &undo]() {
        if (undo.newId != 0u) {
            static_cast<void>(active.scene.removeNode(undo.newId));
        }
    });
    scene::SceneNode node{};
    node.id = 0u;
    node.parentId = parentId;
    node.name = name.empty()
                    ? (light.kind == scene::LocalLightKind::Spot ? "Spot Light" : "Point Light")
                    : std::move(name);
    node.localTransform = localTransform;
    node.light = light;
    auto addedId = active.scene.addNode(std::move(node));
    if (!addedId) {
        return std::unexpected(detail::sceneError(std::move(addedId.error())));
    }
    const std::uint64_t newId = *addedId;
    undo.newId = newId;

    std::optional<SceneSubtreeSnapshot> preparedUndo;
    auto published = tx->publish(
        prepareRender,
        {.rebuildOutline = true, .bumpRevisionWhenUnchanged = true},
        [&]() -> std::expected<void, StaticSceneError> {
            if (!undoSnapshot) {
                return {};
            }
            preparedUndo = captureSubtreeSnapshot(newId);
            if (!preparedUndo) {
                return std::unexpected(
                    StaticSceneError{
                        StaticSceneStage::Validate,
                        active.source,
                        "cannot prepare undo snapshot before scene publication"});
            }
            return {};
        });
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    if (undoSnapshot) {
        *undoSnapshot = std::move(*preparedUndo);
    }
    return *findSceneNode(newId);
}

std::expected<DirectionalLightWriteOutcome, StaticSceneError>
StaticSceneSession::applyDirectionalLight(
    const std::optional<scene::DirectionalLight>& light,
    std::optional<std::uint64_t> expectedGeneration,
    std::optional<std::uint64_t> expectedContentRevision) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    if (expectedGeneration.has_value() && *expectedGeneration != m_state->sceneGeneration) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "directional light edit targets stale scene generation " +
                    std::to_string(*expectedGeneration) + " (current " +
                    std::to_string(m_state->sceneGeneration) + ")"});
    }
    if (expectedContentRevision.has_value() &&
        *expectedContentRevision != m_state->contentRevision) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "directional light edit targets stale content revision " +
                    std::to_string(*expectedContentRevision) + " (current " +
                    std::to_string(m_state->contentRevision) + ")"});
    }

    if (light.has_value()) {
        const auto finiteVec = [](const std::array<float, 3>& v) noexcept {
            return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
        };
        if (!finiteVec(light->direction) || !finiteVec(light->color) ||
            !std::isfinite(light->intensity)) {
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    m_state->active->source,
                    "directional light contains NaN/Inf"});
        }
        const float lenSq = light->direction[0] * light->direction[0] +
                            light->direction[1] * light->direction[1] +
                            light->direction[2] * light->direction[2];
        if (lenSq < 1e-8F) {
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    m_state->active->source,
                    "directional light direction cannot be zero"});
        }
        if (light->color[0] < 0.F || light->color[1] < 0.F || light->color[2] < 0.F ||
            light->intensity < 0.F) {
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    m_state->active->source,
                    "directional light color and intensity must be non-negative"});
        }
    }

#if defined(AR_ENABLE_TEST_HOOKS)
    if (const char* forced =
            gFailNextDirectionalLightWriteMessage.exchange(nullptr, std::memory_order_acq_rel);
        forced != nullptr) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Save, m_state->active->source, forced});
    }
#endif

    const auto previous = m_state->active->scene.directionalLight();
    if (previous == light) {
        return DirectionalLightWriteOutcome::Unchanged;
    }
    // Prepare candidate input snapshot BEFORE mutating authoritative scene so allocation failure
    // cannot split scene, input snapshot, and contentRevision.
    std::shared_ptr<render::StaticRenderInput> candidateInput;
    if (m_state->active->input != nullptr) {
        candidateInput = std::make_shared<render::StaticRenderInput>(*m_state->active->input);
        if (light.has_value()) {
            candidateInput->directionalLight = render::DirectionalLight{
                light->direction, light->color, light->intensity, light->castShadows};
        } else {
            candidateInput->directionalLight.reset();
        }
    }
    if (light.has_value()) {
        if (auto ok = m_state->active->scene.setDirectionalLight(*light); !ok) {
            return std::unexpected(detail::sceneError(std::move(ok.error())));
        }
    } else {
        m_state->active->scene.clearDirectionalLight();
    }
    if (candidateInput != nullptr) {
        m_state->active->input = std::move(candidateInput);
    }
    ++m_state->contentRevision;
    return DirectionalLightWriteOutcome::Updated;
}

std::expected<void, StaticSceneError>
StaticSceneSession::setDirectionalLight(const scene::DirectionalLight& light) {
    auto res = applyDirectionalLight(light);
    if (!res) {
        return std::unexpected(std::move(res.error()));
    }
    return {};
}

} // namespace ar::runtime
