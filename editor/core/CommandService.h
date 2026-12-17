#pragma once

#include "core/Error.h"
#include "editor/EditorTypes.h"
#include "runtime/SceneOutline.h"
#include "scene/StaticScene.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ar::runtime {
class RuntimeSession;
} // namespace ar::runtime

namespace ar::app {

// Commands borrow narrow capabilities. The runtime adapter is assembled once at the UI boundary.
class ISceneQueries {
public:
    virtual ~ISceneQueries() = default;
    [[nodiscard]] virtual std::uint64_t activeSceneGeneration() const noexcept = 0;
    [[nodiscard]] virtual std::optional<runtime::SceneNodeDetails>
    findSceneNode(std::uint64_t objectId) const = 0;
    [[nodiscard]] virtual std::optional<runtime::MaterialSnapshot>
    findNodeMaterial(std::uint64_t objectId) const = 0;
    [[nodiscard]] virtual std::optional<runtime::SceneSubtreeSnapshot>
    captureSubtreeSnapshot(std::uint64_t objectId) const = 0;
};

class IMaterialEdits {
public:
    virtual ~IMaterialEdits() = default;
    [[nodiscard]] virtual std::expected<runtime::MaterialSnapshot, core::Error>
    updateNodeMaterial(const runtime::MaterialEditRequest& request) = 0;
};

class INodeEdits {
public:
    virtual ~INodeEdits() = default;
    [[nodiscard]] virtual std::expected<runtime::SceneNodeDetails, core::Error>
    updateNodeLight(const runtime::LightEditRequest& request) = 0;
    [[nodiscard]] virtual std::expected<runtime::SceneNodeDetails, core::Error>
    updateNodeTransform(const runtime::TransformEditRequest& request) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    setNodeVisibility(std::uint64_t objectId, bool visible, bool castShadows) = 0;
    [[nodiscard]] virtual std::expected<runtime::SceneNodeDetails, core::Error>
    renameNode(std::uint64_t objectId, std::string_view name) = 0;
};

class IHierarchyEdits {
public:
    virtual ~IHierarchyEdits() = default;
    [[nodiscard]] virtual std::expected<void, core::Error> setNodeParent(
        std::uint64_t objectId,
        std::uint64_t parentId,
        scene::ReparentMode mode,
        std::optional<scene::Transform> localTransform = std::nullopt) = 0;
    [[nodiscard]] virtual std::expected<std::optional<runtime::SceneNodeDetails>, core::Error>
    pollMeshSpawn(
        std::uint64_t& ticket,
        const std::filesystem::path& assetRef,
        std::string_view name,
        const scene::Transform& localTransform,
        runtime::SceneSubtreeSnapshot* undoSnapshot = nullptr) = 0;
    virtual void cancelMeshSpawn(std::uint64_t ticket) = 0;
    [[nodiscard]] virtual std::expected<runtime::SceneNodeDetails, core::Error> spawnLightNode(
        const scene::LocalLight& light,
        std::string_view name,
        const scene::Transform& localTransform,
        std::uint64_t parentId = scene::kNoParent,
        runtime::SceneSubtreeSnapshot* undoSnapshot = nullptr) = 0;
    [[nodiscard]] virtual std::expected<runtime::SceneNodeDetails, core::Error> duplicateNode(
        std::uint64_t objectId, runtime::SceneSubtreeSnapshot* undoSnapshot = nullptr) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error> removeNode(std::uint64_t objectId) = 0;
    [[nodiscard]] virtual std::expected<runtime::SceneNodeDetails, core::Error>
    restoreSubtreeSnapshot(const runtime::SceneSubtreeSnapshot& snapshot) = 0;
};

class ICommandBackend : public ISceneQueries,
                        public IMaterialEdits,
                        public INodeEdits,
                        public IHierarchyEdits {
public:
    ~ICommandBackend() override = default;
};

// Adapts runtime::RuntimeSession to ICommandBackend without taking ownership.
class RuntimeCommandBackend final : public ICommandBackend {
public:
    explicit RuntimeCommandBackend(runtime::RuntimeSession& session) noexcept
        : m_session(session) {}

