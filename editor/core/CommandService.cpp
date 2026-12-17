#include "editor/core/CommandService.h"

#include "runtime/RuntimeSession.h"

#include <algorithm>
#include <utility>

namespace ar::app {

// ---- RuntimeCommandBackend ----

std::uint64_t RuntimeCommandBackend::activeSceneGeneration() const noexcept {
    return m_session.sceneOutline().sceneGeneration;
}

std::optional<runtime::SceneNodeDetails>
RuntimeCommandBackend::findSceneNode(std::uint64_t objectId) const {
    return m_session.findSceneNode(objectId);
}

std::optional<runtime::MaterialSnapshot>
RuntimeCommandBackend::findNodeMaterial(std::uint64_t objectId) const {
    return m_session.findNodeMaterial(objectId);
}

std::expected<runtime::MaterialSnapshot, core::Error>
RuntimeCommandBackend::updateNodeMaterial(const runtime::MaterialEditRequest& request) {
    return m_session.updateNodeMaterial(request);
}

std::expected<runtime::SceneNodeDetails, core::Error>
RuntimeCommandBackend::updateNodeLight(const runtime::LightEditRequest& request) {
    return m_session.updateNodeLight(request);
}

std::expected<runtime::SceneNodeDetails, core::Error>
RuntimeCommandBackend::updateNodeTransform(const runtime::TransformEditRequest& request) {
    return m_session.updateNodeTransform(request);
}

std::expected<void, core::Error>
RuntimeCommandBackend::setNodeVisibility(std::uint64_t objectId, bool visible, bool castShadows) {
    return m_session.setNodeVisibility(objectId, visible, castShadows);
}

std::expected<runtime::SceneNodeDetails, core::Error>
RuntimeCommandBackend::renameNode(std::uint64_t objectId, std::string_view name) {
    return m_session.renameNode(objectId, std::string(name));
}

std::expected<void, core::Error> RuntimeCommandBackend::setNodeParent(
    std::uint64_t objectId,
    std::uint64_t parentId,
    scene::ReparentMode mode,
    std::optional<scene::Transform> localTransform) {
    return m_session.setNodeParent(objectId, parentId, mode, localTransform);
}

void RuntimeCommandBackend::cancelMeshSpawn(std::uint64_t ticket) {
    m_session.cancelMeshSpawn(ticket);
}
std::expected<std::optional<runtime::SceneNodeDetails>, core::Error>
RuntimeCommandBackend::pollMeshSpawn(
    std::uint64_t& ticket,
    const std::filesystem::path& assetRef,
    std::string_view name,
    const scene::Transform& localTransform,
    runtime::SceneSubtreeSnapshot* undoSnapshot) {
    return m_session.pollMeshSpawn(ticket, assetRef, name, localTransform, undoSnapshot);
}

std::expected<runtime::SceneNodeDetails, core::Error> RuntimeCommandBackend::spawnLightNode(
    const scene::LocalLight& light,
    std::string_view name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    runtime::SceneSubtreeSnapshot* undoSnapshot) {
    return m_session.spawnLightNode(
        light, std::string(name), localTransform, parentId, undoSnapshot);
}

std::expected<runtime::SceneNodeDetails, core::Error> RuntimeCommandBackend::duplicateNode(
    std::uint64_t objectId, runtime::SceneSubtreeSnapshot* undoSnapshot) {
    return m_session.duplicateNode(objectId, undoSnapshot);
}

std::expected<void, core::Error> RuntimeCommandBackend::removeNode(std::uint64_t objectId) {
    return m_session.removeNode(objectId);
}

std::optional<runtime::SceneSubtreeSnapshot>
RuntimeCommandBackend::captureSubtreeSnapshot(std::uint64_t objectId) const {
    return m_session.captureSubtreeSnapshot(objectId);
}

std::expected<runtime::SceneNodeDetails, core::Error>
RuntimeCommandBackend::restoreSubtreeSnapshot(const runtime::SceneSubtreeSnapshot& snapshot) {
    return m_session.restoreSubtreeSnapshot(snapshot);
}

// ---- CompoundCommand ----

CompoundCommand::CompoundCommand(
    std::string label,
    std::uint64_t sceneGeneration,
    std::vector<std::unique_ptr<IEditorCommand>> children)
    : m_label(std::move(label)), m_sceneGeneration(sceneGeneration),
      m_children(std::move(children)) {}

std::expected<void, core::Error> CompoundCommand::execute(CommandEnv& env) {
    for (const auto& child : m_children) {
        if (!child) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "CompoundCommand cannot contain null child commands"});
        }
    }
    std::vector<std::size_t> appliedIndices;
    appliedIndices.reserve(m_children.size());
    for (std::size_t idx = 0u; idx < m_children.size(); ++idx) {
        auto ok = m_children[idx]->execute(env);
        if (!ok) {
            std::string rollbackErrors;
            for (std::size_t rev = appliedIndices.size(); rev > 0u; --rev) {
                const std::size_t undoIdx = appliedIndices[rev - 1u];
                if (auto undone = m_children[undoIdx]->undo(env); !undone) {
                    if (!rollbackErrors.empty()) {
                        rollbackErrors.append("; ");
                    }
                    rollbackErrors.append(undone.error().message);
                }
            }
            if (!rollbackErrors.empty()) {
                core::Error combined = ok.error();
                combined.message += " (rollback failed: " + rollbackErrors + ")";
                return std::unexpected(std::move(combined));
            }
            return std::unexpected(ok.error());
        }
        appliedIndices.push_back(idx);
    }
    return {};
}

