#include "editor/EditorCommandHistory.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace ar::app {
namespace {

bool transformEquals(const scene::Transform& a, const scene::Transform& b) noexcept {
    constexpr float kEps = 1e-5F;
    for (std::size_t i = 0u; i < 3u; ++i) {
        if (std::abs(a.position[i] - b.position[i]) > kEps ||
            std::abs(a.scale[i] - b.scale[i]) > kEps) {
            return false;
        }
    }
    // Quaternions q and -q represent the same rotation.
    float dot = 0.F;
    for (std::size_t i = 0u; i < 4u; ++i) {
        dot += a.rotation[i] * b.rotation[i];
    }
    return std::abs(std::abs(dot) - 1.F) <= 1e-4F;
}

bool validateTransformValue(const scene::Transform& t) noexcept {
    const auto finite = [](float v) { return std::isfinite(v); };
    if (!std::ranges::all_of(t.position, finite) || !std::ranges::all_of(t.rotation, finite) ||
        !std::ranges::all_of(t.scale, finite)) {
        return false;
    }
    const float qLenSq = t.rotation[0] * t.rotation[0] + t.rotation[1] * t.rotation[1] +
                         t.rotation[2] * t.rotation[2] + t.rotation[3] * t.rotation[3];
    if (!std::isfinite(qLenSq) || qLenSq <= 1e-6F) {
        return false;
    }
    for (float s : t.scale) {
        if (std::abs(s) <= 1e-5F) {
            return false;
        }
    }
    return true;
}

scene::Transform transformFromDetails(const runtime::SceneNodeDetails& details) noexcept {
    return scene::Transform{details.position, details.rotation, details.scale};
}

UndoRedoTarget targetOf(const EditorCommand& cmd) noexcept {
    if (const auto* mat = std::get_if<MaterialEditCommand>(&cmd)) {
        return UndoRedoTarget{EditorCommandTargetKind::Material, mat->objectId};
    }
    if (const auto* tr = std::get_if<TransformEditCommand>(&cmd)) {
        return UndoRedoTarget{EditorCommandTargetKind::Transform, tr->objectId};
    }
    if (const auto* vis = std::get_if<VisibilityEditCommand>(&cmd)) {
        return UndoRedoTarget{EditorCommandTargetKind::Visibility, vis->objectId};
    }
    if (const auto* ren = std::get_if<RenameNodeCommand>(&cmd)) {
        return UndoRedoTarget{EditorCommandTargetKind::Rename, ren->objectId};
    }
    if (const auto* rep = std::get_if<ReparentNodeCommand>(&cmd)) {
        return UndoRedoTarget{EditorCommandTargetKind::Reparent, rep->objectId};
    }
    if (const auto* crt = std::get_if<CreateSubtreeCommand>(&cmd)) {
        return UndoRedoTarget{EditorCommandTargetKind::CreateSubtree, crt->rootId};
    }
    const auto& del = std::get<DeleteSubtreeCommand>(cmd);
    return UndoRedoTarget{EditorCommandTargetKind::DeleteSubtree, del.rootId};
}

} // namespace

EditorCommandHistory::EditorCommandHistory(std::size_t maxHistory) noexcept
    : m_maxHistory(maxHistory == 0u ? 1u : maxHistory) {}

void EditorCommandHistory::onSceneGenerationChanged(std::uint64_t sceneGeneration) noexcept {
    if (m_sceneGeneration == sceneGeneration) {
        return;
    }
    m_sceneGeneration = sceneGeneration;
    m_history.clear();
    m_cursor = 0u;
    m_preview.reset();
    m_pending.reset();
    m_transformPreview.reset();
    m_pendingTransform.reset();
    m_pendingVisibility.reset();
    m_pendingSceneOp.reset();
    m_dirty = false;
}

