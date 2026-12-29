#pragma once

#include "core/Error.h"
#include "editor/EditorTypes.h"
#include "runtime/SceneEdits.h"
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

namespace ar::app {

using runtime::IHierarchyEdits;
using runtime::IMaterialEdits;
using runtime::INodeEdits;
using runtime::ISceneLightingEdits;
using runtime::ISceneQueries;
using ICommandBackend = runtime::ISceneEdits;

struct CommandEnv {
    using MaterialRemaps = std::vector<std::pair<std::uint64_t, std::uint32_t>>;
    CommandEnv(ICommandBackend& backend, EditorSelection& selected, MaterialRemaps remaps = {})
        : queries(backend), materials(backend), nodes(backend), hierarchy(backend),
          lighting(backend), selection(selected), remappedMaterialIds(std::move(remaps)) {}
    const ISceneQueries& queries;
    IMaterialEdits& materials;
    INodeEdits& nodes;
    IHierarchyEdits& hierarchy;
    ISceneLightingEdits& lighting;
    EditorSelection& selection;
    // Filled by subtree-restore commands so CommandService can remap cached material IDs
    // in sibling commands on the same undo stack.
    MaterialRemaps remappedMaterialIds;

    struct MaterialView {
        const ISceneQueries& queries;
        IMaterialEdits& materials;
    };
    struct NodeView {
        const ISceneQueries& queries;
        INodeEdits& nodes;
    };
    struct HierarchyView {
        const ISceneQueries& queries;
        IHierarchyEdits& hierarchy;
        EditorSelection& selection;
        MaterialRemaps& remappedMaterialIds;
    };
    struct LightingView {
        const ISceneQueries& queries;
        ISceneLightingEdits& lighting;
    };

    [[nodiscard]] MaterialView materialView() noexcept {
        return MaterialView{queries, materials};
    }
    [[nodiscard]] NodeView nodeView() noexcept {
        return NodeView{queries, nodes};
    }
    [[nodiscard]] HierarchyView hierarchyView() noexcept {
        return HierarchyView{queries, hierarchy, selection, remappedMaterialIds};
    }
    [[nodiscard]] LightingView lightingView() noexcept {
        return LightingView{queries, lighting};
    }
};

using MaterialCommandView = CommandEnv::MaterialView;
using NodeCommandView = CommandEnv::NodeView;
using HierarchyCommandView = CommandEnv::HierarchyView;
using LightingCommandView = CommandEnv::LightingView;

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

// Least-privilege leaf bases: CommandService dispatches through CommandEnv while concrete
// commands only receive the capability view matching their mutation domain.
class IMaterialCommand : public IEditorCommand {
public:
    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) final {
        return executeMaterial(env.materialView());
    }
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) final {
        return undoMaterial(env.materialView());
    }

protected:
    [[nodiscard]] virtual std::expected<void, core::Error>
    executeMaterial(MaterialCommandView view) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    undoMaterial(MaterialCommandView view) = 0;
};

class INodeCommand : public IEditorCommand {
public:
    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) final {
        return executeNode(env.nodeView());
    }
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) final {
        return undoNode(env.nodeView());
    }

protected:
    [[nodiscard]] virtual std::expected<void, core::Error> executeNode(NodeCommandView view) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error> undoNode(NodeCommandView view) = 0;
};

class IHierarchyCommand : public IEditorCommand {
public:
    std::expected<CommandProgress, core::Error> advance(CommandEnv& env) final {
        return advanceHierarchy(env.hierarchyView());
    }
    void cancelPending(CommandEnv& env) final {
        cancelPendingHierarchy(env.hierarchyView());
    }
    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) final {
        return executeHierarchy(env.hierarchyView());
    }
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) final {
        return undoHierarchy(env.hierarchyView());
    }