std::expected<void, core::Error> CompoundCommand::undo(CommandEnv& env) {
    for (std::size_t i = m_children.size(); i > 0u; --i) {
        if (!m_children[i - 1u]) {
            continue;
        }
        if (auto ok = m_children[i - 1u]->undo(env); !ok) {
            return std::unexpected(ok.error());
        }
    }
    return {};
}

void CompoundCommand::onMaterialIdsRemapped(
    std::span<const std::pair<std::uint64_t, std::uint32_t>> remapped) noexcept {
    for (auto& child : m_children) {
        if (child) {
            child->onMaterialIdsRemapped(remapped);
        }
    }
}

// ---- CommandService ----

CommandService::CommandService(std::size_t maxDepth) noexcept
    : m_maxDepth(std::max<std::size_t>(1u, maxDepth)) {}

void CommandService::onSceneGenerationChanged(std::uint64_t generation) noexcept {
    if (m_sceneGeneration == generation) {
        return;
    }
    const std::uint64_t previous = m_sceneGeneration;
    m_sceneGeneration = generation;
    if (previous != 0u) {
        clear();
    }
}

void CommandService::enqueue(std::unique_ptr<IEditorCommand> command) {
    if (command != nullptr) {
        m_pendingQueue.push_back(std::move(command));
    }
}

void CommandService::updatePreview(PreviewTransaction transaction) {
    if (!m_previews.empty() && m_previews.back().key == transaction.key &&
        m_previews.back().sceneGeneration == transaction.sceneGeneration) {
        auto& preview = m_previews.back();
        // A failed cancellation owns recovery until it succeeds; newer UI deltas cannot erase it.
        if (preview.cancelRequested) {
            return;
        }
        preview.applyLatest = std::move(transaction.applyLatest);
        preview.buildCommitCommand = std::move(transaction.buildCommitCommand);
        preview.hasPendingApply = true;
        preview.modified = true;
    } else {
        transaction.hasPendingApply = true;
        transaction.modified = true;
        // Keep the previous owner until flush can apply/commit it before the new target.
        m_previews.push_back(std::move(transaction));
    }
}

void CommandService::requestCommitPreview() noexcept {
    if (!m_previews.empty()) {
        m_previews.back().commitRequested = true;
    }
}

void CommandService::requestCancelPreview() noexcept {
    if (!m_previews.empty()) {
        m_previews.back().cancelRequested = true;
        m_previews.back().commitRequested = false;
    }
}