std::optional<MaterialCommandDispatch> EditorCommandHistory::updatePreview(
    const runtime::MaterialSnapshot& current,
    MaterialField field,
    runtime::MaterialEditScope scope,
    const MaterialFieldValue& newValue) {
    if (hasPendingDispatch() || !validateMaterialFieldValue(field, newValue)) {
        return std::nullopt;
    }
    onSceneGenerationChanged(current.sceneGeneration);
    if (m_transformPreview.has_value()) {
        static_cast<void>(commitTransformPreview());
    }

    const MaterialFieldValue currentValue = readMaterialField(current.parameters, field);
    if (m_preview.has_value() && (m_preview->sceneGeneration != current.sceneGeneration ||
                                  m_preview->objectId != current.objectId ||
                                  m_preview->field != field || m_preview->scope != scope)) {
        static_cast<void>(commitPreview());
    }

    if (!m_preview.has_value()) {
        if (materialFieldEquals(currentValue, newValue)) {
            return std::nullopt;
        }
        m_preview = ActiveMaterialPreview{
            current.sceneGeneration,
            current.objectId,
            field,
            scope,
            current.isInstanceOverride,
            current.isInstanceOverride,
            current.materialId,
            current.materialId,
            currentValue,
            currentValue,
            false,
        };
    } else if (materialFieldEquals(m_preview->latestValue, newValue)) {
        return std::nullopt;
    }

    const runtime::MaterialParameters updatedParams =
        writeMaterialField(current.parameters, field, newValue);
    MaterialCommandDispatch dispatch{
        MaterialDispatchKind::Preview,
        runtime::MaterialEditRequest{
            current.sceneGeneration,
            current.objectId,
            current.materialId,
            scope,
            updatedParams,
        },
    };
    MaterialEditCommand staged{};
    staged.sceneGeneration = current.sceneGeneration;
    staged.objectId = current.objectId;
    staged.field = field;
    staged.scope = scope;
    staged.afterValue = newValue;
    m_pending = PendingDispatch{MaterialDispatchKind::Preview, std::move(staged)};
    return dispatch;
}

bool EditorCommandHistory::commitPreview() noexcept {
    if (!m_preview.has_value()) {
        return false;
    }
    ActiveMaterialPreview preview = std::move(*m_preview);
    m_preview.reset();
    if (!preview.hasAppliedPreview ||
        materialFieldEquals(preview.initialValue, preview.latestValue)) {
        return false;
    }
    MaterialEditCommand cmd{};
    cmd.sceneGeneration = preview.sceneGeneration;
    cmd.objectId = preview.objectId;
    cmd.field = preview.field;
    cmd.scope = preview.scope;
    cmd.createdInstanceOverride = !preview.wasInstanceOverride && preview.latestIsOverride;
    cmd.beforeMaterialId = preview.initialMaterialId;
    cmd.afterMaterialId = preview.latestMaterialId;
    cmd.beforeValue = std::move(preview.initialValue);
    cmd.afterValue = std::move(preview.latestValue);
    pushCommand(std::move(cmd));
    return true;
}

std::optional<MaterialCommandDispatch> EditorCommandHistory::commitSingleStep(
    const runtime::MaterialSnapshot& current,
    MaterialField field,
    runtime::MaterialEditScope scope,
    const MaterialFieldValue& newValue) {
    if (hasPendingDispatch() || !validateMaterialFieldValue(field, newValue)) {
        return std::nullopt;
    }
    onSceneGenerationChanged(current.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
    }
    if (m_transformPreview.has_value()) {
        static_cast<void>(commitTransformPreview());
    }
    const MaterialFieldValue beforeValue = readMaterialField(current.parameters, field);
    if (materialFieldEquals(beforeValue, newValue)) {
        return std::nullopt;
    }
    MaterialEditCommand staged{};
    staged.sceneGeneration = current.sceneGeneration;
    staged.objectId = current.objectId;
    staged.field = field;
    staged.scope = scope;
    staged.createdInstanceOverride =
        !current.isInstanceOverride && scope == runtime::MaterialEditScope::InstanceOverride;
    staged.beforeMaterialId = current.materialId;
    staged.afterMaterialId = current.materialId;
    staged.beforeValue = beforeValue;
    staged.afterValue = newValue;

    const runtime::MaterialParameters updatedParams =
        writeMaterialField(current.parameters, field, newValue);
    m_pending = PendingDispatch{MaterialDispatchKind::SingleStepCommit, std::move(staged)};
    return MaterialCommandDispatch{
        MaterialDispatchKind::SingleStepCommit,
        runtime::MaterialEditRequest{
            current.sceneGeneration,
            current.objectId,
            current.materialId,
            scope,
            updatedParams,
        },
    };
}

std::optional<MaterialCommandDispatch>
EditorCommandHistory::cancelPreview(const runtime::MaterialSnapshot& current) {
    if (!m_preview.has_value() || hasPendingDispatch()) {
        return std::nullopt;
    }
    ActiveMaterialPreview preview = std::move(*m_preview);
    m_preview.reset();
    if (!preview.hasAppliedPreview) {
        return std::nullopt;
    }
    const MaterialFieldValue liveValue = readMaterialField(current.parameters, preview.field);
    if (current.sceneGeneration != preview.sceneGeneration ||
        current.objectId != preview.objectId || current.materialId != preview.latestMaterialId ||
        !materialFieldEquals(liveValue, preview.latestValue)) {
        return std::nullopt;
    }

    const bool revertToShared = !preview.wasInstanceOverride && preview.latestIsOverride;
    const runtime::MaterialEditScope revertScope =
        revertToShared ? runtime::MaterialEditScope::RestoreShared : preview.scope;
    const runtime::MaterialParameters revertedParams =
        writeMaterialField(current.parameters, preview.field, preview.initialValue);

    m_pending = PendingDispatch{MaterialDispatchKind::CancelPreview, MaterialEditCommand{}};
    return MaterialCommandDispatch{
        MaterialDispatchKind::CancelPreview,
        runtime::MaterialEditRequest{
            preview.sceneGeneration,
            preview.objectId,
            preview.latestMaterialId,
            revertScope,
            revertedParams,
        },
    };
}

