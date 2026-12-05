#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include "editor/MaterialProperties.h"
#include "runtime/SceneOutline.h"

namespace ar::app {

enum class MaterialDispatchKind {
    Preview,
    SingleStepCommit,
    CancelPreview,
    Undo,
    Redo,
};

struct MaterialEditCommand {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    MaterialField field = MaterialField::Roughness;
    runtime::MaterialEditScope scope = runtime::MaterialEditScope::SharedMaterial;
    bool createdInstanceOverride = false;
    std::uint32_t beforeMaterialId = 0u;
    std::uint32_t afterMaterialId = 0u;
    MaterialFieldValue beforeValue{};
    MaterialFieldValue afterValue{};
};

struct ActiveMaterialPreview {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    MaterialField field = MaterialField::Roughness;
    runtime::MaterialEditScope scope = runtime::MaterialEditScope::SharedMaterial;
    bool wasInstanceOverride = false;
    bool latestIsOverride = false;
    std::uint32_t initialMaterialId = 0u;
    std::uint32_t latestMaterialId = 0u;
    MaterialFieldValue initialValue{};
    MaterialFieldValue latestValue{};
    bool hasAppliedPreview = false;
};

struct MaterialCommandDispatch {
    MaterialDispatchKind kind = MaterialDispatchKind::Preview;
    runtime::MaterialEditRequest request{};
};

// Pure CPU transaction, preview coalescing, and undo/redo history for migrated material fields.
// Every history cursor advance happens only after runtime confirms the write succeeded.
class EditorCommandHistory {
public:
    static constexpr std::size_t kDefaultMaxHistory = 256u;

    explicit EditorCommandHistory(std::size_t maxHistory = kDefaultMaxHistory) noexcept;

    void onSceneGenerationChanged(std::uint64_t sceneGeneration) noexcept;

    [[nodiscard]] std::optional<MaterialCommandDispatch> updatePreview(
        const runtime::MaterialSnapshot& current,
        MaterialField field,
        runtime::MaterialEditScope scope,
        const MaterialFieldValue& newValue);

    // Finalizes an active drag preview on item release; pushes a single coalesced undo entry if
    // the value actually changed and runtime accepted at least one preview update.
    bool commitPreview() noexcept;

    // Single-step non-drag edit (e.g., direct typed input); enters history only after runtime ack.
    [[nodiscard]] std::optional<MaterialCommandDispatch> commitSingleStep(
        const runtime::MaterialSnapshot& current,
        MaterialField field,
        runtime::MaterialEditScope scope,
        const MaterialFieldValue& newValue);

    // Esc cancellation: reverts an active preview without pushing an undo entry. Refuses to
    // overwrite if the same property was modified externally since the last preview apply.
    [[nodiscard]] std::optional<MaterialCommandDispatch>
    cancelPreview(const runtime::MaterialSnapshot& current);

    [[nodiscard]] std::expected<MaterialCommandDispatch, std::string> requestUndo(
        const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration);

    [[nodiscard]] std::expected<MaterialCommandDispatch, std::string> requestRedo(
        const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration);

    // Must be called after runtime executes the dispatched request.
    // On failure, undo/redo cursors do not advance and uncommitted single-step edits are dropped.
    void onMaterialEditResult(
        bool succeeded, const std::optional<runtime::MaterialSnapshot>& resultingSnapshot) noexcept;

    void markDirty() noexcept {
        m_dirty = true;
    }
    void onSaveResult(bool succeeded) noexcept {
        if (succeeded) {
            m_dirty = false;
        }
    }

    [[nodiscard]] bool hasActivePreview() const noexcept {
        return m_preview.has_value();
    }
    [[nodiscard]] const std::optional<ActiveMaterialPreview>& activePreview() const noexcept {
        return m_preview;
    }
    [[nodiscard]] bool hasPendingDispatch() const noexcept {
        return m_pending.has_value();
    }
    [[nodiscard]] bool canUndo() const noexcept {
        return m_cursor > 0u && !m_pending.has_value() && !m_preview.has_value();
    }
    [[nodiscard]] bool canRedo() const noexcept {
        return m_cursor < m_history.size() && !m_pending.has_value() && !m_preview.has_value();
    }
    [[nodiscard]] std::size_t undoCount() const noexcept {
        return m_cursor;
    }
    [[nodiscard]] std::size_t redoCount() const noexcept {
        return m_history.size() - m_cursor;
    }
    [[nodiscard]] bool isDirty() const noexcept {
        return m_dirty;
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept {
        return m_sceneGeneration;
    }
    [[nodiscard]] std::optional<std::uint64_t> nextUndoObjectId() const noexcept {
        return m_cursor > 0u ? std::optional<std::uint64_t>(m_history[m_cursor - 1u].objectId)
                             : std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> nextRedoObjectId() const noexcept {
        return m_cursor < m_history.size()
                   ? std::optional<std::uint64_t>(m_history[m_cursor].objectId)
                   : std::nullopt;
    }

private:
    struct PendingDispatch {
        MaterialDispatchKind kind = MaterialDispatchKind::Preview;
        MaterialEditCommand staged{};
    };

    void pushCommand(MaterialEditCommand command) noexcept;

    std::size_t m_maxHistory = kDefaultMaxHistory;
    std::uint64_t m_sceneGeneration = 0u;
    std::vector<MaterialEditCommand> m_history;
    std::size_t m_cursor = 0u;
    std::optional<ActiveMaterialPreview> m_preview;
    std::optional<PendingDispatch> m_pending;
    bool m_dirty = false;
};

} // namespace ar::app