CommandFlushResult CommandService::flush(CommandEnv& env) {
    CommandFlushResult result{};
    const std::uint64_t activeGen = env.queries.activeSceneGeneration();
    onSceneGenerationChanged(activeGen);

    // 1. Finish older preview owners before applying a different control's transaction.
    while (!m_previews.empty()) {
        auto& preview = m_previews.front();
        if (preview.sceneGeneration != activeGen) {
            m_previews.pop_front();
            continue;
        }
        if (preview.cancelRequested) {
            if (preview.revertToInitial) {
                if (auto ok = preview.revertToInitial(env); !ok) {
                    result.anyFailed = true;
                    result.statusOk = false;
                    result.statusMessage = ok.error().message;
                    return result;
                }
            }
            m_previews.pop_front();
            result.statusMessage = "Preview cancelled";
            continue;
        }
        if (preview.hasPendingApply && preview.applyLatest) {
            if (auto ok = preview.applyLatest(env); !ok) {
                result.anyFailed = true;
                result.statusOk = false;
                result.statusMessage = ok.error().message;
                return result;
            }
            preview.hasPendingApply = false;
            preview.applied = true;
        }
        if (preview.commitRequested || m_previews.size() > 1u) {
            if (preview.applied && preview.modified) {
                auto cmd = preview.buildCommitCommand ? preview.buildCommitCommand() : nullptr;
                if (!cmd) {
                    result.anyFailed = true;
                    result.statusOk = false;
                    result.statusMessage = "Preview commit did not produce an undo command";
                    return result; // Keep the applied transaction and recovery callback.
                }
                pushCommitted(std::move(cmd));
                ++result.executedCount;
            }
            m_previews.pop_front();
            continue;
        }
        break;
    }

    // 2. Execute queued single-step commands serially.
    // Keep FIFO order across frames. No later command or undo can overtake a pending import.
    auto remaining = m_pendingQueue.size();
    while (remaining > 0u) {
        --remaining;
        auto& cmd = m_pendingQueue.front();
        if (!cmd) {
            m_pendingQueue.pop_front();
            continue;
        }
        if (cmd->sceneGeneration() != activeGen) {
            result.anyFailed = true;
            result.statusOk = false;
            result.statusMessage = "Command rejected: stale scene generation";
            cmd->cancelPending(env);
            m_pendingQueue.pop_front();
            continue;
        }
        env.remappedMaterialIds.clear();
        const auto progress = cmd->advance(env);
        if (progress && *progress == CommandProgress::Pending) {
            if (!result.anyFailed) {
                result.statusMessage = "Loading " + std::string(cmd->label());
            }
            return result;
        }
        auto finished = std::move(cmd);
        m_pendingQueue.pop_front();
        if (!progress) {
            finished->cancelPending(env);
            result.anyFailed = true;
            result.statusOk = false;
            result.statusMessage = progress.error().message;
            continue;
        }
        if (!env.remappedMaterialIds.empty()) {
            propagateMaterialRemap(env.remappedMaterialIds);
        }
        const std::string labelCopy(finished->label());
        pushCommitted(std::move(finished));
        ++result.executedCount;
        result.statusOk = true;
        result.statusMessage = labelCopy;
    }

    // 3. Execute pending Undo requests.
    while (m_pendingUndoCount > 0u) {
        --m_pendingUndoCount;
        if (!canUndo()) {
            result.statusOk = false;
            result.statusMessage = "Nothing to undo";
            break;
        }
        IEditorCommand& cmd = *m_stack[m_cursor - 1u];
        if (cmd.sceneGeneration() != activeGen) {
            result.anyFailed = true;
            result.statusOk = false;
            result.statusMessage = "Undo rejected: stale scene generation";
            break;
        }
        env.remappedMaterialIds.clear();
        if (auto ok = cmd.undo(env); !ok) {
            result.anyFailed = true;
            result.statusOk = false;
            result.statusMessage = ok.error().message;
            break;
        }
        --m_cursor;
        if (!env.remappedMaterialIds.empty()) {
            propagateMaterialRemap(env.remappedMaterialIds);
        }
        updateDirtyFlag();
        ++result.executedCount;
        result.statusOk = true;
        result.statusMessage = "Undo applied";
    }

    // 4. Execute pending Redo requests.
    while (m_pendingRedoCount > 0u) {
        --m_pendingRedoCount;
        if (!canRedo()) {
            result.statusOk = false;
            result.statusMessage = "Nothing to redo";
            break;
        }
        IEditorCommand& cmd = *m_stack[m_cursor];
        if (cmd.sceneGeneration() != activeGen) {
            result.anyFailed = true;
            result.statusOk = false;
            result.statusMessage = "Redo rejected: stale scene generation";
            break;
        }
        env.remappedMaterialIds.clear();
        if (auto ok = cmd.execute(env); !ok) {
            result.anyFailed = true;
            result.statusOk = false;
            result.statusMessage = ok.error().message;
            break;
        }
        ++m_cursor;
        if (!env.remappedMaterialIds.empty()) {
            propagateMaterialRemap(env.remappedMaterialIds);
        }
        updateDirtyFlag();
        ++result.executedCount;
        result.statusOk = true;
        result.statusMessage = "Redo applied";
    }

    return result;
}