std::expected<MaterialCommandDispatch, std::string> EditorCommandHistory::requestUndo(
    const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration) {
    if (hasPendingDispatch()) {
        return std::unexpected("another command is still in flight");
    }
    if (hasAnyActivePreview()) {
        return std::unexpected("finish or cancel the active preview before undo");
    }
    if (m_cursor == 0u) {
        return std::unexpected("nothing to undo");
    }
    const auto* cmd = std::get_if<MaterialEditCommand>(&m_history[m_cursor - 1u]);
    if (cmd == nullptr) {
        return std::unexpected("next undo command is not a material edit");
    }
    if (cmd->sceneGeneration != activeSceneGeneration) {
        return std::unexpected("undo rejected: scene generation changed");
    }
    if (targetSnapshot == nullptr || targetSnapshot->objectId != cmd->objectId) {
        return std::unexpected("undo rejected: target object no longer exists");
    }
    if (targetSnapshot->materialId != cmd->afterMaterialId) {
        return std::unexpected("undo rejected: target material was replaced");
    }

    const runtime::MaterialEditScope undoScope =
        cmd->createdInstanceOverride ? runtime::MaterialEditScope::RestoreShared : cmd->scope;
    const runtime::MaterialParameters undoParams =
        writeMaterialField(targetSnapshot->parameters, cmd->field, cmd->beforeValue);
    m_pending = PendingDispatch{MaterialDispatchKind::Undo, *cmd};
    return MaterialCommandDispatch{
        MaterialDispatchKind::Undo,
        runtime::MaterialEditRequest{
            cmd->sceneGeneration,
            cmd->objectId,
            cmd->afterMaterialId,
            undoScope,
            undoParams,
        },
    };
}

std::expected<MaterialCommandDispatch, std::string> EditorCommandHistory::requestRedo(
    const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration) {
    if (hasPendingDispatch()) {
        return std::unexpected("another command is still in flight");
    }
    if (hasAnyActivePreview()) {
        return std::unexpected("finish or cancel the active preview before redo");
    }
    if (m_cursor >= m_history.size()) {
        return std::unexpected("nothing to redo");
    }
    const auto* cmd = std::get_if<MaterialEditCommand>(&m_history[m_cursor]);
    if (cmd == nullptr) {
        return std::unexpected("next redo command is not a material edit");
    }
    if (cmd->sceneGeneration != activeSceneGeneration) {
        return std::unexpected("redo rejected: scene generation changed");
    }
    if (targetSnapshot == nullptr || targetSnapshot->objectId != cmd->objectId) {
        return std::unexpected("redo rejected: target object no longer exists");
    }
    if (targetSnapshot->materialId != cmd->beforeMaterialId) {
        return std::unexpected("redo rejected: target material was replaced");
    }

    const runtime::MaterialEditScope redoScope =
        cmd->createdInstanceOverride ? runtime::MaterialEditScope::InstanceOverride : cmd->scope;
    const runtime::MaterialParameters redoParams =
        writeMaterialField(targetSnapshot->parameters, cmd->field, cmd->afterValue);
    m_pending = PendingDispatch{MaterialDispatchKind::Redo, *cmd};
    return MaterialCommandDispatch{
        MaterialDispatchKind::Redo,
        runtime::MaterialEditRequest{
            cmd->sceneGeneration,
            cmd->objectId,
            cmd->beforeMaterialId,
            redoScope,
            redoParams,
        },
    };
}

