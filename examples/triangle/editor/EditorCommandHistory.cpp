#include "editor/EditorCommandHistory.h"

#include <utility>

namespace ar::app {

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
    m_dirty = false;
}

std::optional<MaterialCommandDispatch> EditorCommandHistory::updatePreview(
    const runtime::MaterialSnapshot& current,
    MaterialField field,
    runtime::MaterialEditScope scope,
    const MaterialFieldValue& newValue) {
    if (m_pending.has_value() || !validateMaterialFieldValue(field, newValue)) {
        return std::nullopt;
    }
    onSceneGenerationChanged(current.sceneGeneration);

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
    if (m_pending.has_value() || !validateMaterialFieldValue(field, newValue)) {
        return std::nullopt;
    }
    onSceneGenerationChanged(current.sceneGeneration);
    if (m_preview.has_value()) {
        static_cast<void>(commitPreview());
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
    if (!m_preview.has_value() || m_pending.has_value()) {
        return std::nullopt;
    }
    ActiveMaterialPreview preview = std::move(*m_preview);
    m_preview.reset();
    if (!preview.hasAppliedPreview) {
        return std::nullopt;
    }
    // External modification guard: do not overwrite if another operation changed this property.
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
    if (m_pending.has_value()) {
        return std::unexpected("another material command is still in flight");
    }
    if (m_preview.has_value()) {
        return std::unexpected("finish or cancel the active preview before undo");
    }
    if (m_cursor == 0u) {
        return std::unexpected("nothing to undo");
    }
    const MaterialEditCommand& cmd = m_history[m_cursor - 1u];
    if (cmd.sceneGeneration != activeSceneGeneration) {
        return std::unexpected("undo rejected: scene generation changed");
    }
    if (targetSnapshot == nullptr || targetSnapshot->objectId != cmd.objectId) {
        return std::unexpected("undo rejected: target object no longer exists");
    }
    if (targetSnapshot->materialId != cmd.afterMaterialId) {
        return std::unexpected("undo rejected: target material was replaced");
    }

    const runtime::MaterialEditScope undoScope =
        cmd.createdInstanceOverride ? runtime::MaterialEditScope::RestoreShared : cmd.scope;
    const runtime::MaterialParameters undoParams =
        writeMaterialField(targetSnapshot->parameters, cmd.field, cmd.beforeValue);
    m_pending = PendingDispatch{MaterialDispatchKind::Undo, cmd};
    return MaterialCommandDispatch{
        MaterialDispatchKind::Undo,
        runtime::MaterialEditRequest{
            cmd.sceneGeneration,
            cmd.objectId,
            cmd.afterMaterialId,
            undoScope,
            undoParams,
        },
    };
}

std::expected<MaterialCommandDispatch, std::string> EditorCommandHistory::requestRedo(
    const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration) {
    if (m_pending.has_value()) {
        return std::unexpected("another material command is still in flight");
    }
    if (m_preview.has_value()) {
        return std::unexpected("finish or cancel the active preview before redo");
    }
    if (m_cursor >= m_history.size()) {
        return std::unexpected("nothing to redo");
    }
    const MaterialEditCommand& cmd = m_history[m_cursor];
    if (cmd.sceneGeneration != activeSceneGeneration) {
        return std::unexpected("redo rejected: scene generation changed");
    }
    if (targetSnapshot == nullptr || targetSnapshot->objectId != cmd.objectId) {
        return std::unexpected("redo rejected: target object no longer exists");
    }
    if (targetSnapshot->materialId != cmd.beforeMaterialId) {
        return std::unexpected("redo rejected: target material was replaced");
    }

    const runtime::MaterialEditScope redoScope =
        cmd.createdInstanceOverride ? runtime::MaterialEditScope::InstanceOverride : cmd.scope;
    const runtime::MaterialParameters redoParams =
        writeMaterialField(targetSnapshot->parameters, cmd.field, cmd.afterValue);
    m_pending = PendingDispatch{MaterialDispatchKind::Redo, cmd};
    return MaterialCommandDispatch{
        MaterialDispatchKind::Redo,
        runtime::MaterialEditRequest{
            cmd.sceneGeneration,
            cmd.objectId,
            cmd.beforeMaterialId,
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
            if (resultingSnapshot.has_value()) {
                m_history[m_cursor].beforeMaterialId = resultingSnapshot->materialId;
            }
            m_dirty = true;
        }
        break;
    case MaterialDispatchKind::Redo:
        if (m_cursor < m_history.size()) {
            if (resultingSnapshot.has_value()) {
                m_history[m_cursor].afterMaterialId = resultingSnapshot->materialId;
            }
            ++m_cursor;
            m_dirty = true;
        }
        break;
    }
}

void EditorCommandHistory::pushCommand(MaterialEditCommand command) noexcept {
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