std::expected<void, core::Error> CommandService::cancelPendingEdits(CommandEnv& env) {
    for (auto& cmd : m_pendingQueue) {
        cmd->cancelPending(env);
    }
    m_pendingQueue.clear();
    m_pendingUndoCount = 0;
    m_pendingRedoCount = 0;
    const auto generation = env.queries.activeSceneGeneration();
    while (!m_previews.empty()) {
        auto& preview = m_previews.front();
        if (preview.applied && preview.sceneGeneration == generation && preview.revertToInitial) {
            if (auto reverted = preview.revertToInitial(env); !reverted) {
                return std::unexpected(reverted.error());
            }
        }
        m_previews.pop_front();
    }
    return {};
}

std::string_view CommandService::nextUndoLabel() const noexcept {
    if (!canUndo()) {
        return {};
    }
    return m_stack[m_cursor - 1u]->label();
}

std::string_view CommandService::nextRedoLabel() const noexcept {
    if (!canRedo()) {
        return {};
    }
    return m_stack[m_cursor]->label();
}

void CommandService::onSaveResult(bool succeeded) noexcept {
    if (succeeded) {
        m_savedCursor = m_cursor;
        m_dirty = false;
        m_externalDirty = false;
    }
}

void CommandService::clear() noexcept {
    m_stack.clear();
    m_cursor = 0u;
    m_savedCursor = 0u;
    m_dirty = false;
    m_externalDirty = false;
    m_pendingQueue.clear();
    m_pendingUndoCount = 0u;
    m_pendingRedoCount = 0u;
    m_previews.clear();
}

void CommandService::pushCommitted(std::unique_ptr<IEditorCommand> command) {
    if (m_cursor < m_stack.size()) {
        m_stack.erase(m_stack.begin() + static_cast<std::ptrdiff_t>(m_cursor), m_stack.end());
        if (m_savedCursor && *m_savedCursor > m_cursor) {
            m_savedCursor.reset();
        }
    }
    m_stack.push_back(std::move(command));
    m_cursor = m_stack.size();
    while (m_stack.size() > m_maxDepth) {
        m_stack.erase(m_stack.begin());
        --m_cursor;
        if (m_savedCursor) {
            if (*m_savedCursor == 0u) {
                m_savedCursor.reset();
            } else {
                --(*m_savedCursor);
            }
        }
    }
    updateDirtyFlag();
}

void CommandService::updateDirtyFlag() noexcept {
    m_dirty = !m_savedCursor.has_value() || (*m_savedCursor != m_cursor);
}

void CommandService::propagateMaterialRemap(
    std::span<const std::pair<std::uint64_t, std::uint32_t>> remapped) noexcept {
    for (auto& cmd : m_stack) {
        if (cmd) {
            cmd->onMaterialIdsRemapped(remapped);
        }
    }
}

} // namespace ar::app