void EditorCommandHistory::onMaterialEditResult(
    bool succeeded, const std::optional<runtime::MaterialSnapshot>& resultingSnapshot) noexcept {
    if (!m_pending.has_value()) {
        return;
    }
    PendingDispatch completed = std::move(*m_pending);
    m_pending.reset();
    if (!succeeded) {
        return;
    }

    switch (completed.kind) {
    case MaterialDispatchKind::Preview:
        if (m_preview.has_value() && resultingSnapshot.has_value() &&
            m_preview->objectId == resultingSnapshot->objectId) {
            m_preview->latestMaterialId = resultingSnapshot->materialId;
            m_preview->latestIsOverride = resultingSnapshot->isInstanceOverride;
            m_preview->latestValue =
                readMaterialField(resultingSnapshot->parameters, m_preview->field);
            m_preview->hasAppliedPreview = true;
        }
        break;
    case MaterialDispatchKind::SingleStepCommit:
        if (resultingSnapshot.has_value()) {
            completed.staged.afterMaterialId = resultingSnapshot->materialId;
            completed.staged.afterValue =
                readMaterialField(resultingSnapshot->parameters, completed.staged.field);
            pushCommand(std::move(completed.staged));
        }
        break;
    case MaterialDispatchKind::CancelPreview:
        break;
    case MaterialDispatchKind::Undo:
        if (m_cursor > 0u) {
            --m_cursor;
            if (auto* mat = std::get_if<MaterialEditCommand>(&m_history[m_cursor]);
                mat != nullptr && resultingSnapshot.has_value()) {
                mat->beforeMaterialId = resultingSnapshot->materialId;
            }
            m_dirty = true;
        }
        break;
    case MaterialDispatchKind::Redo:
        if (m_cursor < m_history.size()) {
            if (auto* mat = std::get_if<MaterialEditCommand>(&m_history[m_cursor]);
                mat != nullptr && resultingSnapshot.has_value()) {
                mat->afterMaterialId = resultingSnapshot->materialId;
            }
            ++m_cursor;
            m_dirty = true;
        }
        break;
    }
}

std::optional<TransformCommandDispatch> EditorCommandHistory::updateTransformPreview(
    const runtime::SceneNodeDetails& current, const scene::Transform& newTransform) {
    if (hasPendingDispatch() || !validateTransformValue(newTransform) || current.id == 0u) {
        return std::nullopt;
    }
    onSceneGenerationChanged(current.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
    }

    const scene::Transform currentTransform = transformFromDetails(current);
    if (m_transformPreview.has_value() &&
        (m_transformPreview->sceneGeneration != current.sceneGeneration ||
         m_transformPreview->objectId != current.id)) {
        static_cast<void>(commitTransformPreview());
    }

    if (!m_transformPreview.has_value()) {
        if (transformEquals(currentTransform, newTransform)) {
            return std::nullopt;
        }
        m_transformPreview = ActiveTransformPreview{
            current.sceneGeneration,
            current.id,
            currentTransform,
            currentTransform,
            false,
        };
    } else if (transformEquals(m_transformPreview->latestTransform, newTransform)) {
        return std::nullopt;
    }

    TransformEditCommand staged{};
    staged.sceneGeneration = current.sceneGeneration;
    staged.objectId = current.id;
    staged.afterTransform = newTransform;
    m_pendingTransform = PendingTransformDispatch{MaterialDispatchKind::Preview, std::move(staged)};
    return TransformCommandDispatch{
        MaterialDispatchKind::Preview,
        runtime::TransformEditRequest{
            current.sceneGeneration,
            current.id,
            newTransform.position,
            newTransform.rotation,
            newTransform.scale,
        },
    };
}

bool EditorCommandHistory::commitTransformPreview() noexcept {
    if (!m_transformPreview.has_value()) {
        return false;
    }
    ActiveTransformPreview preview = std::move(*m_transformPreview);
    m_transformPreview.reset();
    if (!preview.hasAppliedPreview ||
        transformEquals(preview.initialTransform, preview.latestTransform)) {
        return false;
    }
    TransformEditCommand cmd{};
    cmd.sceneGeneration = preview.sceneGeneration;
    cmd.objectId = preview.objectId;
    cmd.beforeTransform = preview.initialTransform;
    cmd.afterTransform = preview.latestTransform;
    pushCommand(std::move(cmd));
    return true;
}

std::optional<TransformCommandDispatch> EditorCommandHistory::commitTransformSingleStep(
    const runtime::SceneNodeDetails& current, const scene::Transform& newTransform) {
    if (hasPendingDispatch() || !validateTransformValue(newTransform) || current.id == 0u) {
        return std::nullopt;
    }
    onSceneGenerationChanged(current.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
    }
    if (m_transformPreview.has_value()) {
        static_cast<void>(commitTransformPreview());
    }
    const scene::Transform before = transformFromDetails(current);
    if (transformEquals(before, newTransform)) {
        return std::nullopt;
    }
    TransformEditCommand staged{current.sceneGeneration, current.id, before, newTransform};
    m_pendingTransform =
        PendingTransformDispatch{MaterialDispatchKind::SingleStepCommit, std::move(staged)};
    return TransformCommandDispatch{
        MaterialDispatchKind::SingleStepCommit,
        runtime::TransformEditRequest{
            current.sceneGeneration,
            current.id,
            newTransform.position,
            newTransform.rotation,
            newTransform.scale,
        },
    };
}

