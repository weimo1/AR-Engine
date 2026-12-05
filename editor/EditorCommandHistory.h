#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "editor/MaterialProperties.h"
#include "runtime/SceneOutline.h"
#include "scene/StaticScene.h"

namespace ar::app {

enum class MaterialDispatchKind {
    Preview,
    SingleStepCommit,
    CancelPreview,
    Undo,
    Redo,
};

enum class EditorCommandTargetKind {
    Material,
    Transform,
    Visibility,
    Rename,
    Reparent,
    CreateSubtree,
    DeleteSubtree,
};

struct UndoRedoTarget {
    EditorCommandTargetKind kind = EditorCommandTargetKind::Material;
    std::uint64_t objectId = 0u;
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

struct TransformEditCommand {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    scene::Transform beforeTransform{};
    scene::Transform afterTransform{};
};

struct VisibilityEditCommand {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    bool beforeVisible = true;
    bool beforeCastShadows = true;
    bool afterVisible = true;
    bool afterCastShadows = true;
};

struct RenameNodeCommand {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    std::string beforeName;
    std::string afterName;
};

struct ReparentNodeCommand {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    std::uint64_t beforeParentId = scene::kNoParent;
    scene::Transform beforeTransform{};
    std::uint64_t afterParentId = scene::kNoParent;
    scene::Transform afterTransform{};
};

struct CreateSubtreeCommand {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t rootId = 0u;
    runtime::SceneSubtreeSnapshot snapshot{};
};

struct DeleteSubtreeCommand {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t rootId = 0u;
    runtime::SceneSubtreeSnapshot snapshot{};
};

using EditorCommand = std::variant<
    MaterialEditCommand,
    TransformEditCommand,
    VisibilityEditCommand,
    RenameNodeCommand,
    ReparentNodeCommand,
    CreateSubtreeCommand,
    DeleteSubtreeCommand>;

enum class SceneOpAction {
    Rename,
    Reparent,
    RemoveSubtree,
    RestoreSubtree,
};

struct SceneOpCommandDispatch {
    MaterialDispatchKind kind = MaterialDispatchKind::Undo;
    SceneOpAction action = SceneOpAction::Rename;
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    std::string name;
    std::uint64_t parentId = scene::kNoParent;
    scene::Transform localTransform{};
    runtime::SceneSubtreeSnapshot snapshot{};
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

struct ActiveTransformPreview {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    scene::Transform initialTransform{};
    scene::Transform latestTransform{};
    bool hasAppliedPreview = false;
};

struct MaterialCommandDispatch {
    MaterialDispatchKind kind = MaterialDispatchKind::Preview;
    runtime::MaterialEditRequest request{};
};

struct TransformCommandDispatch {
    MaterialDispatchKind kind = MaterialDispatchKind::Preview;
    runtime::TransformEditRequest request{};
};

struct VisibilityCommandDispatch {
    MaterialDispatchKind kind = MaterialDispatchKind::SingleStepCommit;
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    bool visible = true;
    bool castShadows = true;
};

// Pure CPU transaction, preview coalescing, and unified undo/redo history shared by
// Material Inspector, Transform Inspector, and Scene View 3D Gizmo.
// Every history cursor advance happens only after runtime confirms the write succeeded.
class EditorCommandHistory {
public:
    static constexpr std::size_t kDefaultMaxHistory = 256u;

    explicit EditorCommandHistory(std::size_t maxHistory = kDefaultMaxHistory) noexcept;

    void onSceneGenerationChanged(std::uint64_t sceneGeneration) noexcept;

    // --- Material commands ---
    [[nodiscard]] std::optional<MaterialCommandDispatch> updatePreview(
        const runtime::MaterialSnapshot& current,
        MaterialField field,
        runtime::MaterialEditScope scope,
        const MaterialFieldValue& newValue);

    bool commitPreview() noexcept;

    [[nodiscard]] std::optional<MaterialCommandDispatch> commitSingleStep(
        const runtime::MaterialSnapshot& current,
        MaterialField field,
        runtime::MaterialEditScope scope,
        const MaterialFieldValue& newValue);

    [[nodiscard]] std::optional<MaterialCommandDispatch>
    cancelPreview(const runtime::MaterialSnapshot& current);

    [[nodiscard]] std::expected<MaterialCommandDispatch, std::string> requestUndo(
        const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration);

    [[nodiscard]] std::expected<MaterialCommandDispatch, std::string> requestRedo(
        const runtime::MaterialSnapshot* targetSnapshot, std::uint64_t activeSceneGeneration);

    void onMaterialEditResult(
        bool succeeded, const std::optional<runtime::MaterialSnapshot>& resultingSnapshot) noexcept;

    // --- Transform commands (shared by Inspector Transform and Scene View Gizmo) ---
    [[nodiscard]] std::optional<TransformCommandDispatch> updateTransformPreview(
        const runtime::SceneNodeDetails& current, const scene::Transform& newTransform);

    bool commitTransformPreview() noexcept;

