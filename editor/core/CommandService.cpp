#include "editor/core/CommandService.h"

#include <algorithm>
#include <utility>

namespace ar::app {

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
    ++m_editRevision;
    if (previous != 0u) {
        clear();
    }
}

void CommandService::enqueue(std::unique_ptr<IEditorCommand> command) {
    if (command != nullptr) {
        m_pendingQueue.push_back(std::move(command));
        ++m_editRevision;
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
        ++m_editRevision;
    } else {
        transaction.hasPendingApply = true;
        transaction.modified = true;
        // Keep the previous owner until flush can apply/commit it before the new target.
        m_previews.push_back(std::move(transaction));
        ++m_editRevision;
    }
}

void CommandService::requestCommitPreview() noexcept {
    if (!m_previews.empty()) {
        m_previews.back().commitRequested = true;
        ++m_editRevision;
    }
}

void CommandService::requestCancelPreview() noexcept {
    if (!m_previews.empty()) {
        m_previews.back().cancelRequested = true;
        m_previews.back().commitRequested = false;
        ++m_editRevision;
    }
}

bool CommandService::resolvePreviews(
    CommandEnv& env, std::uint64_t activeGen, bool commitActivePreview, FrameEditReceipt& result) {
    if (commitActivePreview && !m_previews.empty() && !m_previews.back().cancelRequested) {
        m_previews.back().commitRequested = true;
    }
    // Finish older preview owners before applying a different control's transaction.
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
                    return false;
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
                return false;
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
                    return false; // Keep the applied transaction and recovery callback.
                }
                pushCommitted(std::move(cmd));
                ++result.executedCount;
            }
            m_previews.pop_front();
            continue;
        }
        break;
    }
    return true;
}

bool CommandService::advanceQueuedCommandsOnce(
    CommandEnv& env, std::uint64_t activeGen, FrameEditReceipt& result) {
    // Keep FIFO order across frames. No later command or undo can overtake a pending import,
    // and each pending async command is polled at most once per frame flush.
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
            return false;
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
        if (!result.anyFailed) {
            result.statusOk = true;
            result.statusMessage = labelCopy;
        }
    }
    return true;
}

void CommandService::finalizeReceipt(std::uint64_t activeGen, FrameEditReceipt& result) noexcept {
    ++m_editRevision;
    result.sceneGeneration = activeGen;
    result.editRevision = m_editRevision;
    result.hasPendingCommands = hasPendingCommands();
    result.hasActivePreview = hasActivePreview();
    result.isDirty = isDirty();
}

FrameEditReceipt CommandService::flush(CommandEnv& env, CommandFlushOptions options) {
    FrameEditReceipt result{};
    const std::uint64_t activeGen = env.queries.activeSceneGeneration();
    onSceneGenerationChanged(activeGen);

    if (m_externalEditFailure.has_value()) {
        auto failure = std::move(*m_externalEditFailure);
        m_externalEditFailure.reset();
        if (failure.sceneGeneration == activeGen || failure.sceneGeneration == 0u) {
            result.anyFailed = true;
            result.statusOk = false;
            result.statusMessage = std::move(failure.message);
        }
    }

    // 1. Resolve active preview transitions (cancel / apply / commit).
    if (!resolvePreviews(env, activeGen, options.commitActivePreview, result)) {
        finalizeReceipt(activeGen, result);
        return result;
    }

    // 2. Advance queued commands at most once (suspending on first Pending async command).
    if (!advanceQueuedCommandsOnce(env, activeGen, result)) {
        finalizeReceipt(activeGen, result);
        return result;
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
        if (!result.anyFailed) {
            result.statusOk = true;
            result.statusMessage = "Undo applied";
        }
    }

    // 4. Execute pending Redo requests.
    while (m_pendingRedoCount > 0u) {
        --m_pendingRedoCount;
        if (!canRedo()) {
            if (!result.anyFailed) {
                result.statusOk = false;
                result.statusMessage = "Nothing to redo";
            }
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
        if (!result.anyFailed) {
            result.statusOk = true;
            result.statusMessage = "Redo applied";
        }
    }

    finalizeReceipt(activeGen, result);
    return result;
}

FrameEditReceipt CommandService::commitPreviewsOnly(CommandEnv& env) {
    FrameEditReceipt result{};
    const std::uint64_t activeGen = env.queries.activeSceneGeneration();
    onSceneGenerationChanged(activeGen);
    static_cast<void>(resolvePreviews(env, activeGen, true, result));
    finalizeReceipt(activeGen, result);
    return result;
}

std::expected<void, core::Error> CommandService::cancelPendingEdits(CommandEnv& env) {
    for (auto& cmd : m_pendingQueue) {
        cmd->cancelPending(env);
    }
    m_pendingQueue.clear();
    m_pendingUndoCount = 0;
    m_pendingRedoCount = 0;
    m_externalEditFailure.reset();
    ++m_editRevision;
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
        ++m_editRevision;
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
    m_externalEditFailure.reset();
    m_previews.clear();
    ++m_editRevision;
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