std::optional<TransformCommandDispatch>
EditorCommandHistory::cancelTransformPreview(const runtime::SceneNodeDetails& current) {
    if (!m_transformPreview.has_value() || hasPendingDispatch()) {
        return std::nullopt;
    }
    ActiveTransformPreview preview = std::move(*m_transformPreview);
    m_transformPreview.reset();
    if (!preview.hasAppliedPreview) {
        return std::nullopt;
    }
    const scene::Transform liveTransform = transformFromDetails(current);
    if (current.sceneGeneration != preview.sceneGeneration || current.id != preview.objectId ||
        !transformEquals(liveTransform, preview.latestTransform)) {
        return std::nullopt;
    }

    m_pendingTransform =
        PendingTransformDispatch{MaterialDispatchKind::CancelPreview, TransformEditCommand{}};
    return TransformCommandDispatch{
        MaterialDispatchKind::CancelPreview,
        runtime::TransformEditRequest{
            preview.sceneGeneration,
            preview.objectId,
            preview.initialTransform.position,
            preview.initialTransform.rotation,
            preview.initialTransform.scale,
        },
    };
}

std::expected<TransformCommandDispatch, std::string> EditorCommandHistory::requestTransformUndo(
    const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration) {
    if (hasPendingDispatch()) {
        return std::unexpected("another command is still in flight");
    }
    if (hasAnyActivePreview()) {
        return std::unexpected("finish or cancel the active preview before undo");
    }
    if (m_cursor == 0u) {
        return std::unexpected("nothing to undo");
    }
    const auto* cmd = std::get_if<TransformEditCommand>(&m_history[m_cursor - 1u]);
    if (cmd == nullptr) {
        return std::unexpected("next undo command is not a transform edit");
    }
    if (cmd->sceneGeneration != activeSceneGeneration) {
        return std::unexpected("undo rejected: scene generation changed");
    }
    if (targetSnapshot == nullptr || targetSnapshot->id != cmd->objectId) {
        return std::unexpected("undo rejected: target object no longer exists");
    }

    m_pendingTransform = PendingTransformDispatch{MaterialDispatchKind::Undo, *cmd};
    return TransformCommandDispatch{
        MaterialDispatchKind::Undo,
        runtime::TransformEditRequest{
            cmd->sceneGeneration,
            cmd->objectId,
            cmd->beforeTransform.position,
            cmd->beforeTransform.rotation,
            cmd->beforeTransform.scale,
        },
    };
}

std::expected<TransformCommandDispatch, std::string> EditorCommandHistory::requestTransformRedo(
    const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration) {
    if (hasPendingDispatch()) {
        return std::unexpected("another command is still in flight");
    }
    if (hasAnyActivePreview()) {
        return std::unexpected("finish or cancel the active preview before redo");
    }
    if (m_cursor >= m_history.size()) {
        return std::unexpected("nothing to redo");
    }
    const auto* cmd = std::get_if<TransformEditCommand>(&m_history[m_cursor]);
    if (cmd == nullptr) {
        return std::unexpected("next redo command is not a transform edit");
    }
    if (cmd->sceneGeneration != activeSceneGeneration) {
        return std::unexpected("redo rejected: scene generation changed");
    }
    if (targetSnapshot == nullptr || targetSnapshot->id != cmd->objectId) {
        return std::unexpected("redo rejected: target object no longer exists");
    }

    m_pendingTransform = PendingTransformDispatch{MaterialDispatchKind::Redo, *cmd};
    return TransformCommandDispatch{
        MaterialDispatchKind::Redo,
        runtime::TransformEditRequest{
            cmd->sceneGeneration,
            cmd->objectId,
            cmd->afterTransform.position,
            cmd->afterTransform.rotation,
            cmd->afterTransform.scale,
        },
    };
}

void EditorCommandHistory::onTransformEditResult(
    bool succeeded, const std::optional<runtime::SceneNodeDetails>& resultingSnapshot) noexcept {
    if (!m_pendingTransform.has_value()) {
        return;
    }
    PendingTransformDispatch completed = std::move(*m_pendingTransform);
    m_pendingTransform.reset();
    if (!succeeded) {
        return;
    }

    switch (completed.kind) {
    case MaterialDispatchKind::Preview:
        if (m_transformPreview.has_value() && resultingSnapshot.has_value() &&
            m_transformPreview->objectId == resultingSnapshot->id) {
            m_transformPreview->latestTransform = transformFromDetails(*resultingSnapshot);
            m_transformPreview->hasAppliedPreview = true;
        }
        break;
    case MaterialDispatchKind::SingleStepCommit:
        if (resultingSnapshot.has_value()) {
            completed.staged.afterTransform = transformFromDetails(*resultingSnapshot);
            pushCommand(std::move(completed.staged));
        }
        break;
    case MaterialDispatchKind::CancelPreview:
        break;
    case MaterialDispatchKind::Undo:
        if (m_cursor > 0u) {
            --m_cursor;
            m_dirty = true;
        }
        break;
    case MaterialDispatchKind::Redo:
        if (m_cursor < m_history.size()) {
            ++m_cursor;
            m_dirty = true;
        }
        break;
    }
}