    [[nodiscard]] std::uint64_t activeSceneGeneration() const noexcept override;
    [[nodiscard]] std::optional<runtime::SceneNodeDetails>
    findSceneNode(std::uint64_t objectId) const override;
    [[nodiscard]] std::optional<runtime::MaterialSnapshot>
    findNodeMaterial(std::uint64_t objectId) const override;
    [[nodiscard]] std::expected<runtime::MaterialSnapshot, core::Error>
    updateNodeMaterial(const runtime::MaterialEditRequest& request) override;
    [[nodiscard]] std::expected<runtime::SceneNodeDetails, core::Error>
    updateNodeLight(const runtime::LightEditRequest& request) override;
    [[nodiscard]] std::expected<runtime::SceneNodeDetails, core::Error>
    updateNodeTransform(const runtime::TransformEditRequest& request) override;
    [[nodiscard]] std::expected<void, core::Error>
    setNodeVisibility(std::uint64_t objectId, bool visible, bool castShadows) override;
    [[nodiscard]] std::expected<runtime::SceneNodeDetails, core::Error>
    renameNode(std::uint64_t objectId, std::string_view name) override;
    [[nodiscard]] std::expected<void, core::Error> setNodeParent(
        std::uint64_t objectId,
        std::uint64_t parentId,
        scene::ReparentMode mode,
        std::optional<scene::Transform> localTransform = std::nullopt) override;
    [[nodiscard]] std::expected<std::optional<runtime::SceneNodeDetails>, core::Error>
    pollMeshSpawn(
        std::uint64_t& ticket,
        const std::filesystem::path& assetRef,
        std::string_view name,
        const scene::Transform& localTransform,
        runtime::SceneSubtreeSnapshot* undoSnapshot = nullptr) override;
    void cancelMeshSpawn(std::uint64_t ticket) override;
    [[nodiscard]] std::expected<runtime::SceneNodeDetails, core::Error> spawnLightNode(
        const scene::LocalLight& light,
        std::string_view name,
        const scene::Transform& localTransform,
        std::uint64_t parentId = scene::kNoParent,
        runtime::SceneSubtreeSnapshot* undoSnapshot = nullptr) override;
    [[nodiscard]] std::expected<runtime::SceneNodeDetails, core::Error> duplicateNode(
        std::uint64_t objectId, runtime::SceneSubtreeSnapshot* undoSnapshot = nullptr) override;
    [[nodiscard]] std::expected<void, core::Error> removeNode(std::uint64_t objectId) override;
    [[nodiscard]] std::optional<runtime::SceneSubtreeSnapshot>
    captureSubtreeSnapshot(std::uint64_t objectId) const override;
    [[nodiscard]] std::expected<runtime::SceneNodeDetails, core::Error>
    restoreSubtreeSnapshot(const runtime::SceneSubtreeSnapshot& snapshot) override;

private:
    runtime::RuntimeSession& m_session;
};

struct CommandEnv {
    using MaterialRemaps = std::vector<std::pair<std::uint64_t, std::uint32_t>>;
    CommandEnv(ICommandBackend& backend, EditorSelection& selected, MaterialRemaps remaps = {})
        : queries(backend), materials(backend), nodes(backend), hierarchy(backend),
          selection(selected), remappedMaterialIds(std::move(remaps)) {}
    const ISceneQueries& queries;
    IMaterialEdits& materials;
    INodeEdits& nodes;
    IHierarchyEdits& hierarchy;
    EditorSelection& selection;
    // Filled by subtree-restore commands so CommandService can remap cached material IDs
    // in sibling commands on the same undo stack.
    MaterialRemaps remappedMaterialIds;
};

enum class CommandProgress { Pending, Committed };

class IEditorCommand {
public:
    virtual ~IEditorCommand() = default;

    [[nodiscard]] virtual std::string_view label() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t sceneGeneration() const noexcept = 0;

    // Only the queue may suspend first execution. History and compound commands stay synchronous.
    virtual std::expected<CommandProgress, core::Error> advance(CommandEnv& env) {
        auto executed = execute(env);
        if (!executed) {
            return std::unexpected(std::move(executed.error()));
        }
        return CommandProgress::Committed;
    }
    virtual void cancelPending(CommandEnv&) {}
    [[nodiscard]] virtual std::expected<void, core::Error> execute(CommandEnv& env) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error> undo(CommandEnv& env) = 0;

    virtual void onMaterialIdsRemapped(
        std::span<const std::pair<std::uint64_t, std::uint32_t>> /*remapped*/) noexcept {}
};

// Executes a sequence of child commands atomically: if any child fails during execute(),
// previously succeeded children are undone in reverse order and the error is returned.
class CompoundCommand final : public IEditorCommand {
public:
    CompoundCommand(
        std::string label,
        std::uint64_t sceneGeneration,
        std::vector<std::unique_ptr<IEditorCommand>> children);

    [[nodiscard]] std::string_view label() const noexcept override {
        return m_label;
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept override {
        return m_sceneGeneration;
    }

    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) override;
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) override;
    void onMaterialIdsRemapped(
        std::span<const std::pair<std::uint64_t, std::uint32_t>> remapped) noexcept override;

private:
    std::string m_label;
    std::uint64_t m_sceneGeneration = 0u;
    std::vector<std::unique_ptr<IEditorCommand>> m_children;
};