protected:
    virtual std::expected<CommandProgress, core::Error>
    advanceHierarchy(HierarchyCommandView view) {
        auto executed = executeHierarchy(view);
        if (!executed) {
            return std::unexpected(std::move(executed.error()));
        }
        return CommandProgress::Committed;
    }
    virtual void cancelPendingHierarchy(HierarchyCommandView) {}
    [[nodiscard]] virtual std::expected<void, core::Error>
    executeHierarchy(HierarchyCommandView view) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    undoHierarchy(HierarchyCommandView view) = 0;
};

class ILightingCommand : public IEditorCommand {
public:
    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) final {
        return executeLighting(env.lightingView());
    }
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) final {
        return undoLighting(env.lightingView());
    }

protected:
    [[nodiscard]] virtual std::expected<void, core::Error>
    executeLighting(LightingCommandView view) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    undoLighting(LightingCommandView view) = 0;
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

struct CommandFlushOptions {
    bool commitActivePreview = false;
};

struct FrameEditReceipt {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t editRevision = 0u;
    std::size_t executedCount = 0u;
    bool anyFailed = false;
    bool hasPendingCommands = false;
    bool hasActivePreview = false;
    bool isDirty = false;
    std::string statusMessage;
    bool statusOk = true;
};

using CommandFlushResult = FrameEditReceipt;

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
    // Records an already-applied persistent scene mutation (e.g. atomic observation preset load)
    // directly into undo/redo history so subsequent undo/redo and dirty tracking remain consistent.
    void recordCommittedCommand(std::unique_ptr<IEditorCommand> command);
    void requestUndo() noexcept {
        m_pendingUndoCount += 1u;
        ++m_editRevision;
    }
    void requestRedo() noexcept {
        m_pendingRedoCount += 1u;
        ++m_editRevision;
    }

    // Continuous preview transaction API (slider / gizmo drag).
    void updatePreview(PreviewTransaction transaction);
    void requestCommitPreview() noexcept;
    void requestCancelPreview() noexcept;
    [[nodiscard]] bool hasActivePreview() const noexcept {
        return !m_previews.empty();
    }
    [[nodiscard]] std::string_view activePreviewKey() const noexcept {
        return m_previews.empty() ? std::string_view{} : std::string_view{m_previews.back().key};
    }

    // Executes one frame edit pass: resolve preview decisions, advance queued async/sync commands
    // at most once, apply pending undo/redo, and stamp a FrameEditReceipt.
    [[nodiscard]] FrameEditReceipt flush(CommandEnv& env, CommandFlushOptions options = {});
    // Commits active previews before saving without advancing m_pendingQueue or undo/redo.
    [[nodiscard]] FrameEditReceipt commitPreviewsOnly(CommandEnv& env);
    // Shutdown only: discard queued edits/undo, roll back applied previews without executing them.
    [[nodiscard]] std::expected<void, core::Error> cancelPendingEdits(CommandEnv& env);

    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept {
        return m_sceneGeneration;
    }
    [[nodiscard]] std::uint64_t editRevision() const noexcept {
        return m_editRevision;
    }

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
        ++m_editRevision;
    }
    void onSaveResult(bool succeeded) noexcept;

    void clear() noexcept;

private:
    bool resolvePreviews(
        CommandEnv& env,
        std::uint64_t activeGen,
        bool commitActivePreview,
        FrameEditReceipt& result);
    bool
    advanceQueuedCommandsOnce(CommandEnv& env, std::uint64_t activeGen, FrameEditReceipt& result);
    void finalizeReceipt(std::uint64_t activeGen, FrameEditReceipt& result) noexcept;
    void pushCommitted(std::unique_ptr<IEditorCommand> command);
    void updateDirtyFlag() noexcept;
    void propagateMaterialRemap(
        std::span<const std::pair<std::uint64_t, std::uint32_t>> remapped) noexcept;

    std::size_t m_maxDepth = kDefaultMaxUndoDepth;
    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_editRevision = 0u;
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