std::optional<VisibilityCommandDispatch> EditorCommandHistory::commitVisibilitySingleStep(
    const runtime::SceneNodeDetails& current, bool visible, bool castShadows) {
    if (hasPendingDispatch() || current.id == 0u || !current.hasMesh) {
        return std::nullopt;
    }
    onSceneGenerationChanged(current.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
    }
    if (m_transformPreview.has_value()) {
        static_cast<void>(commitTransformPreview());
    }
    if (current.visible == visible && current.castShadows == castShadows) {
        return std::nullopt;
    }
    VisibilityEditCommand staged{
        current.sceneGeneration,
        current.id,
        current.visible,
        current.castShadows,
        visible,
        castShadows};
    m_pendingVisibility = PendingVisibilityDispatch{MaterialDispatchKind::SingleStepCommit, staged};
    return VisibilityCommandDispatch{
        MaterialDispatchKind::SingleStepCommit,
        current.sceneGeneration,
        current.id,
        visible,
        castShadows};
}

std::expected<VisibilityCommandDispatch, std::string> EditorCommandHistory::requestVisibilityUndo(
    const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration) {
    if (hasPendingDispatch()) {
        return std::unexpected("another command is still in flight");
    }
    if (hasAnyActivePreview()) {
        return std::unexpected("finish or cancel the active preview before undo");
    }
    if (m_cursor == 0u) {
        return std::unexpected("nothing to undo");
    }
    const auto* cmd = std::get_if<VisibilityEditCommand>(&m_history[m_cursor - 1u]);
    if (cmd == nullptr) {
        return std::unexpected("next undo command is not a visibility edit");
    }
    if (cmd->sceneGeneration != activeSceneGeneration) {
        return std::unexpected("undo rejected: scene generation changed");
    }
    if (targetSnapshot == nullptr || targetSnapshot->id != cmd->objectId ||
        !targetSnapshot->hasMesh) {
        return std::unexpected("undo rejected: target object no longer exists");
    }
    m_pendingVisibility = PendingVisibilityDispatch{MaterialDispatchKind::Undo, *cmd};
    return VisibilityCommandDispatch{
        MaterialDispatchKind::Undo,
        cmd->sceneGeneration,
        cmd->objectId,
        cmd->beforeVisible,
        cmd->beforeCastShadows};
}

std::expected<VisibilityCommandDispatch, std::string> EditorCommandHistory::requestVisibilityRedo(
    const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration) {
    if (hasPendingDispatch()) {
        return std::unexpected("another command is still in flight");
    }
    if (hasAnyActivePreview()) {
        return std::unexpected("finish or cancel the active preview before redo");
    }
    if (m_cursor >= m_history.size()) {
        return std::unexpected("nothing to redo");
    }
    const auto* cmd = std::get_if<VisibilityEditCommand>(&m_history[m_cursor]);
    if (cmd == nullptr) {
        return std::unexpected("next redo command is not a visibility edit");
    }
    if (cmd->sceneGeneration != activeSceneGeneration) {
        return std::unexpected("redo rejected: scene generation changed");
    }
    if (targetSnapshot == nullptr || targetSnapshot->id != cmd->objectId ||
        !targetSnapshot->hasMesh) {
        return std::unexpected("redo rejected: target object no longer exists");
    }
    m_pendingVisibility = PendingVisibilityDispatch{MaterialDispatchKind::Redo, *cmd};
    return VisibilityCommandDispatch{
        MaterialDispatchKind::Redo,
        cmd->sceneGeneration,
        cmd->objectId,
        cmd->afterVisible,
        cmd->afterCastShadows};
}

void EditorCommandHistory::onVisibilityEditResult(bool succeeded) noexcept {
    if (!m_pendingVisibility.has_value()) {
        return;
    }
    PendingVisibilityDispatch completed = std::move(*m_pendingVisibility);
    m_pendingVisibility.reset();
    if (!succeeded) {
        return;
    }
    switch (completed.kind) {
    case MaterialDispatchKind::SingleStepCommit:
        pushCommand(completed.staged);
        break;
    case MaterialDispatchKind::Undo:
        if (m_cursor > 0u) {
            --m_cursor;
            m_dirty = true;
        }
        break;
    case MaterialDispatchKind::Redo:
        if (m_cursor < m_history.size()) {
            ++m_cursor;
            m_dirty = true;
        }
        break;
    case MaterialDispatchKind::Preview:
    case MaterialDispatchKind::CancelPreview:
        break;
    }
}