// Descriptor for a continuous interactive drag/slider preview (material slider, gizmo drag, etc.).
struct PreviewTransaction {
    std::string key;
    std::uint64_t sceneGeneration = 0u;
    std::function<std::expected<void, core::Error>(CommandEnv&)> applyLatest;
    std::function<std::expected<void, core::Error>(CommandEnv&)> revertToInitial;
    std::function<std::unique_ptr<IEditorCommand>()> buildCommitCommand;
    bool hasPendingApply = false;
    bool modified = false;
    bool applied = false;
    bool commitRequested = false;
    bool cancelRequested = false;
};

struct CommandFlushResult {
    std::size_t executedCount = 0u;
    bool anyFailed = false;
    std::string statusMessage;
    bool statusOk = true;
};

// Layer-2 pure CPU unified command queue, continuous preview coalescer, and undo/redo stack.
// Zero ImGui dependency; safe to unit test without any window or GPU device.
class CommandService {
public:
    static constexpr std::size_t kDefaultMaxUndoDepth = 128u;

    explicit CommandService(std::size_t maxDepth = kDefaultMaxUndoDepth) noexcept;

    // Scene switches release runtime mesh prefetches in StaticSceneSession::cancelAllMeshPrefetches
    // before advancing sceneGeneration; this clears only editor-side queues/history without
    // issuing duplicate runtime cancellations. Same-scene shutdown uses cancelPendingEdits(env).
    void onSceneGenerationChanged(std::uint64_t generation) noexcept;

    // Deferred queue API (called during UI panel onDraw; executed in frame-end flush).
    void enqueue(std::unique_ptr<IEditorCommand> command);
    void requestUndo() noexcept {
        m_pendingUndoCount += 1u;
    }
    void requestRedo() noexcept {
        m_pendingRedoCount += 1u;
    }

    // Continuous preview transaction API (slider / gizmo drag).
    void updatePreview(PreviewTransaction transaction);
    void requestCommitPreview() noexcept;
    void requestCancelPreview() noexcept;
    [[nodiscard]] bool hasActivePreview() const noexcept {
        return !m_previews.empty();
    }

    // Executes queued preview updates, commands, and undo/redo requests serially at frame end.
    [[nodiscard]] CommandFlushResult flush(CommandEnv& env);
    // Shutdown only: discard queued edits/undo, roll back applied previews without executing them.
    [[nodiscard]] std::expected<void, core::Error> cancelPendingEdits(CommandEnv& env);

    [[nodiscard]] bool canUndo() const noexcept {
        return m_cursor > 0u;
    }
    [[nodiscard]] bool canRedo() const noexcept {
        return m_cursor < m_stack.size();
    }
    [[nodiscard]] std::size_t undoCount() const noexcept {
        return m_cursor;
    }
    [[nodiscard]] std::size_t redoCount() const noexcept {
        return m_stack.size() - m_cursor;
    }
    [[nodiscard]] std::string_view nextUndoLabel() const noexcept;
    [[nodiscard]] std::string_view nextRedoLabel() const noexcept;

    [[nodiscard]] bool hasPendingCommands() const noexcept {
        return !m_pendingQueue.empty();
    }
    [[nodiscard]] bool isDirty() const noexcept {
        if (m_dirty || m_externalDirty || hasPendingCommands()) {
            return true;
        }
        for (const auto& preview : m_previews) {
            if (preview.applied) {
                return true;
            }
        }
        return false;
    }
    void markDirty() noexcept {
        m_externalDirty = true;
    }
    void onSaveResult(bool succeeded) noexcept;

    void clear() noexcept;

private:
    void pushCommitted(std::unique_ptr<IEditorCommand> command);
    void updateDirtyFlag() noexcept;
    void propagateMaterialRemap(
        std::span<const std::pair<std::uint64_t, std::uint32_t>> remapped) noexcept;

    std::size_t m_maxDepth = kDefaultMaxUndoDepth;
    std::uint64_t m_sceneGeneration = 0u;
    std::vector<std::unique_ptr<IEditorCommand>> m_stack;
    std::size_t m_cursor = 0u;
    std::optional<std::size_t> m_savedCursor = 0u;
    bool m_dirty = false;
    bool m_externalDirty = false;

    std::deque<std::unique_ptr<IEditorCommand>> m_pendingQueue;
    std::size_t m_pendingUndoCount = 0u;
    std::size_t m_pendingRedoCount = 0u;

    std::deque<PreviewTransaction> m_previews;
};

} // namespace ar::app