    [[nodiscard]] std::optional<TransformCommandDispatch> commitTransformSingleStep(
        const runtime::SceneNodeDetails& current, const scene::Transform& newTransform);

    [[nodiscard]] std::optional<TransformCommandDispatch>
    cancelTransformPreview(const runtime::SceneNodeDetails& current);

    [[nodiscard]] std::expected<TransformCommandDispatch, std::string> requestTransformUndo(
        const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration);

    [[nodiscard]] std::expected<TransformCommandDispatch, std::string> requestTransformRedo(
        const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration);

    void onTransformEditResult(
        bool succeeded, const std::optional<runtime::SceneNodeDetails>& resultingSnapshot) noexcept;

    // --- Visibility commands ---
    [[nodiscard]] std::optional<VisibilityCommandDispatch> commitVisibilitySingleStep(
        const runtime::SceneNodeDetails& current, bool visible, bool castShadows);

    [[nodiscard]] std::expected<VisibilityCommandDispatch, std::string> requestVisibilityUndo(
        const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration);

    [[nodiscard]] std::expected<VisibilityCommandDispatch, std::string> requestVisibilityRedo(
        const runtime::SceneNodeDetails* targetSnapshot, std::uint64_t activeSceneGeneration);

    void onVisibilityEditResult(bool succeeded) noexcept;

    // --- Scene structure commands (Rename / Reparent / Spawn / Duplicate / Delete) ---
    void recordRename(RenameNodeCommand cmd);
    void recordReparent(ReparentNodeCommand cmd);
    void recordCreateSubtree(CreateSubtreeCommand cmd);
    void recordDeleteSubtree(DeleteSubtreeCommand cmd);

    [[nodiscard]] std::expected<SceneOpCommandDispatch, std::string>
    requestSceneOpUndo(std::uint64_t activeSceneGeneration);
    [[nodiscard]] std::expected<SceneOpCommandDispatch, std::string>
    requestSceneOpRedo(std::uint64_t activeSceneGeneration);
    void onSceneOpResult(
        bool succeeded,
        const std::vector<std::pair<std::uint64_t, std::uint32_t>>& restoredMaterialIds =
            {}) noexcept;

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
    [[nodiscard]] bool hasActiveTransformPreview() const noexcept {
        return m_transformPreview.has_value();
    }
    [[nodiscard]] bool hasAnyActivePreview() const noexcept {
        return m_preview.has_value() || m_transformPreview.has_value();
    }
    [[nodiscard]] const std::optional<ActiveMaterialPreview>& activePreview() const noexcept {
        return m_preview;
    }
    [[nodiscard]] const std::optional<ActiveTransformPreview>&
    activeTransformPreview() const noexcept {
        return m_transformPreview;
    }
    [[nodiscard]] bool hasPendingDispatch() const noexcept {
        return m_pending.has_value() || m_pendingTransform.has_value() ||
               m_pendingVisibility.has_value() || m_pendingSceneOp.has_value();
    }
    [[nodiscard]] bool canUndo() const noexcept {
        return m_cursor > 0u && !hasPendingDispatch() && !hasAnyActivePreview();
    }
    [[nodiscard]] bool canRedo() const noexcept {
        return m_cursor < m_history.size() && !hasPendingDispatch() && !hasAnyActivePreview();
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
    [[nodiscard]] std::optional<UndoRedoTarget> nextUndoTarget() const noexcept;
    [[nodiscard]] std::optional<UndoRedoTarget> nextRedoTarget() const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> nextUndoObjectId() const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> nextRedoObjectId() const noexcept;

private:
    struct PendingDispatch {
        MaterialDispatchKind kind = MaterialDispatchKind::Preview;
        MaterialEditCommand staged{};
    };
    struct PendingTransformDispatch {
        MaterialDispatchKind kind = MaterialDispatchKind::Preview;
        TransformEditCommand staged{};
    };
    struct PendingVisibilityDispatch {
        MaterialDispatchKind kind = MaterialDispatchKind::SingleStepCommit;
        VisibilityEditCommand staged{};
    };
    struct PendingSceneOpDispatch {
        MaterialDispatchKind kind = MaterialDispatchKind::Undo;
        SceneOpAction action = SceneOpAction::Rename;
    };

    void pushCommand(EditorCommand command) noexcept;

    std::size_t m_maxHistory = kDefaultMaxHistory;
    std::uint64_t m_sceneGeneration = 0u;
    std::vector<EditorCommand> m_history;
    std::size_t m_cursor = 0u;
    std::optional<ActiveMaterialPreview> m_preview;
    std::optional<PendingDispatch> m_pending;
    std::optional<ActiveTransformPreview> m_transformPreview;
    std::optional<PendingTransformDispatch> m_pendingTransform;
    std::optional<PendingVisibilityDispatch> m_pendingVisibility;
    std::optional<PendingSceneOpDispatch> m_pendingSceneOp;
    bool m_dirty = false;
};

} // namespace ar::app