void EditorCommandHistory::recordRename(RenameNodeCommand cmd) {
    if (cmd.objectId == 0u || cmd.beforeName == cmd.afterName) {
        return;
    }
    onSceneGenerationChanged(cmd.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
    }
    if (m_transformPreview.has_value()) {
        static_cast<void>(commitTransformPreview());
    }
    pushCommand(std::move(cmd));
}

void EditorCommandHistory::recordReparent(ReparentNodeCommand cmd) {
    if (cmd.objectId == 0u) {
        return;
    }
    onSceneGenerationChanged(cmd.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
    }
    if (m_transformPreview.has_value()) {
        static_cast<void>(commitTransformPreview());
    }
    pushCommand(std::move(cmd));
}

void EditorCommandHistory::recordCreateSubtree(CreateSubtreeCommand cmd) {
    if (cmd.rootId == 0u || cmd.snapshot.nodes.empty()) {
        return;
    }
    onSceneGenerationChanged(cmd.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
    }
    if (m_transformPreview.has_value()) {
        static_cast<void>(commitTransformPreview());
    }
    pushCommand(std::move(cmd));
}

void EditorCommandHistory::recordDeleteSubtree(DeleteSubtreeCommand cmd) {
    if (cmd.rootId == 0u || cmd.snapshot.nodes.empty()) {
        return;
    }
    onSceneGenerationChanged(cmd.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
    }
    if (m_transformPreview.has_value()) {
        static_cast<void>(commitTransformPreview());
    }
    pushCommand(std::move(cmd));
}

std::expected<SceneOpCommandDispatch, std::string>
EditorCommandHistory::requestSceneOpUndo(std::uint64_t activeSceneGeneration) {
    if (hasPendingDispatch()) {
        return std::unexpected("another command is still in flight");
    }
    if (hasAnyActivePreview()) {
        return std::unexpected("finish or cancel the active preview before undo");
    }
    if (m_cursor == 0u) {
        return std::unexpected("nothing to undo");
    }
    const auto& entry = m_history[m_cursor - 1u];
    SceneOpCommandDispatch out{};
    out.kind = MaterialDispatchKind::Undo;
    if (const auto* ren = std::get_if<RenameNodeCommand>(&entry)) {
        if (ren->sceneGeneration != activeSceneGeneration) {
            return std::unexpected("undo rejected: scene generation changed");
        }
        out.action = SceneOpAction::Rename;
        out.sceneGeneration = ren->sceneGeneration;
        out.objectId = ren->objectId;
        out.name = ren->beforeName;
    } else if (const auto* rep = std::get_if<ReparentNodeCommand>(&entry)) {
        if (rep->sceneGeneration != activeSceneGeneration) {
            return std::unexpected("undo rejected: scene generation changed");
        }
        out.action = SceneOpAction::Reparent;
        out.sceneGeneration = rep->sceneGeneration;
        out.objectId = rep->objectId;
        out.parentId = rep->beforeParentId;
        out.localTransform = rep->beforeTransform;
    } else if (const auto* crt = std::get_if<CreateSubtreeCommand>(&entry)) {
        if (crt->sceneGeneration != activeSceneGeneration) {
            return std::unexpected("undo rejected: scene generation changed");
        }
        out.action = SceneOpAction::RemoveSubtree;
        out.sceneGeneration = crt->sceneGeneration;
        out.objectId = crt->rootId;
    } else if (const auto* del = std::get_if<DeleteSubtreeCommand>(&entry)) {
        if (del->sceneGeneration != activeSceneGeneration) {
            return std::unexpected("undo rejected: scene generation changed");
        }
        out.action = SceneOpAction::RestoreSubtree;
        out.sceneGeneration = del->sceneGeneration;
        out.objectId = del->rootId;
        out.snapshot = del->snapshot;
    } else {
        return std::unexpected("next undo command is not a scene structure op");
    }
    m_pendingSceneOp = PendingSceneOpDispatch{MaterialDispatchKind::Undo, out.action};
    return out;
}

std::expected<SceneOpCommandDispatch, std::string>
EditorCommandHistory::requestSceneOpRedo(std::uint64_t activeSceneGeneration) {
    if (hasPendingDispatch()) {
        return std::unexpected("another command is still in flight");
    }
    if (hasAnyActivePreview()) {
        return std::unexpected("finish or cancel the active preview before redo");
    }
    if (m_cursor >= m_history.size()) {
        return std::unexpected("nothing to redo");
    }
    const auto& entry = m_history[m_cursor];
    SceneOpCommandDispatch out{};
    out.kind = MaterialDispatchKind::Redo;
    if (const auto* ren = std::get_if<RenameNodeCommand>(&entry)) {
        if (ren->sceneGeneration != activeSceneGeneration) {
            return std::unexpected("redo rejected: scene generation changed");
        }
        out.action = SceneOpAction::Rename;
        out.sceneGeneration = ren->sceneGeneration;
        out.objectId = ren->objectId;
        out.name = ren->afterName;
    } else if (const auto* rep = std::get_if<ReparentNodeCommand>(&entry)) {
        if (rep->sceneGeneration != activeSceneGeneration) {
            return std::unexpected("redo rejected: scene generation changed");
        }
        out.action = SceneOpAction::Reparent;
        out.sceneGeneration = rep->sceneGeneration;
        out.objectId = rep->objectId;
        out.parentId = rep->afterParentId;
        out.localTransform = rep->afterTransform;
    } else if (const auto* crt = std::get_if<CreateSubtreeCommand>(&entry)) {
        if (crt->sceneGeneration != activeSceneGeneration) {
            return std::unexpected("redo rejected: scene generation changed");
        }
        out.action = SceneOpAction::RestoreSubtree;
        out.sceneGeneration = crt->sceneGeneration;
        out.objectId = crt->rootId;
        out.snapshot = crt->snapshot;
    } else if (const auto* del = std::get_if<DeleteSubtreeCommand>(&entry)) {
        if (del->sceneGeneration != activeSceneGeneration) {
            return std::unexpected("redo rejected: scene generation changed");
        }
        out.action = SceneOpAction::RemoveSubtree;
        out.sceneGeneration = del->sceneGeneration;
        out.objectId = del->rootId;
    } else {
        return std::unexpected("next redo command is not a scene structure op");
    }
    m_pendingSceneOp = PendingSceneOpDispatch{MaterialDispatchKind::Redo, out.action};
    return out;
}

void EditorCommandHistory::onSceneOpResult(
    bool succeeded,
    const std::vector<std::pair<std::uint64_t, std::uint32_t>>& restoredMaterialIds) noexcept {
    if (!m_pendingSceneOp.has_value()) {
        return;
    }
    const PendingSceneOpDispatch completed = *m_pendingSceneOp;
    m_pendingSceneOp.reset();
    if (!succeeded) {
        return;
    }
    if (completed.kind == MaterialDispatchKind::Undo && m_cursor > 0u) {
        --m_cursor;
        m_dirty = true;
    } else if (completed.kind == MaterialDispatchKind::Redo && m_cursor < m_history.size()) {
        ++m_cursor;
        m_dirty = true;
    }
    // Remap historical MaterialEditCommand IDs for restored nodes so subsequent Undo/Redo of
    // earlier material overrides on those restored nodes stays valid.
    if (completed.action == SceneOpAction::RestoreSubtree && !restoredMaterialIds.empty()) {
        for (const auto& [objId, newMatId] : restoredMaterialIds) {
            for (auto it = m_history.rbegin(); it != m_history.rend(); ++it) {
                if (auto* mat = std::get_if<MaterialEditCommand>(&*it);
                    mat != nullptr && mat->objectId == objId) {
                    mat->afterMaterialId = newMatId;
                    break;
                }
            }
        }
    }
}

std::optional<UndoRedoTarget> EditorCommandHistory::nextUndoTarget() const noexcept {
    if (m_cursor == 0u) {
        return std::nullopt;
    }
    return targetOf(m_history[m_cursor - 1u]);
}

std::optional<UndoRedoTarget> EditorCommandHistory::nextRedoTarget() const noexcept {
    if (m_cursor >= m_history.size()) {
        return std::nullopt;
    }
    return targetOf(m_history[m_cursor]);
}

std::optional<std::uint64_t> EditorCommandHistory::nextUndoObjectId() const noexcept {
    const auto target = nextUndoTarget();
    return target ? std::optional<std::uint64_t>(target->objectId) : std::nullopt;
}

std::optional<std::uint64_t> EditorCommandHistory::nextRedoObjectId() const noexcept {
    const auto target = nextRedoTarget();
    return target ? std::optional<std::uint64_t>(target->objectId) : std::nullopt;
}

void EditorCommandHistory::pushCommand(EditorCommand command) noexcept {
    if (m_cursor < m_history.size()) {
        m_history.resize(m_cursor);
    }
    if (m_history.size() >= m_maxHistory) {
        m_history.erase(m_history.begin());
        if (m_cursor > 0u) {
            --m_cursor;
        }
    }
    m_history.push_back(std::move(command));
    m_cursor = m_history.size();
    m_dirty = true;
}

} // namespace ar::app
